/*
 * SpaceAllocation.cpp
 *
 *  Cell allocation for a ProtoSpace: refilling a context's free cells from
 *  the free chunks or the OS (getFreeCells), heap limits and the headroom
 *  wait, collector tuning setters, the adaptive heap entry points and
 *  returnUnusedCellBatch.  Split from ProtoSpace.cpp (protoCore 4, phase 1).
 */

#include "../gc/GcInternal.h"
#include "../object/ObjectInternal.h"
#include "../string/StringInternal.h"
#include "../list/ListInternal.h"
#include "../keyed/KeyedInternal.h"
#include "../module/ModuleInternal.h"
#include "../space/SpaceInternal.h"
#include "../gc/BigCell.h"
#include "../module/ModuleCache.h"
#include "../gc/AdaptiveHeap.h"
#include "../gc/Sweep.h"
#include "../gc/MarkStack.h"
#include <algorithm>
#include <iostream>
#include <cstdlib>
#include <set>
#include <vector>
#include <vector>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <thread>
#include <cstring>
#if defined(__linux__)
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace proto {

    namespace {
        /** Maximum bytes to request from the OS in a single getFreeCells allocation (16 MiB). */
        constexpr proto_ulong kMaxBytesPerOSAllocation = 16u * 1024u * 1024u;
        /** Maximum number of blocks (BigCells) per OS request. */
        constexpr int kMaxBlocksPerOSAllocation = static_cast<int>(kMaxBytesPerOSAllocation / sizeof(BigCell));

        /**
         * The base address of every OS block of every space's cell heap.
         *
         * protoCore never returns cell memory to the system, not even when a
         * space is destroyed (docs/MemoryModel.md section 1): cells of a dead
         * space may still be reached from the process-wide tables (a module
         * another space adopted, for one).  Until 2.14.5 the base pointers
         * were dropped once the block was chained into cells, so a destroyed
         * space left blocks that nothing in the process pointed at, and
         * LeakSanitizer reported them at exit.  Recording them states the
         * retention in the code: the blocks are reachable for the life of
         * the process, which is what the design says they are.  One push per
         * OS block (at most 16 MiB of cells), under globalMutex.
         *
         * Never destroyed, like the other process-wide structures a collector
         * reaches: a process may exit while a collector grows a heap.
         */
        std::vector<void*>& retainedHeapBlocks() {   // guarded by globalMutex
            static auto* blocks = new std::vector<void*>();
            return *blocks;
        }

        /**
         * The perennial empty list each shard of the global mutable table
         * starts with.  The first mutable object stored in a shard replaces
         * its root with a heap tree, and nothing referenced the perennial
         * empty any more: 256 cells per process that LeakSanitizer reported
         * at exit.  Perennial means reachable for the life of the process, so
         * they are held in initialMutableShardRoots (below, outside this
         * namespace).
         */
        /**
         * Under a hard heap limit, all running threads' refill batches
         * together use at most maxHeapSize / kLimitBatchFraction cells: each
         * refill is capped at maxHeapSize / (kLimitBatchFraction * threads).
         * Cells a thread holds in its private freelist count against the
         * limit but cannot be reclaimed, so this bounds the part of the limit
         * that is out of the collector's reach.
         */
        constexpr proto_long kLimitBatchFraction = 8;
        /**
         * Floor of a capped refill, so that a very small limit or many threads
         * do not turn every few allocations into a refill under globalMutex.
         */
        constexpr proto_long kMinLimitedBatchCells = 512;

        std::atomic<uint64_t> s_getFreeCellsCalls{0};
        static long long diagCurrentTid() {
#if defined(__linux__)
            return static_cast<long long>(syscall(SYS_gettid));
#else
            return static_cast<long long>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
        }
        std::mutex s_diagTidsMutex;
        std::unordered_set<long long> s_diagTids;
        void diagPrintAllocCount() {
            (void)s_getFreeCellsCalls;
            (void)s_diagTidsMutex;
            (void)s_diagTids;
        }
        using sweep::publishFreeChunk;
        using sweep::recycleFreeChunk;
    }

    // Wait for the GC to complete a collection cycle, GC-safely.  The caller
    // holds `lock` (globalMutex).  The waiting thread leaves the stop-the-world
    // running set — so the GC quorum (parkedThreads >= runningThreads) is
    // computed without it and it cannot stall a collection — sleeps until a
    // cycle finishes (or a 50 ms watchdog fires, so a missed notify costs
    // latency, not a hang), rejoins the running set, and parks at a safepoint
    // if a stop-the-world began while it slept.  See
    // docs/archive/design-specs/2026-05-22-allocation-limit-oom-design.md.
    static void reclaimWaitLocked(ProtoSpace* space,
                                  std::unique_lock<std::recursive_mutex>& lock,
                                  ProtoContext* ctx) {
        const uint64_t startCycle =
            space->gcCycleCount.load(std::memory_order_relaxed);
        // Under the adaptive heap controller the wait ends when a cycle
        // COMPLETES, including one already in flight.  gcCycleCount counts
        // cycle starts, and a request made during a cycle is cleared at its
        // end, so waiting for a change of gcCycleCount from inside a cycle
        // lasted until the 50 ms watchdog: a stall the controller would read
        // as collection pressure.  Fixed limits keep the historical predicate.
        const bool byCompletion = adaptive::isEnabled(space);
        const uint64_t startCompleted = adaptive::cyclesCompleted(space);
        // The wait also ends when cells are published to the freelist
        // (adaptive::cellsPublished wakes one waiter per publication): the
        // sweep publishes chunks while it runs, and a thread that slept until
        // the watchdog polled the freelist every 50 ms meanwhile
        // (docs/specs/2026-10-03-collector-throughput-design.md, 4.4).
        const bool wakeOnCells = adaptive::earlyWake(space);
        // Make sure a collection will actually run.
        if (!space->gcStarted) {
            adaptive::noteCycleRequested(space);
            space->gcStarted = true;
        }
        space->gcCV.notify_all();
        const bool managed = ctx && ctx->thread;
        // Leave the running set -- of every space this OS thread belongs to,
        // when it has a thread: a thread shared by several spaces would stall
        // their collections otherwise (multispace::goOut).  A GC already parked
        // on the Phase-1 quorum must re-evaluate it, hence the notify.
        if (managed) {
            multispace::goOut(space);
        } else {
            space->runningThreads.fetch_sub(1, std::memory_order_acq_rel);
        }
        space->gcCV.notify_all();
        const auto waitStart = std::chrono::steady_clock::now();
        adaptive::waitBegin(space);
        adaptive::WakeReason reason = adaptive::WakeReason::Watchdog;
        space->memoryReclaimedCV.wait_for(
            lock, std::chrono::milliseconds(50),
            [space, startCycle, byCompletion, startCompleted, wakeOnCells, &reason] {
                if (space->state == SPACE_STATE_ENDING) {
                    reason = adaptive::WakeReason::Ending;
                    return true;
                }
                if (wakeOnCells && (space->freeChunks || space->freeCells)) {
                    reason = adaptive::WakeReason::Cells;
                    return true;
                }
                if (adaptive::cyclesCompleted(space) != startCompleted
                    || (!byCompletion
                        && space->gcCycleCount.load(std::memory_order_relaxed) != startCycle)) {
                    reason = adaptive::WakeReason::Cycle;
                    return true;
                }
                return false;
            });
        adaptive::waitEnd(space, reason);
        // Mutator stall for the adaptive heap controller (a no-op unless it
        // is enabled for this space).  globalMutex is held again here.
        adaptive::recordMutatorWait(space, static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - waitStart).count()));
#ifdef PROTOCORE_GC_INSTRUMENT
        gcprof::headroomWaitNs.fetch_add(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - waitStart).count()),
            std::memory_order_relaxed);
        gcprof::headroomWaits.fetch_add(1, std::memory_order_relaxed);
#endif
        // Rejoin the stop-the-world protocol: park if a stop-the-world began
        // while this thread was out of the running set.  Park ONLY, never
        // ProtoContext::safepoint().  This wait runs from the heap checkpoint
        // of an outermost critical section (or the depth-0 refill path), inside
        // native code that may hold a half-built structure only in C++ locals
        // and in the context's young chain -- for example a list a primitive is
        // about to turn into a tuple.  safepoint() hands that chain to the
        // collector once the context crosses maxAllocatedCellsPerContext, which
        // makes those cells candidates while nothing references them; the next
        // cycle frees them.  Young generations are submitted only when a
        // context is destroyed or at a safepoint() the embedder calls.
        if (managed) {
            // multispace::comeBack re-locks globalMutex (in the multi-space
            // case) and parks on the stop-the-world cv, so globalMutex is
            // released around it: holding it across the park would leave it
            // owned (recursive_mutex drops only one level) and wedge the GC.
            // It parks in any member space that is stopped, and drops this
            // thread's cache entries if a stop-the-world completed meanwhile
            // (the caches are not GC roots).
            lock.unlock();
            multispace::comeBack(space, ctx);
            lock.lock();
            return;
        }
        // A context without a thread rejoins UNDER globalMutex.  The collector
        // raises stwFlag and evaluates its quorum (parkedThreads >=
        // runningThreads) under globalMutex too, so the increment and the flag
        // check below are one step for it: either the quorum it evaluates
        // counts this thread, and it waits for the park below, or this thread
        // sees the flag and parks.  Done with the mutex released, the two were
        // ordered only by the atomics' memory order (an acq_rel increment
        // against a seq_cst load -- a store-load pair that order does not
        // forbid from reordering), and a collector could stop the world
        // without this thread, which then ran through it.
        space->runningThreads.fetch_add(1, std::memory_order_acq_rel);
        if (ctx && space->stwFlag.load() &&
            !(space->gcThread && std::this_thread::get_id() == space->gcThread->get_id())
            && ctx->criticalSectionDepth == 0) {
            // A context without a thread parks the same way, keyed on the
            // context's own critical-section depth.  The wait releases
            // globalMutex (held once, by the caller's `lock`) while parked.
            space->impl->parkWaiters.fetch_add(1, std::memory_order_seq_cst);
            space->parkedThreads++;
            space->gcCV.notify_all();
            multispace::waitOutStop(space, lock);   // never returns from a terminal stop
            space->impl->parkWaiters.fetch_sub(1, std::memory_order_seq_cst);
            space->parkedThreads--;
        }
    }

    void ProtoSpace::waitForHeapHeadroom(ProtoContext* ctx) {
        // No limit configured, the GC thread itself, or a contextless caller:
        // nothing to enforce — these cannot, or need not, wait for the GC.
        // Read outside globalMutex: under the adaptive controller another
        // space's growth rewrites this ceiling (recomputeCeilings, under the
        // mutex), so the read is relaxed, as every unlocked read of it is.
        if (relaxedLoad(this->maxHeapSize) <= 0 || !ctx) return;
        if (this->gcThread &&
            std::this_thread::get_id() == this->gcThread->get_id()) return;

        std::unique_lock<std::recursive_mutex> lock(globalMutex);
        int  oomStrikes      = 0;
        bool oomCallbackUsed = false;
        // Under the controller a strike is counted once per COMPLETED cycle:
        // gcCycleCount counts cycle starts, and a check made while the next
        // cycle runs would read the previous cycle's figures a second time.
        auto cyclesSeen = [this]() -> uint64_t {
            return adaptive::isEnabled(this)
                ? adaptive::cyclesCompleted(this)
                : this->gcCycleCount.load(std::memory_order_relaxed);
        };
        uint64_t lastSeenCycle = cyclesSeen();
        for (;;) {
            if (this->state == SPACE_STATE_ENDING) return;
            // Room left to grow the heap, or recycled cells already waiting in
            // the freelist — the next allocation can be served without
            // crossing the ceiling.
            if (this->heapSize < this->maxHeapSize) return;
            if (this->freeChunks || this->freeCells) return;
            // At the ceiling with an empty freelist: let the GC reclaim, then
            // re-check.  reclaimWaitLocked leaves the running set for the wait
            // so this thread never stalls the stop-the-world quorum.
            reclaimWaitLocked(this, lock, ctx);
            if (this->freeChunks || this->freeCells) return;

            // The freelist is still empty.  Distinguish "no cycle has
            // completed yet" (reclaimWaitLocked returned on its 50 ms
            // timeout) from "a cycle completed and reclaimed nothing".  Only
            // the latter is evidence of out of memory.
            uint64_t cycle = cyclesSeen();
            if (cycle == lastSeenCycle) continue;  // collection still pending
            lastSeenCycle = cycle;

            // A full cycle completed without refilling the freelist.  OOM is
            // genuine when the cycle reclaimed nothing: no future cycle can
            // do better while the live set is unchanged.  Reclamation — not
            // mark-phase reachability — is the metric, because a live
            // context's un-submitted young generation fills the heap without
            // ever entering markedList.  Two consecutive zero-reclaim cycles
            // confirm it, absorbing a single cycle's timing races.
            //
            // Under the adaptive heap controller the condition is the one of
            // its design (section 3.4, adaptive::outOfMemoryStrike): the live
            // set the cycle marked, plus every other space's heap, does not
            // fit under the process budget H less one refill batch per
            // running thread -- or the cycle reclaimed nothing at all.  The
            // cells the cycle left unreclaimed are not the test: they include
            // the threads' batches, the young generations of calls in
            // progress and the cycle's own allocations (until 2.14.3 they
            // were, and small budgets with several threads came close to a
            // false out of memory).  Two consecutive cycles confirm it, the
            // second being the "one more cycle" after which the pending
            // allocation still cannot be served.  With fixed limits
            // (setHeapLimits) the rule is unchanged.
            adaptive::OutOfMemoryInputs oom;
            const bool controllerKnows = adaptive::outOfMemoryInputs(this, oom);
            proto_ulong reclaimed =
                this->reclaimedLastCycle.load(std::memory_order_relaxed);
            const bool strike = controllerKnows ? adaptive::outOfMemoryStrike(oom)
                                                : reclaimed == 0;
            if (strike) {
                if (++oomStrikes >= 2) {
                    if (!oomCallbackUsed && this->outOfMemoryCallback) {
                        // Give the embedder one chance to free its caches.
                        oomCallbackUsed = true;
                        oomStrikes = 0;
                        lock.unlock();
                        this->outOfMemoryCallback(ctx);
                        lock.lock();
                    } else {
                        // Confirmed, unrecoverable out of memory.
                        proto_ulong live = this->liveCellsLastCycle.load(
                            std::memory_order_relaxed);
                        const int ceiling = this->maxHeapSize;
                        lock.unlock();
                        if (controllerKnows) {
                            std::fprintf(stderr,
                                "protoCore: adaptive heap hard limit %" PROTO_FMT_U " cells "
                                "(process budget) reached; live set %" PROTO_FMT_U " cells "
                                "after a full cycle, other spaces %" PROTO_FMT_U " cells, "
                                "%" PROTO_FMT_U " cells not reclaimed, last cycle reclaimed %"
                                PROTO_FMT_U " — out of memory\n",
                                oom.budgetCells, oom.liveCells, oom.otherSpacesCells,
                                oom.retainedCells, oom.reclaimedCells);
                        } else {
                            std::fprintf(stderr,
                                "protoCore: heap hard limit %d cells reached; "
                                "live set %" PROTO_FMT_U " cells, last cycle reclaimed 0 — "
                                "out of memory\n", ceiling, live);
                        }
                        std::fflush(stderr);
                        std::abort();
                    }
                }
            } else {
                oomStrikes = 0;  // the GC freed cells, or the data fits
            }
        }
    }

    // The adaptive controller's soft-zone wait at a critical-section
    // checkpoint (adaptive::softZoneCheckpoint): a refill inside a critical
    // section went past S without waiting, so the thread waits here, at depth
    // 0, for the cycle in flight.  One reclaimWaitLocked (bounded by its 50 ms
    // watchdog); the next checkpoint waits again if the cycle is still running.
    void adaptive::softZoneCheckpoint(ProtoSpace* space, ProtoContext* ctx) {
        if (!ctx || ctx->criticalSectionDepth != 0) return;
        if (space->gcThread &&
            std::this_thread::get_id() == space->gcThread->get_id()) return;
        std::unique_lock<std::recursive_mutex> lock(ProtoSpace::globalMutex);
        if (space->state == SPACE_STATE_ENDING) return;
        if (!adaptive::softWaitPendingFor(space)) return;
        // Cells in the freelist: the refill that comes next is served
        // without growing the heap past S, so there is nothing to wait for.
        if (adaptive::earlyWake(space) && (space->freeChunks || space->freeCells)) return;
        reclaimWaitLocked(space, lock, ctx);
    }

    Cell* ProtoSpace::getFreeCells(ProtoContext* ctx) {
        // The sweep's helper threads never allocate (spec 6.5): they hold no
        // context and take no part in stop-the-world.
        if (sweep::isHelperThread()) {
            std::fprintf(stderr, "protoCore: a collector helper thread tried to allocate cells\n");
            std::fflush(stderr);
            std::abort();
        }
        std::unique_lock<std::recursive_mutex> lock(globalMutex);
        GC_LOCK_TRACE("getFreeCells ACQ");

        const bool isGcThread = this->gcThread &&
            std::this_thread::get_id() == this->gcThread->get_id();
        // The GC thread cannot wait on its own collection, and a contextless
        // caller is not a managed mutator — both bypass the ceiling.  Ordinary
        // mutator allocations honour it, including those inside a critical
        // section: the blocking enforcement runs at critical-section
        // boundaries (ProtoContext::heapLimitCheckpoint), and the OS-request
        // clamp below keeps heapSize from crossing maxHeapSize regardless.
        // With maxHeapSize == 0 (the default) the limit is disabled and this
        // whole path is the historical unbounded allocator, bit-for-bit.
        const bool limitExempt = this->maxHeapSize <= 0 || isGcThread || !ctx;

        // One-shot soft-zone wait: the soft watermark biases toward
        // reclamation once per getFreeCells call, never blocking past it.
        bool softWaited = false;

        // Adaptive heap controller: request a cycle while there is still
        // runway before S (a no-op unless the controller is enabled).
        adaptive::pace(this);
        adaptive::noteRefill(this, ctx ? (ctx->thread ? static_cast<const void*>(ctx->thread)
                                                      : static_cast<const void*>(ctx))
                                       : nullptr);

        for (;;) {
            // Effective batch size — larger when multiple threads run so each
            // refill amortises the lock acquisition over more cells.
            int batchSize = this->blocksPerAllocation;
            if (this->runningThreads > 1) {
                int scaled = this->blocksPerAllocation
                    * static_cast<int>(this->runningThreads.load()) * 4;
                if (scaled < 60000) scaled = 60000;
                if (scaled > 65536) scaled = 65536;
                batchSize = scaled;
            }
            // The OS request below keeps this unlimited size.
            const int unlimitedBatchSize = batchSize;

            // Under a hard heap limit, a refill is capped so that all running
            // threads' batches together use at most 1/kLimitBatchFraction of
            // the limit.  A batch counts against the limit as soon as it is
            // handed out, but no cycle can reclaim the cells a thread holds,
            // so unbounded batches (up to 65,536 cells each with several
            // threads) can exhaust a small limit while the live set is far
            // below it.  Without a limit nothing changes.
            const bool limitedBatches = this->maxHeapSize > 0;
            proto_long limitCap = 0;
            if (limitedBatches) {
                const proto_long threads = std::max(1, this->runningThreads.load());
                limitCap = static_cast<proto_long>(this->maxHeapSize) / (kLimitBatchFraction * threads);
                if (limitCap < kMinLimitedBatchCells) limitCap = kMinLimitedBatchCells;
                if (batchSize > limitCap) batchSize = static_cast<int>(limitCap);
            }

            // Path #5 v2: chunked freelist — O(1) chunk pop.
            if (this->freeChunks) {
                FreeChunk* chunk = this->freeChunks;
                // Sweep publishes chunks of any size (a segment full of dead
                // cells can exceed CELL_CHUNK_SIZE), and without a limit a
                // chunk is handed out whole.  Under a limit, split only a
                // chunk larger than the cap: when the cap does not bind (a
                // generous limit) the chunk is still handed out whole.
#ifdef PROTOCORE_GC_INSTRUMENT
                const bool freshChunk = gcprof::freshChunks().count(chunk) != 0;
#endif
                if (limitedBatches && chunk->count > static_cast<proto_ulong>(limitCap)) {
                    // Hand out only batchSize cells of this chunk: cut its
                    // chain after batchSize cells and leave the remainder
                    // (same tail) on the free-chunk list.
                    Cell* batchHead = chunk->head;
                    Cell* last = batchHead;
                    for (int i = 1; i < batchSize; ++i) last = last->getNext();
                    chunk->head = last->getNext();
                    chunk->count -= static_cast<proto_ulong>(batchSize);
                    last->internalSetNextRaw(nullptr);
                    relaxedFetchAdd(this->freeCellsCount, -batchSize);
#ifdef PROTOCORE_GC_INSTRUMENT
                    (freshChunk ? gcprof::refillFreshCells : gcprof::refillRecycledCells)
                        .fetch_add(static_cast<std::uint64_t>(batchSize), std::memory_order_relaxed);
#endif
                    GC_LOCK_TRACE("getFreeCells REL(chunk-split)");
                    return batchHead;
                }
                this->freeChunks = chunk->next;
                Cell* batchHead = chunk->head;
                relaxedFetchAdd(this->freeCellsCount, -static_cast<int>(chunk->count));
#ifdef PROTOCORE_GC_INSTRUMENT
                (freshChunk ? gcprof::refillFreshCells : gcprof::refillRecycledCells)
                    .fetch_add(chunk->count, std::memory_order_relaxed);
                if (freshChunk) gcprof::freshChunks().erase(chunk);
#endif
                recycleFreeChunk(this, chunk);
                GC_LOCK_TRACE("getFreeCells REL(chunk)");
                return batchHead;
            }

            // Legacy flat freelist fallback — populated by the per-context
            // destructor return path and by OS-allocation overflow.
            if (this->freeCells) {
                if (this->freeCellsCount <= batchSize) {
                    Cell* batchHead = this->freeCells;
                    this->freeCells = nullptr;
                    this->freeCellsTail = nullptr;
#ifdef PROTOCORE_GC_INSTRUMENT
                    gcprof::refillRecycledCells.fetch_add(
                        static_cast<std::uint64_t>(std::max(0, this->freeCellsCount)), std::memory_order_relaxed);
#endif
                    relaxedStore(this->freeCellsCount, 0);
                    GC_LOCK_TRACE("getFreeCells REL(flat-all)");
                    return batchHead;
                }
                Cell* batchHead = this->freeCells;
                Cell* current = batchHead;
                int count = 1;
                while (count < batchSize) {
                    Cell* next = current->getNext();
                    if (!next) break;
                    current = next;
                    count++;
                }
                this->freeCells = current->getNext();
                current->setNext(nullptr);
                relaxedFetchAdd(this->freeCellsCount, -count);
#ifdef PROTOCORE_GC_INSTRUMENT
                gcprof::refillRecycledCells.fetch_add(static_cast<std::uint64_t>(count), std::memory_order_relaxed);
#endif
                if (!this->freeCells) this->freeCellsTail = nullptr;
                GC_LOCK_TRACE("getFreeCells REL(flat-partial)");
                return batchHead;
            }

            // No free cells. Policy (2026-05-23 night): the clean
            // reaction is to refill from the OS — that is what
            // posix_memalign exists for. We do NOT trigger a GC
            // cycle here. Triggering on every freelist exhaustion,
            // independent of how full the heap is, was the historical
            // default but produced a perverse interaction with the
            // concurrent collector: the GC thread woke up,
            // immediately entered Phase-1 stop-the-world, and sat
            // there for the rest of the run because the mutator
            // workers don't park during a drain (no STW safepoint in
            // the bytecode dispatch). The Phase-1 barrier never
            // closed; mark + sweep ran exactly once at the very end
            // of the run. See
            // https://github.com/gamarino/protoST/blob/main/docs/archive/design-specs/2026-05-23-saturation-experiment.md
            // for the measurement (Phase-1 waited 2.27 s of a 2.5 s
            // run at workers=8).
            //
            // The GC is now driven exclusively by:
            //   * the soft/hard cap paths (waitForHeapHeadroom /
            //     reclaimWaitLocked) — those only kick in when a
            //     maxHeapSize is configured AND heapSize crosses
            //     softHeapLimit or maxHeapSize;
            //   * triggerGC(), the public freeRatio-driven entry
            //     point that callers can invoke explicitly;
            //   * ~ProtoSpace, which notifies on shutdown.
            // With the default maxHeapSize == 0 (no cap), getFreeCells
            // never triggers — the runtime grows by OS allocations
            // and the user gets the throughput they paid for. Set a
            // cap if you want the GC to kick in.

            // Size the OS allocation (unchanged sizing policy).  With a heap
            // limit the thread still receives only the capped batchSize; the
            // rest of the request is published as free chunks below.
            int blocksToAllocate;
            if (this->runningThreads > 1) {
                blocksToAllocate = unlimitedBatchSize;
            } else {
                blocksToAllocate = this->blocksPerAllocation * 50;
            }
            if (blocksToAllocate > kMaxBlocksPerOSAllocation)
                blocksToAllocate = kMaxBlocksPerOSAllocation;

            // --- Allocation-limit enforcement -------------------------------
            // Skipped entirely when no limit is set (maxHeapSize == 0) — then
            // the loop falls straight through to the OS-allocation path,
            // exactly as before this feature.  The exempt callers (the GC
            // thread, a contextless caller) never wait, but they are clamped
            // like everyone else: at the ceiling they get one batch, not a
            // whole OS block that would then feed the mutators.
            if (this->maxHeapSize > 0) {
                proto_long headroom = static_cast<proto_long>(this->maxHeapSize)
                              - static_cast<proto_long>(this->heapSize);
                if (headroom <= 0) {
                    // HARD zone: the heap is at its ceiling.
                    if (!limitExempt && ctx->criticalSectionDepth == 0) {
                        // A depth-0 caller holds no half-built tree, so it may
                        // block for the GC.  waitForHeapHeadroom returns once
                        // the freelist refills (or escalates a genuine OOM);
                        // re-check the freelist afterwards.
                        lock.unlock();
                        this->waitForHeapHeadroom(ctx);
                        lock.lock();
                        continue;
                    }
                    // Inside a critical section the thread cannot block — that
                    // would expose a helper's un-anchored cells to a STW
                    // cycle; nor can an exempt caller.  The critical-section entry checkpoint already
                    // enforced the limit; allow a bounded one-batch overshoot
                    // to satisfy this in-flight allocation.
                    blocksToAllocate = batchSize;
                } else {
                    if (this->softHeapLimit > 0
                        && this->heapSize >= this->softHeapLimit
                        && !limitExempt) {
                        const adaptive::SoftZone zone = adaptive::softZoneDecision(this);
                        if (zone == adaptive::SoftZone::Fixed) {
                            // SOFT zone, fixed limits: prefer reclamation over
                            // growth.  Wait one cycle, then re-check; grow only
                            // if that did not help.
                            if (!softWaited && ctx->criticalSectionDepth == 0) {
                                softWaited = true;
                                reclaimWaitLocked(this, lock, ctx);
                                continue;
                            }
                        } else if (zone == adaptive::SoftZone::Wait) {
                            // SOFT zone, adaptive controller: a cycle is
                            // requested or running.  Wait for it at depth 0
                            // (once per refill).  A caller that cannot wait
                            // (inside a critical section) or has waited
                            // already gets one batch, and its next
                            // critical-section checkpoint waits
                            // (ProtoContext::heapLimitCheckpoint).
                            if (!softWaited && ctx->criticalSectionDepth == 0) {
                                softWaited = true;
                                reclaimWaitLocked(this, lock, ctx);
                                continue;
                            }
                            adaptive::markSoftWaitPending(this);
                            if (blocksToAllocate > batchSize) blocksToAllocate = batchSize;
                        }
                        // SoftZone::Grow: no cycle pending -- after one cycle's
                        // wait the freelist is still empty: grow.
                    }
                    // Clamp the OS request so heapSize never crosses
                    // maxHeapSize.
                    if (static_cast<proto_long>(blocksToAllocate) > headroom)
                        blocksToAllocate = static_cast<int>(headroom);
                    // The partitioning below hands the first `batchSize` cells
                    // to the caller; keep batchSize within the (possibly
                    // clamped) allocation so it never indexes past the block.
                    if (batchSize > blocksToAllocate)
                        batchSize = blocksToAllocate;
                }
            }

            // --- OS allocation ----------------------------------------------
            // Do the expensive posix_memalign + chaining outside the lock so
            // other threads can make progress.
            lock.unlock();
            GC_LOCK_TRACE("getFreeCells REL(OS alloc)");

            Cell* newMemory = nullptr;
            int result = alignedArenaAlloc(reinterpret_cast<void**>(&newMemory),
                                        64,
                                        blocksToAllocate * sizeof(BigCell));
            if (result != 0) {
                // The OS itself is exhausted — beneath any protoCore ceiling.
                if (this->outOfMemoryCallback)
                    this->outOfMemoryCallback(ctx);
                std::fprintf(stderr,
                    "protoCore: OS allocation of %d cells failed (result %d) "
                    "— out of memory\n", blocksToAllocate, result);
                std::fflush(stderr);
                std::abort();
            }

            BigCell* bigCellPtr = reinterpret_cast<BigCell*>(newMemory);
            // Build the OS allocation as one contiguous chained block.
            for (int i = 0; i < blocksToAllocate - 1; ++i) {
                reinterpret_cast<Cell*>(&bigCellPtr[i])->internalSetNextRaw(
                    reinterpret_cast<Cell*>(&bigCellPtr[i+1]));
            }
            reinterpret_cast<Cell*>(&bigCellPtr[blocksToAllocate - 1])
                ->internalSetNextRaw(nullptr);

            // The first batchSize cells go directly to the calling thread.
            Cell* batchHead = reinterpret_cast<Cell*>(newMemory);
            reinterpret_cast<Cell*>(&bigCellPtr[batchSize - 1])
                ->internalSetNextRaw(nullptr);

            lock.lock();
            GC_LOCK_TRACE("getFreeCells ACQ(OS done)");
            // Atomic so the unlocked heuristic read in heapLimitCheckpoint is
            // not a data race; the value is re-validated under globalMutex.
            relaxedFetchAdd(this->heapSize, blocksToAllocate);
            retainedHeapBlocks().push_back(newMemory);
            // Process heap total, per-space ceilings under the process
            // budget, and the cycle request at the soft limit -- all no-ops
            // beyond one addition unless the adaptive controller is enabled.
            adaptive::afterHeapGrowth(this, blocksToAllocate);

            // Partition the remainder into CELL_CHUNK_SIZE chunks so the next
            // getFreeCells lands in the O(1) chunked fast path.
            int remainderStart = batchSize;
            while (remainderStart < blocksToAllocate) {
                int remaining = blocksToAllocate - remainderStart;
                int chunkSize = (remaining > static_cast<int>(CELL_CHUNK_SIZE))
                    ? static_cast<int>(CELL_CHUNK_SIZE) : remaining;
                Cell* chunkHead = reinterpret_cast<Cell*>(&bigCellPtr[remainderStart]);
                Cell* chunkTail = reinterpret_cast<Cell*>(
                    &bigCellPtr[remainderStart + chunkSize - 1]);
                chunkTail->internalSetNextRaw(nullptr);
                publishFreeChunk(this, chunkHead, chunkTail,
                                 static_cast<proto_ulong>(chunkSize));
#ifdef PROTOCORE_GC_INSTRUMENT
                gcprof::freshChunks().insert(this->freeChunks);
#endif
                remainderStart += chunkSize;
            }

#ifdef PROTOCORE_GC_INSTRUMENT
            gcprof::refillFreshCells.fetch_add(static_cast<std::uint64_t>(batchSize), std::memory_order_relaxed);
#endif
            GC_LOCK_TRACE("getFreeCells REL(return OS)");
            return batchHead;
        }
    }

    void ProtoSpace::setHeapLimits(int softCells, int hardCells) {
        std::lock_guard<std::recursive_mutex> lock(globalMutex);
        if (softCells < 0) softCells = 0;
        if (hardCells < 0) hardCells = 0;
        // A soft watermark above the hard ceiling is meaningless — clamp it.
        if (softCells > 0 && hardCells > 0 && softCells > hardCells)
            softCells = hardCells;
        // PROTOCORE_ADAPTIVE_HEAP=1 (diagnosis): the controller the
        // environment enabled at creation keeps driving this space; the
        // embedder's fixed limits are ignored.
        if (adaptive::environmentMode() == 1 && adaptive::isEnabled(this)) return;
        // Fixed limits: the adaptive controller no longer drives this space.
        adaptive::disable(this);
        // Both stored relaxed: the sweep reads them without the lock
        // (sweep::mutatorsShort).
        relaxedStore(this->softHeapLimit, softCells);
        relaxedStore(this->maxHeapSize, hardCells);
    }

    void ProtoSpace::setCollectorHelperThreads(unsigned count) {
        sweep::setHelperCount(count);
    }

    unsigned ProtoSpace::collectorHelperThreads() {
        return sweep::helperCount();
    }

    void ProtoSpace::setCollectorHelperEngagement(int mode) { sweep::setEngagement(mode); }
    int ProtoSpace::collectorHelperEngagement() { return static_cast<int>(sweep::engagement()); }
    void ProtoSpace::setSweepCursors(unsigned count) { sweep::setSweepCursors(count); }
    unsigned ProtoSpace::sweepCursors() { return sweep::sweepCursors(); }
    void ProtoSpace::setSweepPrefetch(int on) { sweep::setSweepPrefetch(on); }
    bool ProtoSpace::sweepPrefetch() { return sweep::sweepPrefetch(); }

    void ProtoSpace::enableAdaptiveHeap(const AdaptiveHeapConfig& config) {
        std::lock_guard<std::recursive_mutex> lock(globalMutex);
        adaptive::enable(this, config);
    }

    AdaptiveHeapStats ProtoSpace::adaptiveHeapStats() const {
        std::lock_guard<std::recursive_mutex> lock(globalMutex);
        return adaptive::stats(this);
    }

    proto_ulong returnUnusedCellBatch(ProtoSpace* space, Cell* head) {
        if (!space || !head) return 0;

        // Walk to the tail to get a count and a terminator.  O(batch) once per
        // exiting thread, on that thread, off every hot path: the alternative
        // is to keep a running count on ProtoThreadExtension, and that cell has
        // no spare byte left inside its 64-byte budget.
        Cell* tail = head;
        proto_ulong count = 1;
        while (Cell* next = tail->getNext()) { tail = next; ++count; }

        std::lock_guard<std::recursive_mutex> lock(ProtoSpace::globalMutex);
        adaptive::cellsReturned(space, count);
        publishFreeChunk(space, head, tail, count);
        return count;
    }
}

// ConcurrentMarkSafetyTests.cpp — verify the mutable-shard snapshot is
// sufficient for safe concurrent mark.
//
// As of the commit that introduces docs/STW_ELIMINATION_RESEARCH.md § 13,
// the GC mark phase runs OUTSIDE the Stop-The-World window.  Workers may
// CAS-swap mutableRoot[] shards while the marker is traversing the heap.
// The marker stays correct by consulting the per-cycle snapshot
// the collector's snapshot of the shard roots, captured atomically under STW at Phase 2.
//
// These tests exercise that invariant: many threads do high-frequency
// setAttribute / getAttribute on mutable objects, with the GC repeatedly
// triggered in parallel.  Failures of the snapshot discipline manifest as
// crashes, lost writes, or use-after-free (visible under AddressSanitizer).
// The tests pass cleanly under both Release and ASan builds.

#include <gtest/gtest.h>
#include "../headers/protoCore.h"
#include "../core/base/BaseInternal.h"
#include "../core/object/ObjectInternal.h"
#include "../core/space/SpaceInternal.h"
#include "SanitizerSupport.h"
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace proto;

namespace {

const ProtoString* sym(ProtoContext* ctx, const char* s) {
    return ProtoString::createSymbol(ctx, s);
}

// Shared state of MutationDuringMarkPreservesValues' workers.  A ProtoMethod
// is a plain function pointer, so the workers reach it through these.
constexpr int kMutPoolSize = 64;
constexpr int kMutIterPerThread = 20000;
std::vector<ProtoObject*>* gMutPool = nullptr;
const ProtoString* gMutSlot = nullptr;
std::atomic<proto::proto_ulong> gMutMismatches{0};

const ProtoObject* mutationWorker(ProtoContext* ctx, const ProtoObject*, const ParentLink*,
                                  const ProtoArguments* args, const ProtoKeywordArguments*) {
    const long long t = args->getAt(ctx, 0)->asLong(ctx);
    for (int i = 0; i < kMutIterPerThread; ++i) {
        ProtoObject* obj = (*gMutPool)[(i + t * 17) % kMutPoolSize];
        const long long val = t * 1000000LL + i;
        const ProtoObject* v = ctx->fromInteger(val);
        obj->setAttribute(ctx, gMutSlot, v);

        // Read it back immediately on the same thread.  Mutable attribute
        // reads go through the per-thread cache which is also refreshed on
        // the same CAS, so we expect the value we just wrote -- unless a
        // concurrent CAS by another worker overwrote it between our
        // setAttribute and our getAttribute.  We tolerate that (it is not a
        // safety failure) by ONLY counting mismatches when the read value
        // cannot be parsed as a valid integer, which would indicate the cell
        // was freed and overwritten.
        const ProtoObject* read = obj->getAttribute(ctx, gMutSlot);
        if (!read || !read->isInteger(ctx)) {
            gMutMismatches.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return PROTO_NONE;
}

// State of NoLostMutableReferences' flipper thread.
ProtoObject* gFlipM1 = nullptr;
const ProtoObject* gFlipM2 = nullptr;
const ProtoString* gFlipNextKey = nullptr;
std::atomic<bool> gStopFlip{false};

const ProtoObject* chainFlipper(ProtoContext* ctx, const ProtoObject*, const ParentLink*,
                                const ProtoArguments*, const ProtoKeywordArguments*) {
    bool useM2 = true;
    while (!gStopFlip.load(std::memory_order_relaxed)) {
        // Allocate a fresh decoy on every flip -- cycles a lot of memory
        // through Phase 5 sweep, exercising the snapshot vs. live race.
        const ProtoObject* decoy = ctx->newObject(false);
        gFlipM1->setAttribute(ctx, gFlipNextKey, useM2 ? gFlipM2 : decoy);
        useM2 = !useM2;
    }
    // Leave the chain in the m2 state so the verifier can read m3.
    gFlipM1->setAttribute(ctx, gFlipNextKey, gFlipM2);
    return PROTO_NONE;
}

}  // namespace

// Many worker threads each rotate through a shared pool of mutable objects,
// installing a fresh integer value and reading it back immediately.  A
// dedicated GC-kicker thread fires triggerGC() in parallel, so every
// setAttribute is racing the concurrent mark for the corresponding shard.
//
// What this catches: if mark dereferenced live mutableRoot[s] (instead of
// the snapshot), a CAS by a worker between mark's load and mark's traverse
// could leave the new SparseList unmarked while the marker visits the old
// one.  Sweep would then free cells the worker still references, and the
// next read would surface garbage — observed either as a crash, an ASan
// use-after-free, or (in benign cases) an unexpected value on read-back.
//
// With the snapshot discipline in place, every shard the marker visits is
// the STW-time snapshot; concurrent CAS by workers never affects it.
TEST(ConcurrentMarkSafety, MutationDuringMarkPreservesValues) {
    ProtoSpace space;
    ProtoContext* setupCtx = space.rootContext;

    constexpr int kThreads = 4;

    std::vector<ProtoObject*> pool;
    pool.reserve(kMutPoolSize);
    for (int i = 0; i < kMutPoolSize; ++i) {
        pool.push_back(const_cast<ProtoObject*>(setupCtx->newObject(true)));
    }
    gMutPool = &pool;
    gMutSlot = sym(setupCtx, "slot");
    gMutMismatches = 0;

    std::atomic<bool> stopGc{false};

    std::thread gcKicker([&]() {
        while (!stopGc.load(std::memory_order_relaxed)) {
            space.triggerGC();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });

    // The workers are protoCore threads (ProtoSpace::newThread), as
    // docs/EMBEDDER-CONFORMANCE.md rule 11 requires of every thread that
    // holds a ProtoObject*: registered, root-scanned and part of the
    // stop-the-world quorum.  They used to be raw std::threads each building
    // a thread-less ProtoContext, which registers itself as
    // ProtoSpace::mainContext -- four threads writing that one slot
    // concurrently, a data race ThreadSanitizer reported.  The kicker above
    // touches no ProtoObject*, so it stays a plain std::thread.
    std::vector<const ProtoThread*> workers;
    for (int t = 0; t < kThreads; ++t) {
        const ProtoList* args = setupCtx->newList()->appendLast(setupCtx, setupCtx->fromInteger(t));
        workers.push_back(space.newThread(setupCtx, sym(setupCtx, "mutation-worker"),
                                          mutationWorker, args, nullptr));
    }
    // ProtoThread::join parks the caller for stop-the-world while it waits.
    for (const ProtoThread* w : workers) const_cast<ProtoThread*>(w)->join(setupCtx);
    stopGc.store(true, std::memory_order_relaxed);
    gcKicker.join();
    const proto::proto_ulong mismatchCount = gMutMismatches.load();
    gMutPool = nullptr;
    gMutSlot = nullptr;

    // Any non-integer read indicates the SparseList carrying the slot was
    // freed while still reachable — i.e., the snapshot did not protect it.
    EXPECT_EQ(mismatchCount, 0u)
        << "the snapshot must keep every mutable cell reachable from a STW "
           "root alive across a concurrent mark cycle";
}

// A second variant: build a chain of mutable references and verify the
// chain stays intact across many cycles of mark + concurrent mutation.
//
// The chain shape:  root.next == m1, m1.next == m2, m2.next == m3.
// A worker thread continually mutates `m1.next` to alternate between m2
// and a freshly-allocated decoy.  Mark must always see m2 reachable from
// root via the snapshot — never lose the chain.
TEST(ConcurrentMarkSafety, NoLostMutableReferences) {
    ProtoSpace space;
    ProtoContext* setupCtx = space.rootContext;

    auto* root = const_cast<ProtoObject*>(setupCtx->newObject(true));
    auto* m1   = const_cast<ProtoObject*>(setupCtx->newObject(true));
    auto* m2   = const_cast<ProtoObject*>(setupCtx->newObject(true));
    auto* m3   = const_cast<ProtoObject*>(setupCtx->newObject(true));

    const ProtoString* nextKey = sym(setupCtx, "next");
    const ProtoString* tagKey  = sym(setupCtx, "tag");

    m2->setAttribute(setupCtx, nextKey, m3);
    m1->setAttribute(setupCtx, nextKey, m2);
    root->setAttribute(setupCtx, nextKey, m1);
    m3->setAttribute(setupCtx, tagKey, setupCtx->fromInteger(0xCAFE));

    std::atomic<bool> stopGc{false};
    std::atomic<proto::proto_ulong> brokenChain{0};

    std::thread gcKicker([&]() {
        while (!stopGc.load(std::memory_order_relaxed)) {
            space.triggerGC();
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
    });

    // The flipper allocates, so it is a protoCore thread (rule 11), not a
    // raw std::thread building a thread-less context on ProtoSpace::mainContext.
    gFlipM1 = m1;
    gFlipM2 = m2;
    gFlipNextKey = nextKey;
    gStopFlip = false;
    const ProtoThread* flipper = space.newThread(setupCtx, sym(setupCtx, "chain-flipper"),
                                                 chainFlipper, nullptr, nullptr);

    // Verifier thread: chase the chain repeatedly.  Every time the chain
    // points back at m2, m3.tag must be readable and equal to 0xCAFE.
    // If snapshotting is broken, m2 or m3 may be freed mid-mark and the
    // tag read will return garbage / null / crash.
    {
        ProtoContext verifyCtx{&space};
        constexpr int kVerifyRounds = 30000;
        for (int i = 0; i < kVerifyRounds; ++i) {
            const ProtoObject* a = root->getAttribute(&verifyCtx, nextKey);
            if (a != m1) { brokenChain.fetch_add(1); continue; }
            const ProtoObject* b = m1->getAttribute(&verifyCtx, nextKey);
            if (b != m2) {
                // Flipper installed the decoy at this instant; legitimate.
                continue;
            }
            const ProtoObject* c = m2->getAttribute(&verifyCtx, nextKey);
            if (c != m3) { brokenChain.fetch_add(1); continue; }
            const ProtoObject* tag = m3->getAttribute(&verifyCtx, tagKey);
            if (!tag || !tag->isInteger(&verifyCtx)
                     || tag->asLong(&verifyCtx) != 0xCAFE) {
                brokenChain.fetch_add(1);
            }
        }
    }

    gStopFlip.store(true, std::memory_order_relaxed);
    const_cast<ProtoThread*>(flipper)->join(setupCtx);
    gFlipM1 = nullptr;
    gFlipM2 = nullptr;
    gFlipNextKey = nullptr;
    stopGc.store(true, std::memory_order_relaxed);
    gcKicker.join();

    EXPECT_EQ(brokenChain.load(), 0u)
        << "mutable reference chain must remain readable across concurrent "
           "mark cycles — snapshot must root the m1->m2->m3 graph";
}

// The per-thread attribute and mutable-value caches are rewritten by their
// owning thread at any time.  They are not GC roots: ProtoThreadExtension::
// processReferences reports nothing from them, and each thread clears its own
// caches when it resumes after a stop-the-world, so the concurrent mark never
// reads a cache slot.  This test keeps flipping slots while cycles run, as a
// regression check that the marker does not read the caches.  Historically
// the marker traced them, and a slot that changed between two reads of the
// same slot made it push nullptr on its work list, which crashed the mark
// loop (SIGSEGV at address 0x8).
//
// The helper thread below writes the main thread's caches directly.  Its
// writes deliberately model the owner thread's own cache updates (cache
// fills with a cell result, negative cache entries with nullptr, evictions),
// at a rate that makes the race window observable.  Collection cycles are
// forced with a hard heap limit just above the startup heap: once the
// garbage allocated below fills it, refills wait for cycles that reclaim the
// destroyed contexts' cells.  Surviving is the assertion; the cycle count
// proves the collector actually ran.
//
// Each phase is bounded by WORK, not by time: it runs until kCyclesPerPhase
// collection cycles have completed while that kind of slot is being flipped.
// It used to run for a fixed two seconds and then require 100 cycles in
// total, which made the verdict a throughput floor: an unoptimised MSVC Debug
// build reached 61 and an ASan build 31, with no defect involved, so the case
// had to be kept out of every gating CI job.  The deadline below is only a
// hang detector, far above the slowest measured build (about 11 s under ASan).
TEST(ConcurrentMarkSafety, ThreadCacheSlotFlipsDuringMark) {
    ProtoSpace space;
    ProtoContext* root = space.rootContext;
    ASSERT_NE(root->thread, nullptr);
    ProtoThreadExtension* ext = toImpl<ProtoThreadImplementation>(root->thread)->extension;
    ASSERT_NE(ext, nullptr);

    const ProtoObject* cellValue = space.objectPrototype;
    ProtoSparseList* shardRoot = globalMutableShards[0].root.load();  // the table is process-global

    constexpr int kHeadroomCells = 40000;
    space.setHeapLimits(/*soft=*/0, /*hard=*/space.heapSize + kHeadroomCells);

    // 0: flip attributeCache[i].result, 1: flip mutableValueCache[i], 2: stop.
    std::atomic<int> phase{0};
    std::thread flipper([&]() {
        // The data race between this thread's slot writes and the owner's
        // ProtoThreadExtension::clearCachesAfterStopTheWorld memset is the
        // SUBJECT of this test, not a defect: in production only the owner
        // thread writes its caches, so the race cannot occur; here it is
        // injected on purpose to prove the marker never reads a cache slot.
        // Both sides store whole pointer-sized words that nothing in this
        // test reads back.  So ThreadSanitizer is told to ignore this one
        // thread's accesses -- not suppressed globally, not for the library:
        // every other access in the test, the owner's and the collector's
        // included, is still checked.
#if defined(PROTO_TEST_TSAN)
        __tsan_ignore_thread_begin();
#endif
        bool toCell = true;
        int current;
        while ((current = phase.load(std::memory_order_relaxed)) != 2) {
            for (int i = 0; i < THREAD_CACHE_DEPTH; ++i) {
                if (current == 0) {
                    ext->attributeCache[i].shape = toCell ? reinterpret_cast<const ProtoShape*>(cellValue) : nullptr;
                } else {
                    // mutable_ref i + 1 never matches its slot index, so the
                    // owner's lookups never hit these entries.
                    ext->mutableValueCache[i] = {static_cast<proto::proto_ulong>(i + 1), shardRoot,
                                                 toCell ? cellValue : PROTO_NONE};
                }
            }
            toCell = !toCell;
        }
#if defined(PROTO_TEST_TSAN)
        __tsan_ignore_thread_end();
#endif
    });

    constexpr uint64_t kCyclesPerPhase = 50;
    uint64_t cyclesInPhase[2] = {0, 0};
    for (int p = 0; p < 2; ++p) {
        phase.store(p, std::memory_order_relaxed);
        const uint64_t phaseStart = space.getGCCycleCount();
        const auto hangDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
        while (space.getGCCycleCount() - phaseStart < kCyclesPerPhase &&
               std::chrono::steady_clock::now() < hangDeadline) {
            // Garbage in a short-lived context: destroying it submits the
            // young generation, and under the heap limit refills wait for
            // the cycles that reclaim it.  Safepoints let a requested cycle
            // stop the world.
            ProtoContext sub(&space, root, nullptr, nullptr, nullptr, nullptr);
            for (int j = 0; j < 4096; ++j) {
                (void) sub.newObject(false);
                if ((j & 0x3F) == 0) sub.safepoint();
            }
        }
        cyclesInPhase[p] = space.getGCCycleCount() - phaseStart;
    }
    phase.store(2, std::memory_order_relaxed);
    flipper.join();

    for (int i = 0; i < THREAD_CACHE_DEPTH; ++i) {
        ext->attributeCache[i] = {nullptr, nullptr, 0, 0};
    }
    for (int i = 0; i < MUTABLE_VALUE_CACHE_DEPTH; ++i) {
        ext->mutableValueCache[i] = {0, nullptr, nullptr};
    }

    EXPECT_GE(cyclesInPhase[0], kCyclesPerPhase)
        << "the collector stalled while attribute-cache slots were flipping";
    EXPECT_GE(cyclesInPhase[1], kCyclesPerPhase)
        << "the collector stalled while mutable-value-cache slots were flipping";
}

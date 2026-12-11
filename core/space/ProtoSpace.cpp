/*
 * ProtoSpace.cpp
 *
 *  Created on: 2020-05-23
 *      Author: gamarino
 *
 *  The life of a ProtoSpace: construction and bootstrap of the prototypes,
 *  destruction, per-thread walk pins, the resolution chain, module roots and
 *  thread creation.  The collector lives in SpaceCollector.cpp and cell
 *  allocation in SpaceAllocation.cpp (split in protoCore 4, phase 1).
 */

#include "../base/BaseInternal.h"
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
        // This OS thread's walk-pin shard, plus one; 0 until its first walk.
        // Constant-initialised, so reading it needs no guard; initial-exec
        // where the compiler supports it, so reading it needs no
        // __tls_get_addr call from the shared library (four bytes, well within
        // the static TLS reserve glibc keeps for libraries loaded with
        // dlopen).  An index, not a root set pointer: the same index serves
        // every space of the process.
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((tls_model("initial-exec")))
#endif
        thread_local unsigned tlsWalkPinShard = 0;
        std::atomic<unsigned> nextWalkPinShard{0};
    }

    namespace {
        // The calling ProtoThread's own walk-pin set and the space it belongs
        // to; null until the thread's first walk in its home space, null
        // again after releaseThreadWalkPins.
        thread_local ProtoSpace* tlOwnWalkPinSpace = nullptr;
        thread_local ProtoRootSet* tlOwnWalkPins = nullptr;

        // The space whose main-thread walk-pin set this OS thread owns -- the
        // last space it constructed -- and that space's id.  Thread-local
        // storage, not ProtoSpace::mainThreadId: an OS thread id can be reused
        // once the thread that constructed the space has exited, and a new
        // thread with the old id would then write a single-writer set without
        // being counted in the space's quorum.  This storage dies with its
        // thread.  The id (never reused) guards a space constructed later at
        // the address of a destroyed one.
        thread_local const ProtoSpace* tlMainWalkPinSpace = nullptr;
        thread_local proto_ulong tlMainWalkPinSpaceId = 0;
    }

    ProtoRootSet* ProtoSpaceImplementation::walkPinSetFor(ProtoSpace* space) {
        const ProtoSpaceImplementation* impl = space->impl;
        if (impl->singleWriterWalkPins) {
            if (tlOwnWalkPinSpace == space) return tlOwnWalkPins;
            if (tlMainWalkPinSpace == space && tlMainWalkPinSpaceId == spaceIdOf(space))
                return impl->mainThreadWalkPins;
            if (!tlOwnWalkPinSpace && multispace::isWorkerOf(space)) {
                // First walk of a ProtoThread in its home space: once per thread.
                tlOwnWalkPins = createSingleWriterRootSet(space, "protoCore-thread-walk-pins");
                tlOwnWalkPinSpace = space;
                return tlOwnWalkPins;
            }
        }
        return impl->walkPins[walkPinShard()];
    }

    void releaseThreadWalkPins(ProtoSpace* space) {
        if (tlOwnWalkPinSpace != space || !tlOwnWalkPins) return;
        space->destroyRootSet(tlOwnWalkPins);
        tlOwnWalkPins = nullptr;
        tlOwnWalkPinSpace = nullptr;
    }

    unsigned ProtoSpaceImplementation::walkPinShard() {
        unsigned s = tlsWalkPinShard;
        if (s == 0) {
            // Wraps harmlessly: 2^32 is a multiple of kWalkPinShards.
            s = nextWalkPinShard.fetch_add(1, std::memory_order_relaxed) % kWalkPinShards + 1;
            tlsWalkPinShard = s;
        }
        return s - 1;
    }

    // The perennial empty root of each shard of the global mutable table (see
    // retainedHeapBlocks in the namespace below for why retained memory must
    // stay reachable).  External linkage on purpose: the array is only ever
    // written, and an internal one is removed by the optimiser together with
    // its stores.  Written under globalMutex, once per shard.
    extern const ProtoSparseList* initialMutableShardRoots[ProtoSpace::MUTABLE_ROOT_SHARDS];
    const ProtoSparseList* initialMutableShardRoots[ProtoSpace::MUTABLE_ROOT_SHARDS] = {};

    namespace {
        const ProtoList* buildDefaultResolutionChain(ProtoContext* ctx) {
            // GC critical section: `chain` accumulates entries across the
            // loop and is held in this C++ local between iterations; each
            // appendLast also enters its own critical section internally,
            // but the outer guard covers the gap between them where
            // chain would otherwise be unrooted.
            ProtoContext::CriticalSection cs(ctx);
            const ProtoList* chain = ctx->newList();
            if (!chain) return nullptr;
#if defined(_WIN32)
            const char* defaults[] = { ".", "C:\\Program Files\\proto\\lib" };
            const int n = 2;
#elif defined(__APPLE__)
            const char* defaults[] = { ".", "/usr/local/lib/proto" };
            const int n = 2;
#else
            const char* defaults[] = { ".", "/usr/lib/proto", "/usr/local/lib/proto" };
            const int n = 3;
#endif
            for (int i = 0; i < n && chain; ++i) {
                const ProtoObject* s = ctx->fromUTF8String(defaults[i]);
                if (s) chain = chain->appendLast(ctx, s);
            }
            return chain;
        }
    }
    
    std::recursive_mutex ProtoSpace::globalMutex;

    ProtoSpace::ProtoSpace() :
        state(SPACE_STATE_RUNNING),
        gcThread(nullptr),
        booleanPrototype(nullptr),
        unicodeCharPrototype(nullptr),
        listPrototype(nullptr),
        sparseListPrototype(nullptr),
        tuplePrototype(nullptr),
        stringPrototype(nullptr),
        setPrototype(nullptr),
        multisetPrototype(nullptr),
        rangeIteratorPrototype(nullptr),
        attributeNotFoundGetCallback(nullptr),
        nonMethodCallback(nullptr),
        parameterTwiceAssignedCallback(nullptr),
        parameterNotFoundCallback(nullptr),
        runningThreads(1), // Main thread starts running
        stwFlag(false),
        parkedThreads(0),
        blocksPerAllocation(8192),  // Larger default batch to reduce getFreeCells calls during script load (was 1024; 1151 calls observed for multithread benchmark)
        heapSize(0),
        maxHeapSize(0),
        softHeapLimit(0),
        freeCellsCount(0),
        gcSleepMilliseconds(10),
        tupleRoot(nullptr),
        stringInternMap(nullptr),
        dirtySegments(nullptr),
        dirtySegmentFreePool(nullptr),
        survivorPen(nullptr),
        survivorStagger(SURVIVOR_STAGGER_DEFAULT),
        gcCycleCount(0),
        liveCellsLastCycle(0),
        reclaimedLastCycle(0),
        freeCells(nullptr),
        freeCellsTail(nullptr),
        freeChunks(nullptr),
        freeChunkPool(nullptr),
        gcStarted(false),
        mainContext(nullptr),
        nextMutableRef(1),
        resolutionChain_(nullptr),
        rootContext(nullptr)
    {
        // Record the OS thread that created this space.  ProtoContext uses this
        // to auto-inherit the main thread's ProtoThreadImplementation when a
        // context is created with previous == nullptr (i.e. every runtime's
        // bootstrap context), enabling per-thread attribute and mutable-value
        // caches without requiring each runtime to pass rootContext explicitly.
        this->mainThreadId = std::this_thread::get_id();

        // A process-unique id, carried in the high bits of every mutable_ref
        // this space creates, so a ref names its space and no two spaces
        // share one (docs/GLOBAL_MUTABLE_TABLE.md).  Registered before the
        // first mutable object of the bootstrap below.
        {
            const proto_ulong id = multispace::registerSpace(this);
            this->nextMutableRef.store((id << kMutableRefSpaceShift) | PROTO_UL(1));
        }

        // The tuple interner must exist before the first tuple is built.
        this->tupleInterner = new TupleInterner();

        // Per-context GC threshold: env var override, fall back to default.
        // Only consumed when PROTOCORE_GC_REINCLUDE_SURVIVORS is enabled, but
        // initialised unconditionally so the field is well-defined.
        this->maxAllocatedCellsPerContext = CONTEXT_GC_THRESHOLD_DEFAULT;
        if (const char* envThreshold = std::getenv("PROTOCORE_GC_CONTEXT_THRESHOLD")) {
            char* endPtr = nullptr;
            proto_ulong parsed = std::strtoul(envThreshold, &endPtr, 10);
            if (endPtr && *endPtr == '\0' && parsed > 0 && parsed <= UINT_MAX) {
                this->maxAllocatedCellsPerContext = static_cast<unsigned int>(parsed);
            }
        }

        // Survivor-pen stagger: how many GC cycles between successive
        // folds of the survivor pen back into dirtySegments.  Default 1
        // (re-check every cycle, no stagger).  Higher values reduce mark
        // cost on workloads with stable working sets at the price of
        // delayed reclamation (RSS may grow up to N × working set).
        this->survivorStagger = SURVIVOR_STAGGER_DEFAULT;
        if (const char* envStagger = std::getenv("PROTOCORE_GC_SURVIVOR_STAGGER")) {
            char* endPtr = nullptr;
            proto_ulong parsed = std::strtoul(envStagger, &endPtr, 10);
            if (endPtr && *endPtr == '\0' && parsed >= 1 && parsed <= 256) {
                this->survivorStagger = static_cast<unsigned int>(parsed);
            }
        }

        // Pre-allocate a pool of DirtySegments so submitYoungGeneration's
        // hot path (per-context threshold submission, every context-
        // destruction) can claim one without falling back to a system
        // malloc.  Each DirtySegment is 16 bytes (two pointers), so the
        // initial reservation is small and amortises the cost of every
        // future submission against this single startup burst.
        //
        // Profile of protoPython str_concat_loop with the threshold
        // submission active showed _int_malloc inside libc as a top
        // hotspot — every miss in the pool walked
        // posix_memalign / new — when the burst rate exceeded the GC's
        // sweep cadence (sweep is the only path that returns segments).
        // The pre-allocation keeps the pool warm so steady-state
        // submission is allocation-free, and the existing fallback in
        // submitYoungGeneration still covers pathological pressure.
        constexpr int kInitialDirtySegmentPool = 128;
        for (int i = 0; i < kInitialDirtySegmentPool; ++i) {
            DirtySegment* seg = new DirtySegment();
            seg->cellChain = nullptr;
            seg->next = this->dirtySegmentFreePool.load(std::memory_order_relaxed);
            while (!this->dirtySegmentFreePool.compare_exchange_weak(
                    seg->next, seg,
                    std::memory_order_release,
                    std::memory_order_relaxed)) {
                // seg->next reloaded by compare_exchange_weak on failure.
            }
        }

        // Initialize prototypes
        this->rootContext = new ProtoContext(this, nullptr, nullptr, nullptr, nullptr, nullptr);
        this->booleanPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->unicodeCharPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->listPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->sparseListPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->mapPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->mpscQueuePrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        {
            // State added after the 3.2.0 public layout (ProtoLinkedList spec, D7).
            // Its objects are rooted by a root set of their own, which the
            // collector already scans: nothing is added to the collector's
            // own root scan.
            auto* extension = new ProtoSpaceImplementation();
            extension->roots = this->createRootSet("protoCore-space-extension");
            extension->linkedListPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
            extension->linkedListPrototypeHandle = extension->roots->add(extension->linkedListPrototype);
            for (auto*& shard : extension->walkPins)
                shard = this->createRootSet("protoCore-walk-pins");
            extension->mainThreadWalkPins = createSingleWriterRootSet(this, "protoCore-main-thread-walk-pins");
            // Owned by the constructing thread, which is the space's main
            // thread; see tlMainWalkPinSpace.
            tlMainWalkPinSpace = this;
            tlMainWalkPinSpaceId = spaceIdOf(this);
            this->impl = extension;
        }
        // Mutable so embedders (protoJS Object.prototype, protoPython
        // object.__class__, etc.) can install methods and accept user-
        // level setattr without forking the identity on every write.
        // The cell still serves as the root of the prototype chain; it
        // is allocated through the root context so the GC tracks it.
        this->objectPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(true));
        this->tuplePrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->stringPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->setPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->multisetPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->rangeIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false));
        this->threads = reinterpret_cast<ProtoSparseList*>(const_cast<ProtoObject*>(this->rootContext->newSparseList()->asObject(this->rootContext)));

        // Initialize all other prototypes to a basic object for now
        // This prevents null dereferences if getPrototype is called on an uninitialized type
        this->smallIntegerPrototype = this->objectPrototype;
        this->largeIntegerPrototype = this->objectPrototype;
        this->floatPrototype = this->objectPrototype; // Assuming float is not yet implemented as distinct from double
        this->bytePrototype = this->objectPrototype;
        this->nonePrototype = this->objectPrototype; // PROTO_NONE is a special constant, but its prototype can be objectPrototype
        this->methodPrototype = this->objectPrototype;
        this->bufferPrototype = this->objectPrototype;
        this->pointerPrototype = this->objectPrototype;
        this->doublePrototype = this->objectPrototype;
        this->datePrototype = this->objectPrototype;
        this->timestampPrototype = this->objectPrototype;
        this->timedeltaPrototype = this->objectPrototype;
        this->threadPrototype = this->objectPrototype;
        this->rootObject = this->objectPrototype; // Root object can be the base object prototype

        this->listIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false)->addParent(this->rootContext, this->objectPrototype));
        this->tupleIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false)->addParent(this->rootContext, this->objectPrototype));
        this->stringIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false)->addParent(this->rootContext, this->objectPrototype));
        this->sparseListIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false)->addParent(this->rootContext, this->objectPrototype));
        this->setIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false)->addParent(this->rootContext, this->objectPrototype));
        this->multisetIteratorPrototype = const_cast<ProtoObject*>(this->rootContext->newObject(false)->addParent(this->rootContext, this->objectPrototype));

        // The mutable table is process-global (docs/GLOBAL_MUTABLE_TABLE.md).
        // The first space installs an empty, perennial sparse list in every
        // shard; later spaces find them in place.  `mutableRoot` stays in the
        // class only to keep the ABI 3 layout and is never read.  Also zero
        // the per-cycle GC snapshot of the shard table; the snapshot is
        // populated under STW at every Phase 2 and cleared at the end of every
        // cycle, so steady-state it is always nullptr outside the cycle.
        {
            std::lock_guard<std::recursive_mutex> lock(globalMutex);
            // The side state of pacing and of the headroom waits, for every
            // space (adaptive::registerSpace; removed by forgetSpace).
            adaptive::registerSpace(this);
            for (int s = 0; s < MUTABLE_ROOT_SHARDS; ++s) {
                this->mutableRoot[s].root.store(nullptr);
                this->gcMutableSnapshot[s] = nullptr;
                if (globalMutableShards[s].root.load() == nullptr) {
                    auto* emptyRaw = new(static_cast<ProtoContext*>(nullptr))
                        ProtoSparseListImplementation(nullptr, 0, PROTO_NONE, nullptr, nullptr, true);
                    initialMutableShardRoots[s] = emptyRaw->asSparseList(nullptr);
                    globalMutableShards[s].root.store(
                        const_cast<ProtoSparseList*>(initialMutableShardRoots[s]));
                }
            }
        }

        // P3: interning is process-global.  This is a BORROWED pointer to the one
        // table of this process; the destructor must not free it.  Keeping the
        // field (rather than calling globalSymbolTable() at each use) leaves all
        // eleven existing `ctx->space->symbolTable` call sites untouched, keeps
        // the ProtoSpace layout unchanged, and preserves the mid-construction
        // sentinel that the six null checks in core/object/ObjectAttributes.cpp rely on: the
        // field is null before this line runs and non-null after, per space,
        // regardless of what other spaces have done.
        symbolTable = &globalSymbolTable();
        initStringInternMap(this);
        this->literalData         = const_cast<ProtoString*>(ProtoString::createSymbol(this->rootContext, "__data__"));
        this->literalSetAttribute = const_cast<ProtoString*>(ProtoString::createSymbol(this->rootContext, "setAttribute"));
        this->literalCallMethod   = const_cast<ProtoString*>(ProtoString::createSymbol(this->rootContext, "callMethod"));

        this->resolutionChain_ = buildDefaultResolutionChain(this->rootContext);

        // Adopt the OS process's main thread so the per-thread caches
        // (attribute, mutable-value, free-cells) are reachable through
        // `context->thread` on every getAttribute / setAttribute call
        // from the main thread.  Without this the main thread silently
        // ran with cache=nullptr, which translated to 0 hits and made
        // every attribute read fall through to the prototype-chain
        // walk + AVL implGetAt traversal — observed as 113.6× geomean
        // on pyperformance and 14.5% getAttribute / 11.2% implGetAt
        // in perf profiles of richards_lite.
        new (this->rootContext)
            ProtoThreadImplementation(ProtoThreadImplementation::AdoptMainThreadTag{},
                                       this->rootContext, /*name=*/nullptr, this);

        // The collector's own allocation context.  Built before the GC
        // thread starts, which is the only thread that allocates through it.
        this->gcContext = new ProtoContext(ProtoContext::GCOwnedTag{}, this);

        this->gcThread = std::make_unique<std::thread>(gcThreadLoop, this);

        // Heap limit from the environment:
        //   PROTOCORE_HEAP_LIMIT_CELLS=<hard>          hard ceiling only
        //   PROTOCORE_HEAP_LIMIT_CELLS=<soft>,<hard>   soft watermark and ceiling
        // in cells.  Without a limit protoCore starts no collection cycle by
        // itself, so this is how an embedder runs under a low memory limit
        // (in tests, for example) without calling setHeapLimits.
        //
        // A single value sets only the hard ceiling (soft 0): a soft
        // watermark equal to the ceiling is never consulted, because
        // getFreeCells enters the soft path only while the heap is below the
        // ceiling, so soft 0 states the actual behaviour.  With the ceiling
        // alone the heap grows up to <hard> cells and, from then on, a thread
        // that needs cells waits for a cycle to reclaim them.
        //
        // Applied last, once the space is fully built, so the bootstrap
        // above never waits on a limit.  Each part must be decimal digits
        // with a value up to INT_MAX; a hard part of 0 means no limit.  Any
        // other value is ignored silently, like the other PROTOCORE_*
        // variables read here.
        {
            int softCells = 0;
            int hardCells = 0;
            if (adaptive::parseHeapLimitCells(std::getenv("PROTOCORE_HEAP_LIMIT_CELLS"),
                                              softCells, hardCells)
                && hardCells > 0) {
                this->setHeapLimits(softCells, hardCells);
            }
        }
        // PROTOCORE_ADAPTIVE_HEAP=1, a diagnostic switch: every space runs the
        // adaptive heap controller from its creation, with the default
        // configuration (PROTOCORE_HEAP_LIMIT_CELLS, when set, gives H and
        // S0), and setHeapLimits leaves it enabled.  It measures an existing
        // embedder under the controller without rebuilding it.
        if (adaptive::environmentMode() == 1) {
            std::lock_guard<std::recursive_mutex> lock(globalMutex);
            adaptive::enable(this, AdaptiveHeapConfig());
        }
        // The pins of in-flight ProtoExceptions (core/space/ProtoException.cpp).
        this->exceptionRoots_ = this->createRootSet("protocore-exceptions-in-flight");
    }

    ProtoSpace::~ProtoSpace() {
        {
            std::lock_guard<std::recursive_mutex> lock(globalMutex);
            this->state = SPACE_STATE_ENDING;
            // The sweep in progress, if any, stops claiming segments.
            if (impl) impl->ending.store(true, std::memory_order_relaxed);
            // No thread of another space parks for this space, or rejoins its
            // quorum, from here on.
            multispace::unregisterSpace(this);
            // Its entries in the global mutable table are removed by the next
            // cycle of a live space.
            multispace::recordDestroyedSpace(spaceIdOf(this));
            this->gcCV.notify_all();
            // Its collector may be waiting for the cycle token.
            multispace::cycleCV().notify_all();
            this->stopTheWorldCV.notify_all();
        }
        if (gcThread && gcThread->joinable()) {
            // While it joins, this thread passes no quiescent point.  With
            // several spaces live, the collector being joined may be inside a
            // cycle whose grace period waits for every registered thread of
            // the process, this one included: mark it out of grace periods,
            // as a parked thread is, for the join.  It holds no cell of any
            // space across the join.
            multispace::setQuiescenceOut(true);
            gcThread->join();
            // The last space stops the sweep's helper threads; a later space
            // starts a new pool.  No collector of this space exists any more.
            sweep::shutdownPoolIfNoSpaces();
            sweep::forgetSpace(this);
            multispace::setQuiescenceOut(false);
        }
        {
            // Out of the process heap total and the controller registry.
            std::lock_guard<std::recursive_mutex> lock(globalMutex);
            adaptive::forgetSpace(this);
        }

        // Threads still running at destruction.  The contract
        // (docs/EMBEDDER-CONFORMANCE.md) is to join a space's ProtoThreads
        // before destroying it; a runtime that cannot -- a daemon thread at
        // process exit -- gets this instead of a use-after-free.  Every
        // other thread counted in this space's quorum is stopped as for a
        // collection, and the stop is never lifted:
        //   - a thread that parks (at an allocation, a safepoint, a heap
        //     wait) leaves the park for multispace::terminalPark and blocks
        //     there for the rest of the process;
        //   - a thread out in an unmanaged region (blocking I/O, sleepFor)
        //     counts as stopped now and blocks the same way when it returns,
        //     before it touches anything of the space.
        // Neither ever runs code of this space again, and nothing of theirs
        // is torn down: their stacks and thread-local storage stay as they
        // are, and joining one of them never returns.  The destructor waits
        // for every such thread to reach a safepoint or leave managed code,
        // exactly as a collection does; a thread that does neither (a native
        // loop with no safepoint) keeps it waiting.  The collector has been
        // joined above, so the stop-the-world flag is this stop's alone.
        {
            std::unique_lock<std::recursive_mutex> lock(globalMutex);
            const int self = (multispace::isMember(this) && !multispace::isOutOf(this)) ? 1 : 0;
            if (impl && runningThreads.load() > self) {
                stwFlag.store(true);
                multispace::attention.fetch_add(1);
                gcCV.wait(lock, [this, self] {
                    return parkedThreads.load() + self >= runningThreads.load();
                });
                impl->terminal.store(true, std::memory_order_seq_cst);
                stopTheWorldCV.notify_all();
                gcCV.wait(lock, [this] {
                    return impl->parkWaiters.load(std::memory_order_seq_cst) == 0;
                });
                multispace::attention.fetch_sub(1);
            }
        }

        // PROTOCORE_MUTABLE_CYCLE_CHECK -- the zero-code way to ask rule 13's
        // question of a whole program.
        //
        // Why here and nowhere else.  A cycle among mutable objects is never
        // collected (docs/MemoryModel.md section 7), and the table at teardown is
        // the most informative view there is: every entry still in it either
        // belongs to something still live or is in a cycle.  The GC thread has
        // joined, so nothing can free a cell under the walk and no critical
        // section is needed; `rootContext` is still alive, so attribute names
        // still render; and it costs exactly one `getenv` when the variable is
        // unset.
        //
        // Deliberately NOT hooked into the end of a GC cycle.  The walk is
        // O(live mutable graph), and a per-cycle hook would need a frequency
        // policy, would stall the collector on a schedule nobody chose, and would
        // have to be tuned per runtime.  A long-running process that never exits
        // should call findMutableCycles itself at a quiescent point -- it is three
        // lines, which is why it is public.
        //
        // The value selects the destination.  "1" (or "stderr") writes to
        // stderr; ANYTHING ELSE is a file path the report is APPENDED to, one
        // block per space, with the process id.  The file form is not a
        // convenience: a test suite that diffs a script's stderr fails the moment
        // a diagnostic appears there, which is exactly the suite a maintainer
        // wants to sweep with this, so writing to stderr would make the most
        // valuable use of the variable impossible.
        if (const char* dest = std::getenv("PROTOCORE_MUTABLE_CYCLE_CHECK")) {
            const MutableGraphReport rep = this->findMutableCycles(nullptr);
            const bool toStderr = (std::strcmp(dest, "1") == 0
                                   || std::strcmp(dest, "stderr") == 0);
            std::FILE* out = toStderr ? stderr : std::fopen(dest, "a");
            if (out) {
#if defined(__linux__)
                std::fprintf(out,
                    "protoCore PROTOCORE_MUTABLE_CYCLE_CHECK [pid %ld]: %s",
                    (proto_long) ::getpid(), rep.summary().c_str());
#else
                std::fprintf(out, "protoCore PROTOCORE_MUTABLE_CYCLE_CHECK: %s",
                             rep.summary().c_str());
#endif
                std::fflush(out);
                if (!toStderr) std::fclose(out);
            }
        }

        // Free any embedder root sets that the embedder didn't
        // explicitly destroy.  Doing this after the GC thread has
        // joined means no concurrent forEachRootSet can fire.
        {
            std::lock_guard<std::mutex> lock(rootSetsMutex_);
            for (auto* rs : rootSets_) delete rs;
            rootSets_.clear();
        }
        // P3: retire this space's entries in the process-global module root
        // table.  The table is append-only, so an entry would otherwise outlive
        // the space it names — and the allocator can hand a LATER ProtoSpace the
        // same address, whose collector would then match these entries by owner
        // and trace cells in a heap with no owner.  O(entries), at teardown only,
        // never inside a pause.  Runs after the GC thread has been joined, so no
        // walk of this space's entries can be in flight.
        globalModuleRootTable().purgeSpace(this);

        // The GC thread has joined, so nothing allocates through its context.
        delete this->gcContext;
        this->gcContext = nullptr;
        delete this->rootContext;
        freeStringInternMap(this);
        // P3: `symbolTable` is a BORROWED pointer to the process-global table
        // (globalSymbolTable()).  It must NOT be deleted: the first space to die
        // would free the table every other space of this process is still using,
        // and a single-space test suite cannot reach that use-after-free.
        //
        // `tupleInterner` below IS owned by this space and is still deleted —
        // tuple interning stays per-space (P3 D5), because a tuple's key is its
        // element ADDRESSES, which are per-space, while a symbol's key is its
        // BYTES, which are not.
        delete tupleInterner;
        tupleInterner = nullptr;
        if (impl) destroyShapeTransitionTable(impl);
        delete impl;
        impl = nullptr;

        // Drain DirtySegment lists (live, free pool, and survivor pen)
        // and free the underlying heap nodes.  GC thread is already
        // joined above, so no concurrent access remains.
        for (auto* head : { this->dirtySegments.load(std::memory_order_relaxed),
                            this->dirtySegmentFreePool.load(std::memory_order_relaxed),
                            this->survivorPen.load(std::memory_order_relaxed) }) {
            DirtySegment* seg = head;
            while (seg) {
                DirtySegment* nextSeg = seg->next;
                delete seg;
                seg = nextSeg;
            }
        }
        this->dirtySegments.store(nullptr, std::memory_order_relaxed);
        this->dirtySegmentFreePool.store(nullptr, std::memory_order_relaxed);
        this->survivorPen.store(nullptr, std::memory_order_relaxed);

        // The free-chunk descriptors, published and pooled.  Bookkeeping, not
        // cell memory: the cells they describe stay in the retained heap
        // blocks.  Only this space's collector and threads touch them, and
        // both are gone.  Until 2.14.5 they were never deleted (LeakSanitizer
        // reported them for every destroyed space).
        {
            std::lock_guard<std::recursive_mutex> lock(globalMutex);
            for (FreeChunk* head : { this->freeChunks, this->freeChunkPool }) {
                while (head) {
                    FreeChunk* next = head->next;
                    delete head;
                    head = next;
                }
            }
            this->freeChunks = nullptr;
            this->freeChunkPool = nullptr;
        }
    }

    const ProtoObject* ProtoSpace::getResolutionChain() const {
        if (!resolutionChain_) {
            ProtoSpace* self = const_cast<ProtoSpace*>(this);
            self->resolutionChain_ = buildDefaultResolutionChain(self->rootContext);
        }
        return resolutionChain_ ? resolutionChain_->asObject(rootContext) : PROTO_NONE;
    }

    void ProtoSpace::setResolutionChain(const ProtoObject* newChain) {
        if (!newChain || newChain == PROTO_NONE) {
            resolutionChain_ = buildDefaultResolutionChain(rootContext);
            return;
        }
        const ProtoList* list = newChain->asList(rootContext);
        if (!list) {
            resolutionChain_ = buildDefaultResolutionChain(rootContext);
            return;
        }
        const proto_ulong size = list->getSize(rootContext);
        for (proto_ulong i = 0; i < size; ++i) {
            const ProtoObject* el = list->getAt(rootContext, static_cast<int>(i));
            if (!el || !el->isString(rootContext)) {
                resolutionChain_ = buildDefaultResolutionChain(rootContext);
                return;
            }
        }
        resolutionChain_ = list;
    }

    const ProtoObject* ProtoSpace::getImportModule(ProtoContext* context, const char* logicalPath, const char* attrName2create) {
        if (std::getenv("PROTO_RESOLVE_DIAG")) {
            fprintf(stderr, "TRACE: getImportModule(%s)\n", logicalPath);
        }
        return getImportModuleImpl(this, context, logicalPath, attrName2create);
    }

    // --- P3: the process-global module list, and a GC root -------------------
    //
    // The table is global — a module is loaded once for the process and found
    // once under its ModuleIdentity — while the TRACING stays where the cells
    // are: each entry records the owning space and the Phase-4 walk visits only
    // the collecting space's own entries.  See ModuleRootTable in
    // core/module/ModuleInternal.h.

    void ProtoSpace::addModuleRoot(const ProtoObject* module) {
        globalModuleRootTable().add(module, this);
    }

    proto_ulong ProtoSpace::moduleRootCount() {
        return static_cast<proto_ulong>(globalModuleRootTable().size());
    }

    const ProtoObject* ProtoSpace::registerModule(const ModuleIdentity& id,
                                                   const ProtoObject* module) {
        if (!module || module == PROTO_NONE) return PROTO_NONE;
        // Publish-or-adopt: if this identity is already served, root and return
        // the existing module so two importers share one module, which is what
        // "a module is loaded once for the process" means.
        if (const ProtoObject* existing = sharedModuleCacheGet(id)) {
            addModuleRoot(existing);
            return existing;
        }
        sharedModuleCacheInsert(id, module);
        addModuleRoot(module);
        return module;
    }

    const ProtoObject* ProtoSpace::findModule(const ModuleIdentity& id) {
        return sharedModuleCacheGet(id);
    }

    const ProtoThread* ProtoSpace::newThread(
        ProtoContext* context,
        const ProtoString* name,
        ProtoMethod mainFunction,
        const ProtoList* args,
        const ProtoSparseList* kwargs
    ) {
        // `c` is only the allocation context of the new thread's cells. A
        // context built with no previous context registers itself as a root
        // -- the calling main thread's current context, or else
        // space->mainContext -- and a registration of this temporary context
        // detached the roots of a context still in use: a later cycle freed
        // what only that context held (NewThreadRootsTests). Restoring the
        // registration afterwards still left a window in which the allocations
        // below could park for a stop-the-world that scanned the wrong root, so
        // `c` is built never registered at all (the collector's own
        // allocation-context constructor).
        auto* c = new ProtoContext(ProtoContext::GCOwnedTag{}, this);
        auto* newThreadImpl = new(c) ProtoThreadImplementation(c, name, this, mainFunction, args, kwargs);
        // runningThreads is incremented in ProtoThreadImplementation constructor
        const ProtoThread* result = newThreadImpl->asThread(c);
        // The cells allocated here are never handed to the collector: the
        // thread leaves space->threads when it finishes, before its creator
        // joins it, and the creator holds the handle in C++ memory the
        // collector does not scan (MPSCQueueConcurrency joins a vector of
        // them). Dropping the young chain keeps them out of every cycle, as
        // they always were; destroying `c` returns the rest of its allocation
        // batch to the space (ThreadExitReleaseTests).
        c->lastAllocatedCell = nullptr;
        delete c;
        return result;
    }
}

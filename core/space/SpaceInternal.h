/*
 * space/SpaceInternal.h
 *
 * ProtoSpace machinery: the multi-space registry, per-thread buffers and
 * caches, thread cells, ProtoSpaceImplementation, walk pins and the
 * stop-the-world and thread-exit hooks.
 */

#ifndef PROTOCORE_SPACE_SPACEINTERNAL_H
#define PROTOCORE_SPACE_SPACEINTERNAL_H

#include "../base/BaseInternal.h"
#include "../object/ObjectInternal.h"

namespace proto {

    // ---- Several ProtoSpaces in one process ---------------------------------
    // See docs/GLOBAL_MUTABLE_TABLE.md.  Everything here reduces to the
    // single-space behaviour when the process has one space.

    // A mutable_ref carries its space's id in the bits above this shift, so a
    // ref is unique in the process and names the space that created it.  The
    // first space of a process has id 0 and keeps the refs it always had.
    constexpr unsigned kMutableRefSpaceShift = 40;

    // Shards of the global mutable table.  A write copies the
    // path from its shard's root to the object's entry, and invalidates the
    // cached state of every other object of the shard in every thread, so both
    // costs fall as the shards grow in number; the stop-the-world copies one
    // pointer per shard, so the pause grows with them.  The measurements
    // behind the value are in docs/MUTABLE_SHARDING_AND_CACHE_REFACTOR.md,
    // section 11.  Internal: ProtoSpace::MUTABLE_ROOT_SHARDS only sizes two
    // unused members that keep the ABI 5 layout of the class.
    constexpr unsigned kMutableShardBits = 14;
    constexpr int kMutableShards = 1 << kMutableShardBits;

    // The process-global table of mutable states: kMutableShards shards, each
    // an immutable sparse list keyed by mutable_ref and published by
    // compare-and-swap.  Constant-initialized (all roots null); the first
    // ProtoSpace installs the empty perennial list in every shard.  Every
    // space's collector snapshots and marks all of it.  The table is dense
    // (eight roots per cache line) because the stop-the-world reads all of it:
    // with a line per root the pause was limited by the memory it touched.
    struct MutableShardRoot {
        std::atomic<ProtoSparseList*> root;
    };
    extern PROTOCORE_DATA MutableShardRoot globalMutableShards[kMutableShards];

    // The shard of a mutable object.  Refs are handed out in sequence, so the
    // low bits spread objects evenly; they are rotated to the top of the index
    // so that 256 consecutive refs, objects likely written at the same time by
    // different threads, never share a cache line of the dense table.
    inline unsigned mutableShardOf(proto_ulong ref) {
        constexpr unsigned kSpreadBits = 8;
        const unsigned low = static_cast<unsigned>(ref) & (kMutableShards - 1);
        return (low >> kSpreadBits) | ((low & ((1u << kSpreadBits) - 1)) << (kMutableShardBits - kSpreadBits));
    }

    // The id a space carries in the high bits of its refs.
    inline proto_ulong spaceIdOf(const ProtoSpace* space) {
        return space->nextMutableRef.load(std::memory_order_relaxed) >> kMutableRefSpaceShift;
    }

    namespace multispace {
        // Registry of live spaces, guarded by ProtoSpace::globalMutex.
        // registerSpace returns the space's process-unique id (never reused).
        proto_ulong registerSpace(ProtoSpace* space);
        void unregisterSpace(ProtoSpace* space);
        proto_ulong liveSpaceCount();

        // Non-zero while a space's stop-the-world is raised or a collector
        // waits for a grace period.  The allocation poll and safepoint() read
        // it (one relaxed load) instead of their own space's flag; its slow
        // path parks for a member space's stop-the-world and announces a
        // quiescent state.
        extern std::atomic<int> attention;

        // Process-wide collection epoch: advanced by every cycle's
        // stop-the-world, whatever its space.  A thread clears its attribute
        // and mutable caches when it observes a new epoch at a quiescent
        // point, since a sweep in any space may free an address they name.
        extern std::atomic<uint64_t> gcEpoch;

        // Quiescent-state records, one per registered OS thread (adopted main
        // threads, threads started by newThread, collector threads).  A thread
        // is quiescent at a safepoint outside any critical section, and while
        // it is parked or out of the quorum: there it holds no cell reachable
        // only from C++ locals, the invariant the stop-the-world relies on.
        void ensureQuiescenceRecord();
        void setQuiescenceOut(bool out);
        void quiesce(ProtoContext* context);

        // Grace period: returns once every other registered thread has been
        // quiescent since the call began.  A collector with other spaces live
        // frees its dead cells only after it (docs/GLOBAL_MUTABLE_TABLE.md).
        void waitForGracePeriod();

        // The calling OS thread's membership: a space counts it in its
        // quorum when the thread constructed the space (its adopted main
        // thread) or when the thread was started by the space's newThread.
        void setWorkerSpace(ProtoSpace* space, ProtoThreadImplementation* impl);
        bool isMember(const ProtoSpace* space);
        // True when the calling OS thread was started by `space`'s newThread.
        bool isWorkerOf(const ProtoSpace* space);

        // Parks the calling thread for the stop-the-world of its context's
        // space, as before, or of any other space it is a member of.  Never
        // parks inside a critical section of the space being stopped.
        void parkForAnyStop(ProtoContext* context);

        // Leaves / rejoins the quorum of every space the calling thread is a
        // member of (unmanaged regions, heap-headroom waits).  Nested calls
        // are counted per OS thread; only the outermost pair moves counters.
        // `comeBack` parks if a stop-the-world is raised in a member space.
        // `own` is the space the call is made through; `context`, when
        // given, is the calling thread's current context (its caches are
        // cleared on the way back).
        void goOut(ProtoSpace* own);
        void comeBack(ProtoSpace* own, ProtoContext* context);

        // Threads still running when their space is destroyed (~ProtoSpace's
        // terminal stop).
        //
        // terminalPark: the calling thread leaves the quorum of every other
        // space it is a member of and every grace period, for good, and
        // blocks forever on process-global state.  It never touches a space
        // again.  Never returns.
        [[noreturn]] void terminalPark();
        // Waits out `space`'s stop-the-world on its stopTheWorldCV under
        // `lock` (globalMutex).  The caller counted itself in
        // space->impl->parkWaiters and space->parkedThreads.  If the space's
        // terminal stop is raised instead, it leaves parkWaiters, wakes the
        // destructor and calls terminalPark.
        void waitOutStop(ProtoSpace* space, std::unique_lock<std::recursive_mutex>& lock);
        // True when the calling thread is returning from its outermost
        // unmanaged region into a home space that has been destroyed (or is
        // being destroyed) meanwhile.  Reads only thread-local state and the
        // registry, never the space.
        bool homeSpaceGoneOnReturn();
        // True when the calling thread is out of `space`'s quorum now.
        bool isOutOf(const ProtoSpace* space);

        // Collection cycles are serialized in the process: a cycle holds the
        // token from its stop-the-world request to the end of its bulk
        // unmark, so two markers never share the one mark bit of a cell.
        // Guarded by ProtoSpace::globalMutex.
        extern bool cycleActive;
        std::condition_variable_any& cycleCV();   // never destroyed

        // Cycles, of any space, between their stop-the-world and the end of
        // their Phase 5b.  In that window an entry of the global mutable
        // table whose handle the sweep found dead may name a freed state
        // (states are not roots, docs/GLOBAL_MUTABLE_TABLE.md); a walker
        // that reads the values of the whole table waits for zero.
        extern PROTOCORE_DATA std::atomic<int> mutableReleasesPending;

        // Diagnostics read by tests: cycles running now, and the most ever
        // observed at once in this process.
        // A destroyed space's entries stay in the global table until a
        // later cycle of a live space removes them: ~ProtoSpace records the
        // id, and Phase 5b appends every ref carrying a recorded id to the
        // refs it releases.  Takes the recorded ids, so one cycle does it.
        void recordDestroyedSpace(proto_ulong spaceId);
        // Appends the table keys of every destroyed space to `refs` and
        // forgets those spaces, except `*keepId` when given (a space's own id
        // while its destructor waits for its last cycle), which stays
        // recorded for the next cycle of a live space.
        void appendRefsOfDestroyedSpaces(std::vector<proto_ulong>& refs, const proto_ulong* keepId = nullptr);

        // Entries of the global mutable table whose ref carries `spaceId`.
        // O(table); for tests and diagnostics.
        proto_ulong countMutableEntriesOfSpace(ProtoContext* context, proto_ulong spaceId);

        void noteCycleStart();
        void noteCycleEnd();
        int cyclesHighWater();
        void resetCyclesHighWater();
    }

    /**
     * @brief Per-thread stack of ProtoContext slot arrays.
     *
     * Contexts of one thread are created and destroyed in LIFO order (they
     * are RAII frames chained through `previous`), so their automaticLocals
     * arrays are carved from one per-thread region by moving `top`, with no
     * heap allocation per call.  The region is reserved on first use.  A
     * context destroyed out of order (one created with `new` and deleted
     * later) leaves a hole that `top` absorbs once everything above it is
     * gone.  When `holes` is full a further out-of-order region is not
     * recorded and `top` can no longer descend past it, so the stack below
     * it is lost for the thread's lifetime; contexts then fall back to
     * `new[]` once the rest fills.  A context with no thread, external
     * slots, or no room left falls back to `new[]`.  Not a GC root: the
     * collector reaches slots through the contexts, exactly as before.
     * A context must be destroyed on, and before the end of, the thread
     * whose stack holds its slots (the invariant the mutable-value cache
     * already relies on).
     */
    struct ContextSlotStack {
        static constexpr unsigned kSlots = 1u << 18;    // 2 MiB of slots per thread
        static constexpr unsigned kMaxHoles = 64;
        const ProtoObject** base;
        const ProtoObject** top;
        const ProtoObject** limit;
        unsigned holeCount;
        struct Hole { const ProtoObject** begin; const ProtoObject** end; } holes[kMaxHoles];
    };

    /**
     * @brief The per-thread buffers hung off ProtoThreadExtension.
     *
     * ProtoThreadExtension is a full 64-byte cell, so the slot stack shares
     * the mutable-value cache's allocation, which already has the lifetime
     * it needs: allocated with the extension, freed only after the thread's
     * root context is destroyed.  `ProtoThreadExtension::mutableValueCache`
     * points at the first member, so every existing access is unchanged.
     */
    struct ThreadBuffers {
        MutableValueCacheEntry mutableValueCache[MUTABLE_VALUE_CACHE_DEPTH];
        ContextSlotStack slotStack;
        AttributeCacheEntry* attributeCache;
    };
    static_assert(offsetof(ThreadBuffers, mutableValueCache) == 0,
                  "mutableValueCache must start the ThreadBuffers allocation");

    inline ContextSlotStack* contextSlotStackOf(MutableValueCacheEntry* mutableValueCache) {
        return mutableValueCache ? &reinterpret_cast<ThreadBuffers*>(mutableValueCache)->slotStack : nullptr;
    }

    inline AttributeCacheEntry* shapeCacheOf(MutableValueCacheEntry* mutableValueCache) {
        return mutableValueCache ? reinterpret_cast<ThreadBuffers*>(mutableValueCache)->attributeCache : nullptr;
    }

    class ProtoThreadExtension : public Cell {
    public:
        std::thread* osThread;
        Cell* freeCells;
        AttributeCacheEntry* attributeCache;
        MutableValueCacheEntry* mutableValueCache;
        // 2026-05-25: unmanaged-region depth counter. Lives here rather
        // than on ProtoThreadImplementation because ProtoThreadImpl is
        // a 64-byte Cell with no remaining slot. See
        // ProtoThread::goUnmanaged / returnFromUnmanaged for the
        // contract.
        std::atomic<int> unmanagedDepth{0};
        // Process-wide collection epoch (multispace::gcEpoch) at which this
        // thread last cleared its caches.  Written and read only by the owning
        // thread, at quiescent points; never on the lookup path.
        uint64_t lastClearedEpoch = 0;

        /**
         * @brief Clears both per-thread caches if a stop-the-world completed
         *        since they were last cleared.
         *
         * Called by the owning thread every time it resumes from a
         * stop-the-world wait: the allocation poll's park, safepoint(),
         * synchToGC(), the return from an unmanaged region, and the end of a
         * heap-headroom wait.  Compares lastClearedEpoch with gcCycleCount and,
         * only when it changed, zeroes both tables and records the new count.
         */
        void clearCachesAfterStopTheWorld(const ProtoSpace* space);

        CellType getType() const override { return CellType::ThreadExtension; }

        ProtoThreadExtension(ProtoContext* context);
        ~ProtoThreadExtension() override;
        void finalize(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    class ProtoThreadImplementation : public Cell {
    public:
        CellType getType() const override { return CellType::Thread; }
        ProtoContext *context;
        ProtoThreadExtension* extension;
        const ProtoString* name;
        ProtoSpace* space;
        const ProtoList* args;
        const ProtoSparseList* kwargs;
        // 2026-05-25: unmanaged-region depth counter lives on the
        // ProtoThreadExtension (heap-allocated, not size-constrained)
        // rather than here — ProtoThreadImplementation is a 64-byte
        // Cell and adding the atomic here would overflow that budget.
        // implGoUnmanaged / implReturnFromUnmanaged access
        // extension->unmanagedDepth.

        ProtoThreadImplementation(ProtoContext *context, const ProtoString* name, ProtoSpace* space, ProtoMethod main, const ProtoList* args, const ProtoSparseList* kwargs);

        /** Tag-dispatched constructor used by ProtoSpace for the OS process's
         *  main thread.  Adopts the supplied `mainContext` as `this->context`
         *  rather than allocating a new ProtoContext, and does NOT spawn an
         *  `std::thread` (we ARE the OS thread).  Builds the per-thread
         *  extension (attribute cache, mutable-value cache, free-cells
         *  pool) so that `mainContext->thread` is non-null and the
         *  caches are reachable on every getAttribute / setAttribute
         *  call from the main thread. */
        struct AdoptMainThreadTag {};
        ProtoThreadImplementation(AdoptMainThreadTag, ProtoContext* mainContext,
                                   const ProtoString* name, ProtoSpace* space);

        ~ProtoThreadImplementation() override;

        Cell *implAllocCell(ProtoContext *context);
        const ProtoObject *implAsObject(ProtoContext *context) const override;
        const ProtoThread* asThread(ProtoContext* context) const;
        void implSynchToGC();
        void implSetCurrentContext(ProtoContext* context);
        // 2026-05-25: see ProtoThread::goUnmanaged / returnFromUnmanaged
        // and the field-level comment on `unmanagedDepth` above.
        void implGoUnmanaged();
        void implReturnFromUnmanaged();
        void finalize(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        proto_ulong getHash(ProtoContext* context) const override;
    };


    class ReturnReference : public Cell {
    public:
        Cell *returnValue;

        CellType getType() const override { return CellType::ReturnReference; }

        ReturnReference(ProtoContext *context, Cell *rv);

        void
        processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    /**
     * Per-space state added after the 3.2.0 public layout of ProtoSpace was
     * fixed: reached through ProtoSpace::impl, so that new state never moves
     * a public field (ProtoLinkedList spec, decision D7).  The objects it
     * holds are pinned in `roots`, a root set the space destroys with the
     * others; the collector's own root scan is unchanged.  `walkPins` hold
     * protoCore's own transient pins (WalkPin below): the mutable state a
     * ProtoObject::processOwnAttributes walk is standing on, and the
     * receiver of a ProtoSparseList::processElements / processValues walk,
     * for the duration of that walk.
     */
    class ProtoSpaceImplementation {
    public:
        ProtoRootSet* roots = nullptr;

        /** Shape transition table (PROTOTYPE): opaque, created lazily by
         *  core/object/ObjectAttributes.cpp (ShapeTransitionTable). */
        mutable std::atomic<void*> shapeTransitions{nullptr};

        /** ProtoSpace::setErrorFactoryWithLength (since 3.5.1; kept here so
         *  the public ProtoSpace layout does not change). */
        mutable std::atomic<ProtoErrorFactoryWithLength> errorFactoryWithLength{nullptr};
        ProtoObject* linkedListPrototype = nullptr;
        unsigned long long linkedListPrototypeHandle = 0;

        /**
         * Raised by ~ProtoSpace together with SPACE_STATE_ENDING, before it
         * joins the collector.  The sweep reads it, without globalMutex, at
         * each claim of segments (sweep::SegmentSource::next) and stops
         * claiming once it is up: the destructor does not wait for the rest
         * of a sweep whose space is going away (gcThreadLoop, "A space being
         * destroyed abandons the rest of its sweep").
         */
        mutable std::atomic<bool> ending{false};

        /**
         * The terminal stop (~ProtoSpace, "Threads still running at
         * destruction").  `terminal` is raised once every other member thread
         * of the space is parked or out of its quorum; a thread then waiting
         * in a park of this space leaves it for multispace::terminalPark and
         * never returns.  `parkWaiters` counts the threads between their
         * parkedThreads increment and the end of their park wait, in every
         * park site; the destructor frees the space only once it is zero, so
         * no parked thread reads the space after it is gone.
         */
        mutable std::atomic<bool> terminal{false};
        mutable std::atomic<int> parkWaiters{0};

        /**
         * Raised when the OS thread that constructed the space (its implicit
         * main thread, counted in runningThreads from construction) exits
         * while the space lives on: it is then uncounted, and
         * multispace::isMember no longer matches its id, which the OS may
         * give to a new thread.
         */
        mutable std::atomic<bool> mainThreadExited{false};

        /**
         * The root sets WalkPin pins in, one per shard.  Each is an ordinary
         * root set of the space (createRootSet), destroyed with the others:
         * the collector already scans every root set of the space, so the
         * shards add no line to the stop-the-world root scan, only up to
         * kWalkPinShards more (normally empty) sets to visit.
         *
         * Why shards: a root set is guarded by one mutex, taken by `add` and
         * by `remove`.  With a single set, every walk of every thread took
         * that mutex twice, and N concurrent walkers serialised on it and
         * bounced its cache line: total walks per second fell below the
         * single-thread figure from two threads on (processOwnAttributes on
         * a one-attribute mutable object: 30 M/s on one thread, 9 M/s on
         * two, 4.8 M/s on eight).  Each OS thread is given one shard for its
         * whole life, round-robin at its first walk, so up to kWalkPinShards
         * concurrently walking threads never share a mutex.
         *
         * More than kWalkPinShards walking threads: thread k and thread
         * k + kWalkPinShards share a shard.  Correctness is unaffected (a
         * root set is safe for any number of threads; every pin holds its
         * own entry); only contention returns, between the threads that
         * share a shard and only while both are inside a pin.  The
         * assignment counts every thread that ever walked, so threads that
         * exited still advance it: a long-lived process that creates and
         * retires threads keeps distributing them evenly over the shards.
         */
        static constexpr unsigned kWalkPinShards = 16;
        ProtoRootSet* walkPins[kWalkPinShards] = {};

        /**
         * The calling OS thread's shard index: assigned round-robin at the
         * thread's first walk and kept for its life (core/space/ProtoSpace.cpp).
         * The same index serves every space of the process.
         */
        static unsigned walkPinShard();

        /**
         * Single-writer walk pins (createSingleWriterRootSet): no mutex at
         * all on the pin path.  A thread counted in this space's quorum is
         * the only writer of its own set, and the collector reads root sets
         * only while every counted thread is parked, so the stop-the-world
         * hand-off already orders the two (core/gc/ProtoRootSet.cpp).
         *
         *  - The space's main thread (the OS thread that constructed it)
         *    pins in `mainThreadWalkPins`, created with the space.  It is
         *    recognised by thread-local storage set by the constructor, not
         *    by ProtoSpace::mainThreadId: a reused OS thread id must not
         *    alias it.  A thread that constructs several spaces owns the set
         *    of the last one; it pins in the shards of the others.
         *  - A ProtoThread started by this space's newThread pins in a set it
         *    creates at its first walk and destroys when it exits
         *    (releaseThreadWalkPins, from thread_main).
         *  - Any other thread -- one not counted in this space's quorum, or a
         *    member thread walking in a space other than its own -- pins in
         *    the shards above, behind their mutexes.
         *
         * `singleWriterWalkPins` = false sends every walk to the shards
         * (tests use it to exercise the shared path).
         */
        ProtoRootSet* mainThreadWalkPins = nullptr;
        bool singleWriterWalkPins = true;

        /** The root set a walk on the calling thread pins in, in `space`. */
        static ProtoRootSet* walkPinSetFor(ProtoSpace* space);
    };

    /** See ProtoSpaceImplementation::walkPinSetFor (core/gc/ProtoRootSet.cpp). */
    ProtoRootSet* createSingleWriterRootSet(ProtoSpace* space, const char* name);

    /** Frees the space's shape transition table (core/object/ObjectAttributes.cpp).
     *  ~ProtoSpace calls it after deleting the space's root sets. */
    void destroyShapeTransitionTable(const ProtoSpaceImplementation* impl);

    /**
     * Destroys the calling ProtoThread's own walk-pin set in `space`, if it
     * created one.  Called by thread_main as the thread leaves its space;
     * the set is empty by then (every pin is scoped to a walk).
     */
    void releaseThreadWalkPins(ProtoSpace* space);

    /** Body of a space's collector thread (core/space/SpaceCollector.cpp),
     *  started by the ProtoSpace constructor. */
    void gcThreadLoop(ProtoSpace* space);

    /**
     * RAII pin of one object in this thread's walk-pin root set
     * (ProtoSpaceImplementation::walkPins) for the duration of a walk that
     * hands control to a callback outside any critical section -- the same
     * root-set mechanism ProtoException uses for a value in flight
     * (core/space/ProtoException.cpp).
     *
     * A walk that allocates no Cell cannot put what it stands on in the
     * caller's young generation, and the caller's automatic locals belong to
     * the activation that owns the context (a primitive runs in its caller's
     * context and creates none), so protoCore has no slot of its own there.
     * A root-set entry is a C++-side root the collector already scans; it
     * nests (every walk holds its own entry) and it is released on every
     * exit path, including an exception thrown by the callback.  The entry
     * lives in the shard of the thread that created the pin and is removed
     * from that same shard, whatever thread the destructor runs on.
     *
     * Non-cell values and a context without a space are not pinned.
     * Inline on purpose: out of line, the two calls cost 21 more
     * instructions per walk (measured), more than the sharding itself.
     */
    class WalkPin {
    public:
        WalkPin(ProtoContext* context, const ProtoObject* obj) {
            if (context && context->space && context->space->impl && ProtoObject::isCellPointer(obj)) {
                roots_ = ProtoSpaceImplementation::walkPinSetFor(context->space);
                handle_ = roots_->add(obj);
            }
        }
        ~WalkPin() { if (roots_) roots_->remove(handle_); }
        WalkPin(const WalkPin&) = delete;
        WalkPin& operator=(const WalkPin&) = delete;
    private:
        ProtoRootSet* roots_ = nullptr;
        ProtoRootSet::Handle handle_ = ProtoRootSet::kNullHandle;
    };
    static_assert(sizeof(ProtoThreadImplementation) <= 64, "ProtoThreadImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoThreadExtension) <= 64, "ProtoThreadExtension exceeds 64 bytes!");

    /**
     * @brief Park for a stop-the-world, and nothing else (core/space/ProtoContext.cpp).
     *
     * The parking half of ProtoContext::safepoint(), without the young-
     * generation submission.  Internal to protoCore: it is the poll a native
     * O(n) loop uses to stay interruptible when every cell it still needs is
     * already anchored from a real GC root, so that handing the young chain
     * over would buy nothing and could orphan an in-flight cell.
     *
     * Fast path is one relaxed load of `stwFlag`.  It never parks while
     * `criticalSectionDepth > 0`, so it is inert - and must never be relied
     * on - inside a critical section.
     *
     * Callers: ProtoContext::newList(n, items) and ProtoMPSCQueue::takeAll.
     */
    void parkForStopTheWorld(ProtoContext* context);

    using ThreadExitHook = void (*)(ProtoContext* context);

    /**
     * @brief TEST ONLY.  Called on an exiting managed thread after its body
     *        returned and before the thread leaves `space->threads`.
     *
     * protoCore never installs it and it is null in every build.  It exists
     * because the defect it reproduces (GitHub issue #3: the thread left the
     * stop-the-world quorum before it left the threads list, so a cycle could
     * stop the world and walk its context while it still ran) lives in a
     * window a few allocations wide, which a race hits about 3 times in 40
     * runs.  A hook body may wait, bounded, for the collector; it must not
     * join, allocate, or hold ProtoSpace::globalMutex across a wait.
     * test/ThreadExitQuorumTests.cpp installs it.
     *
     * Declared in the internal header only: an embedder cannot reach it.
     */
    extern PROTOCORE_DATA std::atomic<ThreadExitHook> threadExitHook;
}

#endif // PROTOCORE_SPACE_SPACEINTERNAL_H

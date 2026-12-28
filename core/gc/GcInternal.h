/*
 * gc/GcInternal.h
 *
 * Collector-side declarations: GC instrumentation counters, DirtySegment and
 * the cell-batch return used by the allocator.
 */

#ifndef PROTOCORE_GC_GCINTERNAL_H
#define PROTOCORE_GC_GCINTERNAL_H

#include "../base/BaseInternal.h"

#ifdef PROTOCORE_GC_INSTRUMENT
#include <unordered_set>
#endif

namespace proto {

#ifdef PROTOCORE_GC_INSTRUMENT
    // Mutator-side counters of the GC profile (PROTOCORE_GC_PROFILE=1),
    // compiled in only with -DPROTOCORE_GC_INSTRUMENT=ON.  Process-wide,
    // summed over all mutator threads; defined in core/space/SpaceCollector.cpp.
    namespace gcprof {
        // Time mutator threads spent parked for a stop-the-world, from the
        // moment each parked until the world resumed (includes waiting for
        // the slowest thread to reach the quorum).
        extern std::atomic<std::uint64_t> mutatorParkNs;
        extern std::atomic<std::uint64_t> mutatorParks;
        // Time mutator threads spent waiting for heap headroom
        // (reclaimWaitLocked: soft-zone, controller checkpoint and hard-zone
        // waits).
        extern std::atomic<std::uint64_t> headroomWaitNs;
        extern std::atomic<std::uint64_t> headroomWaits;
        // Cells handed out by getFreeCells, by origin: fresh from an OS block
        // (the caller's batch or a chunk carved from the block's remainder:
        // contiguous) or recycled (chunks a sweep or a returned batch
        // published: cells in whatever order the sweep met them).
        extern std::atomic<std::uint64_t> refillFreshCells;
        extern std::atomic<std::uint64_t> refillRecycledCells;
        // Free chunks carved from a fresh OS block, by address (globalMutex
        // held): tells the two origins above apart.
        std::unordered_set<const void*>& freshChunks();
    }
#endif

    struct DirtySegment {
        Cell* cellChain;
        DirtySegment* next;
    };

    /**
     * @brief Give an unused allocation batch back to the space, and credit
     *        `freeCellsCount` for it.  Returns the number of cells returned.
     *
     * The cells must be untouched free cells that no thread can still hand
     * out - i.e. the caller has already detached the batch from whatever
     * freelist head owned it.  Takes ProtoSpace::globalMutex, so it must not
     * be called from a finalizer, from inside a stop-the-world phase, or at
     * criticalSectionDepth > 0.
     *
     * The only caller is the exiting-thread release path in core/space/Thread.cpp;
     * it lives here rather than in that file so that the freelist internals
     * (FreeChunk, publishFreeChunk) stay with the allocator
     * (core/space/SpaceAllocation.cpp, core/gc/Sweep.h).
     */
    proto_ulong returnUnusedCellBatch(ProtoSpace* space, Cell* head);
}

#endif // PROTOCORE_GC_GCINTERNAL_H

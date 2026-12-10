/*
 * concurrent/ConcurrentInternal.h
 *
 * Concurrency primitives: the lock-free MPSC queue cells and its test hook.
 */

#ifndef PROTOCORE_CONCURRENT_CONCURRENTINTERNAL_H
#define PROTOCORE_CONCURRENT_CONCURRENTINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    /**
     * @brief Lock-free multi-producer / single-consumer queue cell.
     *
     * Specification: protoScala/docs/platform/PMQ-SPEC.md.  The GC
     * correctness argument lives in core/concurrent/ProtoMPSCQueue.cpp; read it
     * before touching any of the three fields below.
     *
     * This is the first protoCore cell with state that changes after
     * publication, which is why every such field is a std::atomic:
     *
     *   head          the LIFO chain of pushed nodes.  Producers
     *                 CAS-prepend; the chain is fully linked at every
     *                 instant, so the collector can always walk it.
     *   retained      chains that takeAll has detached but that the
     *                 running collector may still need.  A takeAll
     *                 publishes here BEFORE it detaches; a marker reads
     *                 `head` BEFORE this.  Both orderings are required
     *                 for correctness.
     *   retainedEpoch the GC cycle number `retained` belongs to.  The
     *                 single consumer releases `retained` when it sees
     *                 a different ProtoSpace::getGCCycleCount().
     *
     * The queue adds nothing to the stop-the-world pause and needs no
     * write barrier (PMQ-SPEC section 3).
     */
    class ProtoMPSCQueueImplementation final : public Cell {
    public:
        mutable std::atomic<const ProtoMPSCQueueNodeImplementation*> head;
        mutable std::atomic<const ProtoMPSCQueueRetainImplementation*> retained;
        mutable std::atomic<uint64_t> retainedEpoch;

        CellType getType() const override { return CellType::MPSCQueue; }

        explicit ProtoMPSCQueueImplementation(ProtoContext* context);

        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };

    /**
     * @brief One queued item.  Internal: never exposed as a ProtoObject word.
     *
     * `item` is written in the constructor.  `next` is written only while
     * the node is still private to the pushing thread - the publishing CAS
     * on ProtoMPSCQueueImplementation::head is what makes it visible, and
     * after that CAS succeeds the field is never written again.  It is a
     * std::atomic because the collector's young-chain walk may read it
     * while a losing CAS retry rewrites it.
     */
    class ProtoMPSCQueueNodeImplementation final : public Cell {
    public:
        const ProtoObject* const item;
        mutable std::atomic<const ProtoMPSCQueueNodeImplementation*> next;

        CellType getType() const override { return CellType::MPSCQueueNode; }

        ProtoMPSCQueueNodeImplementation(ProtoContext* context, const ProtoObject* item);

        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };

    /**
     * @brief One chain detached by takeAll, kept reachable for the
     *        collector that was running when it was detached.
     *
     * Internal: never exposed as a ProtoObject word.  A FRESH cell is
     * allocated for every takeAll; the stack link must not be folded into
     * the detached chain's own head node, because that node may already
     * have been marked, and the marker never revisits a marked cell - the
     * link would then be invisible and the older chains would be lost.
     */
    class ProtoMPSCQueueRetainImplementation final : public Cell {
    public:
        mutable std::atomic<const ProtoMPSCQueueNodeImplementation*> chain;
        mutable std::atomic<const ProtoMPSCQueueRetainImplementation*> next;

        CellType getType() const override { return CellType::MPSCQueueRetain; }

        explicit ProtoMPSCQueueRetainImplementation(ProtoContext* context);

        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };
    static_assert(sizeof(ProtoMPSCQueueImplementation) <= 64, "ProtoMPSCQueueImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMPSCQueueNodeImplementation) <= 64, "ProtoMPSCQueueNodeImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMPSCQueueRetainImplementation) <= 64, "ProtoMPSCQueueRetainImplementation exceeds 64 bytes!");

    /**
     * @brief The two points inside ProtoMPSCQueue::takeAll's publish window
     *        at which a producer's prepend is invisible to the retain cell
     *        that is about to be published.
     */
    enum class PmqWindowPhase {
        AfterHeadLoad,   ///< after `head` was loaded, before the retain publish
        BeforeDetach     ///< after the retain publish, before the detaching exchange
    };

    using PmqTakeAllWindowHook =
        void (*)(ProtoContext* context, const ProtoMPSCQueue* queue, PmqWindowPhase phase);

    /**
     * @brief TEST ONLY.  Called inside ProtoMPSCQueue::takeAll's publish
     *        window, where only a racing producer can otherwise reach.
     *
     * protoCore never installs it and it is null in every build; it exists
     * because the loss it reproduces (a node prepended inside the window is
     * reachable only from a C++ local across the walk's stop-the-world polls)
     * happens in a window a few instructions wide.  Reproducing it by racing
     * gave 4 failures in 40 runs — p ~ 0.12, which cannot distinguish a fix
     * from luck.  Installing a hook turns the interleaving into a decision, so
     * test/ProtoMPSCQueueWindowTests.cpp fails every time the widening store
     * in takeAll is removed.
     *
     * A hook body stands in for a producer, so it may push (push allocates
     * inside its OWN critical section, exactly as a real producer's would) but
     * it must not do anything a producer could not: no join, no wait on
     * another protoCore thread, and nothing that acquires
     * ProtoSpace::globalMutex — the consumer is at criticalSectionDepth > 0
     * there and cannot park, so a collector waiting for the stop-the-world
     * quorum while holding that mutex would deadlock against it.
     *
     * Declared in the internal header only: an embedder cannot reach it.
     */
    extern PROTOCORE_DATA std::atomic<PmqTakeAllWindowHook> pmqTakeAllWindowHook;
}

#endif // PROTOCORE_CONCURRENT_CONCURRENTINTERNAL_H

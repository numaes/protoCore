/*
 * object/ObjectInternal.h
 *
 * The object model: parent links, shapes and attribute trees, object cells
 * (immutable, mutable, lazy), method cells and the attribute caches.
 */

#ifndef PROTOCORE_OBJECT_OBJECTINTERNAL_H
#define PROTOCORE_OBJECT_OBJECTINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    class ParentLinkImplementation : public Cell {
    public:
        const ParentLinkImplementation *parent;
        const ProtoObject *object;

        CellType getType() const override { return CellType::ParentLink; }

        ParentLinkImplementation(ProtoContext *context, const ParentLinkImplementation *parent, const ProtoObject *object);

        ~ParentLinkImplementation() override = default;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoObject *getObject(ProtoContext *context) const;

        const ParentLinkImplementation *getParent(ProtoContext *context) const;
    };

    /**
     * @brief Internal 64-byte cell describing an object's attribute layout.
     *
     * A singly-linked list of up to 4 attribute names per cell, filled from
     * `names[3]` down to `names[0]` (unused leading slots are nullptr).
     * The offset of non-null `b->names[i]` in the object's value table is:
     *   offset = ((b->count - 1) & ~3UL) + (3 - i)
     *
     * Name index (3.6.2).  Proving that a name is absent from a chain used
     * to walk every block, so adding N attributes to one object cost
     * O(N^2).  Blocks whose first offset `(count - 1) & ~3` is a multiple of
     * SHAPE_INDEX_STRIDE and at least SHAPE_INDEX_FIRST are *indexed*: their
     * `link` points to a ProtoShapeIndex that maps every name of the older
     * blocks to its offset and holds the older block itself.  Whether a
     * block is indexed follows from its `count` alone, so no field is
     * spent on it.  A lookup visits at most SHAPE_INDEX_STRIDE / 4 blocks
     * before it reaches an index; chains of up to SHAPE_INDEX_FIRST names
     * (all interned shapes among them) carry no index at all.
     */
    class ProtoShape final : public Cell {
    public:
        static constexpr proto_ulong SHAPE_INDEX_FIRST = 64;
        static constexpr proto_ulong SHAPE_INDEX_STRIDE = 32;

        const proto_ulong count;
        // Older block (a ProtoShape) or, for an indexed block, the
        // ProtoShapeIndex covering every older block.  Use nextBlock().
        const Cell *const link;
        const ProtoString *names[4];

        CellType getType() const override { return CellType::Shape; }

        ProtoShape(ProtoContext *context, proto_ulong count, const Cell *link,
                   const ProtoString *n0, const ProtoString *n1,
                   const ProtoString *n2, const ProtoString *n3);

        ~ProtoShape() override = default;

        /// True when a block of `count` attributes links to a ProtoShapeIndex.
        static bool isIndexedCount(proto_ulong count) {
            if (count == 0) return false;  // (0 - 1) & ~3 would wrap
            const proto_ulong base = (count - 1) & ~PROTO_UL(3);
            return base >= SHAPE_INDEX_FIRST && (base % SHAPE_INDEX_STRIDE) == 0;
        }

        bool isIndexed() const { return isIndexedCount(count); }

        /// The index of an indexed block (nullptr otherwise).
        inline const ProtoShapeIndex *index() const;

        /// The next older block, or nullptr at the end of the chain.
        inline const ProtoShape *nextBlock() const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    /**
     * @brief Internal 64-byte cell linking an indexed ProtoShape block to
     *        the older blocks of its chain.
     *
     * `names` maps the word of every attribute name held by `next` and the
     * blocks older than it to that name's offset (a SmallInteger).  It is
     * built from the previous index by inserting the SHAPE_INDEX_STRIDE (or,
     * for the first index, SHAPE_INDEX_FIRST) names added since, so each
     * name costs one persistent AVL insert, O(log N) cells, once.
     */
    class ProtoShapeIndex final : public Cell {
    public:
        const ProtoShape *const next;
        const ProtoSparseListImplementation *const names;

        CellType getType() const override { return CellType::ShapeIndex; }

        ProtoShapeIndex(ProtoContext *context, const ProtoShape *next,
                        const ProtoSparseListImplementation *names);

        ~ProtoShapeIndex() override = default;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    inline const ProtoShapeIndex *ProtoShape::index() const {
        return isIndexed() ? static_cast<const ProtoShapeIndex *>(link) : nullptr;
    }

    inline const ProtoShape *ProtoShape::nextBlock() const {
        return isIndexed() ? static_cast<const ProtoShapeIndex *>(link)->next
                           : static_cast<const ProtoShape *>(link);
    }

    /**
     * @brief Test hook: resolves `name` in `shape` exactly as attribute
     *        lookup does, without the per-thread cache, and reports in
     *        `blocksVisited` the shape blocks it read plus one per index
     *        probe.  Returns the offset, or -1 when `name` is absent.
     */
    proto_long shapeFindOffsetForTesting(const ProtoShape *shape, const ProtoString *name,
                                         unsigned *blocksVisited);

    /**
     * @brief Internal 64-byte leaf block holding up to 6 attribute values.
     */
    class ProtoAttrLeafCell final : public Cell {
    public:
        const ProtoObject *values[6];

        CellType getType() const override { return CellType::AttrLeaf; }

        ProtoAttrLeafCell(ProtoContext *context,
                          const ProtoObject *v0, const ProtoObject *v1,
                          const ProtoObject *v2, const ProtoObject *v3,
                          const ProtoObject *v4, const ProtoObject *v5);

        ProtoAttrLeafCell(ProtoContext *context, proto_ulong idx, const ProtoObject *val);

        ~ProtoAttrLeafCell() override = default;

        const ProtoAttrLeafCell *withValueAt(ProtoContext *context, proto_ulong idx,
                                             const ProtoObject *val) const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    /**
     * @brief Internal 64-byte branch block holding up to 6 child block pointers
     *        (either ProtoAttrBranchCell* or ProtoAttrLeafCell*).
     */
    class ProtoAttrBranchCell final : public Cell {
    public:
        const Cell *children[6];

        CellType getType() const override { return CellType::AttrBranch; }

        ProtoAttrBranchCell(ProtoContext *context,
                            const Cell *c0, const Cell *c1, const Cell *c2,
                            const Cell *c3, const Cell *c4, const Cell *c5);

        ProtoAttrBranchCell(ProtoContext *context, proto_ulong idx, const Cell *child);

        ~ProtoAttrBranchCell() override = default;

        const ProtoAttrBranchCell *withChildAt(ProtoContext *context, proto_ulong idx,
                                               const Cell *child) const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
    };

    class ProtoObjectCell : public Cell {
    public:
        const ParentLinkImplementation *parent;
        const ProtoShape *shape;
        union {
            const ProtoObject *values[4];
            const Cell *blocks[4];
            uintptr_t rawSlots[4];
            struct {
                proto_ulong mutable_ref;
                const ProtoObjectCell *initialState;
            };
            struct {
                uintptr_t lazy_reserved_zero;
                const ProtoObject *lazy_producer;
                mutable const ProtoObject *lazy_value;
                mutable uint64_t lazy_stateEpoch;
            };
        };

        CellType getType() const override { return CellType::Object; }

        ProtoObjectCell(ProtoContext *context, const ParentLinkImplementation *parent,
                        const ProtoShape *shape = nullptr,
                        uintptr_t s0 = 0, uintptr_t s1 = 0, uintptr_t s2 = 0, uintptr_t s3 = 0);

        ProtoObjectCell(ProtoContext *context, const ParentLinkImplementation *parent,
                        const ProtoShape *shape,
                        const ProtoObject *v0, const ProtoObject *v1,
                        const ProtoObject *v2, const ProtoObject *v3);

        ProtoObjectCell(ProtoContext *context, const ParentLinkImplementation *parent,
                        const ProtoShape *shape,
                        const Cell *b0, const Cell *b1, const Cell *b2, const Cell *b3);

        ~ProtoObjectCell() override = default;

        bool isMutableCell() const {
            return shape == nullptr && mutable_ref > 0;
        }

        proto_ulong getMutableRef() const {
            return isMutableCell() ? mutable_ref : 0;
        }

        const ProtoObjectCell *addParent(ProtoContext *context, const ProtoObject *newParentToAdd) const;

        const ProtoObject *asObject(ProtoContext *context) const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        // The lazy object this cell is (ProtoObject::newLazyChild), or nullptr
        // for a plain object. Declared last so the vtable slots of the
        // virtuals above keep their positions.
        virtual const ProtoLazyObjectCell *asLazyCell() const { return nullptr; }
    };

    /**
     * @brief Converts this internal implementation object into its public API handle.
     * This method sets the correct type tag on a `ProtoObjectPointer` union to create
     * a valid `ProtoObject*` that can be returned to the user.
     * Inline so that every object translation unit (ObjectAttributes.cpp,
     * ObjectInheritance.cpp, ProtoObject.cpp) keeps it inlined after the split.
     */
    inline const ProtoObject* ProtoObjectCell::asObject(ProtoContext* context) const
    {
        ProtoObjectPointer p{};
        p.objectCellImplementation = this;
        p.op.pointer_tag = POINTER_TAG_OBJECT;
        return p.oid;
    }

    /**
     * @brief Handle cell for a mutable object (`CellType::MutableObject`).
     *
     * Always has `shape == nullptr`. Holds `mutable_ref` in `rawSlots[0]` and
     * an optional immutable birth state in `initialState` (`rawSlots[1]`) when
     * created via `clone(context, true)` / `newClone(context, true)`.
     */
    class ProtoMutableObjectCell final : public ProtoObjectCell {
    public:
        CellType getType() const override { return CellType::MutableObject; }

        ProtoMutableObjectCell(ProtoContext *context, const ParentLinkImplementation *parent,
                               proto_ulong ref, const ProtoObjectCell *init = nullptr);

        ~ProtoMutableObjectCell() override = default;

        void finalize(ProtoContext *context) const override;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    /**
     * @brief An immutable object cell with a lazy slot (ProtoObject::newLazyChild).
     *
     * A ProtoObjectCell in every respect -- tag POINTER_TAG_OBJECT, CellType
     * Object, prototype chain and attributes -- plus a value computed once by
     * a producer.  Everything generic code reads from an object cell is
     * there, so no pointer tag is needed: only the lazy accessors ask for
     * asLazyCell().
     *
     * The three fields fill the 64-byte cell exactly.  `stateEpoch` packs
     * the state (ProtoObject::LazyState, low two bits) and, once Realized,
     * the process-wide GC epoch (multispace::gcEpoch) read at publication.
     *
     * Why this is safe under protoCore's concurrent mark, with no barrier
     * (the argument core/concurrent/ProtoMPSCQueue.cpp makes for the queue):
     *
     *   * `producer` is written in the constructor and never again; `value`
     *     is written once, by the single caller whose compare-and-set moved
     *     the state to Publishing, BEFORE the release store of Realized.
     *     processReferences loads the state (acquire) BEFORE `value`, so a
     *     marker that sees Realized sees the value.
     *   * The producer is reported unless the state is Realized with an
     *     epoch older than the current one.  The epoch is bumped under the
     *     pause at the start of every cycle of every space (cycles are
     *     serialised process-wide), so "older" means the value was already
     *     published when this cycle's world stopped.  Anything the producer
     *     reaches that is still needed is then reachable from the value, from
     *     a root the pause scanned, or is a young cell -- so not tracing the
     *     producer can free only what nobody uses.  In the cycle during
     *     which the publication happens the producer is still traced, which
     *     covers a marker that reads the slot before the value lands.
     *   * "Every read of the producer preceded the pause" needs two more
     *     things.  getLazyProducer answers the producer only in Unrealized
     *     or Claimed, never in Publishing; and the reader's state load, the
     *     compare-and-set that leaves those states, the epoch load that
     *     follows it, and the collector's epoch increment are seq_cst.  In
     *     their single total order a read after a pause precedes the
     *     compare-and-set, so the publisher's epoch is at least that
     *     pause's.  This holds when the publisher is a thread of another
     *     space, which this space's pause does not stop.
     *   * `value` may be the first path from a cell older than the pause to
     *     a cell allocated after it.  The marker then marks and scans that
     *     young cell; it is not a candidate, it is unmarked with the rest of
     *     the marked list at the end of the cycle, and mutators never write
     *     its header word after construction, so the shared mark bit is
     *     safe.
     *   * The value may reach the lazy object itself, an immutable cycle
     *     with no mutable handle: collectable, and not reported by
     *     findMutableCycles (core/gc/MutableCycles.cpp).
     *   * Nothing is ever cleared: a producer the collector has freed stays
     *     as a dangling word that no accessor returns (getLazyProducer
     *     answers nullptr once Realized), and finalize does not read it.
     */
    class ProtoLazyObjectCell final : public ProtoObjectCell {
    public:
        ProtoLazyObjectCell(ProtoContext *context, const ParentLinkImplementation *parent,
                            const ProtoObject *producer);

        const ProtoObject *getProducerField() const { return lazy_producer; }
        std::atomic<const ProtoObject *> &valueAtomic() const {
            return *reinterpret_cast<std::atomic<const ProtoObject *> *>(&lazy_value);
        }
        std::atomic<uint64_t> &stateEpochAtomic() const {
            return *reinterpret_cast<std::atomic<uint64_t> *>(&lazy_stateEpoch);
        }

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;

        // The lazy slot's references alone (the value, and the producer
        // until it is released): what processReferences adds to the object
        // cell's. Also used by findMutableCycles, which walks an object
        // cell's own fields itself.
        void processLazyReferences(ProtoContext *context, void *self,
                                   void (*method)(ProtoContext *, void *, const Cell *)) const;

        const ProtoLazyObjectCell *asLazyCell() const override { return this; }
    };

    // Object cell constructors and ProtoObjectCell::addParent: inline so that
    // ObjectAttributes.cpp and ObjectInheritance.cpp (object creation,
    // clone, newChild, setParents) keep them inlined after the split of
    // ProtoObject.cpp (protoCore 4, phase 1).
    inline ProtoObjectCell::ProtoObjectCell(ProtoContext* context,
                                     const ParentLinkImplementation* parent,
                                     const ProtoShape* shape,
                                     uintptr_t s0, uintptr_t s1, uintptr_t s2, uintptr_t s3)
        : Cell(context), parent(parent), shape(shape), rawSlots{s0, s1, s2, s3} {}

    inline ProtoObjectCell::ProtoObjectCell(ProtoContext* context,
                                     const ParentLinkImplementation* parent,
                                     const ProtoShape* shape,
                                     const ProtoObject* v0, const ProtoObject* v1,
                                     const ProtoObject* v2, const ProtoObject* v3)
        : Cell(context), parent(parent), shape(shape), values{v0, v1, v2, v3} {}

    inline ProtoObjectCell::ProtoObjectCell(ProtoContext* context,
                                     const ParentLinkImplementation* parent,
                                     const ProtoShape* shape,
                                     const Cell* b0, const Cell* b1, const Cell* b2, const Cell* b3)
        : Cell(context), parent(parent), shape(shape), blocks{b0, b1, b2, b3} {}

    inline ProtoMutableObjectCell::ProtoMutableObjectCell(ProtoContext* context,
                                                   const ParentLinkImplementation* parent,
                                                   proto_ulong ref,
                                                   const ProtoObjectCell* init)
        : ProtoObjectCell(context, parent, nullptr,
                          static_cast<uintptr_t>(ref),
                          reinterpret_cast<uintptr_t>(init),
                          0, 0) {}

    inline const ProtoObjectCell* ProtoObjectCell::addParent(
        ProtoContext* context, const ProtoObject* newParentToAdd) const
    {
        const auto* newParentLink = new(context) ParentLinkImplementation(
            context,
            this->parent,
            newParentToAdd
        );

        return new(context) ProtoObjectCell(
            context,
            newParentLink,
            this->shape,
            this->rawSlots[0],
            this->rawSlots[1],
            this->rawSlots[2],
            this->rawSlots[3]
        );
    }

    class ProtoMethodCell : public Cell {
    public:
        const ProtoObject *self;
        ProtoMethod method;

        CellType getType() const override { return CellType::MethodCell; }

        ProtoMethodCell(ProtoContext *context, const ProtoObject *selfObject, ProtoMethod methodTarget);

        const ProtoObject *
        implInvoke(ProtoContext *context, const ProtoArguments *args, const ProtoKeywordArguments *kwargs) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        proto_ulong getHash(ProtoContext *context) const override;

        void finalize(ProtoContext *context) const;

        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *context, void *self, const Cell *cell)) const override;

        const ProtoObject *implGetSelf(ProtoContext *context) const;

        ProtoMethod implGetMethod(ProtoContext *context) const;
    };

    // Padded to 32 bytes so:
    //   1. The address-of-entry computation collapses to a single SHL ,5
    //      (vs. the 3-LEA chain that 24 bytes forces — lea (%rax,%rax,2)
    //      followed by lea (%r15,%rax,8)).
    //   2. Two entries fit in one 64-byte cache line; no entry crosses a
    //      line boundary, eliminating split-line loads on the hit path.
    // The padding field is intentionally unused; it stays nullptr.
    struct AttributeCacheEntry {
        const ProtoShape*  shape;
        const ProtoString* name;
        proto_long         offset;
        proto_ulong        count;
    };
    static_assert(sizeof(AttributeCacheEntry) == 32,
                  "AttributeCacheEntry must be 32 bytes for SHL-indexable hot path");

    /**
     * @brief Per-thread cache entry for mutable-object snapshot resolution.
     *
     * The cache short-circuits the "load mutableRoot[shard] + AVL implGetAt(mutable_ref)"
     * sequence on the common own-thread read path. Validity is established by pointer
     * equality on shard_root: if the cached shard_root still matches the current shard
     * root pointer, the cached current_value is the live snapshot. Any successful CAS
     * by any thread (including this one) replaces shard_root and naturally invalidates
     * stale entries on the next lookup.
     *
     * Neither per-thread cache is a GC root: ProtoThreadExtension::processReferences does
     * not trace them.  Instead the owning thread clears both caches after every
     * stop-the-world, when it leaves the park (see
     * ProtoThreadExtension::clearCachesAfterStopTheWorld), before it can look anything up
     * again.  Every entry a lookup can see was therefore written after the last
     * stop-the-world, so its pointers were marked at that stop-the-world or allocated
     * after it, and none of them is freed or reused before the next stop-the-world, which
     * clears the entry first.  The lookup path is unchanged.
     */
    struct MutableValueCacheEntry {
        proto_ulong       mutable_ref;     // 0 = empty entry
        ProtoSparseList*    shard_root;      // shard root pointer at the time we cached
        const ProtoObject*  current_value;   // resolved snapshot
    };
    static_assert(sizeof(ProtoObjectCell) == 64, "ProtoObjectCell must fill one 64-byte cell");
    static_assert(sizeof(ProtoMutableObjectCell) == 64, "ProtoMutableObjectCell must fill one 64-byte cell");
    static_assert(sizeof(ProtoLazyObjectCell) == 64, "ProtoLazyObjectCell must fill one 64-byte cell");
    static_assert(sizeof(ProtoShape) == 64, "ProtoShape must fill one 64-byte cell");
    static_assert(sizeof(ProtoShapeIndex) <= 64, "ProtoShapeIndex exceeds 64 bytes!");
    static_assert(sizeof(ProtoAttrLeafCell) == 64, "ProtoAttrLeafCell must fill one 64-byte cell");
    static_assert(sizeof(ProtoAttrBranchCell) == 64, "ProtoAttrBranchCell must fill one 64-byte cell");
    static_assert(sizeof(ProtoMethodCell) <= 64, "ProtoMethodCell exceeds 64 bytes!");
}

#endif // PROTOCORE_OBJECT_OBJECTINTERNAL_H

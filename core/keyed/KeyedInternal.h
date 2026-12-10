/*
 * keyed/KeyedInternal.h
 *
 * Keyed collections: sparse lists, maps, sets, multisets and their iterators.
 */

#ifndef PROTOCORE_KEYED_KEYEDINTERNAL_H
#define PROTOCORE_KEYED_KEYEDINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    /*
     * Tag-dispatched raw-lookup helper for ProtoSparseList consumers
     * inside protoCore that need to distinguish "key absent" from "key
     * present, value is PROTO_NONE".  The public ProtoSparseList::getAt
     * trampoline maps both cases to PROTO_NONE for caller convenience,
     * which is wrong for attribute-existence checks (e.g. assigning
     * `x = None` and then importing `from m import x`).
     *
     * Returns:
     *   - the stored value (possibly PROTO_NONE) when the key is present
     *   - nullptr when the key is absent
     *
     * Mirrors what `ProtoSparseListImplementation::implGetAt` returned
     * before SmallSparseList existed; pass-through for the AVL form,
     * dense scan over the inline keys[] for the Small form.  This lives
     * in the internal header so the call is fully inlinable inside the
     * shared library.  Defined later in this header (after the impl
     * classes are visible).
     */
    inline const ProtoObject* sparseListGetRaw(
        ProtoContext* context, const ProtoSparseList* sl, proto_ulong offset);

    /**
     * @brief Removes a sorted, duplicate-free array of keys from `sl` in one
     * pass (either form). Answers `sl` itself when none of the keys is
     * present. Subtrees without any of the keys are shared, not copied, so a
     * dense run of keys costs far fewer cells than one removeAt per key. The
     * collector releases dead mutables' table entries with it.
     */
    const ProtoSparseList* sparseListRemoveSorted(
        ProtoContext* context, const ProtoSparseList* sl, const proto_ulong* keys, std::size_t count);


    class ProtoSetImplementation : public Cell {
    public:
        // Raw IMPL pointer (audit/01-layers.md F1.1): the backing
        // sparse list is always the AVL form; never a tagged public-API
        // handle in private struct fields.
        //
        // Each key is a hash; its value is the bucket of that hash: a
        // non-empty ProtoList of the distinct elements (by pointer) stored
        // under it.  `size` counts elements, not buckets.
        const ProtoSparseListImplementation *list;
        proto_ulong size;

        CellType getType() const override { return CellType::Set; }

        ProtoSetImplementation(ProtoContext *context, const ProtoSparseListImplementation *list, proto_ulong size);

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoSet *asProtoSet(ProtoContext *context) const;
        void processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    class ProtoMultisetImplementation : public Cell {
    public:
        // Raw IMPL pointer — see ProtoSetImplementation comment.
        //
        // Each key is a hash; its value is the bucket of that hash: a
        // non-empty ProtoList of (element, count) pairs laid out flat,
        // [e0, c0, e1, c1, ...], one pair per distinct element (by pointer)
        // stored under it, each count a SmallInteger >= 1.  `size` is the
        // total of the counts; `distinct` is the number of pairs.
        const ProtoSparseListImplementation *list;
        proto_ulong size;
        proto_ulong distinct;

        CellType getType() const override { return CellType::Multiset; }

        ProtoMultisetImplementation(ProtoContext *context, const ProtoSparseListImplementation *list,
                                    proto_ulong size, proto_ulong distinct);

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoMultiset *asProtoMultiset(ProtoContext *context) const;
        void processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    class ProtoSparseListImplementation final : public Cell {
    public:
        using KeyType = proto_ulong;
        const proto_ulong key;
        const ProtoObject *value;
        const ProtoSparseListImplementation *previous;
        const ProtoSparseListImplementation *next;
        const proto_ulong hash;
        proto_ulong size: 24;
        proto_ulong height: 8;
        proto_ulong isEmpty: 1;

        CellType getType() const override { return CellType::SparseList; }

        ProtoSparseListImplementation(ProtoContext *context, proto_ulong k, const ProtoObject *v,
                                      const ProtoSparseListImplementation *p, const ProtoSparseListImplementation *n,
                                      bool empty);

        // Copy of a non-empty node whose subtree keeps its shape (a value
        // replacement): size and height come from the node being copied
        // instead of being recomputed from the children.
        ProtoSparseListImplementation(ProtoContext *context, proto_ulong k, const ProtoObject *v,
                                      const ProtoSparseListImplementation *p, const ProtoSparseListImplementation *n,
                                      proto_ulong nodeSize, proto_ulong nodeHeight);

        bool implHas(ProtoContext *context, proto_ulong offset) const;

        const ProtoObject *implGetAt(ProtoContext *context, proto_ulong offset) const;

        const ProtoSparseListImplementation *
        implSetAt(ProtoContext *context, proto_ulong offset, const ProtoObject *newValue) const;

        const ProtoSparseListImplementation *implRemoveAt(ProtoContext *context, proto_ulong offset) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoSparseList *asSparseList(ProtoContext *context) const;

        const ProtoSparseListIteratorImplementation *implGetIterator(ProtoContext *context) const;
        const ProtoSparseListIteratorImplementation *implGetIteratorWithQueue(ProtoContext *context, const ProtoSparseListIteratorImplementation* queue) const;
        void processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    /*
     * ProtoSparseListSmallImplementation — single-cell inline storage for
     * sparse lists with up to MAX_INLINE = 3 (key, value) pairs.  Layout:
     *
     *   Cell base                   16 B  (vtable + next_and_flags)
     *   keys[3]   (unsigned long)   24 B
     *   values[3] (ProtoObject*)    24 B
     *                              -----
     *                               64 B  → fits one Cell exactly
     *
     * Empty-slot sentinel: values[i] == nullptr.  The keys[i] of an unused
     * slot is undefined (not read).  Used slots are dense from index 0
     * within constructor calls but may have holes after removeAt — getSize
     * counts non-null values.
     *
     * Aggregate operations (setAt) PROMOTE to the AVL form when the result
     * exceeds MAX_INLINE.  removeAt does NOT degrade an AVL back to Small
     * (intentional: keeps the path simple, AVL is acceptable for any size).
     *
     * Read operations (has, getAt, getSize) are O(MAX_INLINE) linear scans
     * — branchless and L1-resident — so they are faster than the AVL path
     * for small tables despite the O(N) form, because the AVL costs O(log N)
     * cache-missed pointer chases.
     *
     * Iteration: getIterator on a Small builds a temporary AVL form so the
     * existing ProtoSparseListIteratorImplementation works unchanged.  This
     * is acceptable because the closure-cell hot path that motivated this
     * class never iterates — it only sets the single __cv__ slot.
     */
    class ProtoSparseListSmallImplementation final : public Cell {
    public:
        using KeyType = proto_ulong;
        static constexpr unsigned MAX_INLINE = 3;

        proto_ulong      keys[MAX_INLINE];
        const ProtoObject* values[MAX_INLINE];   // nullptr = unused slot

        CellType getType() const override { return CellType::SparseListSmall; }

        // Empty Small (all values[i] == nullptr).
        explicit ProtoSparseListSmallImplementation(ProtoContext *context);

        // Populated Small.  n must be ≤ MAX_INLINE.  Caller-supplied keys/values
        // are copied verbatim; values[i] == nullptr marks empty slots.
        ProtoSparseListSmallImplementation(ProtoContext *context, unsigned n,
                                            const proto_ulong *keys,
                                            const ProtoObject *const *values);

        // O(N) linear scan.
        proto_ulong      implCount() const;            // count non-null values
        bool               implHas(ProtoContext *context, proto_ulong offset) const;
        const ProtoObject* implGetAt(ProtoContext *context, proto_ulong offset) const;

        // Internal helper used by trampolines: returns the i-th used (key,value)
        // pair in iteration order (key-asc), with `idx` ranging [0..implCount()).
        // Used by promotion and iterator-builder paths.
        bool implPairAt(unsigned i, proto_ulong *outKey, const ProtoObject **outValue) const;

        // Build an equivalent AVL ProtoSparseListImplementation.  Used on
        // overflow promotion and on iterator construction.  Single CS at
        // caller; this does the build only.
        const ProtoSparseListImplementation *promoteToAVL(ProtoContext *context) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;
        const ProtoSparseList *asSparseList(ProtoContext *context) const;
        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    class ProtoSparseListIteratorImplementation final : public Cell {
        friend class ProtoSparseListImplementation;

    private:
        const int state;
        const ProtoSparseListImplementation *current;
        const ProtoSparseListIteratorImplementation *queue;
    public:
        CellType getType() const override { return CellType::SparseListIterator; }

        ProtoSparseListIteratorImplementation(ProtoContext *context, int s, const ProtoSparseListImplementation *c,
                                              const ProtoSparseListIteratorImplementation *q);

        int implHasNext() const;

        proto_ulong implNextKey() const;

        const ProtoObject *implNextValue() const;

        const ProtoSparseListIteratorImplementation *implAdvance(ProtoContext *context) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        void
        processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    /*
     * ProtoMap cells.  Identical to the ProtoSparseList cells
     * except that the key is a `const ProtoObject*` which processReferences
     * reports to the collector when it carries a cell pointer.  Keys are
     * ordered and compared by their word (sparse_avl::keyWord).  nullptr is
     * not a valid key: the Small form marks empty slots with keys[i] ==
     * nullptr.  Both forms carry POINTER_TAG_MAP; the public
     * trampolines tell them apart with getType().
     */
    class ProtoMapImplementation final : public Cell {
    public:
        using KeyType = const ProtoObject*;

        const ProtoObject* const key;
        const ProtoObject* value;
        const ProtoMapImplementation* previous;
        const ProtoMapImplementation* next;
        proto_ulong size: 24;
        proto_ulong height: 8;
        proto_ulong isEmpty: 1;

        CellType getType() const override { return CellType::Map; }

        ProtoMapImplementation(ProtoContext* context, const ProtoObject* k, const ProtoObject* v,
                                            const ProtoMapImplementation* p,
                                            const ProtoMapImplementation* n, bool empty);

        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };

    class ProtoMapSmallImplementation final : public Cell {
    public:
        using KeyType = const ProtoObject*;
        static constexpr unsigned MAX_INLINE = 3;

        const ProtoObject* keys[MAX_INLINE];     // nullptr = unused slot
        const ProtoObject* values[MAX_INLINE];

        CellType getType() const override { return CellType::MapSmall; }

        explicit ProtoMapSmallImplementation(ProtoContext* context);
        // n <= MAX_INLINE, no nullptr key in the n-prefix, key-word ascending.
        ProtoMapSmallImplementation(ProtoContext* context, unsigned n,
                                                 const ProtoObject* const* keys,
                                                 const ProtoObject* const* values);

        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };

    class ProtoMapIteratorImplementation final : public Cell {
    public:
        const int state;
        const ProtoMapImplementation* current;
        const ProtoMapIteratorImplementation* queue;

        CellType getType() const override { return CellType::MapIterator; }

        ProtoMapIteratorImplementation(ProtoContext* context, int s,
                                                    const ProtoMapImplementation* c,
                                                    const ProtoMapIteratorImplementation* q);

        int implHasNext() const;
        const ProtoObject* implNextKey() const;
        const ProtoObject* implNextValue() const;
        const ProtoMapIteratorImplementation* implAdvance(ProtoContext* context) const;

        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
    };

    class ProtoSetIteratorImplementation : public Cell {
    public:
        // `iterator` is positioned on a bucket (see ProtoSetImplementation);
        // `index` is the position of the current element inside it.
        const ProtoSparseListIteratorImplementation* iterator;
        proto_ulong index;

        CellType getType() const override { return CellType::SetIterator; }

        ProtoSetIteratorImplementation(ProtoContext* context, const ProtoSparseListIteratorImplementation* it,
                                       proto_ulong index = 0);
        int implHasNext(ProtoContext* context) const;
        const ProtoObject* implNext(ProtoContext* context);
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        inline const ProtoSetIterator* asSetIterator(ProtoContext* context) const {
            ProtoObjectPointer p;
            p.setIteratorImplementation = this;
            p.op.pointer_tag = POINTER_TAG_SET_ITERATOR;
            return p.setIterator;
        }
    };

    class ProtoMultisetIteratorImplementation : public Cell {
    public:
        // `iterator` is positioned on a bucket (see ProtoMultisetImplementation);
        // `index` is the pair number of the current element inside it (the
        // element is at 2 * index, its count at 2 * index + 1).
        const ProtoSparseListIteratorImplementation* iterator;
        proto_ulong index;

        CellType getType() const override { return CellType::MultisetIterator; }

        ProtoMultisetIteratorImplementation(ProtoContext* context, const ProtoSparseListIteratorImplementation* it,
                                            proto_ulong index = 0);
        int implHasNext(ProtoContext* context) const;
        const ProtoObject* implNext(ProtoContext* context);
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        inline const ProtoMultisetIterator* asMultisetIterator(ProtoContext* context) const {
            ProtoObjectPointer p;
            p.multisetIteratorImplementation = this;
            p.op.pointer_tag = POINTER_TAG_MULTISET_ITERATOR;
            return p.multisetIterator;
        }
    };

    /**
     * Visits every entry of `list` in ascending key order, for protoCore's
     * own walks whose callback neither allocates nor parks (copying keyword
     * pairs out, counting keys).  Allocates nothing, takes no critical
     * section and pins nothing, so it costs no root-set entry: the caller
     * guarantees `list` stays reachable, which holds trivially when `fn`
     * cannot let a collection run.  Embedder-facing walks go through
     * ProtoSparseList::processElements, which pins its receiver.
     */
    void walkSparseListNoPark(const ProtoSparseList* list, void* self,
                              void (*fn)(void*, proto_ulong, const ProtoObject*));
    static_assert(sizeof(ProtoSparseListIteratorImplementation) <= 64, "ProtoSparseListIteratorImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoSparseListImplementation) <= 64, "ProtoSparseListImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoSparseListSmallImplementation) <= 64, "ProtoSparseListSmallImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMapImplementation) <= 64, "ProtoMapImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMapSmallImplementation) <= 64, "ProtoMapSmallImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMapIteratorImplementation) <= 64, "ProtoMapIteratorImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoSetIteratorImplementation) <= 64, "ProtoSetIteratorImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMultisetIteratorImplementation) <= 64, "ProtoMultisetIteratorImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoMultisetImplementation) <= 64, "ProtoMultisetImplementation exceeds 64 bytes!");

    // Definition of the tag-dispatched raw-lookup helper declared above.
    // Placed here so both impl classes are fully visible; fully inlinable
    // since this header is internal to protoCore.
    inline const ProtoObject* sparseListGetRaw(
        ProtoContext* context, const ProtoSparseList* sl, proto_ulong offset)
    {
        if (!sl) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = reinterpret_cast<const ProtoObject*>(sl);
        if (pa.op.pointer_tag == POINTER_TAG_SPARSE_LIST_SMALL) {
            return toImpl<const ProtoSparseListSmallImplementation>(sl)->implGetAt(context, offset);
        }
        return toImpl<const ProtoSparseListImplementation>(sl)->implGetAt(context, offset);
    }
}

#endif // PROTOCORE_KEYED_KEYEDINTERNAL_H

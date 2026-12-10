/*
 * list/ListInternal.h
 *
 * Ordered collections: tuples and the tuple interner, lists (small, tree and
 * RRB forms), linked lists and their iterators.
 */

#ifndef PROTOCORE_LIST_LISTINTERNAL_H
#define PROTOCORE_LIST_LISTINTERNAL_H

#include "../base/BaseInternal.h"

namespace proto {

    // ---- TupleInterner --------------------------------------------------------
    // Canonicalizes tuples: tuples built from the same element pointers are the
    // same object. Every tuple node goes through it — leaves and the internal
    // nodes of large tuples, whose slots hold already-canonical children — so
    // node equality is shallow: same size and identical slot pointers.
    //
    // 64 shards, each with its own hash index behind its own mutex. The mutex
    // is a leaf lock: no Cell is allocated while it is held.
    //
    // P3 (2026-09-24): tuple interning stays PER SPACE, deliberately.  Intern
    // globally what is keyed by CONTENT; keep per-space what is keyed by
    // ADDRESS.  A symbol's key is its bytes, which are space-independent, so a
    // global symbol table produces cross-space identity.  THIS table's key is
    // the SLOT POINTERS (hashSlots / find), and addresses are not
    // space-independent, so a global tuple table would produce no cross-space
    // identity for the ordinary case at all.
    //
    // The one case where it WOULD alias is the hazard, and it is new since P3:
    // symbols are now the same pointers in every space, so a tuple of symbols
    // built in two spaces has identical slots.  A global table would return one
    // node, whose cells live in whichever space created it first — one collector
    // tracing another's heap, and elements kept alive by a foreign collector,
    // for no benefit.  See docs/platform/GLOBAL-INTERNING-SPEC.md in protoScala,
    // section 2.4 and D5, for what going global would additionally require (an
    // owner per entry, owner-filtered marking, and a purgeSpace at teardown —
    // the last of which the module root table did turn out to need).
    //
    // test/GlobalInterningTests.cpp :: GlobalInterning.TupleInternerStaysPerSpace
    // fails if this table is made a singleton.
    //
    // Interned tuples are PERENNIAL, like symbols: entries are never removed.
    // Unlike a symbol, a tuple references heap objects, so the table is a GC
    // root. Entries live in append-only chunks that never move; GC Phase 2
    // records each shard's published entry count under STW and the concurrent
    // mark walks exactly those entries while mutators keep appending (an entry
    // is fully written before it is published). A tuple interned after that
    // snapshot is a young cell of the context that created it, protected by
    // that context until the next cycle's snapshot covers it.
    class TupleInterner {
    public:
        static constexpr int SHARD_COUNT = 64;
        static constexpr size_t CHUNK_SIZE = 256;

        struct Entry {
            uint64_t                        hash;
            const ProtoTupleImplementation* tuple;
            Entry*                          chain;   // hash-index chain, shard mutex
        };

        struct Chunk {
            Entry               entries[CHUNK_SIZE];
            std::atomic<Chunk*> next{nullptr};
        };

        struct Shard {
            std::mutex          mutex;
            Entry**             buckets = nullptr;   // shard mutex
            size_t              bucketCount = 0;     // shard mutex
            std::atomic<Chunk*> first{nullptr};
            Chunk*              last = nullptr;      // shard mutex
            std::atomic<size_t> published{0};
            size_t              gcCaptured = 0;      // GC thread only
        };

        Shard shards[SHARD_COUNT];

        TupleInterner() = default;
        ~TupleInterner();
        TupleInterner(const TupleInterner&) = delete;
        TupleInterner& operator=(const TupleInterner&) = delete;

        // The canonical tuple node for these TUPLE_SIZE slots and size; the
        // node is allocated only the first time it is seen.
        const ProtoTupleImplementation* intern(ProtoContext* context,
                                               const ProtoObject** slots,
                                               proto_ulong size);

        // GC Phase 2 (STW): record each shard's published entry count.
        void captureForGC();

        // GC mark: visit every tuple recorded by the last captureForGC().
        void forEachCaptured(void* user, void (*visit)(void* user, const Cell* tuple)) const;

        // Number of interned tuple nodes.
        size_t size() const;

    private:
        static uint64_t hashSlots(const ProtoObject** slots, proto_ulong size);
        static Entry* find(const Shard& shard, uint64_t hash,
                           const ProtoObject** slots, proto_ulong size);
        static void insertLocked(Shard& shard, uint64_t hash,
                                 const ProtoTupleImplementation* tuple);
    };

    class ProtoTupleImplementation : public Cell {
    public:
        const ProtoObject *slot[TUPLE_SIZE];
        proto_ulong actual_size : 63; // The actual number of elements this node (or its children) represents

        CellType getType() const override { return CellType::Tuple; }

        ProtoTupleImplementation(ProtoContext *context, const ProtoObject **slot_values,
                                 proto_ulong size);
        ~ProtoTupleImplementation() override = default;
        static const ProtoTupleImplementation *
        tupleFromVector(ProtoContext *context, const std::vector<const ProtoObject *>& source);
        static const ProtoTupleImplementation *
        tupleFromList(ProtoContext *context, const ProtoListImplementation *sourceList);
        /** Builds a non-interned concat tuple for rope: slot[0]=left, slot[1]=right, actual_size=totalSize. O(1). */
        static const ProtoTupleImplementation *
        tupleConcat(ProtoContext *context, const ProtoObject *left, const ProtoObject *right, proto_ulong totalSize);

        const ProtoObject *implAsObject(ProtoContext *context) const override;
        const ProtoTuple *asProtoTuple(ProtoContext *context) const;
        const ProtoObject* implGetAt(ProtoContext* context, int index) const;
        proto_ulong implGetSize(ProtoContext* context) const;
        const ProtoList* implAsList(ProtoContext* context) const;
        void finalize(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        proto_ulong getHash(ProtoContext* context) const override;
    };

    class ProtoListImplementation final : public Cell {
    public:
        const ProtoObject *value;
        const ProtoListImplementation *previousNode;
        const ProtoListImplementation *nextNode;
        const proto_ulong hash;
        const proto_ulong size;
        const unsigned char height;
        const bool isEmpty;

        CellType getType() const override { return CellType::List; }

        explicit ProtoListImplementation(ProtoContext *context,
                                         const ProtoObject *v = nullptr,
                                         bool empty = true,
                                         const ProtoListImplementation *prev = nullptr,
                                         const ProtoListImplementation *next = nullptr);

        const ProtoObject *implGetAt(ProtoContext *context, int index) const;

        bool implHas(ProtoContext *context, const ProtoObject *targetValue) const;

        const ProtoListImplementation *implSetAt(ProtoContext *context, int index, const ProtoObject *newValue) const;

        const ProtoListImplementation *
        implInsertAt(ProtoContext *context, int index, const ProtoObject *newValue) const;

        const ProtoListImplementation *implAppendLast(ProtoContext *context, const ProtoObject *newValue) const;

        const ProtoListImplementation *implRemoveAt(ProtoContext *context, int index) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoList *asProtoList(ProtoContext *context) const;

        const ProtoListIteratorImplementation *implGetIterator(ProtoContext *context) const;
        void processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    class ProtoListSmallImplementation final : public Cell {
    public:
        // Inline-storage list: holds up to MAX_INLINE elements in a single
        // 64-byte Cell. The dense slot array avoids per-element AVL
        // allocations (1 + N → 1 cells for N ≤ MAX_INLINE).
        // Output form selection (not promotion) is done at every mutator:
        // operations whose result fits stay in this form; operations whose
        // result exceeds MAX_INLINE produce an AVL ProtoListImplementation.
        // Iteration is handled by retyping ProtoListIteratorImplementation::base
        // to const Cell* and dispatching by tag in implNext / implAdvance.
        static constexpr unsigned MAX_INLINE = 5;

        proto_ulong size;                    // 0..MAX_INLINE
        const ProtoObject *slots[MAX_INLINE];  // dense; [0..size) valid

        CellType getType() const override { return CellType::ListSmall; }

        explicit ProtoListSmallImplementation(ProtoContext *context, unsigned n,
                                              const ProtoObject *const *items);

        const ProtoObject *implGetAt(ProtoContext *context, int index) const;
        bool implHas(ProtoContext *context, const ProtoObject *targetValue) const;
        const ProtoObject *implAsObject(ProtoContext *context) const override;
        const ProtoList *asProtoList(ProtoContext *context) const;
        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    // ---- The RRB form of a ProtoList (docs/LIST_RRB_DESIGN.md) ----------
    //
    // A relaxed radix balanced tree (Bagwell & Rompf 2011) with six slots per
    // node, so that every node fits the 48 useful bytes of a cell, and an open
    // tail of 1..6 elements.  A list built only by appends is a plain radix
    // trie (strict nodes only); concatenation, slicing, insertion and removal
    // anywhere leave relaxed nodes, which carry a table of cumulative sizes.
    // Every node is immutable once reachable.
    //
    // A child reference in an inner node (and the root's `tree`) is a tagged
    // address: bit 0 set means the child is relaxed and the address is its
    // ProtoListRrbSizes cell; bit 0 clear means a strict inner node or a leaf
    // (the height of the walk tells which).

    // A leaf: up to six elements, as stored (nullptr is a legal element).  Its
    // length is not stored: under a strict parent a leaf is full, under a
    // relaxed one the parent's size table gives it.
    class ProtoListRrbLeaf final : public Cell {
    public:
        static constexpr unsigned WIDTH = 6;
        const ProtoObject *slots[WIDTH];

        CellType getType() const override { return CellType::ListRrbLeaf; }
        // Copies items[0..n) and leaves the other slots nullptr.
        ProtoListRrbLeaf(ProtoContext *context, unsigned n, const ProtoObject *const *items);
        const ProtoObject *implAsObject(ProtoContext *context) const override;
        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    // An inner node's children (tagged references, see above); unused slots
    // are 0.  Alone it is a strict node: dense (every child full but the
    // last, every leaf below it full) and indexed by base-6 digits.  Pointed
    // to by a ProtoListRrbSizes it is the children of a relaxed node.
    class ProtoListRrbInner final : public Cell {
    public:
        static constexpr unsigned WIDTH = 6;
        uintptr_t slots[WIDTH];

        CellType getType() const override { return CellType::ListRrbInner; }
        ProtoListRrbInner(ProtoContext *context, unsigned n, const uintptr_t *refs);
        const ProtoObject *implAsObject(ProtoContext *context) const override;
        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    // A relaxed node: the cumulative sizes of its children, 48 bits each
    // (2.8e14 elements, beyond what any memory can hold at >= 10 bytes per
    // element), and the cell that holds the children.
    class ProtoListRrbSizes final : public Cell {
    public:
        unsigned char cum[36];
        unsigned char count;
        unsigned char pad[3];
        const ProtoListRrbInner *kids;

        CellType getType() const override { return CellType::ListRrbSizes; }
        ProtoListRrbSizes(ProtoContext *context, unsigned n, const proto_ulong *childSizes,
                          const ProtoListRrbInner *kids);
        // Entry k is bytes [6k, 6k + 6) of cum, little-endian.  On a
        // little-endian host one 8-byte load reads it: the two bytes past
        // the last entry are `count` and pad[0], inside this object.
        proto_ulong cumAt(unsigned k) const {
            if constexpr (std::endian::native == std::endian::little) {
                proto_ulong v;
                std::memcpy(&v, reinterpret_cast<const unsigned char *>(this)
                                    + (cum - reinterpret_cast<const unsigned char *>(this)) + 6 * k, 8);
                return v & 0xFFFFFFFFFFFFULL;
            } else {
                proto_ulong v = 0;
                for (unsigned b = 0; b < 6; ++b) v |= static_cast<proto_ulong>(cum[6 * k + b]) << (8 * b);
                return v;
            }
        }
        const ProtoObject *implAsObject(ProtoContext *context) const override;
        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    // The list handle of the RRB form (POINTER_TAG_LIST, shared with the AVL
    // form: the runtimes recognise lists by tag).  Layout contract with
    // ProtoListImplementation, checked by test/ListRrbTests.cpp:
    //   * `size` sits at the offset of ProtoListImplementation::size, so the
    //     size of any tag-2 list is read without telling the forms apart;
    //   * the bytes at the offsets of ProtoListImplementation::height and
    //     ::isEmpty are 0 here; a non-empty AVL node has height >= 1 and an
    //     empty one has isEmpty set, so those two bytes tell the forms apart
    //     without a virtual call (listIsRrb in core/list/ProtoList.cpp).
    class ProtoListRrbImplementation final : public Cell {
    public:
        const uintptr_t tree;                 // 0 while every element is in the tail
        const ProtoListRrbLeaf *tail;         // never nullptr (the list has > MAX_INLINE elements)
        const proto_ulong treeSize;
        const proto_ulong reserved;           // 0
        const proto_ulong size;               // = treeSize + tailLen
        const unsigned char avlHeight;        // always 0 (see above)
        const unsigned char avlIsEmpty;       // always 0 (see above)
        const unsigned char height;           // of the tree: 0 = a single leaf
        const unsigned char tailLen;          // 1..6

        CellType getType() const override { return CellType::ListRrb; }
        ProtoListRrbImplementation(ProtoContext *context, uintptr_t tree, unsigned height,
                                   proto_ulong treeSize, const ProtoListRrbLeaf *tail, unsigned tailLen);
        const ProtoObject *implAsObject(ProtoContext *context) const override;
        const ProtoList *asProtoList(ProtoContext *context) const;
        void processReferences(ProtoContext *context, void *self,
                               void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    class ProtoListIteratorImplementation final : public Cell {
    public:
        // base is stored as a tagged ProtoObject* so the iterator can carry
        // either an AVL ProtoListImplementation (POINTER_TAG_LIST) or a
        // ProtoListSmallImplementation (POINTER_TAG_LIST_SMALL); implNext /
        // implAdvance dispatch on the pointer tag, no virtual call.
        // For an RRB base (POINTER_TAG_LIST, CellType::ListRrb) the iterator
        // also carries the leaf (or tail) that holds currentIndex and the
        // index range [leafStart, leafEnd) it covers, so next() reads one
        // slot instead of walking the tree from its root.
        const ProtoObject *base;
        proto_ulong currentIndex;
        const ProtoListRrbLeaf *leaf;        // RRB base only; else nullptr
        proto_ulong leafStart;
        proto_ulong leafEnd;

        CellType getType() const override { return CellType::ListIterator; }

        ProtoListIteratorImplementation(ProtoContext *context, const ProtoObject *b, proto_ulong index,
                                        const ProtoListRrbLeaf *leaf = nullptr, proto_ulong leafStart = 0,
                                        proto_ulong leafEnd = 0);

        int implHasNext() const;

        const ProtoObject *implNext(ProtoContext *context) const;

        const ProtoListIteratorImplementation *implAdvance(ProtoContext *context) const;

        const ProtoObject *implAsObject(ProtoContext *context) const override;

        const ProtoListIterator *asProtoListIterator(ProtoContext *context) const;

        void
        processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const override;
    };

    class ProtoTupleIteratorImplementation : public Cell {
    public:
        const ProtoTupleImplementation* base;
        int currentIndex;

        CellType getType() const override { return CellType::TupleIterator; }

        ProtoTupleIteratorImplementation(ProtoContext* context, const ProtoTupleImplementation* t, int i);
        ~ProtoTupleIteratorImplementation() override = default;
        int implHasNext(ProtoContext* context) const;
        const ProtoObject* implNext(ProtoContext* context);
        const ProtoTupleIteratorImplementation* implAdvance(ProtoContext* context) const;
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        const ProtoTupleIterator* asProtoTupleIterator(ProtoContext* context) const;
        void finalize(ProtoContext* context) const;
        void processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const override;
        proto_ulong getHash(ProtoContext* context) const;
    };

    /**
     * A cell of a ProtoLinkedList (3.3.0; docs/specs/2026-10-25-linked-list-design.md).
     *
     * A list handle is the word of its head cell with POINTER_TAG_LINKED_LIST.
     * `counts` packs the elements of this cell (bits 0-2, 0..4) and of the
     * whole list from this cell on (bits 3-63), so every cell is the head of
     * its own suffix.  Canonical form: every cell is full except the head,
     * which holds ((n - 1) mod 4) + 1 elements.  The empty list is one
     * perennial cell per process with counts == 0, allocated outside the
     * collector.
     */
    class ProtoLinkedListNode final : public Cell {
    public:
        static constexpr unsigned SLOTS = 4;
        static constexpr unsigned NODE_COUNT_BITS = 3;
        static constexpr proto_ulong NODE_COUNT_MASK = (PROTO_UL(1) << NODE_COUNT_BITS) - 1;

        const proto_ulong counts;
        const ProtoLinkedListNode* const next;   // nullptr in the last cell
        const ProtoObject* slot[SLOTS];          // slot[0 .. nodeCount()) valid

        CellType getType() const override { return CellType::LinkedList; }

        // `n` <= SLOTS values, none nullptr, followed by the list `rest`
        // (nullptr or a non-empty cell).
        ProtoLinkedListNode(ProtoContext* context, unsigned n,
                            const ProtoObject* const* values,
                            const ProtoLinkedListNode* rest);

        unsigned nodeCount() const { return static_cast<unsigned>(counts & NODE_COUNT_MASK); }
        proto_ulong totalCount() const { return counts >> NODE_COUNT_BITS; }

        const ProtoLinkedList* asLinkedList() const;
        const ProtoObject* implAsObject(ProtoContext* context) const override;
        void processReferences(ProtoContext* context, void* self,
                               void (*method)(ProtoContext*, void*, const Cell*)) const override;
        proto_ulong getHash(ProtoContext* context) const override;
    };
    static_assert(sizeof(ProtoListImplementation) <= 64, "ProtoListImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoListSmallImplementation) <= 64, "ProtoListSmallImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoListRrbImplementation) <= 64, "ProtoListRrbImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoListRrbLeaf) == 64, "ProtoListRrbLeaf must fill exactly one 64-byte cell");
    static_assert(sizeof(ProtoListRrbInner) == 64, "ProtoListRrbInner must fill exactly one 64-byte cell");
    static_assert(sizeof(ProtoListRrbSizes) == 64, "ProtoListRrbSizes must fill exactly one 64-byte cell");
    static_assert(sizeof(ProtoListIteratorImplementation) <= 64, "ProtoListIteratorImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoLinkedListNode) == 64, "ProtoLinkedListNode must fill exactly one 64-byte cell");
    static_assert(sizeof(ProtoTupleIteratorImplementation) <= 64, "ProtoTupleIteratorImplementation exceeds 64 bytes!");
    static_assert(sizeof(ProtoTupleImplementation) <= 64, "ProtoTupleImplementation exceeds 64 bytes!");
}

#endif // PROTOCORE_LIST_LISTINTERNAL_H

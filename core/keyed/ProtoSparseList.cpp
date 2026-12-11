/*
 * ProtoSparseList.cpp
 *
 *  Created on: 2017-05-01
 *      Author: gamarino
 */

#include "../base/BaseInternal.h"
#include "../keyed/KeyedInternal.h"
#include "../space/SpaceInternal.h"
#include "SparseListAlgorithms.h"
#include <algorithm> // For std::max

namespace proto
{
    //=========================================================================
    // ProtoSparseListIteratorImplementation
    //=========================================================================
    ProtoSparseListIteratorImplementation::ProtoSparseListIteratorImplementation(ProtoContext* context, int s, const ProtoSparseListImplementation* c, const ProtoSparseListIteratorImplementation* q)
        : Cell(context), state(s), current(c), queue(q) {}

    int ProtoSparseListIteratorImplementation::implHasNext() const {
        return state == ITERATOR_NEXT_THIS && current && !current->isEmpty;
    }

    proto_ulong ProtoSparseListIteratorImplementation::implNextKey() const {
        return (state == ITERATOR_NEXT_THIS && current) ? current->key : 0;
    }

    const ProtoObject* ProtoSparseListIteratorImplementation::implNextValue() const {
        return (state == ITERATOR_NEXT_THIS && current) ? current->value : nullptr;
    }

    const ProtoSparseListIteratorImplementation* ProtoSparseListIteratorImplementation::implAdvance(ProtoContext* context) const {
        if (state == ITERATOR_NEXT_THIS) {
            // After yielding 'current', we should descend into 'current->next' (if any)
            // and then continue with the 'queue'.
            if (current && current->next && !current->next->isEmpty) {
                return current->next->implGetIteratorWithQueue(context, queue);
            }
            return queue;
        }
        return nullptr;
    }

    const ProtoObject* ProtoSparseListIteratorImplementation::implAsObject(ProtoContext* context) const {
        ProtoObjectPointer p;
        p.voidPointer = const_cast<ProtoSparseListIteratorImplementation*>(this);
        p.op.pointer_tag = POINTER_TAG_SPARSE_LIST_ITERATOR;
        return p.oid;
    }

    void ProtoSparseListIteratorImplementation::processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const {
        if (current) {
            method(context, self, current);
        }
        if (queue) {
            method(context, self, queue);
        }
    }

    //=========================================================================
    // ProtoSparseListImplementation
    //=========================================================================
    ProtoSparseListImplementation::ProtoSparseListImplementation(ProtoContext* context, proto_ulong k, const ProtoObject* v, const ProtoSparseListImplementation* p, const ProtoSparseListImplementation* n, bool empty)
        : Cell(context), key(k), value(v), previous(p), next(n),
          // P8 — `hash` was only used to propagate up the tree during
          // construction; it is never read externally and never queried
          // for SparseList equality.  Computing it required a virtual
          // `v->getHash(context)` per node (which inside ProtoObject::getHash
          // triggers the isString chain probe — 3.78 % of bench CPU
          // before this change).  Set to 0; the field is retained for
          // ABI / cell-layout stability but no longer drives a virtual.
          hash(0),
          size(empty ? 0 : (v != nullptr) + sparse_avl::nodeSize(p) + sparse_avl::nodeSize(n)),
          height(empty ? 0 : 1 + std::max(sparse_avl::nodeHeight(p), sparse_avl::nodeHeight(n))),
          isEmpty(empty) {}

    ProtoSparseListImplementation::ProtoSparseListImplementation(ProtoContext* context, proto_ulong k, const ProtoObject* v, const ProtoSparseListImplementation* p, const ProtoSparseListImplementation* n, proto_ulong nodeSize, proto_ulong nodeHeight)
        : Cell(context), key(k), value(v), previous(p), next(n), hash(0),
          size(nodeSize), height(nodeHeight), isEmpty(false) {}

    bool ProtoSparseListImplementation::implHas(ProtoContext* context, proto_ulong offset) const {
        return implGetAt(context, offset) != nullptr;
    }

    const ProtoObject* ProtoSparseListImplementation::implGetAt(ProtoContext*, proto_ulong offset) const {
        return sparse_avl::getAt(this, offset);
    }

    const ProtoSparseListImplementation* ProtoSparseListImplementation::implSetAt(ProtoContext* context, proto_ulong offset, const ProtoObject* newValue) const {
        // A new value for a key already present leaves the tree's shape as it
        // is: copy the root-to-key path only, without recomputing sizes and
        // heights from the siblings and without rebalancing.  Inserts and
        // removals take the general path.
        if (newValue != nullptr) {
            bool absent = false;
            const ProtoSparseListImplementation* replaced =
                sparse_avl::replaceValue(context, this, offset, newValue, absent);
            if (!absent) return replaced;
        }
        return sparse_avl::setAt(context, this, offset, newValue);
    }

    // Kept as an out-of-line function: it has external linkage today and
    // removing the symbol is not part of this change.
    const ProtoSparseListImplementation* findMin(const ProtoSparseListImplementation* node) {
        return sparse_avl::findMin(node);
    }

    const ProtoSparseListImplementation* ProtoSparseListImplementation::implRemoveAt(ProtoContext* context, proto_ulong offset) const {
        return sparse_avl::removeAt(context, this, offset);
    }


    const ProtoSparseListIteratorImplementation* ProtoSparseListImplementation::implGetIterator(ProtoContext* context) const {
        return implGetIteratorWithQueue(context, nullptr);
    }

    const ProtoSparseListIteratorImplementation* ProtoSparseListImplementation::implGetIteratorWithQueue(ProtoContext* context, const ProtoSparseListIteratorImplementation* queue) const {
        return sparse_avl::iteratorWithQueue(context, this, queue);
    }

    void ProtoSparseListImplementation::processReferences(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const Cell*)) const {
        if (const Cell* c = ProtoObject::asCellPointer(value)) method(context, self, c);
        if (previous) {
            method(context, self, previous);
        }
        if (next) {
            method(context, self, next);
        }
    }

    const ProtoObject* ProtoSparseListImplementation::implAsObject(ProtoContext* context) const {
        ProtoObjectPointer p{};
        p.voidPointer = const_cast<ProtoSparseListImplementation*>(this);
        p.op.pointer_tag = POINTER_TAG_SPARSE_LIST;
        return p.oid;
    }

    const ProtoSparseList* ProtoSparseListImplementation::asSparseList(ProtoContext* context) const {
        return reinterpret_cast<const ProtoSparseList*>(implAsObject(context));
    }

    //=========================================================================
    // ProtoSparseListSmallImplementation
    //=========================================================================
    //
    // Single-cell inline sparse list with up to MAX_INLINE = 3 (key, value)
    // pairs.  Used by ProtoContext::newSparseList() so every fresh sparse
    // list starts as a Small; setAt promotes to the AVL form when the
    // result would exceed MAX_INLINE.  removeAt does NOT degrade an AVL
    // back to Small — keeping AVL is fine, the asymmetry simplifies the
    // hot path.
    //
    // **Empty-slot sentinel: keys[i] == 0.**  Reading a slot is a single
    // compare on the key array.  Storing key 0 is therefore not
    // representable in this form: setAt(offset=0, ...) promotes the entire
    // list to the AVL form, which has no such reservation.  The AVL form
    // can store key 0 transparently; only the inline form bans it.
    //
    // values[i] is also kept nullptr in unused slots so that
    // processReferences can skip them safely without re-reading the key.
    //
    // Slots are NOT kept dense after removeAt — implCount() does a
    // 3-element linear scan over keys to ignore cleared slots.  All public
    // reads / writes preserve key-ascending order among used slots so
    // iterator output matches the AVL form bit-for-bit.

    ProtoSparseListSmallImplementation::ProtoSparseListSmallImplementation(ProtoContext* context)
        : Cell(context)
    {
        for (unsigned i = 0; i < MAX_INLINE; ++i) {
            keys[i] = 0;            // 0 = empty-slot sentinel
            values[i] = nullptr;
        }
    }

    ProtoSparseListSmallImplementation::ProtoSparseListSmallImplementation(
        ProtoContext* context, unsigned n,
        const proto_ulong* ks, const ProtoObject* const* vs
    ) : Cell(context)
    {
        // Caller guarantees n ≤ MAX_INLINE, no zero key in the n-prefix
        // (zero-key entries must go via the AVL form), and key-asc ordering
        // of the n-prefix.  Unused slots are zeroed.
        for (unsigned i = 0; i < MAX_INLINE; ++i) {
            if (i < n) {
                keys[i] = ks[i];
                values[i] = vs[i];
            } else {
                keys[i] = 0;
                values[i] = nullptr;
            }
        }
    }

    proto_ulong ProtoSparseListSmallImplementation::implCount() const {
        return sparse_avl::smallCount(this);
    }

    bool ProtoSparseListSmallImplementation::implHas(ProtoContext*, proto_ulong offset) const {
        return sparse_avl::smallHas(this, offset);
    }

    const ProtoObject* ProtoSparseListSmallImplementation::implGetAt(ProtoContext*, proto_ulong offset) const {
        return sparse_avl::smallGetAt(this, offset);
    }

    bool ProtoSparseListSmallImplementation::implPairAt(unsigned i, proto_ulong* outKey, const ProtoObject** outValue) const {
        return sparse_avl::smallPairAt(this, i, outKey, outValue);
    }

    const ProtoSparseListImplementation*
    ProtoSparseListSmallImplementation::promoteToAVL(ProtoContext* context) const {
        return sparse_avl::smallPromote<ProtoSparseListSmallImplementation, ProtoSparseListImplementation>(context, this);
    }

    const ProtoObject* ProtoSparseListSmallImplementation::implAsObject(ProtoContext*) const {
        ProtoObjectPointer p{};
        p.sparseListSmallImplementation = this;
        p.op.pointer_tag = POINTER_TAG_SPARSE_LIST_SMALL;
        return p.oid;
    }

    const ProtoSparseList* ProtoSparseListSmallImplementation::asSparseList(ProtoContext* context) const {
        return reinterpret_cast<const ProtoSparseList*>(implAsObject(context));
    }

    void ProtoSparseListSmallImplementation::processReferences(
        ProtoContext* context, void* self,
        void (*method)(ProtoContext*, void*, const Cell*)) const
    {
        for (unsigned i = 0; i < MAX_INLINE; ++i) {
            // keys[i] == 0 marks an empty slot; values[i] is also nullptr
            // there per the construction contract.  Skip empties.
            if (keys[i] == 0) continue;
            if (const Cell* c = ProtoObject::asCellPointer(values[i])) {
                method(context, self, c);
            }
        }
    }

    //=========================================================================
    // Tag-dispatch helpers (file-local) for the public trampolines
    //=========================================================================
    namespace {
        inline bool isSparseListSmall(const ProtoSparseList* sl) {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(sl);
            return pa.op.pointer_tag == POINTER_TAG_SPARSE_LIST_SMALL;
        }

        // setAt on a Small.  Returns a fresh Small (size <= MAX_INLINE) or
        // promotes to the AVL form when the resulting size would exceed
        // MAX_INLINE or offset == 0 (the Small's empty-slot sentinel).
        // Caller wraps in CriticalSection.
        const ProtoSparseList* setAtSmall(
            ProtoContext* context,
            const ProtoSparseListSmallImplementation* small,
            proto_ulong offset,
            const ProtoObject* value)
        {
            return reinterpret_cast<const ProtoSparseList*>(
                sparse_avl::smallSetAt<ProtoSparseListSmallImplementation, ProtoSparseListImplementation>(
                    context, small, offset, value));
        }

        // removeAt on a Small.  Stays Small (size only shrinks).  Caller
        // wraps in CriticalSection.
        const ProtoSparseList* removeAtSmall(
            ProtoContext* context,
            const ProtoSparseListSmallImplementation* small,
            proto_ulong offset)
        {
            return setAtSmall(context, small, offset, nullptr);
        }

        // Return the size (used-slot count) regardless of form.
        inline proto_ulong sparseListSize(const ProtoSparseList* sl) {
            if (!sl) return 0;
            if (isSparseListSmall(sl)) {
                return toImpl<const ProtoSparseListSmallImplementation>(sl)->implCount();
            }
            return toImpl<const ProtoSparseListImplementation>(sl)->size;
        }
    } // anonymous namespace

    // ProtoSparseList / ProtoSparseListIterator external API trampolines
    bool ProtoSparseList::has(ProtoContext* context, proto_ulong offset) const {
        if (isSparseListSmall(this)) {
            return toImpl<const ProtoSparseListSmallImplementation>(this)->implHas(context, offset);
        }
        return toImpl<const ProtoSparseListImplementation>(this)->implHas(context, offset);
    }
    const ProtoObject* ProtoSparseList::getAt(ProtoContext* context, proto_ulong offset) const {
        const ProtoObject* result;
        if (isSparseListSmall(this)) {
            result = toImpl<const ProtoSparseListSmallImplementation>(this)->implGetAt(context, offset);
        } else {
            result = toImpl<const ProtoSparseListImplementation>(this)->implGetAt(context, offset);
        }
        return result ? result : PROTO_NONE;
    }
    const ProtoSparseList* ProtoSparseList::setAt(ProtoContext* context, proto_ulong offset, const ProtoObject* value) const {
        // GC critical section: setAtSmall / implSetAt may build several
        // new cells; the result is reachable only via this C++ frame's
        // return value until the caller publishes it.  Same discipline as
        // ProtoList::setAt and ProtoObject::setAttribute.
        ProtoContext::CriticalSection cs(context);
        if (isSparseListSmall(this)) {
            return setAtSmall(context, toImpl<const ProtoSparseListSmallImplementation>(this), offset, value);
        }
        return toImpl<const ProtoSparseListImplementation>(this)->implSetAt(context, offset, value)->asSparseList(context);
    }
    const ProtoSparseList* sparseListRemoveSorted(
        ProtoContext* context, const ProtoSparseList* sl, const proto_ulong* keys, std::size_t count) {
        if (!sl || count == 0) return sl;
        ProtoContext::CriticalSection cs(context);
        if (isSparseListSmall(sl)) {
            // At most MAX_INLINE entries: one removeAt per key is already cheap.
            for (std::size_t i = 0; i < count; ++i) sl = sl->removeAt(context, keys[i]);
            return sl;
        }
        const auto* root = toImpl<const ProtoSparseListImplementation>(sl);
        const ProtoSparseListImplementation* out = sparse_avl::removeSorted(context, root, keys, keys + count);
        if (out == root) return sl;
        if (!out) out = sparse_avl::makeEmpty<ProtoSparseListImplementation>(context);
        return out->asSparseList(context);
    }

    const ProtoSparseList* ProtoSparseList::removeAt(ProtoContext* context, proto_ulong offset) const {
        ProtoContext::CriticalSection cs(context);
        if (isSparseListSmall(this)) {
            return removeAtSmall(context, toImpl<const ProtoSparseListSmallImplementation>(this), offset);
        }
        return toImpl<const ProtoSparseListImplementation>(this)->implRemoveAt(context, offset)->asSparseList(context);
    }
    // --- ProtoKeywordArguments ---
    // A key is the interned name's pointer (ProtoKeywordArgument).

    const ProtoSparseList* ProtoKeywordArguments::asSparseList(ProtoContext* context) const {
        if (dict_) return dict_;
        const ProtoSparseList* result = context->newSparseList();
        for (unsigned i = 0; i < count_; ++i)
            result = result->setAt(context, reinterpret_cast<proto_ulong>(pairs_[i].name), pairs_[i].value);
        return result;
    }

    namespace {
        struct PairFill {
            ProtoKeywordArgument* pairs;
            unsigned at;
            static void add(void* self, proto_ulong key, const ProtoObject* value) {
                auto* f = static_cast<PairFill*>(self);
                f->pairs[f->at++] = {reinterpret_cast<const ProtoString*>(key), value};
            }
        };
    }

    ProtoSparseListKeywordArguments::ProtoSparseListKeywordArguments(ProtoContext* context,
                                                                     const ProtoSparseList* dict)
        : ProtoKeywordArguments(nullptr, 0, dict) {
        const unsigned n = dict ? static_cast<unsigned>(dict->getSize(context)) : 0;
        ProtoKeywordArgument* slots = inline_;
        if (n > kInline) {
            heap_.resize(n);
            slots = heap_.data();
        }
        PairFill fill{slots, 0};
        if (n) walkSparseListNoPark(dict, &fill, &PairFill::add);
        pairs_ = slots;
        count_ = fill.at;
    }

    proto_ulong ProtoSparseList::getSize(ProtoContext* context) const {
        return sparseListSize(this);
    }
    const ProtoObject* ProtoSparseList::asObject(ProtoContext* context) const {
        if (isSparseListSmall(this)) {
            return toImpl<const ProtoSparseListSmallImplementation>(this)->implAsObject(context);
        }
        return toImpl<const ProtoSparseListImplementation>(this)->implAsObject(context);
    }
    const ProtoSparseListIterator* ProtoSparseList::getIterator(ProtoContext* context) const {
        // For Small we promote to AVL once and reuse the existing iterator.
        // This matches the closure-cell hot path: writes dominate; reads /
        // iterations on the Small form are rare and short.
        ProtoContext::CriticalSection cs(context);
        const ProtoSparseListIteratorImplementation* impl;
        if (isSparseListSmall(this)) {
            const auto* avl = toImpl<const ProtoSparseListSmallImplementation>(this)->promoteToAVL(context);
            impl = avl->implGetIterator(context);
        } else {
            impl = toImpl<const ProtoSparseListImplementation>(this)->implGetIterator(context);
        }
        return impl ? reinterpret_cast<const ProtoSparseListIterator*>(impl->implAsObject(context)) : nullptr;
    }

    namespace {
        // Visits every entry of `list` in ascending key order: the inline
        // pairs of the small form, or an in-order walk of the AVL form.
        // Allocates nothing, takes no critical section and never parks; what
        // `fn` does in between is the caller's business.
        template<class Fn>
        void walkEntries(const ProtoSparseList* list, Fn&& fn) {
            if (isSparseListSmall(list)) {
                // Copy the used slots out and sort them once (implPairAt
                // would rebuild and re-sort them for every index).
                using Small = ProtoSparseListSmallImplementation;
                const auto* small = toImpl<const Small>(list);
                Small::KeyType ks[Small::MAX_INLINE];
                const ProtoObject* vs[Small::MAX_INLINE];
                unsigned n = 0;
                for (unsigned j = 0; j < Small::MAX_INLINE; ++j) {
                    if (sparse_avl::keyWord(small->keys[j]) != 0) {
                        ks[n] = small->keys[j];
                        vs[n] = small->values[j];
                        ++n;
                    }
                }
                sparse_avl::sortPairs<Small>(ks, vs, n);
                for (unsigned i = 0; i < n; ++i) fn(ks[i], vs[i]);
                return;
            }
            sparse_avl::inorder(toImpl<const ProtoSparseListImplementation>(list), fn);
        }

        inline bool hasNoEntries(const ProtoSparseList* list) {
            if (isSparseListSmall(list))
                return toImpl<const ProtoSparseListSmallImplementation>(list)->implCount() == 0;
            return toImpl<const ProtoSparseListImplementation>(list)->isEmpty;
        }
    }

    void walkSparseListNoPark(const ProtoSparseList* list, void* self,
                              void (*fn)(void*, proto_ulong, const ProtoObject*)) {
        if (!list || !fn) return;
        walkEntries(list, [&](proto_ulong k, const ProtoObject* v) { fn(self, k, v); });
    }

    // The walk holds no GC critical section across `method`: the callback may
    // allocate, call safepoint(), park for a collection, wait on another
    // ProtoThread and run arbitrary embedder code.  Up to 3.3.1 the AVL form
    // was walked with an iterator chain of Cells allocated on `context` and
    // held only in a C++ local, which is why it ran the whole walk -- every
    // callback included -- inside a critical section: no stop-the-world could
    // begin until the walk ended, and a callback that waited for a collection
    // (or for a thread that needed one) waited forever.
    //
    // The receiver is pinned for the duration of the walk.  The critical
    // section used to keep it alive implicitly -- no collection could run --
    // and embedders rely on that: the tree getOwnAttributes() answers for a
    // MUTABLE object hangs off that object's current state, which a write
    // from another thread can supersede, after which only the caller's C++
    // local reaches it.  The pin keeps that guarantee without the critical
    // section, for both forms.
    void ProtoSparseList::processElements(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, proto_ulong, const ProtoObject*)) const {
        if (!this || !method || hasNoEntries(this)) return;
        WalkPin pin(context, asObject(context));
        walkEntries(this, [&](proto_ulong k, const ProtoObject* v) { method(context, self, k, v); });
    }

    void ProtoSparseList::processValues(ProtoContext* context, void* self, void (*method)(ProtoContext*, void*, const ProtoObject*)) const {
        if (!this || !method || hasNoEntries(this)) return;
        WalkPin pin(context, asObject(context));
        walkEntries(this, [&](proto_ulong, const ProtoObject* v) { method(context, self, v); });
    }

    int ProtoSparseListIterator::hasNext(ProtoContext* context) const { if (!this) return 0; return toImpl<const ProtoSparseListIteratorImplementation>(this)->implHasNext(); }
    proto_ulong ProtoSparseListIterator::nextKey(ProtoContext* context) const { if (!this) return 0; return toImpl<const ProtoSparseListIteratorImplementation>(this)->implNextKey(); }
    const ProtoObject* ProtoSparseListIterator::nextValue(ProtoContext* context) const { if (!this) return nullptr; return toImpl<const ProtoSparseListIteratorImplementation>(this)->implNextValue(); }
    const ProtoSparseListIterator* ProtoSparseListIterator::advance(ProtoContext* context) {
        if (!this) return nullptr;
        const auto* nextImpl = toImpl<const ProtoSparseListIteratorImplementation>(this)->implAdvance(context);
        return nextImpl ? reinterpret_cast<const ProtoSparseListIterator*>(nextImpl->implAsObject(context)) : nullptr;
    }
    const ProtoObject* ProtoSparseListIterator::asObject(ProtoContext* context) const { if (!this) return nullptr; return toImpl<const ProtoSparseListIteratorImplementation>(this)->implAsObject(context); }
}

/*
 * ObjectInheritance.cpp
 *
 *  Inheritance in the object model: prototypes, cloning and children,
 *  isInstanceOf and the parent-chain API (addParent, setParents, ...).
 *  Split from ProtoObject.cpp (protoCore 4, phase 1).
 */

#include "../base/BaseInternal.h"
#include "../object/ObjectInternal.h"
#include "../numeric/NumericInternal.h"
#include "../external/ExternalInternal.h"
#include "../string/StringInternal.h"
#include "../list/ListInternal.h"
#include "../keyed/KeyedInternal.h"
#include "../space/SpaceInternal.h"
#include "../keyed/SparseListAlgorithms.h"
#include "../gc/Sweep.h"
#include "ObjectMutableState.h"
#include <algorithm>
#include <cmath>
#include <compare>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace proto
{

    namespace {
        /**
         * Fixed-capacity inline buffer with heap fallback: the common case
         * (a parent list of a few dozen to a couple hundred entries) never
         * touches the heap; an arbitrarily large one grows into it (like
         * `std::vector`, but `std::vector` always heap-allocates once it
         * holds anything, even one element — the whole point here is to
         * avoid that for the overwhelmingly common, small case). `T` must
         * be trivially copyable; only ever instantiated with
         * `const ProtoObject*`.
         */
        template <typename T, size_t InlineCapacity>
        class SmallVector {
        public:
            SmallVector() : data_(inline_), capacity_(InlineCapacity) {}
            ~SmallVector() { if (data_ != inline_) delete[] data_; }
            SmallVector(const SmallVector&) = delete;
            SmallVector& operator=(const SmallVector&) = delete;

            void reserve(size_t n) { if (n > capacity_) growTo(n); }
            void push_back(T v) {
                if (size_ == capacity_) growTo(capacity_ * 2);
                data_[size_++] = v;
            }
            size_t size() const { return size_; }
            T& operator[](size_t i) { return data_[i]; }
            const T& operator[](size_t i) const { return data_[i]; }

        private:
            void growTo(size_t newCapacity) {
                if (newCapacity < capacity_ * 2) newCapacity = capacity_ * 2;
                T* newData = new T[newCapacity];
                for (size_t i = 0; i < size_; ++i) newData[i] = data_[i];
                if (data_ != inline_) delete[] data_;
                data_ = newData;
                capacity_ = newCapacity;
            }

            T inline_[InlineCapacity];
            T* data_;
            size_t capacity_;
            size_t size_ = 0;
        };

        /**
         * Small open-addressing pointer set with the same inline-capacity-
         * then-heap-fallback shape as SmallVector above, used to make
         * setParents's flattening dedup O(1) amortised per lookup instead
         * of an O(current-size) linear scan of the accumulator per
         * candidate — the linear scan made a single setParents call
         * O(total-ancestor-count^2) (3ms for a 4,000-parent list; see the
         * CHANGELOG for the re-measured numbers after this fix). Linear
         * probing, power-of-two sizing, grows (rehashes into a larger
         * `new[]`-allocated table) once the load factor would exceed 1/2.
         */
        class ObjectPointerSet {
        public:
            ObjectPointerSet() : table_(inlineTable_), capacity_(kInlineCapacity) {
                for (size_t i = 0; i < capacity_; ++i) table_[i] = nullptr;
            }
            ~ObjectPointerSet() { if (table_ != inlineTable_) delete[] table_; }
            ObjectPointerSet(const ObjectPointerSet&) = delete;
            ObjectPointerSet& operator=(const ObjectPointerSet&) = delete;

            // Inserts `key`. Returns true iff it was NOT already present
            // (i.e. it was newly inserted).
            bool insert(const ProtoObject* key) {
                if ((count_ + 1) * 2 > capacity_) grow();
                size_t idx = slotFor(key, table_, capacity_);
                if (table_[idx] == key) return false;
                table_[idx] = key;
                ++count_;
                return true;
            }

        private:
            static size_t hashOf(const ProtoObject* key) {
                // ProtoObjectCell pointers are 64-byte aligned; shift away
                // the always-zero low bits to spread the hash.
                return static_cast<size_t>(reinterpret_cast<uintptr_t>(key) >> 6);
            }
            static size_t slotFor(const ProtoObject* key, const ProtoObject* const* table, size_t capacity) {
                size_t idx = hashOf(key) & (capacity - 1);
                while (table[idx] != nullptr && table[idx] != key) {
                    idx = (idx + 1) & (capacity - 1);
                }
                return idx;
            }
            void grow() {
                size_t newCapacity = capacity_ * 2;
                auto* newTable = new const ProtoObject*[newCapacity];
                for (size_t i = 0; i < newCapacity; ++i) newTable[i] = nullptr;
                for (size_t i = 0; i < capacity_; ++i) {
                    if (table_[i] != nullptr) {
                        newTable[slotFor(table_[i], newTable, newCapacity)] = table_[i];
                    }
                }
                if (table_ != inlineTable_) delete[] table_;
                table_ = newTable;
                capacity_ = newCapacity;
            }

            static constexpr size_t kInlineCapacity = 512; // power of two
            const ProtoObject* inlineTable_[kInlineCapacity];
            const ProtoObject** table_;
            size_t capacity_;
            size_t count_ = 0;
        };

        // Inline capacity shared by the flattening accumulator and its
        // dedup set: sized to comfortably cover BOTH step 1 (the listed
        // parents) and step 2 (their ancestors) for realistic hierarchies
        // without touching the heap; SmallVector/ObjectPointerSet grow
        // into the heap automatically for anything larger.
        //
        // Stack cost of flattenParentsOrder's two locals at this
        // capacity: FlatParentList's inline_ is 256 * 8 bytes = 2 KiB;
        // ObjectPointerSet's inlineTable_ is 512 * 8 bytes = 4 KiB (sized
        // 2x for a <=50% load factor) — ~6 KiB total per call. Not
        // recursive, so this is a one-time cost per `setParents` call,
        // not a per-level one; still worth keeping in mind if this
        // constant is ever raised.
        constexpr size_t SET_PARENTS_INLINE_CAPACITY = 256;
        using FlatParentList = SmallVector<const ProtoObject*, SET_PARENTS_INLINE_CAPACITY>;

        /**
         * @brief Computes setParents's flattened, de-duplicated ancestor
         * ORDER — no Cell allocation at all, so this is safe (and, for
         * performance, deliberately called) OUTSIDE any GC critical
         * section and OUTSIDE a mutable receiver's CAS retry loop: it
         * depends only on `newParents` and each listed parent's own
         * already-published chain, never on the receiver's own current
         * state, so recomputing it on every CAS retry bought nothing but
         * cost.
         *
         * Fills `outFlat`, in order: (1) the entries of `newParents`, in
         * the given order, de-duplicated; (2) every ancestor of each of
         * those listed parents — walking each parent's own chain in that
         * parent's own order, in the SAME order the parents were listed —
         * that is not already present. A list that already contains every
         * ancestor of every listed parent (e.g. a full linearization) is
         * unaffected by step 2 and installs exactly as given, in the exact
         * same order: a no-op relative to step 1 alone.
         *
         * `skipIdentity`, when non-null, is OMITTED wherever it would
         * otherwise be added — as a listed parent, or as an ancestor of
         * one — instead of being inserted: a mutable receiver can never
         * become its own ancestor this way. This is a silent no-op for
         * that ONE entry, not an error: it matches `addParent`, which
         * already tolerates `obj->addParent(ctx, obj)` as a no-op (via
         * `hasParent`'s `target == this` short-circuit — see
         * `ProtoObject::addParent`), and it means the exception this used
         * to throw here can no longer reach an embedder through
         * `setParents` at all. See `ProtoObject::setParents`'s doc
         * comment for why the comparison is only meaningful for a mutable
         * receiver, and CHANGELOG.md for why a THROWING version of this
         * check was replaced (it only ever caught a DIRECT reference back
         * to the receiver — one hop through a listed parent's own chain —
         * never a longer cycle built up over several `setParents` calls
         * on different mutable objects; skipping is exactly as complete a
         * guard as throwing was, without an exception embedders must
         * catch). `skipIdentity` MUST be the receiver's STABLE PUBLIC
         * HANDLE (the `this` a caller holds), never a resolved mutable
         * snapshot pointer: a mutable object's snapshot pointer changes on
         * every mutation, so comparing against one would never match a
         * reference back to the SAME logical object (whose identity, from
         * every OTHER object's point of view, is the handle, not whatever
         * snapshot happened to be current when it was last read).
         */
        void flattenParentsOrder(ProtoContext* context, const ProtoList* newParents,
                                  const ProtoObject* skipIdentity, FlatParentList& outFlat)
        {
            if (!newParents) return;
            proto_ulong n = newParents->getSize(context);
            outFlat.reserve(n);
            ObjectPointerSet seen;

            // Step 1: listed parents, given order, de-duplicated.
            for (proto_ulong i = 0; i < n; ++i) {
                const ProtoObject* p = newParents->getAt(context, static_cast<int>(i));
                if (!p) continue;
                if (skipIdentity && p == skipIdentity) continue; // no-op: never its own parent
                if (seen.insert(p)) outFlat.push_back(p);
            }

            // Step 2: each listed parent's own ancestors, in the parent's
            // own chain order, appended once each, in listed-parent order.
            // Index over the step-1 count specifically (not outFlat.size(),
            // which grows during this loop) so parents are processed in
            // their original listed order even as their ancestors are
            // appended after them.
            //
            // Non-object policy (consistent with step 1, which accepts
            // any entry regardless of tag — addParent/setParents both
            // accept a non-object "parent", e.g. a heap ProtoString, and
            // getAttribute/hasAttribute/getAttributes already answer for
            // one through its own prototype): a listed parent that is not
            // a real object cell simply has no OWN chain to walk here, so
            // it contributes nothing beyond its own step-1 entry — it is
            // NOT removed from `outFlat`, only skipped as a source of
            // further ancestors, exactly as it has no attributes chain of
            // its own to search either.
            const size_t listedCount = outFlat.size();
            for (size_t idx = 0; idx < listedCount; ++idx) {
                const ProtoObject* p = outFlat[idx];
                if (!proto::isObjectFast(p)) continue; // no chain to walk

                const ProtoObjectCell* pOc = resolveOwnCell(context, p);
                const ParentLinkImplementation* link = pOc->parent;
                while (link && ((uintptr_t)link & 0x3F) == 0) {
                    auto pl = toImpl<const ParentLinkImplementation>(link);
                    if (pl->getType() != CellType::ParentLink) break;

                    const ProtoObject* anc = pl->getObject(context);
                    if (anc && !(skipIdentity && anc == skipIdentity) && seen.insert(anc)) {
                        outFlat.push_back(anc);
                    }

                    link = pl->getParent(context);
                }
            }
        }

        /**
         * @brief Builds the ParentLinkImplementation chain from an
         * already-flattened, ordered list (flattenParentsOrder above).
         * Allocates one Cell per entry — the caller MUST hold a GC
         * critical section for the duration: the intermediate links are
         * not reachable from any root until the final head this returns
         * is itself linked into a ProtoObjectCell.
         *
         * Called ONCE per `setParents` call (not once per CAS retry on a
         * mutable receiver, unlike the flattening step's old, folded-
         * together implementation): the chain is the same regardless of
         * how many times the CAS is retried, so the retry loop just
         * re-wraps this SAME precomputed chain in a fresh ProtoObjectCell
         * each attempt (see ProtoObject::setParents).
         */
        const ParentLinkImplementation* buildParentChainFromFlat(ProtoContext* context, const FlatParentList& flat)
        {
            // Tail-first: flat's LAST entry becomes the chain tail, flat's
            // FIRST entry the chain head, matching getParents()'s
            // head-first emit order.
            const ParentLinkImplementation* newChain = nullptr;
            for (size_t i = flat.size(); i > 0; --i) {
                newChain = new(context) ParentLinkImplementation(context, newChain, flat[i - 1]);
            }
            return newChain;
        }
    }

    //=========================================================================
    // ProtoObject external API (trampolines to ProtoObjectCell and other impl types)
    //=========================================================================
    const ProtoObject* ProtoObject::getPrototype(ProtoContext* context) const
    {
        ProtoObjectPointer pa{};
        pa.oid = this;

        switch (pa.op.pointer_tag)
        {
        case POINTER_TAG_OBJECT: {
            auto* oc = toImpl<const ProtoObjectCell>(this);
            if (oc->parent && ((uintptr_t)oc->parent & 0x3F) == 0) {
                 auto* pl = toImpl<const ParentLinkImplementation>(oc->parent);
                 if (pl->getType() == CellType::ParentLink) return pl->getObject(context);
            }
            // The objectPrototype is the root of the chain: returning it
            // here would loop back into itself.  All other parentless
            // cells fall through to objectPrototype as the conventional
            // root.
            if (this == context->space->objectPrototype) return nullptr;
            return context->space->objectPrototype;
        }
        case POINTER_TAG_EMBEDDED_VALUE:
            switch (pa.op.embedded_type)
            {
            case EMBEDDED_TYPE_SMALLINT: return context->space->smallIntegerPrototype;
            case EMBEDDED_TYPE_BOOLEAN: return context->space->booleanPrototype;
            case EMBEDDED_TYPE_UNICODE_CHAR: return context->space->unicodeCharPrototype;
            case EMBEDDED_TYPE_INLINE_STRING: return context->space->stringPrototype;
            case EMBEDDED_TYPE_NONE: return context->space->nonePrototype;
            default: return context->space->objectPrototype; // Fallback for unknown embedded types
            }
        case POINTER_TAG_LIST: return context->space->listPrototype;
        case POINTER_TAG_LIST_SMALL: return context->space->listPrototype;
        case POINTER_TAG_LIST_ITERATOR: return context->space->listIteratorPrototype;
        case POINTER_TAG_SPARSE_LIST: return context->space->sparseListPrototype;
        case POINTER_TAG_SPARSE_LIST_SMALL: return context->space->sparseListPrototype;
        case POINTER_TAG_SPARSE_LIST_ITERATOR: return context->space->sparseListIteratorPrototype;
        case POINTER_TAG_MAP: return context->space->mapPrototype;
        case POINTER_TAG_MPSC_QUEUE: return context->space->mpscQueuePrototype;
        case POINTER_TAG_LINKED_LIST: return context->space->getLinkedListPrototype();
        case POINTER_TAG_TUPLE: return context->space->tuplePrototype;
        case POINTER_TAG_TUPLE_ITERATOR: return context->space->tupleIteratorPrototype;
        case POINTER_TAG_STRING: return context->space->stringPrototype;
        case POINTER_TAG_SYMBOL: return context->space->stringPrototype;
        case POINTER_TAG_STRING_ITERATOR: return context->space->stringIteratorPrototype;
        case POINTER_TAG_SET: return context->space->setPrototype;
        case POINTER_TAG_SET_ITERATOR: return context->space->setIteratorPrototype;
        case POINTER_TAG_MULTISET: return context->space->multisetPrototype;
        case POINTER_TAG_MULTISET_ITERATOR: return context->space->multisetIteratorPrototype;
        case POINTER_TAG_BYTE_BUFFER: return context->space->bufferPrototype;
        case POINTER_TAG_EXTERNAL_POINTER: return context->space->pointerPrototype;
        case POINTER_TAG_EXTERNAL_BUFFER: return context->space->pointerPrototype;
        case POINTER_TAG_METHOD: return context->space->methodPrototype;
        case POINTER_TAG_THREAD: return context->space->threadPrototype;
        case POINTER_TAG_LARGE_INTEGER: return context->space->largeIntegerPrototype;
        case POINTER_TAG_DOUBLE: return context->space->doublePrototype;
        case POINTER_TAG_RANGE_ITERATOR: return context->space->rangeIteratorPrototype;
        default: return context->space->objectPrototype; // Default for unknown tags
        }
    }

    const ProtoObject* ProtoObject::newClone(ProtoContext* context, bool isMutable) const
    {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) return PROTO_NONE;

        ProtoContext::CriticalSection cs(context);
        const ProtoObjectCell* oc = resolveOwnCell(context, this);

        if (isMutable) {
            proto_ulong ref = generate_mutable_ref(context);
            const ProtoObjectCell* init = nullptr;
            if (oc->shape != nullptr) {
                init = new(context) ProtoObjectCell(
                    context, oc->parent, oc->shape,
                    oc->rawSlots[0], oc->rawSlots[1], oc->rawSlots[2], oc->rawSlots[3]);
            }
            return (new(context) ProtoMutableObjectCell(context, oc->parent, ref, init))->asObject(context);
        }

        return (new(context) ProtoObjectCell(
            context, oc->parent, oc->shape,
            oc->rawSlots[0], oc->rawSlots[1], oc->rawSlots[2], oc->rawSlots[3]))->asObject(context);
    }

    const ProtoObject* ProtoObject::clone(ProtoContext* context, bool isMutable) const
    {
        return newClone(context, isMutable);
    }

    const ProtoObject* ProtoObject::newChild(ProtoContext* context, bool isMutable) const
    {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) {
             const ProtoObject* prototype = getPrototype(context);
             return prototype ? prototype->newChild(context, isMutable) : PROTO_NONE;
        }
        proto_ulong ref = isMutable ? generate_mutable_ref(context) : 0;

        ProtoContext::CriticalSection cs(context);
        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        const auto* link = new(context) ParentLinkImplementation(context, oc->parent, this);
        if (isMutable) {
            return (new(context) ProtoMutableObjectCell(context, link, ref, nullptr))->asObject(context);
        }
        return (new(context) ProtoObjectCell(context, link, nullptr))->asObject(context);
    }

    // newChild(false) with a ProtoLazyObjectCell in place of the object cell
    // (core/object/ProtoLazyObject.cpp holds the slot's operations).
    const ProtoObject* ProtoObject::newLazyChild(ProtoContext* context, const ProtoObject* producer) const
    {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) {
            const ProtoObject* prototype = getPrototype(context);
            return prototype ? prototype->newLazyChild(context, producer) : PROTO_NONE;
        }
        ProtoContext::CriticalSection cs(context);
        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        auto* newObject = new(context) ProtoLazyObjectCell(
            context, new(context) ParentLinkImplementation(context, oc->parent, this),
            producer);
        return newObject->asObject(context);
    }

    namespace {
        /**
         * @brief Is `ancestor` a direct entry of the chain starting at `link`?
         *
         * A pure linear scan, no allocation, no recursion, no length limit —
         * exactly the chain-navigation loop `ProtoObject::getAttribute`
         * uses. `ProtoObject::newChild`, `ProtoObjectCell::addParent` (via
         * the public `ProtoObject::addParent` trampoline) AND the
         * `flattenParentsOrder`/`buildParentChainFromFlat` pair `setParents`
         * uses all guarantee that an object's own chain already contains
         * every one of its ancestors as a direct entry, so this single-level
         * scan is complete and exact for any object — there is no
         * construction path that leaves an ancestor reachable only through
         * a visited parent's own separate chain. (Function names, not line
         * numbers: this file changes shape often enough that line citations
         * go stale quickly — grep for the name instead.)
         */
        bool chainHasAncestor(ProtoContext* context, const ParentLinkImplementation* link,
                               const ProtoObject* ancestor)
        {
            while (link && ((uintptr_t)link & 0x3F) == 0) {
                auto pl = toImpl<const ParentLinkImplementation>(link);
                if (pl->getType() != CellType::ParentLink) break;
                if (pl->getObject(context) == ancestor) return true;
                link = pl->getParent(context);
            }
            return false;
        }
    }

    const ProtoObject* ProtoObject::isInstanceOf(ProtoContext* context, const ProtoObject* prototype) const
    {
        if (!this || !prototype || !context) return PROTO_NONE;

        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag == POINTER_TAG_OBJECT) {
            // Object receiver: search this object's OWN chain directly,
            // mutable-resolved — rather than through getPrototype(), which
            // does not resolve a mutable receiver's current snapshot.
            const ProtoObjectCell* oc = resolveOwnCell(context, this);
            if (chainHasAncestor(context, oc->parent, prototype)) return PROTO_TRUE;

            // Universal-root fallback: an object with NO parent chain of
            // its own conventionally descends from objectPrototype — the
            // same fallback getPrototype() applies for a parentless object
            // cell (core/object/ProtoObject.cpp getPrototype, POINTER_TAG_OBJECT
            // case). This only applies here, at the top level, matching
            // getPrototype()'s own scope: an object WITH an explicit chain
            // is not implicitly rooted at objectPrototype unless its own
            // construction put it there (e.g. via addParent).
            if (!hasValidParentLink(oc) && this != context->space->objectPrototype
                    && prototype == context->space->objectPrototype) {
                return PROTO_TRUE;
            }
            return PROTO_NONE;
        }

        // Non-object receiver (SmallInteger, string, list, ...): answered
        // through its prototype, same as today.
        const ProtoObject* start = this->getPrototype(context);
        if (!start) return PROTO_NONE;
        if (start == prototype) return PROTO_TRUE;
        if (!proto::isObjectFast(start)) return PROTO_NONE;
        const ProtoObjectCell* startOc = resolveOwnCell(context, start);
        return chainHasAncestor(context, startOc->parent, prototype) ? PROTO_TRUE : PROTO_NONE;
    }

    const ProtoObject* ProtoObject::getFirstParent(ProtoContext* context) const {
        if (!proto::isObjectFast(this)) return PROTO_NONE;
        const ProtoObjectCell* oc = resolveOwnCell(context, this);

        if (oc->parent && ((uintptr_t)oc->parent & 0x3F) == 0) {
            auto pl = toImpl<const ParentLinkImplementation>(oc->parent);
            if (pl->getType() == CellType::ParentLink) return pl->getObject(context);
        }
        return PROTO_NONE;
    }

    const ProtoList* ProtoObject::getParents(ProtoContext* context) const {
        if (!proto::isObjectFast(this)) return context->newList();

        ProtoContext::CriticalSection cs(context);
        const ProtoObjectCell* oc = resolveOwnCell(context, this);

        const ProtoList* parents = context->newList();
        const ParentLinkImplementation* p = oc->parent;
        while (p && ((uintptr_t)p & 0x3F) == 0) {
            auto pl = toImpl<const ParentLinkImplementation>(p);
            if (pl->getType() != CellType::ParentLink) break;
            
            parents = parents->appendLast(context, pl->getObject(context));
            p = pl->getParent(context);
        }
        return parents;
    }

    int ProtoObject::hasParent(ProtoContext* context, const ProtoObject* target) const {
        if (!this || !target || !context) return 0;
        if (target == this) return 1;

        if (!proto::isObjectFast(this)) return 0;

        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        const ParentLinkImplementation* link = oc->parent;
        while (link && ((uintptr_t)link & 0x3F) == 0) {
            auto pl = toImpl<const ParentLinkImplementation>(link);
            if (pl->getType() != CellType::ParentLink) break;
            if (pl->getObject(context) == target) return 1;
            link = pl->getParent(context);
        }
        return 0;
    }

    const ProtoObject* ProtoObject::addParentInternal(ProtoContext* context, const ProtoObject* newParent) const {
        if (!isCell(context)) return this;

        const auto* oc = toImpl<const ProtoObjectCell>(this);

        if (oc->isMutableCell()) {
             const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
             const proto_ulong ref = moc->mutable_ref;
             int shard = ref % context->space->MUTABLE_ROOT_SHARDS;
             ProtoContext::CriticalSection cs(context);
             int casIteration = 0;
             while (true) {
                 ++casIteration;

                 ProtoSparseList* oldRoot = nullptr;
                 const ProtoObject* storedState = nullptr;
                 resolveMutableState(context, ref, &oldRoot, &storedState);

                 const ProtoObjectCell* currentOc = nullptr;
                 if (storedState != nullptr) {
                     currentOc = toImpl<const ProtoObjectCell>(storedState);
                 } else if (moc->initialState != nullptr) {
                     currentOc = moc->initialState;
                 } else {
                     currentOc = moc;
                 }

                 auto* newState = currentOc->addParent(context, newParent)->asObject(context);

                 const ProtoSparseList* oldRootSL =
                     (oldRoot == nullptr) ? context->newSparseList() : oldRoot;
                 ProtoSparseList* newRoot = const_cast<ProtoSparseList*>(
                     oldRootSL->setAt(context, ref, newState));
                 ProtoSparseList* expected = oldRoot;
                 if (globalMutableShards[shard].root.compare_exchange_weak(expected, newRoot)) {
                     refreshMutableCache(context, ref, newRoot, newState);
                     break;
                 }
                 if ((casIteration & 31) == 0) {
                     std::this_thread::yield();
                 }
             }

             return this;
        }

        ProtoContext::CriticalSection cs(context);
        return oc->addParent(context, newParent)->asObject(context);
    }

    const ProtoObject* ProtoObject::addParent(ProtoContext* context, const ProtoObject* newParent) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT || !isCellPointerFast(newParent)) return this;

        ProtoContext::CriticalSection cs(context);

        const ProtoObject* result = this;
        const ProtoList* mroOfNew = newParent->getParents(context);

        if (mroOfNew) {
            for (int i = static_cast<int>(mroOfNew->getSize(context)) - 1; i >= 0; --i) {
                const ProtoObject* ancestor = mroOfNew->getAt(context, i);
                if (ancestor != newParent && !result->hasParent(context, ancestor)) {
                    result = result->addParentInternal(context, ancestor);
                }
            }
        }

        if (!result->hasParent(context, newParent)) {
            result = result->addParentInternal(context, newParent);
        }

        return result;
    }

    const ProtoObject* ProtoObject::setParents(ProtoContext* context, const ProtoList* newParents) const {
        if (!this || !context) return this;
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) return this;

        const auto* oc = toImpl<const ProtoObjectCell>(this);
        const bool isMut = oc->isMutableCell();

        FlatParentList flat;
        flattenParentsOrder(context, newParents, isMut ? this : nullptr, flat);

        ProtoContext::CriticalSection cs(context);
        const ParentLinkImplementation* newChain = buildParentChainFromFlat(context, flat);

        if (isMut) {
            const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
            const proto_ulong ref = moc->mutable_ref;
            int shard = ref % context->space->MUTABLE_ROOT_SHARDS;
            int casIteration = 0;
            while (true) {
                ++casIteration;

                ProtoSparseList* oldRoot = nullptr;
                const ProtoObject* storedState = nullptr;
                resolveMutableState(context, ref, &oldRoot, &storedState);

                const ProtoObjectCell* currentOc = nullptr;
                if (storedState != nullptr) {
                    currentOc = toImpl<const ProtoObjectCell>(storedState);
                } else if (moc->initialState != nullptr) {
                    currentOc = moc->initialState;
                } else {
                    currentOc = moc;
                }

                auto* newState = (new(context) ProtoObjectCell(
                    context, newChain, currentOc->shape,
                    currentOc->rawSlots[0], currentOc->rawSlots[1],
                    currentOc->rawSlots[2], currentOc->rawSlots[3]))->asObject(context);

                const ProtoSparseList* oldRootSL =
                    (oldRoot == nullptr) ? context->newSparseList() : oldRoot;
                ProtoSparseList* newRoot = const_cast<ProtoSparseList*>(
                    oldRootSL->setAt(context, ref, newState));
                ProtoSparseList* expected = oldRoot;
                if (globalMutableShards[shard].root.compare_exchange_weak(expected, newRoot)) {
                    refreshMutableCache(context, ref, newRoot, newState);
                    break;
                }
                if ((casIteration & 31) == 0) {
                    std::this_thread::yield();
                }
            }

            return this;
        }

        return (new(context) ProtoObjectCell(
            context, newChain, oc->shape,
            oc->rawSlots[0], oc->rawSlots[1], oc->rawSlots[2], oc->rawSlots[3]))->asObject(context);
    }

} // namespace proto

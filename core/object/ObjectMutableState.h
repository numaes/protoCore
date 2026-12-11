/*
 * ObjectMutableState.h
 *
 *  Inline helpers that resolve a mutable object's current state through the
 *  per-thread mutable-value cache, shared by ObjectAttributes.cpp and
 *  ObjectInheritance.cpp.  They were local to ProtoObject.cpp; they stay in an
 *  anonymous namespace so that each translation unit keeps its own
 *  internal-linkage copy, exactly as before the split, and remain inlinable
 *  on the attribute and parent write paths.  Private to core/object/.
 */

#ifndef PROTOCORE_OBJECT_OBJECTMUTABLESTATE_H
#define PROTOCORE_OBJECT_OBJECTMUTABLESTATE_H

#include "ObjectInternal.h"
#include "../keyed/KeyedInternal.h"
#include "../space/SpaceInternal.h"

namespace proto {
    namespace {
        /**
         * Per-thread cache lookup for a mutable object's current snapshot AND the
         * shard root that produced it.  Returns both because writers (setAttribute,
         * addParentInternal) need the shard root pointer as the CAS `expected`
         * value, while readers only consume the snapshot.
         *
         * Validation: the cached entry is live iff `mutable_ref` matches AND the cached
         * `shard_root` pointer equals the current `mutableRoot[shard].root`. Any successful
         * CAS by any thread (including this one) replaces the shard root pointer, which
         * naturally invalidates stale entries on the next lookup.
         *
         * On miss, performs the authoritative load + AVL `implGetAt` and refreshes the
         * cache. `*outShardRoot` is filled with the LIVE shard root pointer regardless
         * of cache hit/miss. `*outCurrent` is the snapshot for `mutable_ref` in that
         * shard (nullptr when the object has not yet been mutated since allocation).
         */
        inline void resolveMutableState(ProtoContext* context,
                                          proto_ulong mutable_ref,
                                          ProtoSparseList** outShardRoot,
                                          const ProtoObject** outCurrent) {
            // Hot path: pull the cache pointer directly from the
            // context's stashed slot.  Avoids the
            // `toImpl(context->thread) → threadImpl->extension →
            // mutableValueCache` chain (1 toImpl + 2 loads + 2
            // null-checks) that the previous code paid on EVERY
            // mutable read.  The slot is populated at context
            // construction and refreshed by ProtoThreadImplementation
            // when the extension is first wired up; nullptr in early
            // bootstrap / off-thread paths, falls into the slow path.
            MutableValueCacheEntry* cache =
                context ? context->mutableValueCache_ : nullptr;
            int shard = mutable_ref % ProtoSpace::MUTABLE_ROOT_SHARDS;
            proto_ulong idx = mutable_ref % MUTABLE_VALUE_CACHE_DEPTH;

            // Validate cache entry by re-loading the live shard root.
            if (cache && cache[idx].mutable_ref == mutable_ref) {
                ProtoSparseList* live =
                    globalMutableShards[shard].root.load(std::memory_order_acquire);
                if (live == cache[idx].shard_root) {
                    if (outShardRoot) *outShardRoot = live;
                    if (outCurrent)   *outCurrent   = cache[idx].current_value;
                    return;
                }
            }

            // Authoritative resolve: live load + tag-dispatched raw read.
            // Nullptr-for-absent matters here so an entry whose value
            // happens to be PROTO_NONE (rare but legal) is not confused
            // with "no such mutable state".
            ProtoSparseList* live =
                globalMutableShards[shard].root.load(std::memory_order_acquire);
            const ProtoObject* snap = sparseListGetRaw(context, live, mutable_ref);

            // Cache the result, INCLUDING the negative case (snap == nullptr).
            // Negative caching is critical: a mutable object that has not yet been
            // mutated (e.g. a fresh function created with mutable=true that no decorator
            // touched) would otherwise pay a fresh load + AVL implGetAt on every
            // attribute read forever. With negative caching, the second and later reads
            // hit the cache and return nullptr immediately; the caller falls back to
            // the original `this` pointer at zero extra cost.
            if (cache) {
                cache[idx] = {mutable_ref, live, snap};
            }
            if (outShardRoot) *outShardRoot = live;
            if (outCurrent)   *outCurrent   = snap;
        }

        /** Read-only convenience wrapper: returns just the current snapshot. */
        inline const ProtoObject* resolveMutableSnapshot(ProtoContext* context,
                                                         proto_ulong mutable_ref) {
            const ProtoObject* snap = nullptr;
            resolveMutableState(context, mutable_ref, nullptr, &snap);
            return snap;
        }

        /**
         * Refresh the per-thread mutable-value cache after a successful CAS on the
         * shard root. Called on the writing thread; subsequent reads on this thread
         * will hit the cache with the freshly published `(new_root, new_value)` pair.
         */
        inline void refreshMutableCache(ProtoContext* context,
                                        proto_ulong mutable_ref,
                                        ProtoSparseList* new_root,
                                        const ProtoObject* new_value) {
            // Same stashed-pointer fast-path as resolveMutableState:
            // skip the toImpl + extension chain, go straight to
            // context->mutableValueCache_.
            if (!context || !context->mutableValueCache_) return;
            proto_ulong idx = mutable_ref % MUTABLE_VALUE_CACHE_DEPTH;
            context->mutableValueCache_[idx] = {mutable_ref, new_root, new_value};
        }

        /**
         * Resolves `node` (assumed to be a real ProtoObjectCell — callers
         * check `isObjectFast` first) to the ProtoObjectCell whose `parent`
         * field reflects its CURRENT state: for a mutable object this is
         * the live mutable snapshot, exactly as getAttribute / getParents /
         * getFirstParent resolve it. Unlike `getPrototype`, which reads the
         * handle cell's own (possibly stale, pre-first-mutation) `parent`
         * field directly, this always answers for the object's current
         * version — required for `newChild` (a mutable prototype's child
         * must capture the class's CURRENT ancestors, not its birth state)
         * and for `isInstanceOf`/`hasParent` (to see parents added via
         * `addParent`/`setParents` on a mutable receiver).
         */
        inline const ProtoObjectCell* resolveOwnCell(ProtoContext* context, const ProtoObject* node) {
            auto* oc = toImpl<const ProtoObjectCell>(node);
            if (oc->isMutableCell()) {
                const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
                const ProtoObject* storedState = resolveMutableSnapshot(context, moc->mutable_ref);
                if (storedState != nullptr && storedState != node) {
                    ProtoObjectPointer psa{};
                    psa.oid = storedState;
                    if (psa.op.pointer_tag == POINTER_TAG_OBJECT) {
                        return toImpl<const ProtoObjectCell>(storedState);
                    }
                }
                if (moc->initialState != nullptr) {
                    return moc->initialState;
                }
            }
            return oc;
        }

        /**
         * Is `oc->parent` a genuine, well-formed ParentLink cell (as opposed
         * to absent, misaligned, or — impossible in practice, but checked
         * anyway — some other cell type)? The same alignment-plus-getType()
         * probe the chain-navigation loops use (chainHasAncestor above,
         * getAttribute's walk) rather than a bare truthy check on the raw
         * pointer.
         */
        inline bool hasValidParentLink(const ProtoObjectCell* oc) {
            if (!oc->parent || ((uintptr_t)oc->parent & 0x3F) != 0) return false;
            return toImpl<const ParentLinkImplementation>(oc->parent)->getType() == CellType::ParentLink;
        }
    }
}

#endif // PROTOCORE_OBJECT_OBJECTMUTABLESTATE_H

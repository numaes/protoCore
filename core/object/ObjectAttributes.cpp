/*
 * ObjectAttributes.cpp
 *
 *  Attribute storage of the object model: shapes and the shape transition
 *  table, attribute leaf and branch cells, object cells, the per-thread
 *  attribute cache and the ProtoObject attribute API (get, set, remove,
 *  has, enumerate).  Split from ProtoObject.cpp (protoCore 4, phase 1).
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

#if defined(__GNUC__) || defined(__clang__)
#define PROTO_LIKELY(x) __builtin_expect(!!(x), 1)
#define PROTO_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define PROTO_LIKELY(x) (x)
#define PROTO_UNLIKELY(x) (x)
#endif

#ifdef PROTO_CACHE_STATS
#include <atomic>
#include <cstdio>
#include <cstdlib>
namespace proto {
    std::atomic<proto_ulong> protoCacheStats_hits{0};
    std::atomic<proto_ulong> protoCacheStats_collisions{0};
    std::atomic<proto_ulong> protoCacheStats_coldMisses{0};

    // Per-call view of getAttribute (the counters above are per chain step).
    // Depth buckets: found at step 0, 1, 2, 3-4, 5+, and not found.
    std::atomic<proto_ulong> protoCacheStats_calls{0};
    std::atomic<proto_ulong> protoCacheStats_steps{0};
    std::atomic<proto_ulong> protoCacheStats_mutableSteps{0};
    std::atomic<proto_ulong> protoCacheStats_callsNoAvl{0};
    std::atomic<proto_ulong> protoCacheStats_depth[6]{};
    std::atomic<proto_ulong> protoCacheStats_directHits{0};
    std::atomic<proto_ulong> protoCacheStats_directMisses{0};
    // Collisions where the evicted entry had the same name: a different
    // object (or a newer snapshot of the same mutable) reading the same
    // attribute, as opposed to two unrelated keys sharing a slot.
    std::atomic<proto_ulong> protoCacheStats_collisionsSameName{0};

    static void protoCacheStatsRecordCall(proto_ulong steps, proto_ulong avlSteps,
                                          proto_ulong mutableSteps, bool found) {
        protoCacheStats_calls.fetch_add(1, std::memory_order_relaxed);
        protoCacheStats_steps.fetch_add(steps, std::memory_order_relaxed);
        protoCacheStats_mutableSteps.fetch_add(mutableSteps, std::memory_order_relaxed);
        if (avlSteps == 0) protoCacheStats_callsNoAvl.fetch_add(1, std::memory_order_relaxed);
        const proto_ulong d = steps ? steps - 1 : 0;
        const int bucket = !found ? 5 : d <= 2 ? static_cast<int>(d) : d <= 4 ? 3 : 4;
        protoCacheStats_depth[bucket].fetch_add(1, std::memory_order_relaxed);
    }

    namespace {
        struct ProtoCacheStatsDumper {
            ~ProtoCacheStatsDumper() {
                proto_ulong h = protoCacheStats_hits.load();
                proto_ulong c = protoCacheStats_collisions.load();
                proto_ulong m = protoCacheStats_coldMisses.load();
                proto_ulong total = h + c + m;
                std::fprintf(stderr,
                    "[proto-cache-stats] lookups=%" PROTO_FMT_U " hits=%" PROTO_FMT_U " collisions=%" PROTO_FMT_U " coldMisses=%" PROTO_FMT_U " hitRate=%.2f%% collisionRate=%.2f%%\n",
                    total, h, c, m,
                    total ? (100.0 * h / total) : 0.0,
                    total ? (100.0 * c / total) : 0.0);
                std::fprintf(stderr,
                    "[proto-cache-stats] collisionsSameName=%" PROTO_FMT_U " (%.2f%% of collisions)\n",
                    protoCacheStats_collisionsSameName.load(),
                    c ? 100.0 * protoCacheStats_collisionsSameName.load() / c : 0.0);
                proto_ulong calls = protoCacheStats_calls.load();
                proto_ulong steps = protoCacheStats_steps.load();
                proto_ulong noAvl = protoCacheStats_callsNoAvl.load();
                auto pct = [calls](proto_ulong v) { return calls ? 100.0 * v / calls : 0.0; };
                std::fprintf(stderr,
                    "[proto-cache-stats] getAttribute calls=%" PROTO_FMT_U " stepsPerCall=%.2f mutableStepRate=%.2f%% callsWithoutAvl=%.2f%%"
                    " foundAt0=%.2f%% at1=%.2f%% at2=%.2f%% at3-4=%.2f%% at5+=%.2f%% notFound=%.2f%%\n",
                    calls, calls ? static_cast<double>(steps) / calls : 0.0,
                    steps ? 100.0 * protoCacheStats_mutableSteps.load() / steps : 0.0,
                    pct(noAvl),
                    pct(protoCacheStats_depth[0].load()), pct(protoCacheStats_depth[1].load()),
                    pct(protoCacheStats_depth[2].load()), pct(protoCacheStats_depth[3].load()),
                    pct(protoCacheStats_depth[4].load()), pct(protoCacheStats_depth[5].load()));
                proto_ulong dh = protoCacheStats_directHits.load();
                proto_ulong dm = protoCacheStats_directMisses.load();
                std::fprintf(stderr,
                    "[proto-cache-stats] getOwnAttributeDirect calls=%" PROTO_FMT_U " hitRate=%.2f%%\n",
                    dh + dm, (dh + dm) ? 100.0 * dh / (dh + dm) : 0.0);
            }
        };
        static ProtoCacheStatsDumper s_dumper;
    }
}
#endif
namespace proto
{
    namespace {

        inline AttributeCacheEntry* getShapeCache(ProtoContext* context) {
            if (!context) return nullptr;
            if (AttributeCacheEntry* c = shapeCacheOf(context->mutableValueCache_)) return c;
            if (context->thread) {
                auto* threadImpl = toImpl<ProtoThreadImplementation>(context->thread);
                if (threadImpl->extension) return threadImpl->extension->attributeCache;
            }
            return nullptr;
        }

        inline proto_ulong shapeCacheSlot(const ProtoShape* shape, const ProtoString* name) {
            const uint64_t h = (reinterpret_cast<uint64_t>(shape) * 0x9E3779B97F4A7C15ULL) ^
                               (reinterpret_cast<uint64_t>(name)  * 0xBF58476D1CE4E5B9ULL);
            return static_cast<proto_ulong>((h >> 54) ^ (h >> 32)) % THREAD_CACHE_DEPTH;
        }

        /// Offset stored in a ProtoShapeIndex entry (a SmallInteger).
        inline proto_long shapeIndexOffset(const ProtoObject* v) {
            ProtoObjectPointer p{};
            p.oid = v;
            return static_cast<proto_long>(p.si.smallInteger);
        }

        inline const ProtoObject* shapeIndexValue(proto_ulong offset) {
            ProtoObjectPointer p{};
            p.si.pointer_tag = POINTER_TAG_EMBEDDED_VALUE;
            p.si.embedded_type = EMBEDDED_TYPE_SMALLINT;
            p.si.smallInteger = static_cast<proto_long>(offset);
            return p.oid;
        }

        /**
         * The chain walk behind findAttributeOffset.  Reads at most
         * SHAPE_INDEX_STRIDE / 4 blocks (SHAPE_INDEX_FIRST / 4 on a chain
         * that has no index yet) and, on reaching an indexed block, answers
         * from its ProtoShapeIndex: every name older than that block is in
         * the index, so the walk stops there whether the name is found or
         * not.  When `cache` is given, a (block, name) hit on any block
         * after the head also ends the walk.  `foundBlock` is set when the
         * name was found in a block (not through an index).  `steps`, when
         * given, counts the blocks read plus one per index probe.
         */
        template<bool CountSteps>
        inline proto_long walkShapeChain(AttributeCacheEntry* cache,
                                         const ProtoShape* shape,
                                         const ProtoString* name,
                                         const ProtoShape*& foundBlock,
                                         unsigned* steps) {
            for (const ProtoShape* b = shape; b != nullptr; ) {
                if (CountSteps) ++*steps;
                if (b != shape && cache) {
                    const proto_ulong bIdx = shapeCacheSlot(b, name);
                    if (cache[bIdx].shape == b && cache[bIdx].name == name) {
                        return cache[bIdx].offset;
                    }
                }
                const proto_ulong baseOffset = (b->count - 1) & ~PROTO_UL(3);
                if (b->names[3] == name) { foundBlock = b; return static_cast<proto_long>(baseOffset + 0); }
                if (b->names[2] == name) { foundBlock = b; return static_cast<proto_long>(baseOffset + 1); }
                if (b->names[1] == name) { foundBlock = b; return static_cast<proto_long>(baseOffset + 2); }
                if (b->names[0] == name) { foundBlock = b; return static_cast<proto_long>(baseOffset + 3); }
                if (PROTO_UNLIKELY(b->isIndexed())) {
                    if (CountSteps) ++*steps;
                    const auto* ix = static_cast<const ProtoShapeIndex*>(b->link);
                    const ProtoObject* v = sparse_avl::getAt(ix->names, reinterpret_cast<proto_ulong>(name));
                    return v ? shapeIndexOffset(v) : -1;
                }
                b = static_cast<const ProtoShape*>(b->link);
            }
            return -1;
        }

        /**
         * Resolves the attribute offset (0 .. shape->count - 1) of `name` in
         * `shape`, or -1 when `name` is not in `shape`.
         *
         * Uses the per-thread shape cache keyed on (shape, name). On a cache
         * miss at the head `shape`, walks the chain with walkShapeChain
         * (bounded by the name index, see ProtoShape), and caches the
         * resolved offset at the head `shape` (and at the defining block
         * when found in a block) without polluting the cache with every
         * intermediate block on deep chains.
         */
        inline proto_long findAttributeOffset(AttributeCacheEntry* cache,
                                              const ProtoShape* shape,
                                              const ProtoString* name,
                                              proto_ulong& outCount) {
            if (!shape) return -1;

            proto_ulong headIdx = 0;
            if (cache) {
                headIdx = shapeCacheSlot(shape, name);
                if (cache[headIdx].shape == shape && cache[headIdx].name == name) {
#ifdef PROTO_CACHE_STATS
                    ++protoCacheStats_hits;
#endif
                    outCount = cache[headIdx].count;
                    return cache[headIdx].offset;
                }
#ifdef PROTO_CACHE_STATS
                if (cache[headIdx].shape != nullptr) {
                    ++protoCacheStats_collisions;
                    if (cache[headIdx].name == name) ++protoCacheStats_collisionsSameName;
                } else {
                    ++protoCacheStats_coldMisses;
                }
#endif
            }

            outCount = shape->count;
            const ProtoShape* foundBlock = nullptr;
            const proto_long foundOffset = walkShapeChain<false>(cache, shape, name, foundBlock, nullptr);

            if (cache) {
                if (foundBlock && foundBlock != shape) {
                    const proto_ulong fIdx = shapeCacheSlot(foundBlock, name);
                    cache[fIdx] = {foundBlock, name, foundOffset, foundBlock->count};
                }
                cache[headIdx] = {shape, name, foundOffset, outCount};
            }
            return foundOffset;
        }

        inline proto_long findAttributeOffset(AttributeCacheEntry* cache,
                                              const ProtoShape* shape,
                                              const ProtoString* name) {
            proto_ulong dummyCount = 0;
            return findAttributeOffset(cache, shape, name, dummyCount);
        }

        /**
         * Unrolled read of slot `offset` (0 <= offset < count) from `oc`.
         * Depths 0, 1, 2, 3 (count <= 4, 24, 144, 864) use straight-line code
         * with compile-time divisors (6, 36, 216); deeper trees use a loop.
         */
        inline const ProtoObject* getValueAt(const ProtoObjectCell* oc,
                                             proto_ulong count,
                                             proto_ulong offset) {
            if (PROTO_LIKELY(count <= 4)) {
                return oc->values[offset];
            }
            if (PROTO_LIKELY(count <= 24)) {
                const auto* leaf = static_cast<const ProtoAttrLeafCell*>(oc->blocks[offset / 6]);
                return leaf ? leaf->values[offset % 6] : nullptr;
            }
            if (PROTO_LIKELY(count <= 144)) {
                const auto* b1 = static_cast<const ProtoAttrBranchCell*>(oc->blocks[offset / 36]);
                if (!b1) return nullptr;
                const proto_ulong r1 = offset % 36;
                const auto* leaf = static_cast<const ProtoAttrLeafCell*>(b1->children[r1 / 6]);
                return leaf ? leaf->values[r1 % 6] : nullptr;
            }
            if (PROTO_LIKELY(count <= 864)) {
                const auto* b1 = static_cast<const ProtoAttrBranchCell*>(oc->blocks[offset / 216]);
                if (!b1) return nullptr;
                const proto_ulong r1 = offset % 216;
                const auto* b2 = static_cast<const ProtoAttrBranchCell*>(b1->children[r1 / 36]);
                if (!b2) return nullptr;
                const proto_ulong r2 = r1 % 36;
                const auto* leaf = static_cast<const ProtoAttrLeafCell*>(b2->children[r2 / 6]);
                return leaf ? leaf->values[r2 % 6] : nullptr;
            }
            proto_ulong step = 1296; // 6^4
            unsigned depth = 4;
            while (count > 4 * step) {
                step *= 6;
                ++depth;
            }
            const Cell* cur = oc->blocks[offset / step];
            proto_ulong rem = offset % step;
            for (unsigned level = 1; level < depth; ++level) {
                if (!cur) return nullptr;
                step /= 6;
                cur = static_cast<const ProtoAttrBranchCell*>(cur)->children[rem / step];
                rem %= step;
            }
            return cur ? static_cast<const ProtoAttrLeafCell*>(cur)->values[rem] : nullptr;
        }

        const Cell* setSubtreeAt(ProtoContext* context, const Cell* node, unsigned depth,
                                 proto_ulong step, proto_ulong rem, const ProtoObject* value) {
            if (depth == 1) {
                const auto* oldLeaf = static_cast<const ProtoAttrLeafCell*>(node);
                return oldLeaf
                    ? oldLeaf->withValueAt(context, rem, value)
                    : new(context) ProtoAttrLeafCell(context, rem, value);
            }
            const proto_ulong nextStep = step / 6;
            const proto_ulong idx = rem / nextStep;
            const proto_ulong nextRem = rem % nextStep;
            const auto* oldBranch = static_cast<const ProtoAttrBranchCell*>(node);
            const Cell* oldChild = oldBranch ? oldBranch->children[idx] : nullptr;
            const Cell* newChild = setSubtreeAt(context, oldChild, depth - 1, nextStep, nextRem, value);
            return oldBranch
                ? oldBranch->withChildAt(context, idx, newChild)
                : new(context) ProtoAttrBranchCell(context, idx, newChild);
        }

        /**
         * The four slots of an object cell, as a value: the values themselves
         * for at most 4 attributes, else the top blocks of the attribute tree.
         * The path-copy helpers below compute new slots from old ones and
         * build attribute-tree cells only, never an object cell, so a series
         * of writes (setAttributes) makes ONE object cell, with its final
         * shape, from the last slots.  Every object cell then holds what its
         * shape's count says: the collector traces every cell of a context's
         * young generation, garbage included, and reads an object cell's
         * slots by its shape (ProtoObjectCell::processReferences reports
         * blocks as cells when the count exceeds 4).
         */
        struct AttrSlots {
            union {
                const ProtoObject* values[4];
                const Cell* blocks[4];
                uintptr_t raw[4];
            };
            explicit AttrSlots(const ProtoObjectCell* oc)
                : raw{oc->rawSlots[0], oc->rawSlots[1], oc->rawSlots[2], oc->rawSlots[3]} {}
            AttrSlots(const ProtoObject* v0, const ProtoObject* v1,
                      const ProtoObject* v2, const ProtoObject* v3)
                : values{v0, v1, v2, v3} {}
            AttrSlots(const Cell* b0, const Cell* b1, const Cell* b2, const Cell* b3)
                : blocks{b0, b1, b2, b3} {}
        };

        inline const ProtoObjectCell* newObjectCell(ProtoContext* context,
                                                    const ParentLinkImplementation* parent,
                                                    const ProtoShape* shape,
                                                    const AttrSlots& slots) {
            return new(context) ProtoObjectCell(context, parent, shape,
                                                slots.raw[0], slots.raw[1], slots.raw[2], slots.raw[3]);
        }

        /**
         * Unrolled path-copy setting slot `offset` to `value` in the slots
         * `in` of an object of `count` attributes (`in` already has the tree
         * depth of `count`).
         */
        inline AttrSlots slotsWithValueAt(ProtoContext* context,
                                          const AttrSlots& in,
                                          proto_ulong count,
                                          proto_ulong offset,
                                          const ProtoObject* value) {
            if (PROTO_LIKELY(count <= 4)) {
                const ProtoObject* v0 = (offset == 0) ? value : in.values[0];
                const ProtoObject* v1 = (offset == 1) ? value : in.values[1];
                const ProtoObject* v2 = (offset == 2) ? value : in.values[2];
                const ProtoObject* v3 = (offset == 3) ? value : in.values[3];
                return AttrSlots(v0, v1, v2, v3);
            }
            if (PROTO_LIKELY(count <= 24)) {
                const proto_ulong top = offset / 6;
                const proto_ulong rem = offset % 6;
                const auto* oldLeaf = static_cast<const ProtoAttrLeafCell*>(in.blocks[top]);
                const auto* newLeaf = oldLeaf
                    ? oldLeaf->withValueAt(context, rem, value)
                    : new(context) ProtoAttrLeafCell(context, rem, value);
                const Cell* b0 = (top == 0) ? newLeaf : in.blocks[0];
                const Cell* b1 = (top == 1) ? newLeaf : in.blocks[1];
                const Cell* b2 = (top == 2) ? newLeaf : in.blocks[2];
                const Cell* b3 = (top == 3) ? newLeaf : in.blocks[3];
                return AttrSlots(b0, b1, b2, b3);
            }
            if (PROTO_LIKELY(count <= 144)) {
                const proto_ulong top = offset / 36;
                const proto_ulong r1 = offset % 36;
                const proto_ulong mid = r1 / 6;
                const proto_ulong rem = r1 % 6;
                const auto* oldB1 = static_cast<const ProtoAttrBranchCell*>(in.blocks[top]);
                const auto* oldLeaf = oldB1 ? static_cast<const ProtoAttrLeafCell*>(oldB1->children[mid]) : nullptr;
                const auto* newLeaf = oldLeaf
                    ? oldLeaf->withValueAt(context, rem, value)
                    : new(context) ProtoAttrLeafCell(context, rem, value);
                const auto* newB1 = oldB1
                    ? oldB1->withChildAt(context, mid, newLeaf)
                    : new(context) ProtoAttrBranchCell(context, mid, newLeaf);
                const Cell* b0 = (top == 0) ? newB1 : in.blocks[0];
                const Cell* b1 = (top == 1) ? newB1 : in.blocks[1];
                const Cell* b2 = (top == 2) ? newB1 : in.blocks[2];
                const Cell* b3 = (top == 3) ? newB1 : in.blocks[3];
                return AttrSlots(b0, b1, b2, b3);
            }
            if (PROTO_LIKELY(count <= 864)) {
                const proto_ulong top = offset / 216;
                const proto_ulong r1 = offset % 216;
                const proto_ulong m1 = r1 / 36;
                const proto_ulong r2 = r1 % 36;
                const proto_ulong m2 = r2 / 6;
                const proto_ulong rem = r2 % 6;
                const auto* oldB1 = static_cast<const ProtoAttrBranchCell*>(in.blocks[top]);
                const auto* oldB2 = oldB1 ? static_cast<const ProtoAttrBranchCell*>(oldB1->children[m1]) : nullptr;
                const auto* oldLeaf = oldB2 ? static_cast<const ProtoAttrLeafCell*>(oldB2->children[m2]) : nullptr;
                const auto* newLeaf = oldLeaf
                    ? oldLeaf->withValueAt(context, rem, value)
                    : new(context) ProtoAttrLeafCell(context, rem, value);
                const auto* newB2 = oldB2
                    ? oldB2->withChildAt(context, m2, newLeaf)
                    : new(context) ProtoAttrBranchCell(context, m2, newLeaf);
                const auto* newB1 = oldB1
                    ? oldB1->withChildAt(context, m1, newB2)
                    : new(context) ProtoAttrBranchCell(context, m1, newB2);
                const Cell* b0 = (top == 0) ? newB1 : in.blocks[0];
                const Cell* b1 = (top == 1) ? newB1 : in.blocks[1];
                const Cell* b2 = (top == 2) ? newB1 : in.blocks[2];
                const Cell* b3 = (top == 3) ? newB1 : in.blocks[3];
                return AttrSlots(b0, b1, b2, b3);
            }
            proto_ulong step = 1296;
            unsigned depth = 4;
            while (count > 4 * step) {
                step *= 6;
                ++depth;
            }
            const proto_ulong top = offset / step;
            const proto_ulong rem = offset % step;
            const Cell* newSub = setSubtreeAt(context, in.blocks[top], depth, step, rem, value);
            const Cell* b0 = (top == 0) ? newSub : in.blocks[0];
            const Cell* b1 = (top == 1) ? newSub : in.blocks[1];
            const Cell* b2 = (top == 2) ? newSub : in.blocks[2];
            const Cell* b3 = (top == 3) ? newSub : in.blocks[3];
            return AttrSlots(b0, b1, b2, b3);
        }

        /**
         * setSlotAt: the object cell of `targetShape` whose slots are those of
         * `oc` with slot `offset` set to `value` (slotsWithValueAt).
         */
        inline const ProtoObjectCell* setSlotAt(ProtoContext* context,
                                                const ProtoObjectCell* oc,
                                                const ProtoShape* targetShape,
                                                proto_ulong count,
                                                proto_ulong offset,
                                                const ProtoObject* value) {
            return newObjectCell(context, oc->parent, targetShape,
                                 slotsWithValueAt(context, AttrSlots(oc), count, offset, value));
        }

        /**
         * Builds the ProtoShapeIndex an indexed block links to: `older` (the
         * full block just below the new one) and every name of `older` and
         * the blocks under it.  Starts from the index of the previous
         * indexed block and inserts only the names added since, at most
         * SHAPE_INDEX_FIRST of them.
         */
        const ProtoShapeIndex* buildShapeIndex(ProtoContext* context, const ProtoShape* older) {
            constexpr unsigned kMaxPending = ProtoShape::SHAPE_INDEX_FIRST > ProtoShape::SHAPE_INDEX_STRIDE
                ? ProtoShape::SHAPE_INDEX_FIRST : ProtoShape::SHAPE_INDEX_STRIDE;
            const ProtoString* pendingNames[kMaxPending];
            proto_ulong pendingOffsets[kMaxPending];
            unsigned pending = 0;
            const ProtoSparseListImplementation* names = nullptr;
            for (const ProtoShape* b = older; b != nullptr; ) {
                const proto_ulong baseOffset = (b->count - 1) & ~PROTO_UL(3);
                for (int i = 3; i >= 0; --i) {
                    if (!b->names[i]) continue;
                    if (pending == kMaxPending) std::abort();  // broken chain invariant
                    pendingNames[pending] = b->names[i];
                    pendingOffsets[pending] = baseOffset + static_cast<proto_ulong>(3 - i);
                    ++pending;
                }
                if (b->isIndexed()) {
                    names = static_cast<const ProtoShapeIndex*>(b->link)->names;
                    break;
                }
                b = static_cast<const ProtoShape*>(b->link);
            }
            for (unsigned i = 0; i < pending; ++i) {
                const proto_ulong key = reinterpret_cast<proto_ulong>(pendingNames[i]);
                const ProtoObject* value = shapeIndexValue(pendingOffsets[i]);
                names = names
                    ? sparse_avl::setAt(context, names, key, value)
                    : new(context) ProtoSparseListImplementation(context, key, value, nullptr, nullptr, false);
            }
            return new(context) ProtoShapeIndex(context, older, names);
        }

        /**
         * A new block of `count` attributes on top of `older` (a full block,
         * or nullptr), linked through a fresh ProtoShapeIndex when `count`
         * makes it an indexed block.
         */
        inline const ProtoShape* newShapeBlock(ProtoContext* context, proto_ulong count,
                                               const ProtoShape* older,
                                               const ProtoString* n0, const ProtoString* n1,
                                               const ProtoString* n2, const ProtoString* n3) {
            const Cell* link = older;
            if (PROTO_UNLIKELY(ProtoShape::isIndexedCount(count))) {
                link = buildShapeIndex(context, older);
            }
            return new(context) ProtoShape(context, count, link, n0, n1, n2, n3);
        }

        /**
         * Prepends `name` to `oldShape`, packing up to 4 names per ProtoShape cell
         * from `names[3]` down to `names[0]`.
         */
        inline const ProtoShape* extendShape(ProtoContext* context,
                                             const ProtoShape* oldShape,
                                             const ProtoString* name) {
            if (!oldShape) {
                return new(context) ProtoShape(context, 1, nullptr, nullptr, nullptr, nullptr, name);
            }
            const proto_ulong oldCount = oldShape->count;
            const proto_ulong newCount = oldCount + 1;
            const unsigned usedInHead = static_cast<unsigned>(((oldCount - 1) & 3UL) + 1);
            if (usedInHead < 4) {
                const ProtoString* n0 = (usedInHead == 3) ? name : oldShape->names[0];
                const ProtoString* n1 = (usedInHead == 2) ? name : oldShape->names[1];
                const ProtoString* n2 = (usedInHead == 1) ? name : oldShape->names[2];
                const ProtoString* n3 = oldShape->names[3];
                // Same block slot, one more name: the link (older block or
                // index) is shared verbatim.
                return new(context) ProtoShape(context, newCount, oldShape->link, n0, n1, n2, n3);
            }
            return newShapeBlock(context, newCount, oldShape, nullptr, nullptr, nullptr, name);
        }

        // ---------------------------------------------------------------
        // Shape transition table (PROTOTYPE).  (parent shape, name) ->
        // child shape, so that objects adding the same names in the same
        // order converge on the same ProtoShape*.  Interned shapes are
        // pinned in a root set of the space (perennial).  Front: a
        // per-thread direct-mapped cache keyed by space id; back: a
        // per-space table of 64 mutex-protected shards.  Shapes whose
        // parent already has kMaxInternedCount attributes are not
        // interned (dictionary-like objects keep private shapes).
        // PROTOCORE_SHAPE_TRANSITIONS=0 disables it (A/B measurements).
        // ---------------------------------------------------------------
        constexpr proto_ulong kMaxInternedCount = 64;

        struct TransitionKey {
            const ProtoShape* parent;
            const ProtoString* name;
            bool operator==(const TransitionKey& o) const {
                return parent == o.parent && name == o.name;
            }
        };
        struct TransitionKeyHash {
            size_t operator()(const TransitionKey& k) const {
                const uint64_t h = (reinterpret_cast<uint64_t>(k.parent) * 0x9E3779B97F4A7C15ULL) ^
                                   (reinterpret_cast<uint64_t>(k.name)   * 0xBF58476D1CE4E5B9ULL);
                return static_cast<size_t>(h ^ (h >> 29));
            }
        };
        struct ShapeTransitionTable {
            static constexpr unsigned SHARDS = 64;
            struct Shard {
                std::mutex mutex;
                std::unordered_map<TransitionKey, const ProtoShape*, TransitionKeyHash> map;
            };
            Shard shards[SHARDS];
            ProtoRootSet* roots = nullptr;
        };

        struct TransitionCacheEntry {
            proto_ulong spaceId;
            const ProtoShape* parent;
            const ProtoString* name;
            const ProtoShape* child;
        };
        constexpr unsigned kTransitionCacheSize = 512;
        thread_local TransitionCacheEntry tlTransitionCache[kTransitionCacheSize] = {};

        inline bool shapeTransitionsEnabled() {
            static const bool enabled = [] {
                const char* v = std::getenv("PROTOCORE_SHAPE_TRANSITIONS");
                return !(v && v[0] == '0');
            }();
            return enabled;
        }

        ShapeTransitionTable* transitionTableFor(ProtoSpace* space) {
            auto* impl = space->impl;
            void* t = impl->shapeTransitions.load(std::memory_order_acquire);
            if (PROTO_LIKELY(t != nullptr)) return static_cast<ShapeTransitionTable*>(t);
            auto* fresh = new ShapeTransitionTable();
            fresh->roots = space->createRootSet("protoCore-shape-transitions");
            void* expected = nullptr;
            if (impl->shapeTransitions.compare_exchange_strong(expected, fresh,
                                                               std::memory_order_acq_rel)) {
                return fresh;
            }
            space->destroyRootSet(fresh->roots);
            delete fresh;
            return static_cast<ShapeTransitionTable*>(expected);
        }

        /**
         * extendShape through the transition table.  Callers hold a
         * CriticalSection, so a freshly allocated shape cannot be swept
         * before it is pinned in the table's root set.
         */
        const ProtoShape* internedExtendShape(ProtoContext* context,
                                              const ProtoShape* oldShape,
                                              const ProtoString* name) {
            if (!shapeTransitionsEnabled() ||
                (oldShape && oldShape->count >= kMaxInternedCount)) {
                return extendShape(context, oldShape, name);
            }
            const proto_ulong sid = spaceIdOf(context->space);
            const TransitionKey key{oldShape, name};
            const size_t h = TransitionKeyHash{}(key);
            TransitionCacheEntry& e = tlTransitionCache[h % kTransitionCacheSize];
            if (e.spaceId == sid && e.parent == oldShape && e.name == name) {
                return e.child;
            }
            ShapeTransitionTable* table = transitionTableFor(context->space);
            auto& shard = table->shards[(h >> 20) % ShapeTransitionTable::SHARDS];
            const ProtoShape* child = nullptr;
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                auto it = shard.map.find(key);
                if (it != shard.map.end()) {
                    child = it->second;
                } else {
                    child = extendShape(context, oldShape, name);
                    table->roots->add(reinterpret_cast<const ProtoObject*>(child));
                    shard.map.emplace(key, child);
                }
            }
            e = {sid, oldShape, name, child};
            return child;
        }

        /**
         * Appends a brand-new attribute value at `offset = oldCount` (`newCount = oldCount + 1`),
         * handling indirection level transitions (4 -> 5, 24 -> 25, 144 -> 145, 4*6^d -> 4*6^d + 1)
         * without copying existing full subtrees, in the slots `in` of an
         * object of `oldCount` attributes.
         */
        inline AttrSlots slotsWithAppended(ProtoContext* context,
                                           const AttrSlots& in,
                                           proto_ulong oldCount,
                                           const ProtoObject* value) {
            const proto_ulong newCount = oldCount + 1;
            if (PROTO_LIKELY(newCount <= 4)) {
                const ProtoObject* v0 = (oldCount == 0) ? value : in.values[0];
                const ProtoObject* v1 = (oldCount == 1) ? value : (oldCount > 1 ? in.values[1] : nullptr);
                const ProtoObject* v2 = (oldCount == 2) ? value : (oldCount > 2 ? in.values[2] : nullptr);
                const ProtoObject* v3 = (oldCount == 3) ? value : nullptr;
                return AttrSlots(v0, v1, v2, v3);
            }
            if (oldCount == 4) {
                // Transition d: 0 -> 1 (inline 4 values -> first 6-value leaf)
                const auto* leaf = new(context) ProtoAttrLeafCell(
                    context, in.values[0], in.values[1], in.values[2], in.values[3], value, nullptr);
                return AttrSlots(leaf, nullptr, nullptr, nullptr);
            }
            // Check if oldCount is exactly 4 * 6^d (24, 144, 864, ...):
            // if so, the 4 full subtrees in in.blocks[0..3] become children[0..3]
            // of the new root branch at blocks[0], and children[4] gets a fresh spine!
            proto_ulong cap = 24;
            unsigned prevDepth = 1;
            while (cap < oldCount) {
                cap *= 6;
                ++prevDepth;
            }
            if (oldCount == cap) {
                const Cell* spine = new(context) ProtoAttrLeafCell(context, 0, value);
                for (unsigned l = 1; l < prevDepth; ++l) {
                    spine = new(context) ProtoAttrBranchCell(context, 0, spine);
                }
                const auto* rootBranch = new(context) ProtoAttrBranchCell(
                    context, in.blocks[0], in.blocks[1], in.blocks[2], in.blocks[3], spine, nullptr);
                return AttrSlots(rootBranch, nullptr, nullptr, nullptr);
            }
            return slotsWithValueAt(context, in, newCount, oldCount, value);
        }

        /**
         * appendValueAt: the object cell of `newShape` whose slots are those
         * of `oc` with `value` appended at `oldCount` (slotsWithAppended).
         */
        inline const ProtoObjectCell* appendValueAt(ProtoContext* context,
                                                    const ProtoObjectCell* oc,
                                                    const ProtoShape* newShape,
                                                    proto_ulong oldCount,
                                                    const ProtoObject* value) {
            return newObjectCell(context, oc->parent, newShape,
                                 slotsWithAppended(context, AttrSlots(oc), oldCount, value));
        }
    }

    void destroyShapeTransitionTable(const ProtoSpaceImplementation* impl) {
        // Called by ~ProtoSpace after it has deleted every root set of the
        // space, the table's own among them: only the table itself is left.
        // Per-thread cache entries naming this space are never matched
        // again, because space ids are not reused.
        delete static_cast<ShapeTransitionTable*>(
            impl->shapeTransitions.exchange(nullptr, std::memory_order_acq_rel));
    }

    ProtoShape::ProtoShape(ProtoContext* context, proto_ulong count, const Cell* link,
                           const ProtoString* n0, const ProtoString* n1,
                           const ProtoString* n2, const ProtoString* n3)
        : Cell(context), count(count), link(link), names{n0, n1, n2, n3} {}

    void ProtoShape::processReferences(ProtoContext* context, void* self,
                                       void (*method)(ProtoContext*, void*, const Cell*)) const {
        if (this->link) {
            method(context, self, this->link);
        }
    }

    ProtoShapeIndex::ProtoShapeIndex(ProtoContext* context, const ProtoShape* next,
                                     const ProtoSparseListImplementation* names)
        : Cell(context), next(next), names(names) {}

    void ProtoShapeIndex::processReferences(ProtoContext* context, void* self,
                                            void (*method)(ProtoContext*, void*, const Cell*)) const {
        if (this->next) method(context, self, this->next);
        if (this->names) method(context, self, this->names);
    }

    const ProtoObject* ProtoShapeIndex::implAsObject(ProtoContext*) const {
        return PROTO_NONE;
    }

    proto_long shapeFindOffsetForTesting(const ProtoShape* shape, const ProtoString* name,
                                         unsigned* blocksVisited) {
        unsigned steps = 0;
        const ProtoShape* foundBlock = nullptr;
        const proto_long offset = walkShapeChain<true>(nullptr, shape, name, foundBlock, &steps);
        if (blocksVisited) *blocksVisited = steps;
        return offset;
    }

    const ProtoObject* ProtoShape::implAsObject(ProtoContext*) const {
        return PROTO_NONE;
    }

    ProtoAttrLeafCell::ProtoAttrLeafCell(ProtoContext* context,
                                         const ProtoObject* v0, const ProtoObject* v1,
                                         const ProtoObject* v2, const ProtoObject* v3,
                                         const ProtoObject* v4, const ProtoObject* v5)
        : Cell(context), values{v0, v1, v2, v3, v4, v5} {}

    ProtoAttrLeafCell::ProtoAttrLeafCell(ProtoContext* context, proto_ulong idx, const ProtoObject* val)
        : Cell(context),
          values{idx == 0 ? val : nullptr, idx == 1 ? val : nullptr,
                 idx == 2 ? val : nullptr, idx == 3 ? val : nullptr,
                 idx == 4 ? val : nullptr, idx == 5 ? val : nullptr} {}

    const ProtoAttrLeafCell* ProtoAttrLeafCell::withValueAt(ProtoContext* context,
                                                            proto_ulong idx,
                                                            const ProtoObject* val) const {
        return new(context) ProtoAttrLeafCell(
            context,
            idx == 0 ? val : values[0],
            idx == 1 ? val : values[1],
            idx == 2 ? val : values[2],
            idx == 3 ? val : values[3],
            idx == 4 ? val : values[4],
            idx == 5 ? val : values[5]);
    }

    void ProtoAttrLeafCell::processReferences(ProtoContext* context, void* self,
                                              void (*method)(ProtoContext*, void*, const Cell*)) const {
        for (unsigned i = 0; i < 6; ++i) {
            if (const Cell* c = asCellPointerFast(this->values[i])) {
                method(context, self, c);
            }
        }
    }

    const ProtoObject* ProtoAttrLeafCell::implAsObject(ProtoContext*) const {
        return PROTO_NONE;
    }

    ProtoAttrBranchCell::ProtoAttrBranchCell(ProtoContext* context,
                                             const Cell* c0, const Cell* c1, const Cell* c2,
                                             const Cell* c3, const Cell* c4, const Cell* c5)
        : Cell(context), children{c0, c1, c2, c3, c4, c5} {}

    ProtoAttrBranchCell::ProtoAttrBranchCell(ProtoContext* context, proto_ulong idx, const Cell* child)
        : Cell(context),
          children{idx == 0 ? child : nullptr, idx == 1 ? child : nullptr,
                   idx == 2 ? child : nullptr, idx == 3 ? child : nullptr,
                   idx == 4 ? child : nullptr, idx == 5 ? child : nullptr} {}

    const ProtoAttrBranchCell* ProtoAttrBranchCell::withChildAt(ProtoContext* context,
                                                                proto_ulong idx,
                                                                const Cell* child) const {
        return new(context) ProtoAttrBranchCell(
            context,
            idx == 0 ? child : children[0],
            idx == 1 ? child : children[1],
            idx == 2 ? child : children[2],
            idx == 3 ? child : children[3],
            idx == 4 ? child : children[4],
            idx == 5 ? child : children[5]);
    }

    void ProtoAttrBranchCell::processReferences(ProtoContext* context, void* self,
                                                void (*method)(ProtoContext*, void*, const Cell*)) const {
        for (unsigned i = 0; i < 6; ++i) {
            if (this->children[i]) {
                method(context, self, this->children[i]);
            }
        }
    }

    const ProtoObject* ProtoAttrBranchCell::implAsObject(ProtoContext*) const {
        return PROTO_NONE;
    }

    /**
     * @brief Finalizer for the ProtoObjectCell.
     *
     * For the handle of a mutable object (mutable_ref > 0) it records the
     * mutable_ref, so that the collector releases the object's entry in
     * mutableRoot after sweep (releaseFinalizedMutableEntries in
     * core/space/SpaceCollector.cpp).  State cells are always built with mutable_ref 0 and
     * every handle gets its own ref, so only the handle records it.
     *
     * Following the finalizer contract (Cell::finalize) it neither allocates
     * nor touches mutableRoot.  The record is an append to
     * ProtoSpace::gcFinalizedMutableRefs, GC-thread bookkeeping of the same
     * kind as the mark work list: a plain std::vector of integers, used only
     * by the GC thread, which is the only thread that runs finalizers.
     */
    void ProtoMutableObjectCell::finalize(ProtoContext* context) const
    {
        if (this->mutable_ref > 0 && context && context->space) {
            if (std::vector<proto_ulong>* sink = sweep::finalizedRefSink())
                sink->push_back(this->mutable_ref);
            else
                context->space->gcFinalizedMutableRefs.push_back(this->mutable_ref);
        }
    }

    void ProtoMutableObjectCell::processReferences(
        ProtoContext* context,
        void* self,
        void (*method)(
            ProtoContext* context,
            void* self,
            const Cell* cell
        )
    ) const
    {
        if (this->parent) {
            method(context, self, this->parent);
        }
        if (this->initialState) {
            method(context, self, this->initialState);
        }
    }

    void ProtoObjectCell::processReferences(
        ProtoContext* context,
        void* self,
        void (*method)(
            ProtoContext* context,
            void* self,
            const Cell* cell
        )
    ) const
    {
        if (this->parent)
        {
            method(context, self, this->parent);
        }

        if (this->shape)
        {
            method(context, self, this->shape);
            const proto_ulong count = this->shape->count;
            if (count <= 4) {
                for (proto_ulong i = 0; i < count; ++i) {
                    if (const Cell* c = asCellPointerFast(this->values[i])) {
                        method(context, self, c);
                    }
                }
            } else {
                for (unsigned i = 0; i < 4; ++i) {
                    if (this->blocks[i]) {
                        method(context, self, this->blocks[i]);
                    }
                }
            }
        }
    }

    const ProtoObject* ProtoObjectCell::implAsObject(ProtoContext* context) const
    {
        ProtoObjectPointer p{};
        p.objectCellImplementation = this;
        p.op.pointer_tag = POINTER_TAG_OBJECT;
        return p.oid;
    }

    const ProtoObject* ProtoObject::getAttribute(ProtoContext* context, const ProtoString* name, bool callbacks) const
    {
        if (!this || !name || !context) return nullptr;

        {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::Get, PROTO_RETURN_ADDRESS());
                static const bool s_trust =
                    std::getenv("PROTOCORE_TRUST_SYMBOLS") != nullptr;
                if (s_trust) return PROTO_NONE;
                const ProtoObject* sym = context->space->symbolTable->lookupByContent(
                    context, reinterpret_cast<const ProtoObject*>(name));
                if (!sym) return PROTO_NONE;
                name = reinterpret_cast<const ProtoString*>(sym);
            }
        }

        AttributeCacheEntry* cache = getShapeCache(context);

        const ProtoObject* currentPointer = this;
        const ParentLinkImplementation* currentLink = nullptr;
#ifdef PROTO_CACHE_STATS
        proto_ulong pcsSteps = 0, pcsAvlSteps = 0, pcsMutableSteps = 0;
#endif

        while (currentPointer) {
            const bool isObj = (reinterpret_cast<uintptr_t>(currentPointer) & PROTO_UL(0x3F)) == POINTER_TAG_OBJECT;
            if (!isObj) {
                const ProtoObject* nextProto = currentPointer->getPrototype(context);
                if (nextProto == currentPointer) break;
                currentPointer = nextProto;
                continue;
            }

            auto oc = toImpl<const ProtoObjectCell>(currentPointer);
            const ProtoObjectCell* ocValue = oc;
#ifdef PROTO_CACHE_STATS
            ++pcsSteps;
#endif
            if (oc->isMutableCell()) {
#ifdef PROTO_CACHE_STATS
                ++pcsMutableSteps;
#endif
                const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
                const proto::ProtoObject* storedState =
                    resolveMutableSnapshot(context, moc->mutable_ref);
                if (storedState != nullptr) {
                    ocValue = toImpl<const ProtoObjectCell>(storedState);
                } else if (moc->initialState != nullptr) {
                    ocValue = moc->initialState;
                }
            }

            const ProtoShape* shape = ocValue->shape;
            if (shape != nullptr) {
                proto_ulong shapeCount = 0;
                const proto_long offset = findAttributeOffset(cache, shape, name, shapeCount);
                if (offset >= 0) {
                    const ProtoObject* result = getValueAt(
                        ocValue, shapeCount, static_cast<proto_ulong>(offset));
                    if (result != nullptr) {
#ifdef PROTO_CACHE_STATS
                        protoCacheStatsRecordCall(pcsSteps, pcsAvlSteps, pcsMutableSteps, true);
#endif
                        return result;
                    }
                }
            }

            const ParentLinkImplementation* nextLink =
                (currentLink == nullptr) ? ocValue->parent : currentLink->parent;
            if (nextLink && ((uintptr_t)nextLink & 0x3F) == 0) {
                currentPointer = nextLink->object;
                currentLink = nextLink;
            } else {
                currentPointer = nullptr;
                currentLink = nullptr;
            }
        }
#ifdef PROTO_CACHE_STATS
        protoCacheStatsRecordCall(pcsSteps, pcsAvlSteps, pcsMutableSteps, false);
#endif
        return PROTO_NONE;
    }

    namespace {
        inline const ProtoObjectCell* applySingleAttributeWrite(
            ProtoContext* context,
            AttributeCacheEntry* cache,
            const ProtoObjectCell* currentOc,
            const ProtoString* name,
            const ProtoObject* value)
        {
            const ProtoShape* shape = currentOc->shape;
            const proto_ulong oldCount = shape ? shape->count : 0;
            const proto_long offset = findAttributeOffset(cache, shape, name);

            if (offset >= 0) {
                const proto_ulong uoff = static_cast<proto_ulong>(offset);
                if (getValueAt(currentOc, oldCount, uoff) == value) {
                    return currentOc;
                }
                return setSlotAt(context, currentOc, shape, oldCount, uoff, value);
            }

            // Attribute not present in shape: if value is nullptr (removal of
            // non-existent attribute), nothing changes.
            if (value == nullptr) {
                return currentOc;
            }

            const ProtoShape* newShape = internedExtendShape(context, shape, name);
            if (cache) {
                const proto_ulong idx = shapeCacheSlot(newShape, name);
                cache[idx] = {newShape, name, static_cast<proto_long>(oldCount), newShape->count};
            }
            return appendValueAt(context, currentOc, newShape, oldCount, value);
        }

        const ProtoShape* extendShapeBulk(ProtoContext* context,
                                          const ProtoShape* oldShape,
                                          const ProtoString* const* addedNames,
                                          unsigned addedCount)
        {
            if (addedCount == 0) return oldShape;
            if (shapeTransitionsEnabled() &&
                (oldShape ? oldShape->count : 0) + addedCount <= kMaxInternedCount) {
                const ProtoShape* s = oldShape;
                for (unsigned i = 0; i < addedCount; ++i)
                    s = internedExtendShape(context, s, addedNames[i]);
                return s;
            }
            const ProtoShape* curShape = oldShape;
            proto_ulong curCount = oldShape ? oldShape->count : 0;
            unsigned idx = 0;

            if (curShape != nullptr) {
                const unsigned used = static_cast<unsigned>(((curCount - 1) & 3UL) + 1);
                if (used < 4) {
                    const unsigned take = std::min<unsigned>(4 - used, addedCount);
                    const ProtoString* n[4] = {
                        curShape->names[0], curShape->names[1],
                        curShape->names[2], curShape->names[3]
                    };
                    for (unsigned j = 0; j < take; ++j) {
                        n[3 - (used + j)] = addedNames[idx + j];
                    }
                    curCount += take;
                    idx += take;
                    curShape = new(context) ProtoShape(
                        context, curCount, curShape->link, n[0], n[1], n[2], n[3]);
                }
            }

            while (idx < addedCount) {
                const unsigned take = std::min<unsigned>(4, addedCount - idx);
                const ProtoString* n[4] = {nullptr, nullptr, nullptr, nullptr};
                for (unsigned j = 0; j < take; ++j) {
                    n[3 - j] = addedNames[idx + j];
                }
                curCount += take;
                idx += take;
                curShape = newShapeBlock(
                    context, curCount, curShape, n[0], n[1], n[2], n[3]);
            }
            return curShape;
        }
    }

    const ProtoObject* ProtoObject::setAttribute(ProtoContext* context, const ProtoString* name, const ProtoObject* value) const {
        if (!this || !name) return this;

        {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::Set, PROTO_RETURN_ADDRESS());
                const ProtoObject* sym = context->space->symbolTable->intern(
                    context, reinterpret_cast<const ProtoObject*>(name));
                name = reinterpret_cast<const ProtoString*>(sym);
            }
        }

        if (!proto::isObjectFast(this)) return this;
        auto* oc = toImpl<ProtoObjectCell>(this);
        AttributeCacheEntry* cache = getShapeCache(context);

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
                    if (!proto::isObjectFast(storedState)) return this;
                    currentOc = toImpl<const ProtoObjectCell>(storedState);
                } else if (moc->initialState != nullptr) {
                    currentOc = moc->initialState;
                } else {
                    currentOc = moc; // parent = moc->parent, shape = nullptr
                }

                const ProtoObjectCell* nextOc =
                    applySingleAttributeWrite(context, cache, currentOc, name, value);
                if (nextOc == currentOc) {
                    // If the write was a no-op (e.g. removing an absent key),
                    // still publish an empty state if nothing was published yet
                    // and the caller expects the mutable object initialized, or
                    // return immediately if unchanged.
                    if (storedState != nullptr || value == nullptr) return this;
                    nextOc = new(context) ProtoObjectCell(
                        context, currentOc->parent, currentOc->shape,
                        currentOc->rawSlots[0], currentOc->rawSlots[1],
                        currentOc->rawSlots[2], currentOc->rawSlots[3]);
                }

                const ProtoObject* newState = nextOc->asObject(context);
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

        // Immutable object (or ProtoLazyObjectCell, which produces a plain ProtoObjectCell).
        ProtoContext::CriticalSection cs(context);
        const ProtoObjectCell* nextOc = applySingleAttributeWrite(context, cache, oc, name, value);
        if (nextOc == oc) {
            return (new(context) ProtoObjectCell(
                context, oc->parent, oc->shape,
                oc->rawSlots[0], oc->rawSlots[1], oc->rawSlots[2], oc->rawSlots[3]))->asObject(context);
        }
        return nextOc->asObject(context);
    }

    const ProtoObject* ProtoObject::setAttributes(ProtoContext* context, unsigned count,
                                                  const ProtoString* const* names,
                                                  const ProtoObject* const* values) const {
        if (!this || count == 0 || !names || !values) return this;
        if (!proto::isObjectFast(this)) return this;

        struct Write { const ProtoString* name; const ProtoObject* value; };
        constexpr unsigned kInline = 16;
        Write inlineWrites[kInline];
        std::vector<Write> heapWrites;
        Write* writes = inlineWrites;
        if (count > kInline) {
            heapWrites.resize(count);
            writes = heapWrites.data();
        }

        unsigned n = 0;
        for (unsigned i = 0; i < count; ++i) {
            const ProtoString* name = names[i];
            if (!name) continue;
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::SetBulk, PROTO_RETURN_ADDRESS());
                name = reinterpret_cast<const ProtoString*>(context->space->symbolTable->intern(
                    context, reinterpret_cast<const ProtoObject*>(name)));
            }
            // Deduplicate in-place: if `name` already appeared earlier, update
            // its value (later write wins) while keeping its first-seen order.
            bool found = false;
            for (unsigned j = 0; j < n; ++j) {
                if (writes[j].name == name) {
                    writes[j].value = values[i];
                    found = true;
                    break;
                }
            }
            if (!found) {
                writes[n++] = {name, values[i]};
            }
        }
        if (n == 0) return this;

        AttributeCacheEntry* cache = getShapeCache(context);

        auto applyGroup = [&](const ProtoObjectCell* currentOc) -> const ProtoObjectCell* {
            const ProtoShape* oldShape = currentOc->shape;
            const proto_ulong oldCount = oldShape ? oldShape->count : 0;

            struct OffsetWrite { proto_ulong offset; const ProtoObject* value; };
            OffsetWrite inlineUpdates[kInline];
            std::vector<OffsetWrite> heapUpdates;
            OffsetWrite* updates = (n > kInline) ? (heapUpdates.resize(n), heapUpdates.data()) : inlineUpdates;
            unsigned updateCount = 0;

            const ProtoString* inlineAddedNames[kInline];
            const ProtoObject* inlineAddedVals[kInline];
            std::vector<const ProtoString*> heapAddedNames;
            std::vector<const ProtoObject*> heapAddedVals;
            const ProtoString** addedNames = (n > kInline) ? (heapAddedNames.resize(n), heapAddedNames.data()) : inlineAddedNames;
            const ProtoObject** addedVals = (n > kInline) ? (heapAddedVals.resize(n), heapAddedVals.data()) : inlineAddedVals;
            unsigned addedCount = 0;

            for (unsigned i = 0; i < n; ++i) {
                const proto_long off = findAttributeOffset(cache, oldShape, writes[i].name);
                if (off >= 0) {
                    const proto_ulong uoff = static_cast<proto_ulong>(off);
                    if (getValueAt(currentOc, oldCount, uoff) != writes[i].value) {
                        updates[updateCount++] = {uoff, writes[i].value};
                    }
                } else if (writes[i].value != nullptr) {
                    addedNames[addedCount] = writes[i].name;
                    addedVals[addedCount] = writes[i].value;
                    ++addedCount;
                }
            }

            if (updateCount == 0 && addedCount == 0) {
                return currentOc;
            }

            const ProtoShape* newShape = extendShapeBulk(context, oldShape, addedNames, addedCount);
            const proto_ulong newCount = oldCount + addedCount;

            if (newCount <= 4) {
                const ProtoObject* v[4] = {
                    oldCount > 0 ? currentOc->values[0] : nullptr,
                    oldCount > 1 ? currentOc->values[1] : nullptr,
                    oldCount > 2 ? currentOc->values[2] : nullptr,
                    oldCount > 3 ? currentOc->values[3] : nullptr
                };
                for (unsigned i = 0; i < updateCount; ++i) {
                    v[updates[i].offset] = updates[i].value;
                }
                for (unsigned j = 0; j < addedCount; ++j) {
                    v[oldCount + j] = addedVals[j];
                }
                return new(context) ProtoObjectCell(
                    context, currentOc->parent, newShape, v[0], v[1], v[2], v[3]);
            }

            if (newCount <= 24) {
                const ProtoAttrLeafCell* leaves[4] = {nullptr, nullptr, nullptr, nullptr};
                const ProtoObject* leafVals[4][6] = {};
                bool leafDirty[4] = {false, false, false, false};

                if (oldCount <= 4) {
                    for (proto_ulong i = 0; i < oldCount; ++i) {
                        leafVals[0][i] = currentOc->values[i];
                    }
                    if (oldCount > 0) leafDirty[0] = true;
                } else {
                    for (unsigned b = 0; b < 4; ++b) {
                        leaves[b] = static_cast<const ProtoAttrLeafCell*>(currentOc->blocks[b]);
                        if (leaves[b]) {
                            for (unsigned k = 0; k < 6; ++k) leafVals[b][k] = leaves[b]->values[k];
                        }
                    }
                }
                for (unsigned i = 0; i < updateCount; ++i) {
                    const proto_ulong off = updates[i].offset;
                    leafVals[off / 6][off % 6] = updates[i].value;
                    leafDirty[off / 6] = true;
                }
                for (unsigned j = 0; j < addedCount; ++j) {
                    const proto_ulong off = oldCount + j;
                    leafVals[off / 6][off % 6] = addedVals[j];
                    leafDirty[off / 6] = true;
                }
                for (unsigned b = 0; b < 4; ++b) {
                    if (leafDirty[b]) {
                        leaves[b] = new(context) ProtoAttrLeafCell(
                            context,
                            leafVals[b][0], leafVals[b][1], leafVals[b][2],
                            leafVals[b][3], leafVals[b][4], leafVals[b][5]);
                    }
                }
                return new(context) ProtoObjectCell(
                    context, currentOc->parent, newShape,
                    leaves[0], leaves[1], leaves[2], leaves[3]);
            }

            // General case for newCount > 24: apply appends to reach newCount's
            // tree geometry, then apply updates, on the slots alone, and make
            // one object cell of the final shape.  An object cell per step
            // with the final shape would not match it while the steps are
            // below newCount's geometry (values inline under a shape of more
            // than 4 names), and the collector traces such garbage while it
            // is young (AttrSlots).
            AttrSlots slots(currentOc);
            for (unsigned j = 0; j < addedCount; ++j) {
                slots = slotsWithAppended(context, slots, oldCount + j, addedVals[j]);
            }
            for (unsigned i = 0; i < updateCount; ++i) {
                slots = slotsWithValueAt(context, slots, newCount, updates[i].offset, updates[i].value);
            }
            return newObjectCell(context, currentOc->parent, newShape, slots);
        };

        auto* oc = toImpl<const ProtoObjectCell>(this);
        ProtoContext::CriticalSection cs(context);

        if (!oc->isMutableCell()) {
            const ProtoObjectCell* nextOc = applyGroup(oc);
            if (nextOc == oc) {
                return (new(context) ProtoObjectCell(
                    context, oc->parent, oc->shape,
                    oc->rawSlots[0], oc->rawSlots[1], oc->rawSlots[2], oc->rawSlots[3]))->asObject(context);
            }
            return nextOc->asObject(context);
        }

        const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
        const proto_ulong ref = moc->mutable_ref;
        const int shard = ref % context->space->MUTABLE_ROOT_SHARDS;
        int casIteration = 0;
        while (true) {
            ++casIteration;
            ProtoSparseList* oldRoot = nullptr;
            const ProtoObject* storedState = nullptr;
            resolveMutableState(context, ref, &oldRoot, &storedState);

            const ProtoObjectCell* currentOc = nullptr;
            if (storedState != nullptr) {
                if (!proto::isObjectFast(storedState)) return this;
                currentOc = toImpl<const ProtoObjectCell>(storedState);
            } else if (moc->initialState != nullptr) {
                currentOc = moc->initialState;
            } else {
                currentOc = moc;
            }

            const ProtoObjectCell* nextOc = applyGroup(currentOc);
            if (nextOc == currentOc) {
                return this;
            }
            const ProtoObject* newState = nextOc->asObject(context);

            const ProtoSparseList* oldRootSL =
                (oldRoot == nullptr) ? context->newSparseList() : oldRoot;
            ProtoSparseList* newRoot = const_cast<ProtoSparseList*>(
                oldRootSL->setAt(context, ref, newState));
            ProtoSparseList* expected = oldRoot;
            if (globalMutableShards[shard].root.compare_exchange_weak(expected, newRoot)) {
                refreshMutableCache(context, ref, newRoot, newState);
                return this;
            }
            if ((casIteration & 31) == 0) {
                std::this_thread::yield();
            }
        }
    }

    bool ProtoObject::setAttributeIfEqual(ProtoContext* context, const ProtoString* name,
                                          const ProtoObject* expected,
                                          const ProtoObject* newValue) const {
        if (!this || !name) return false;

        {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::SetIfEqual, PROTO_RETURN_ADDRESS());
                const ProtoObject* sym = context->space->symbolTable->intern(
                    context, reinterpret_cast<const ProtoObject*>(name));
                name = reinterpret_cast<const ProtoString*>(sym);
            }
        }

        if (!proto::isObjectFast(this)) return false;
        auto* oc = toImpl<ProtoObjectCell>(this);
        if (!oc->isMutableCell()) return false;

        const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
        const proto_ulong ref = moc->mutable_ref;
        const int shard = ref % context->space->MUTABLE_ROOT_SHARDS;
        AttributeCacheEntry* cache = getShapeCache(context);

        ProtoContext::CriticalSection cs(context);
        int casIteration = 0;
        while (true) {
            ++casIteration;

            ProtoSparseList* oldRoot = nullptr;
            const ProtoObject* storedState = nullptr;
            resolveMutableState(context, ref, &oldRoot, &storedState);

            const ProtoObjectCell* currentOc = nullptr;
            if (storedState != nullptr) {
                if (!proto::isObjectFast(storedState)) return false;
                currentOc = toImpl<const ProtoObjectCell>(storedState);
            } else if (moc->initialState != nullptr) {
                currentOc = moc->initialState;
            } else {
                currentOc = moc;
            }

            const ProtoObject* currentValue = nullptr;
            if (currentOc->shape != nullptr) {
                const proto_long off = findAttributeOffset(cache, currentOc->shape, name);
                if (off >= 0) {
                    currentValue = getValueAt(
                        currentOc, currentOc->shape->count, static_cast<proto_ulong>(off));
                }
            }

            if (currentValue != expected) {
                return false;
            }

            const ProtoObjectCell* nextOc =
                applySingleAttributeWrite(context, cache, currentOc, name, newValue);
            if (nextOc == currentOc && storedState == nullptr) {
                nextOc = new(context) ProtoObjectCell(
                    context, currentOc->parent, currentOc->shape,
                    currentOc->rawSlots[0], currentOc->rawSlots[1],
                    currentOc->rawSlots[2], currentOc->rawSlots[3]);
            }
            const ProtoObject* newState = nextOc->asObject(context);

            const ProtoSparseList* oldRootSL =
                (oldRoot == nullptr) ? context->newSparseList() : oldRoot;
            ProtoSparseList* newRoot = const_cast<ProtoSparseList*>(
                oldRootSL->setAt(context, ref, newState));
            ProtoSparseList* expectedRoot = oldRoot;
            if (globalMutableShards[shard].root.compare_exchange_weak(expectedRoot, newRoot)) {
                refreshMutableCache(context, ref, newRoot, newState);
                return true;
            }
            if ((casIteration & 31) == 0) {
                std::this_thread::yield();
            }
        }
    }

    const ProtoObject* ProtoObject::removeAttribute(ProtoContext* context, const ProtoString* name) const {
        if (!this || !name) return this;

        {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::Remove, PROTO_RETURN_ADDRESS());
                const ProtoObject* sym = context->space->symbolTable->intern(
                    context, reinterpret_cast<const ProtoObject*>(name));
                name = reinterpret_cast<const ProtoString*>(sym);
            }
        }

        if (!proto::isObjectFast(this)) return this;
        auto* oc = toImpl<ProtoObjectCell>(this);
        AttributeCacheEntry* cache = getShapeCache(context);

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
                    if (!proto::isObjectFast(storedState)) return this;
                    currentOc = toImpl<const ProtoObjectCell>(storedState);
                } else if (moc->initialState != nullptr) {
                    currentOc = moc->initialState;
                } else {
                    currentOc = moc;
                }

                if (!currentOc->shape) return this;
                const proto_long off = findAttributeOffset(cache, currentOc->shape, name);
                if (off < 0) return this;
                const proto_ulong uoff = static_cast<proto_ulong>(off);
                if (getValueAt(currentOc, currentOc->shape->count, uoff) == nullptr) {
                    return this;
                }

                const ProtoObjectCell* nextOc = setSlotAt(
                    context, currentOc, currentOc->shape, currentOc->shape->count, uoff, nullptr);
                const ProtoObject* newState = nextOc->asObject(context);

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

        if (!oc->shape) return this;
        const proto_long off = findAttributeOffset(cache, oc->shape, name);
        if (off < 0) return this;
        const proto_ulong uoff = static_cast<proto_ulong>(off);
        if (getValueAt(oc, oc->shape->count, uoff) == nullptr) {
            return this;
        }
        ProtoContext::CriticalSection cs(context);
        return setSlotAt(context, oc, oc->shape, oc->shape->count, uoff, nullptr)->asObject(context);
    }

    const ProtoObject* ProtoObject::getOwnAttributeDirect(ProtoContext* context, const ProtoString* name) const {
        ProtoObjectPointer pa{}; pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) return nullptr;
        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        if (!oc->shape) return nullptr;

        AttributeCacheEntry* cache = getShapeCache(context);
        proto_ulong shapeCount = 0;
        const proto_long off = findAttributeOffset(cache, oc->shape, name, shapeCount);
        if (off < 0) return nullptr;
        return getValueAt(oc, shapeCount, static_cast<proto_ulong>(off));
    }

    const ProtoObject* ProtoObject::hasAttribute(ProtoContext* context, const ProtoString* name) const
    {
        if (!this || !name || !context) return PROTO_FALSE;

        {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::Has, PROTO_RETURN_ADDRESS());
                static const bool s_trust =
                    std::getenv("PROTOCORE_TRUST_SYMBOLS") != nullptr;
                if (s_trust) return PROTO_FALSE;
                const ProtoObject* sym = context->space->symbolTable->lookupByContent(
                    context, reinterpret_cast<const ProtoObject*>(name));
                if (!sym) return PROTO_FALSE;
                name = reinterpret_cast<const ProtoString*>(sym);
            }
        }

        AttributeCacheEntry* cache = getShapeCache(context);
        const ProtoObject* currentPointer = this;
        const ParentLinkImplementation* currentLink = nullptr;

        while (currentPointer) {
            const bool isObj = (reinterpret_cast<uintptr_t>(currentPointer) & PROTO_UL(0x3F)) == POINTER_TAG_OBJECT;
            if (!isObj) {
                const ProtoObject* nextProto = currentPointer->getPrototype(context);
                if (nextProto == currentPointer) break;
                currentPointer = nextProto;
                continue;
            }

            const ProtoObjectCell* ocValue = resolveOwnCell(context, currentPointer);
            if (ocValue->shape != nullptr) {
                const proto_long off = findAttributeOffset(cache, ocValue->shape, name);
                if (off >= 0 && getValueAt(ocValue, ocValue->shape->count, static_cast<proto_ulong>(off)) != nullptr) {
                    return PROTO_TRUE;
                }
            }

            const ParentLinkImplementation* nextLink =
                (currentLink == nullptr) ? ocValue->parent : currentLink->parent;
            if (nextLink && ((uintptr_t)nextLink & 0x3F) == 0) {
                currentPointer = nextLink->object;
                currentLink = nextLink;
            } else {
                currentPointer = nullptr;
                currentLink = nullptr;
            }
        }
        return PROTO_FALSE;
    }

    namespace {
        const ProtoSparseListImplementation* mergeObjectIntoSparseList(
            ProtoContext* context,
            const ProtoSparseListImplementation* attrs,
            const ProtoObjectCell* oc,
            bool overwriteExisting)
        {
            if (!oc || !oc->shape) return attrs;
            const proto_ulong total = oc->shape->count;
            for (const ProtoShape* b = oc->shape; b != nullptr; b = b->nextBlock()) {
                const proto_ulong baseOff = (b->count - 1) & ~PROTO_UL(3);
                for (int i = 3; i >= 0; --i) {
                    const ProtoString* nm = b->names[i];
                    if (!nm) continue;
                    const proto_ulong off = baseOff + static_cast<proto_ulong>(3 - i);
                    const ProtoObject* val = getValueAt(oc, total, off);
                    if (val == nullptr) continue;
                    const proto_ulong key = reinterpret_cast<uintptr_t>(nm);
                    if (overwriteExisting || !attrs || attrs->implGetAt(context, key) == nullptr) {
                        attrs = attrs
                            ? attrs->implSetAt(context, key, val)
                            : new(context) ProtoSparseListImplementation(context, key, val, nullptr, nullptr, false);
                    }
                }
            }
            return attrs;
        }
    }

    const ProtoSparseList* ProtoObject::getAttributes(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) {
            const ProtoObject* prototype = getPrototype(context);
            return prototype ? prototype->getAttributes(context) : context->newSparseList();
        }

        ProtoContext::CriticalSection cs(context);

        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        const ProtoSparseListImplementation* attrs = context->newSparseListImpl();
        attrs = mergeObjectIntoSparseList(context, attrs, oc, true);

        const ParentLinkImplementation* link = oc->parent;
        while (link && ((uintptr_t)link & 0x3F) == 0) {
            auto pl = toImpl<const ParentLinkImplementation>(link);
            if (pl->getType() != CellType::ParentLink) break;

            const ProtoObject* ancestor = pl->getObject(context);
            const ProtoObject* attrSource = ancestor;
            if (!proto::isObjectFast(attrSource)) {
                attrSource = attrSource ? attrSource->getPrototype(context) : nullptr;
            }

            if (attrSource && proto::isObjectFast(attrSource)) {
                const ProtoObjectCell* ancOc = resolveOwnCell(context, attrSource);
                attrs = mergeObjectIntoSparseList(context, attrs, ancOc, false);
            }

            link = pl->getParent(context);
        }

        return attrs ? attrs->asSparseList(context) : context->newSparseList();
    }

    const ProtoSparseList* ProtoObject::getOwnAttributes(ProtoContext* context) const {
        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) return context->newSparseList();

        ProtoContext::CriticalSection cs(context);
        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        const ProtoSparseListImplementation* attrs = context->newSparseListImpl();
        attrs = mergeObjectIntoSparseList(context, attrs, oc, true);
        return attrs ? attrs->asSparseList(context) : context->newSparseList();
    }

    void ProtoObject::processOwnAttributes(
        ProtoContext* context, void* self,
        void (*method)(ProtoContext*, void*, const ProtoString*, const ProtoObject*)) const
    {
        if (!this || !context || !method) return;

        ProtoObjectPointer pa{};
        pa.oid = this;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) return;

        auto oc = toImpl<const ProtoObjectCell>(this);
        const ProtoObject* snapshot = nullptr;
        const ProtoObjectCell* stateOc = oc;
        if (oc->isMutableCell()) {
            const auto* moc = static_cast<const ProtoMutableObjectCell*>(oc);
            const ProtoObject* storedState = resolveMutableSnapshot(context, moc->mutable_ref);
            if (storedState != nullptr) {
                snapshot = storedState;
                stateOc = toImpl<const ProtoObjectCell>(storedState);
            } else if (moc->initialState != nullptr) {
                snapshot = moc->initialState->asObject(context);
                stateOc = moc->initialState;
            }
        }
        if (!stateOc || !stateOc->shape) return;

        WalkPin pin(context, snapshot);

        const proto_ulong total = stateOc->shape->count;
        const ProtoShape* b = stateOc->shape;
        while (b != nullptr) {
            const proto_ulong baseOff = (b->count - 1) & ~PROTO_UL(3);
            const ProtoString* n0 = b->names[0];
            const ProtoString* n1 = b->names[1];
            const ProtoString* n2 = b->names[2];
            const ProtoString* n3 = b->names[3];
            const ProtoShape* nextBlock = b->nextBlock();

            if (n3) {
                const ProtoObject* v = getValueAt(stateOc, total, baseOff + 0);
                if (v != nullptr) method(context, self, n3, v);
            }
            if (n2) {
                const ProtoObject* v = getValueAt(stateOc, total, baseOff + 1);
                if (v != nullptr) method(context, self, n2, v);
            }
            if (n1) {
                const ProtoObject* v = getValueAt(stateOc, total, baseOff + 2);
                if (v != nullptr) method(context, self, n1, v);
            }
            if (n0) {
                const ProtoObject* v = getValueAt(stateOc, total, baseOff + 3);
                if (v != nullptr) method(context, self, n0, v);
            }

            b = nextBlock;
        }
    }

    const ProtoObject* ProtoObject::hasOwnAttribute(ProtoContext* context, const ProtoString* name) const {
        {
            ProtoObjectPointer pa{};
            pa.oid = reinterpret_cast<const ProtoObject*>(name);
            if (pa.op.pointer_tag == POINTER_TAG_STRING && context->space->symbolTable) {
                nonInterned::note(nonInterned::HasOwn, PROTO_RETURN_ADDRESS());
                static const bool s_trust =
                    std::getenv("PROTOCORE_TRUST_SYMBOLS") != nullptr;
                if (s_trust) return PROTO_FALSE;
                const ProtoObject* sym = context->space->symbolTable->lookupByContent(
                    context, reinterpret_cast<const ProtoObject*>(name));
                if (!sym) return PROTO_FALSE;
                name = reinterpret_cast<const ProtoString*>(sym);
            }
        }

        if (!proto::isObjectFast(this)) return PROTO_FALSE;
        const ProtoObjectCell* oc = resolveOwnCell(context, this);
        if (!oc->shape) return PROTO_FALSE;

        AttributeCacheEntry* cache = getShapeCache(context);
        const proto_long off = findAttributeOffset(cache, oc->shape, name);
        if (off < 0) return PROTO_FALSE;
        return context->fromBoolean(
            getValueAt(oc, oc->shape->count, static_cast<proto_ulong>(off)) != nullptr);
    }

} // namespace proto

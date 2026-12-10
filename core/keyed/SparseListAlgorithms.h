/*
 * SparseListAlgorithms.h — internal to protoCore (never installed).
 *
 * The persistent AVL and Small-form algorithms shared by ProtoSparseList
 * (key: unsigned long) and ProtoMap (key: const ProtoObject*).
 * Keys are ordered and compared by their machine word, so both types have
 * one algorithmic implementation.
 *
 * Everything lives in an anonymous namespace: each translation unit gets its
 * own internal-linkage instantiation, so calls stay direct (no PLT) and no
 * symbol is added to libprotoCore's exported interface — exactly the linkage
 * the former file-local helpers in ProtoSparseList.cpp had.
 *
 * Callers wrap every mutator in a ProtoContext::CriticalSection.
 */

#ifndef PROTOCORE_SPARSE_LIST_ALGORITHMS_H
#define PROTOCORE_SPARSE_LIST_ALGORITHMS_H

#include "../../headers/proto_internal.h"
#include <algorithm>
#include <cstdint>

namespace proto::sparse_avl {
namespace {

    inline uintptr_t keyWord(proto_ulong k) { return k; }
    inline uintptr_t keyWord(const ProtoObject* k) { return reinterpret_cast<uintptr_t>(k); }

    template<class Node>
    inline proto_ulong nodeSize(const Node* node) {
        if (!node || (reinterpret_cast<uintptr_t>(node) & 0x3F) != 0) return 0;
        return node->size;
    }

    template<class Node>
    inline int nodeHeight(const Node* node) {
        if (!node || (reinterpret_cast<uintptr_t>(node) & 0x3F) != 0) return 0;
        return node->height;
    }

    template<class Node>
    inline int balanceOf(const Node* node) {
        if (!node || node->isEmpty) return 0;
        return sparse_avl::nodeHeight(node->previous) - sparse_avl::nodeHeight(node->next);
    }

    template<class Node>
    inline const Node* makeEmpty(ProtoContext* context) {
        return new(context) Node(context, typename Node::KeyType{}, nullptr, nullptr, nullptr, true);
    }

    template<class Node>
    const Node* rightRotate(ProtoContext* context, const Node* y) {
        const Node* x = y->previous;
        const Node* t2 = x->next;
        auto* newY = new(context) Node(context, y->key, y->value, t2, y->next, false);
        return new(context) Node(context, x->key, x->value, x->previous, newY, false);
    }

    template<class Node>
    const Node* leftRotate(ProtoContext* context, const Node* x) {
        const Node* y = x->next;
        const Node* t2 = y->previous;
        auto* newX = new(context) Node(context, x->key, x->value, x->previous, t2, false);
        return new(context) Node(context, y->key, y->value, newX, y->next, false);
    }

    template<class Node>
    const Node* rebalance(ProtoContext* context, const Node* node) {
        const int balance = sparse_avl::balanceOf(node);
        if (balance > 1) {                                   // left heavy
            if (sparse_avl::balanceOf(node->previous) < 0) {  // left-right
                const Node* newPrev = sparse_avl::leftRotate(context, node->previous);
                return sparse_avl::rightRotate(context, new(context) Node(context, node->key, node->value, newPrev, node->next, false));
            }
            return sparse_avl::rightRotate(context, node);  // left-left
        }
        if (balance < -1) {                                  // right heavy
            if (sparse_avl::balanceOf(node->next) > 0) {  // right-left
                const Node* newNext = sparse_avl::rightRotate(context, node->next);
                return sparse_avl::leftRotate(context, new(context) Node(context, node->key, node->value, node->previous, newNext, false));
            }
            return sparse_avl::leftRotate(context, node);  // right-right
        }
        return node;
    }

    template<class Node>
    const ProtoObject* getAt(const Node* root, typename Node::KeyType key) {
        const uintptr_t w = sparse_avl::keyWord(key);
        const Node* node = root;
        while (node) {
            if (node->isEmpty) break;
            const uintptr_t nk = sparse_avl::keyWord(node->key);
            if (w < nk) node = node->previous;
            else if (w > nk) node = node->next;
            else return node->value;
        }
        return nullptr;
    }

    template<class Node>
    const Node* removeAt(ProtoContext* context, const Node* self, typename Node::KeyType key);

    // Replaces the value of a key already present by copying the root-to-key
    // path only.  The shape of the tree does not change, so every copied node
    // keeps the size and height of the node it replaces: no sibling is read
    // and nothing is rebalanced.  Sets `absent` (and returns nullptr) when the
    // key is not present, leaving the insert to setAt.  Answers `self` when
    // the key already holds `newValue`.  Requires Node to provide the
    // (context, key, value, previous, next, size, height) constructor.
    template<class Node>
    const Node* replaceValue(ProtoContext* context, const Node* self, typename Node::KeyType key,
                             const ProtoObject* newValue, bool& absent) {
        if (!self || (reinterpret_cast<uintptr_t>(self) & 0x3F) != 0 || self->isEmpty) {
            absent = true;
            return nullptr;
        }
        const uintptr_t w = sparse_avl::keyWord(key);
        const uintptr_t sk = sparse_avl::keyWord(self->key);
        if (w == sk) {
            if (self->value == nullptr) { absent = true; return nullptr; }
            if (self->value == newValue) return self;
            return new(context) Node(context, self->key, newValue, self->previous, self->next,
                                     self->size, self->height);
        }
        const Node* child = w < sk ? self->previous : self->next;
        const Node* newChild = sparse_avl::replaceValue(context, child, key, newValue, absent);
        if (absent) return nullptr;
        if (newChild == child) return self;
        return w < sk
            ? new(context) Node(context, self->key, self->value, newChild, self->next, self->size, self->height)
            : new(context) Node(context, self->key, self->value, self->previous, newChild, self->size, self->height);
    }

    template<class Node>
    const Node* setAt(ProtoContext* context, const Node* self, typename Node::KeyType key, const ProtoObject* newValue) {
        if (newValue == nullptr) return sparse_avl::removeAt(context, self, key);
        if (self->isEmpty) return new(context) Node(context, key, newValue, nullptr, nullptr, false);

        const uintptr_t w = sparse_avl::keyWord(key);
        const uintptr_t sk = sparse_avl::keyWord(self->key);
        const Node* newNode;
        if (w < sk) {
            const Node* newPrev = self->previous
                ? sparse_avl::setAt(context, self->previous, key, newValue)
                : new(context) Node(context, key, newValue, nullptr, nullptr, false);
            newNode = new(context) Node(context, self->key, self->value, newPrev, self->next, false);
        } else if (w > sk) {
            const Node* newNext = self->next
                ? sparse_avl::setAt(context, self->next, key, newValue)
                : new(context) Node(context, key, newValue, nullptr, nullptr, false);
            newNode = new(context) Node(context, self->key, self->value, self->previous, newNext, false);
        } else {
            if (self->value == newValue) return self;
            newNode = new(context) Node(context, self->key, newValue, self->previous, self->next, false);
        }
        return sparse_avl::rebalance(context, newNode);
    }

    template<class Node>
    const Node* findMin(const Node* node) {
        while (node && node->previous && !node->previous->isEmpty) node = node->previous;
        return node;
    }

    template<class Node>
    const Node* removeAt(ProtoContext* context, const Node* self, typename Node::KeyType key) {
        if (self->isEmpty) return self;

        const uintptr_t w = sparse_avl::keyWord(key);
        const uintptr_t sk = sparse_avl::keyWord(self->key);
        const Node* newNode;
        if (w < sk) {
            if (!self->previous) return self;
            const Node* newPrev = sparse_avl::removeAt(context, self->previous, key);
            if (newPrev == self->previous) return self;
            newNode = new(context) Node(context, self->key, self->value, newPrev, self->next, false);
        } else if (w > sk) {
            if (!self->next) return self;
            const Node* newNext = sparse_avl::removeAt(context, self->next, key);
            if (newNext == self->next) return self;
            newNode = new(context) Node(context, self->key, self->value, self->previous, newNext, false);
        } else {
            if (!self->previous || self->previous->isEmpty) {
                if (!self->next || self->next->isEmpty) return sparse_avl::makeEmpty<Node>(context);
                return self->next;
            }
            if (!self->next || self->next->isEmpty) return self->previous;
            const Node* successor = sparse_avl::findMin(self->next);
            const Node* newNext = sparse_avl::removeAt(context, self->next, successor->key);
            newNode = new(context) Node(context, successor->key, successor->value, self->previous, newNext, false);
        }
        return sparse_avl::rebalance(context, newNode);
    }

    //--- Bulk removal (join-based) ---------------------------------------
    //
    // removeSorted removes a sorted, duplicate-free run of keys in one pass:
    // a subtree that holds none of them is kept as it is, one whose every key
    // goes is dropped without allocating, and the surviving parts are joined
    // back into a balanced tree ("Just Join for Parallel Ordered Sets",
    // Blelloch, Ferizovic and Sun). One removeAt per key path-copies the tree
    // once per key; this copies each changed path once. The collector uses it
    // to release the entries of dead mutables from the mutable table.

    template<class Node>
    inline bool isNone(const Node* n) { return !n || n->isEmpty; }

    // A node over `l` and `r`, with an empty child stored as nullptr.
    template<class Node>
    inline const Node* makeNode(ProtoContext* context, typename Node::KeyType k, const ProtoObject* v,
                                const Node* l, const Node* r) {
        return new(context) Node(context, k, v, sparse_avl::isNone(l) ? nullptr : l,
                                 sparse_avl::isNone(r) ? nullptr : r, false);
    }

    // `t` is taller than `r` by two or more: descend t's right spine.
    template<class Node>
    const Node* joinRight(ProtoContext* context, const Node* t, typename Node::KeyType k,
                          const ProtoObject* v, const Node* r) {
        if (sparse_avl::nodeHeight(t) <= sparse_avl::nodeHeight(r) + 1)
            return sparse_avl::makeNode(context, k, v, t, r);
        const Node* nr = sparse_avl::joinRight(context, t->next, k, v, r);
        return sparse_avl::rebalance(context, sparse_avl::makeNode(context, t->key, t->value, t->previous, nr));
    }

    // `t` is taller than `l` by two or more: descend t's left spine.
    template<class Node>
    const Node* joinLeft(ProtoContext* context, const Node* l, typename Node::KeyType k,
                         const ProtoObject* v, const Node* t) {
        if (sparse_avl::nodeHeight(t) <= sparse_avl::nodeHeight(l) + 1)
            return sparse_avl::makeNode(context, k, v, l, t);
        const Node* nl = sparse_avl::joinLeft(context, l, k, v, t->previous);
        return sparse_avl::rebalance(context, sparse_avl::makeNode(context, t->key, t->value, nl, t->next));
    }

    // Every key of `l` < k < every key of `r`; both balanced.
    template<class Node>
    const Node* join(ProtoContext* context, const Node* l, typename Node::KeyType k,
                     const ProtoObject* v, const Node* r) {
        if (sparse_avl::isNone(l)) l = nullptr;
        if (sparse_avl::isNone(r)) r = nullptr;
        const int hl = sparse_avl::nodeHeight(l), hr = sparse_avl::nodeHeight(r);
        if (hl > hr + 1) return sparse_avl::joinRight(context, l, k, v, r);
        if (hr > hl + 1) return sparse_avl::joinLeft(context, l, k, v, r);
        return sparse_avl::makeNode(context, k, v, l, r);
    }

    // Every key of `l` < every key of `r`. nullptr when both are empty.
    template<class Node>
    const Node* join2(ProtoContext* context, const Node* l, const Node* r) {
        if (sparse_avl::isNone(l)) return sparse_avl::isNone(r) ? nullptr : r;
        if (sparse_avl::isNone(r)) return l;
        const Node* last = l;
        while (!sparse_avl::isNone(last->next)) last = last->next;
        const Node* rest = sparse_avl::removeAt(context, l, last->key);
        return sparse_avl::join(context, rest, last->key, last->value, r);
    }

    // Removes the keys in [begin, end) (sorted by keyWord, no duplicates).
    // Answers `node` itself when none of them is present, and nullptr when
    // nothing is left.
    template<class Node>
    const Node* removeSorted(ProtoContext* context, const Node* node,
                             const typename Node::KeyType* begin, const typename Node::KeyType* end) {
        if (begin == end || sparse_avl::isNone(node)) return node;
        const uintptr_t w = sparse_avl::keyWord(node->key);
        const auto* at = std::lower_bound(begin, end, node->key,
            [](typename Node::KeyType a, typename Node::KeyType b) {
                return sparse_avl::keyWord(a) < sparse_avl::keyWord(b);
            });
        const bool hit = at != end && sparse_avl::keyWord(*at) == w;
        const Node* l = sparse_avl::removeSorted(context, node->previous, begin, at);
        const Node* r = sparse_avl::removeSorted(context, node->next, hit ? at + 1 : at, end);
        if (!hit && l == node->previous && r == node->next) return node;
        if (hit) return sparse_avl::join2(context, l, r);
        return sparse_avl::join(context, l, node->key, node->value, r);
    }

    //--- Bulk update (join-based) ----------------------------------------
    //
    // setSorted applies a sorted, duplicate-free run of (key, value) writes
    // in one pass, the update counterpart of removeSorted: a nullptr value
    // removes its key, any other value sets it. A subtree that none of the
    // writes reaches is kept as it is, keys that land in an empty subtree
    // are built into a balanced subtree directly, and the changed parts are
    // joined back. One setAt per key path-copies the tree once per key (and
    // a run of inserts into a fresh tree copies every intermediate tree);
    // this copies each changed path once. ProtoObject::setAttributes uses it
    // to derive a group's new version from the current one.

    // A balanced tree over the non-null entries of [begin, end); nullptr
    // when there are none.
    template<class Node>
    const Node* buildSorted(ProtoContext* context, const typename Node::KeyType* keys,
                            const ProtoObject* const* values, size_t begin, size_t end) {
        // Skip removals at both ends so a run of them builds nothing.
        while (begin < end && values[begin] == nullptr) ++begin;
        while (end > begin && values[end - 1] == nullptr) --end;
        if (begin == end) return nullptr;
        size_t mid = begin + (end - begin) / 2;
        // The pivot must be a real entry; removals in the middle are skipped
        // towards the nearest real entry (one exists: values[begin] != nullptr).
        while (values[mid] == nullptr) --mid;
        const Node* l = sparse_avl::buildSorted<Node>(context, keys, values, begin, mid);
        const Node* r = sparse_avl::buildSorted<Node>(context, keys, values, mid + 1, end);
        return sparse_avl::join(context, l, keys[mid], values[mid], r);
    }

    // Applies the writes in [begin, end) (sorted by keyWord, no duplicates)
    // to `node`. Answers `node` itself when nothing changes, and nullptr when
    // nothing is left.
    template<class Node>
    const Node* setSorted(ProtoContext* context, const Node* node,
                          const typename Node::KeyType* keys, const ProtoObject* const* values,
                          size_t begin, size_t end) {
        if (begin == end) return node;
        if (sparse_avl::isNone(node))
            return sparse_avl::buildSorted<Node>(context, keys, values, begin, end);
        const uintptr_t w = sparse_avl::keyWord(node->key);
        const auto* at = std::lower_bound(keys + begin, keys + end, node->key,
            [](typename Node::KeyType a, typename Node::KeyType b) {
                return sparse_avl::keyWord(a) < sparse_avl::keyWord(b);
            });
        const size_t split = static_cast<size_t>(at - keys);
        const bool hit = split != end && sparse_avl::keyWord(keys[split]) == w;
        const Node* l = sparse_avl::setSorted(context, node->previous, keys, values, begin, split);
        const Node* r = sparse_avl::setSorted(context, node->next, keys, values,
                                              hit ? split + 1 : split, end);
        if (hit && values[split] == nullptr) return sparse_avl::join2(context, l, r);
        const ProtoObject* v = hit ? values[split] : node->value;
        if (l == node->previous && r == node->next && v == node->value) return node;
        return sparse_avl::join(context, l, node->key, v, r);
    }

    // In-order walk; allocates nothing, so it needs no critical section.
    template<class Node, class Fn>
    void inorder(const Node* node, Fn& fn) {
        while (node && !node->isEmpty) {
            sparse_avl::inorder(node->previous, fn);
            fn(node->key, node->value);
            node = node->next;
        }
    }

    template<class Node, class Iter>
    const Iter* iteratorWithQueue(ProtoContext* context, const Node* self, const Iter* queue) {
        if (self->isEmpty) return queue;
        const Node* node = self;
        const Iter* stack = queue;
        while (node && !node->isEmpty) {
            stack = new(context) Iter(context, ITERATOR_NEXT_THIS, node, stack);
            node = node->previous;
        }
        return stack;
    }

    //--- Small inline form.  keyWord(keys[i]) == 0 marks an empty slot. ---

    template<class Small>
    proto_ulong smallCount(const Small* s) {
        proto_ulong c = 0;
        for (unsigned i = 0; i < Small::MAX_INLINE; ++i)
            if (sparse_avl::keyWord(s->keys[i]) != 0) ++c;
        return c;
    }

    template<class Small>
    bool smallHas(const Small* s, typename Small::KeyType key) {
        const uintptr_t w = sparse_avl::keyWord(key);
        if (w == 0) return false;
        for (unsigned i = 0; i < Small::MAX_INLINE; ++i)
            if (sparse_avl::keyWord(s->keys[i]) == w) return true;
        return false;
    }

    template<class Small>
    const ProtoObject* smallGetAt(const Small* s, typename Small::KeyType key) {
        const uintptr_t w = sparse_avl::keyWord(key);
        if (w == 0) return nullptr;
        for (unsigned i = 0; i < Small::MAX_INLINE; ++i)
            if (sparse_avl::keyWord(s->keys[i]) == w) return s->values[i];
        return nullptr;
    }

    template<class Small>
    void sortPairs(typename Small::KeyType* ks, const ProtoObject** vs, unsigned n) {
        for (unsigned i = 1; i < n; ++i) {
            const auto ki = ks[i];
            const ProtoObject* vi = vs[i];
            unsigned j = i;
            while (j > 0 && sparse_avl::keyWord(ks[j - 1]) > sparse_avl::keyWord(ki)) {
                ks[j] = ks[j - 1];
                vs[j] = vs[j - 1];
                --j;
            }
            ks[j] = ki;
            vs[j] = vi;
        }
    }

    template<class Small>
    bool smallPairAt(const Small* s, unsigned i, typename Small::KeyType* outKey, const ProtoObject** outValue) {
        if (i >= Small::MAX_INLINE) return false;
        typename Small::KeyType ks[Small::MAX_INLINE];
        const ProtoObject* vs[Small::MAX_INLINE];
        unsigned n = 0;
        for (unsigned j = 0; j < Small::MAX_INLINE; ++j) {
            if (sparse_avl::keyWord(s->keys[j]) != 0) {
                ks[n] = s->keys[j];
                vs[n] = s->values[j];
                ++n;
            }
        }
        sparse_avl::sortPairs<Small>(ks, vs, n);
        if (i >= n) return false;
        if (outKey) *outKey = ks[i];
        if (outValue) *outValue = vs[i];
        return true;
    }

    template<class Small, class Node>
    const Node* smallPromote(ProtoContext* context, const Small* s) {
        const proto_ulong n = sparse_avl::smallCount(s);
        const Node* avl = sparse_avl::makeEmpty<Node>(context);
        for (unsigned i = 0; i < n; ++i) {
            typename Small::KeyType k;
            const ProtoObject* v;
            if (sparse_avl::smallPairAt(s, i, &k, &v)) avl = sparse_avl::setAt(context, avl, k, v);
        }
        return avl;
    }

    // setAt on a Small (value == nullptr means removeAt).  Returns the tagged
    // handle of a fresh Small, or of an AVL when the result exceeds
    // MAX_INLINE or the key word is 0 (the empty-slot sentinel).
    template<class Small, class Node>
    const ProtoObject* smallSetAt(ProtoContext* context, const Small* small,
                                  typename Small::KeyType key, const ProtoObject* value) {
        using Key = typename Small::KeyType;
        constexpr unsigned M = Small::MAX_INLINE;
        const uintptr_t w = sparse_avl::keyWord(key);

        if (w == 0 && value != nullptr) {
            const Node* avl = sparse_avl::smallPromote<Small, Node>(context, small);
            return sparse_avl::setAt(context, avl, key, value)->implAsObject(context);
        }

        if (value == nullptr) {
            Key ks[M];
            const ProtoObject* vs[M];
            unsigned n = 0;
            for (unsigned i = 0; i < M; ++i) {
                const uintptr_t kw = sparse_avl::keyWord(small->keys[i]);
                if (kw != 0 && kw != w) {
                    ks[n] = small->keys[i];
                    vs[n] = small->values[i];
                    ++n;
                }
            }
            sparse_avl::sortPairs<Small>(ks, vs, n);
            return (new(context) Small(context, n, ks, vs))->implAsObject(context);
        }

        Key ks[M + 1];
        const ProtoObject* vs[M + 1];
        unsigned n = 0;
        bool replaced = false;
        for (unsigned i = 0; i < M; ++i) {
            const uintptr_t kw = sparse_avl::keyWord(small->keys[i]);
            if (kw == 0) continue;
            if (kw == w) {
                ks[n] = key;
                vs[n] = value;
                replaced = true;
            } else {
                ks[n] = small->keys[i];
                vs[n] = small->values[i];
            }
            ++n;
        }
        if (!replaced) {
            ks[n] = key;
            vs[n] = value;
            ++n;
        }
        sparse_avl::sortPairs<Small>(ks, vs, n);
        if (n <= M) return (new(context) Small(context, n, ks, vs))->implAsObject(context);

        const Node* avl = sparse_avl::makeEmpty<Node>(context);
        for (unsigned i = 0; i < n; ++i) avl = sparse_avl::setAt(context, avl, ks[i], vs[i]);
        return avl->implAsObject(context);
    }

}  // anonymous namespace
}  // namespace proto::sparse_avl

#endif  // PROTOCORE_SPARSE_LIST_ALGORITHMS_H

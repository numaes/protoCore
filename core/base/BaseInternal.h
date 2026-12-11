/*
 * base/BaseInternal.h
 *
 * Foundation shared by every family: platform shims, the tagged-pointer
 * union and pointer-tag constants, ExpectedTag/toImpl, CellType and the Cell
 * base class.  It is the seed of the type contract (view 2) of protoCore 4.
 */

#ifndef PROTOCORE_BASE_BASEINTERNAL_H
#define PROTOCORE_BASE_BASEINTERNAL_H

#include "protoCore.h"
#include <thread>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <memory>
#include <string>
#include <algorithm>
#include <climits>
#include <bit>
#include <cstring>
#include <iostream> // For std::cerr and std::abort
#include <vector>
#include <functional>

#include <cstdlib>
#if defined(_WIN32)
#include <cerrno>
#include <malloc.h>
#endif

// Platform shims.  Outside Windows these expand to exactly what the code used
// before; on Windows they supply what the CRT lacks.
#if defined(_MSC_VER) && !defined(__clang__) && (defined(_M_X64) || defined(_M_IX86))
// __builtin_prefetch(p, 1, 1) asks for a low-locality prefetch; SSE has no
// write hint, and _MM_HINT_T2 is its low-locality level.
#include <xmmintrin.h>
#define PROTO_PREFETCH(p) _mm_prefetch(reinterpret_cast<const char*>(p), _MM_HINT_T2)
#elif defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
#include <intrin.h>
#define PROTO_PREFETCH(p) __prefetch(reinterpret_cast<const void*>(p))
#elif defined(_MSC_VER) && !defined(__clang__)
#define PROTO_PREFETCH(p) ((void)0)
#else
#define PROTO_PREFETCH(p) __builtin_prefetch((p), 1, 1)
#endif

namespace proto {
    // Relaxed atomic access to a plain int field (heapSize, maxHeapSize,
    // freeCellsCount).  Their writers hold globalMutex, but heap statistics are
    // also read without it (ProtoSpace::waitForHeapHeadroom's fast path, the
    // conformance library's heap samples), so every write is atomic and every
    // read outside the mutex goes through relaxedLoad.
    // std::atomic_ref where the library has it; Apple's libc++ before LLVM 19
    // does not, and there the compiler's __atomic builtins do the same.
#if defined(__cpp_lib_atomic_ref)
    inline int relaxedLoad(int& v) { return std::atomic_ref<int>(v).load(std::memory_order_relaxed); }
    inline void relaxedStore(int& v, int x) { std::atomic_ref<int>(v).store(x, std::memory_order_relaxed); }
    inline int relaxedFetchAdd(int& v, int x) { return std::atomic_ref<int>(v).fetch_add(x, std::memory_order_relaxed); }
#else
    inline int relaxedLoad(int& v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
    inline void relaxedStore(int& v, int x) { __atomic_store_n(&v, x, __ATOMIC_RELAXED); }
    inline int relaxedFetchAdd(int& v, int x) { return __atomic_fetch_add(&v, x, __ATOMIC_RELAXED); }
#endif

    // Aligned memory that is later released: pair alignedAlloc with
    // alignedFree.  The Windows CRT has no aligned_alloc, and its
    // _aligned_malloc must be released with _aligned_free, not free.
    //
    // `alignment` must be a power of two.  C11/C17 aligned_alloc also
    // requires `size` to be a multiple of `alignment`; anything else is
    // undefined behaviour (glibc tolerates it, AddressSanitizer aborts).  The
    // request is therefore rounded up here, once, for every caller: the
    // block is at least `size` bytes, and callers keep their own logical
    // size.  A zero-byte request is rounded to one alignment unit so the
    // result is always a distinct, freeable block, and a size whose rounding
    // would overflow size_t yields nullptr, like any failed allocation.
    // _aligned_malloc has no size requirement; the same rounding is applied
    // there so both platforms allocate the same number of bytes.
    inline void* alignedAlloc(size_t alignment, size_t size) {
        if (size == 0)
            size = alignment;
        if (size > SIZE_MAX - (alignment - 1))
            return nullptr;
        size = (size + alignment - 1) & ~(alignment - 1);
#if defined(_WIN32)
        return _aligned_malloc(size, alignment);
#else
        return std::aligned_alloc(alignment, size);
#endif
    }
    // Element positions are `int` in the list, tuple and string API
    // (ProtoList::getAt and the impl methods behind it), while sizes are
    // proto_ulong.  Narrowing a size-derived position is exact: a sequence of
    // 2^31 elements would need 2^31 cells of 64 bytes (128 GiB) before it
    // could be indexed out of range.  One named conversion, so every such
    // site says so instead of truncating implicitly.
    inline int toIndex(proto_ulong position) { return static_cast<int>(position); }

    inline void alignedFree(void* p) {
#if defined(_WIN32)
        _aligned_free(p);
#else
        std::free(p);
#endif
    }
}

namespace proto {
    // Cell arenas and perennial cells: aligned memory that is never returned
    // to the system.  posix_memalign where it exists.  Windows has none, and
    // there _aligned_malloc without a matching _aligned_free is correct for
    // memory that is never released.  A protoCore name rather than a global
    // posix_memalign stand-in, so it cannot collide with an embedder's own
    // shim in a translation unit that includes this header.  Unlike
    // aligned_alloc, neither posix_memalign nor _aligned_malloc requires the
    // size to be a multiple of the alignment, so no rounding is needed here
    // (every caller requests whole 64-byte cells regardless).
    inline int alignedArenaAlloc(void** out, size_t alignment, size_t size) {
#if defined(_WIN32)
        *out = _aligned_malloc(size, alignment);
        return *out ? 0 : ENOMEM;
#else
        return ::posix_memalign(out, alignment, size);
#endif
    }
}

#ifdef PROTO_GC_LOCK_TRACE
#include <chrono>
#define GC_LOCK_TRACE(msg) do { \
    auto t = std::chrono::steady_clock::now(); \
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count(); \
    std::cerr << "[gc-lock] " << us << " " << std::this_thread::get_id() << " " << (msg) << "\n"; \
} while(0)
#else
#define GC_LOCK_TRACE(msg) do {} while(0)
#endif

#define THREAD_CACHE_DEPTH 1024
#define MUTABLE_VALUE_CACHE_DEPTH 1024
#define TUPLE_SIZE 4

#define SPACE_STATE_RUNNING 0
#define SPACE_STATE_ENDING 1


namespace proto {
    // Forward Declarations
    class Cell;
    class BigCell;
    struct DirtySegment;
    class ProtoContext;
    class ProtoObjectCell;
    class ProtoMutableObjectCell;
    class ProtoLazyObjectCell;
    class ProtoShape;
    class ProtoShapeIndex;
    class ProtoAttrLeafCell;
    class ProtoAttrBranchCell;
    class ParentLinkImplementation;
    class ProtoListImplementation;
    class ProtoListSmallImplementation;
    class ProtoListRrbImplementation;
    class ProtoListRrbLeaf;
    class ProtoListRrbInner;
    class ProtoListRrbSizes;
    class ProtoListIteratorImplementation;
    class ProtoSparseListImplementation;
    class ProtoSparseListSmallImplementation;
    class ProtoSparseListIteratorImplementation;
    class ProtoMapImplementation;
    class ProtoMapSmallImplementation;
    class ProtoMapIteratorImplementation;
    class ProtoMPSCQueueImplementation;
    class ProtoMPSCQueueNodeImplementation;
    class ProtoMPSCQueueRetainImplementation;
    class ProtoLinkedListNode;
    class ProtoSetImplementation;
    class ProtoSetIteratorImplementation;
    class ProtoMultisetImplementation;
    class ProtoMultisetIteratorImplementation;
    class ProtoTupleImplementation;
    class StringLeafNode;
    class StringInternalNode;
    class ProtoRangeIteratorImplementation;
    class ProtoByteBufferImplementation;
    class ProtoExternalPointerImplementation;
    class ProtoExternalBufferImplementation;
    class ProtoMethodCell;
    class ProtoThreadImplementation;
    class ProtoThreadExtension;
    class LargeIntegerImplementation;
    class DoubleImplementation;
    class Integer;
    class ReturnReference;
    class ProtoTupleIteratorImplementation;
    class ProtoStringIteratorImplementation;
    class TupleDictionary;

    // Pointer Tagging
    union ProtoObjectPointer {
        const ProtoObject *oid;
        void *voidPointer;
        ProtoMethod method;
        const ProtoObjectCell *objectCell;
        const ProtoSparseList *sparseList;
        const ProtoSparseListIterator *sparseListIterator;
        const ProtoList *list;
        const ProtoListIterator *listIterator;
        const ProtoTuple *tuple;
        const ProtoTupleIterator *tupleIterator;
        const ProtoString *string;
        const ProtoStringIterator *stringIterator;
        const ProtoByteBuffer *byteBuffer;
        const ProtoExternalPointer *externalPointer;
        const ProtoExternalBuffer *externalBuffer;
        const ProtoThread *thread;
        const ProtoSet *set;
        const ProtoSetIterator *setIterator;
        const ProtoMultiset *multiset;
        const ProtoMultisetIterator *multisetIterator;
        const LargeIntegerImplementation *largeInteger;
        const DoubleImplementation *protoDouble;
        const ProtoMethodCell *methodCellImplementation;
        const ProtoObjectCell *objectCellImplementation;
        const ProtoSparseListImplementation *sparseListImplementation;
        const ProtoSparseListSmallImplementation *sparseListSmallImplementation;
        const ProtoSparseListIteratorImplementation *sparseListIteratorImplementation;
        const ProtoMap *map;
        const ProtoMapImplementation *mapImplementation;
        const ProtoMapSmallImplementation *mapSmallImplementation;
        const ProtoMPSCQueue *mpscQueue;
        const ProtoLinkedList *linkedList;
        const ProtoLinkedListNode *linkedListNode;
        const ProtoMPSCQueueImplementation *mpscQueueImplementation;
        const ProtoListImplementation *listImplementation;
        const ProtoListSmallImplementation *listSmallImplementation;
        const ProtoListIteratorImplementation *listIteratorImplementation;
        const ProtoTupleImplementation *tupleImplementation;
        const StringLeafNode *stringLeafNode;                   // POINTER_TAG_STRING_LEAF_NODE
        const StringInternalNode *stringInternalNode;           // POINTER_TAG_STRING_INTERNAL_NODE
        const ProtoRangeIteratorImplementation *rangeIteratorImplementation;
        const ProtoStringIteratorImplementation* stringIteratorImplementation;
        const ProtoTupleIteratorImplementation* tupleIteratorImplementation;
        const ProtoByteBufferImplementation *byteBufferImplementation;
        const ProtoExternalPointerImplementation *externalPointerImplementation;
        const ProtoExternalBufferImplementation *externalBufferImplementation;
        const ProtoThreadImplementation *threadImplementation;
        const ProtoSetImplementation *setImplementation;
        const ProtoSetIteratorImplementation *setIteratorImplementation;
        const ProtoMultisetImplementation *multisetImplementation;
        const ProtoMultisetIteratorImplementation *multisetIteratorImplementation;
        const LargeIntegerImplementation *largeIntegerImplementation;
        const DoubleImplementation *doubleImplementation;

        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong value: 54;
        } op;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_long smallInteger: 54;
        } si;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong unicodeValue: 54;
        } unicodeChar;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong booleanValue: 1;
        } booleanValue;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong byteData: 8;
        } byteValue;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong year: 16;
            proto_ulong month: 8;
            proto_ulong day: 8;
        } date;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong timestamp: 54;
        } timestampValue;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_long timedelta: 54;
        } timedeltaValue;
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong hash: 58;
        } asHash;
        /** Inline string UTF-8: byte_count (0..6) in bits 12..10; up to 6 UTF-8 bytes in bits 60..13. */
        struct {
            proto_ulong pointer_tag: 6;
            proto_ulong embedded_type: 4;
            proto_ulong inline_byte_count: 3;   // 0..6 bytes
            proto_ulong inline_utf8_bytes: 48;  // 6 bytes packed (LSB = first byte)
            proto_ulong reserved: 3;
        } inlineString;
    };

// =====================================================================
// Pointer tag layout
// =====================================================================
//
// All Cell-derived types and tagged-pointer primitives are identified by
// the low 6 bits of their handle. Each value below maps 1:1 to a single
// IMPL class — EXCEPT POINTER_TAG_OBJECT (0), which is shared.
//
// Tag 0 (POINTER_TAG_OBJECT) carries SEVEN distinct cell types:
//
//   - ProtoObjectCell        (the user-facing Python/JS object)
//   - ParentLinkImplementation (prototype-chain link node)
//   - ProtoThreadExtension   (per-thread auxiliary state)
//   - ReturnReference        (internal control-flow marker)
//   - TupleDictionary        (internal tuple-keyed lookup helper)
//   - Cell base              (the abstract base; never reached at runtime)
//   - ProtoMapIteratorImplementation (maintainer option D1 = (a):
//     an unboxed C++ iterator handle, PROTOMAP-SPEC.md §7. It is returned only
//     as a raw `const ProtoMapIterator*`, never as a value fed
//     to newChild/addParent/getAttribute, so it can never become reachable
//     from the attribute chain described below.)
//
// All seven occupy 64-byte-aligned cells, so `(uintptr_t)p & 0x3F == 0`
// for any of them. **A bare tag check on POINTER_TAG_OBJECT does NOT
// imply ProtoObjectCell.** Code that needs the distinction must use
// `isObjectFast(p)` (proto_internal.h:isObjectFast) which combines the
// tag check with a virtual `getType()` probe.
//
// The chain walker in `ProtoObject::getAttribute` and the few other
// hot paths that call `toImpl<ProtoObjectCell>(p)` directly rely on a
// narrower invariant: **the chain visits ProtoObjectCells only**, by
// construction (newChild + addParent only ever produce ParentLinks
// whose `object` field is a ProtoObjectCell, and getPrototype on
// non-zero tags returns prototype objects which are themselves
// ProtoObjectCells). The cost paid for this is one virtual call per
// chain step skipped. If you add a new code path that produces a
// non-ProtoObjectCell tag-0 cell reachable from the chain, the
// invariant breaks and crashes appear in `getAttribute` with random
// content read at the `attributes` offset (#92's class of bug).
//
// Audit reference: https://github.com/gamarino/protoPython/blob/main/docs/audits/01-layers.md F1.3.
//
#define POINTER_TAG_OBJECT 0
#define POINTER_TAG_EMBEDDED_VALUE 1
#define POINTER_TAG_LIST 2
#define POINTER_TAG_LIST_ITERATOR 3
#define POINTER_TAG_TUPLE 4
#define POINTER_TAG_TUPLE_ITERATOR 5
#define POINTER_TAG_STRING 6
#define POINTER_TAG_STRING_ITERATOR 7
#define POINTER_TAG_SPARSE_LIST 8
#define POINTER_TAG_SPARSE_LIST_ITERATOR 9
#define POINTER_TAG_BYTE_BUFFER 10
#define POINTER_TAG_EXTERNAL_POINTER 11
#define POINTER_TAG_METHOD 12
#define POINTER_TAG_THREAD 13
#define POINTER_TAG_LARGE_INTEGER 14
#define POINTER_TAG_DOUBLE 15
#define POINTER_TAG_SET 16
#define POINTER_TAG_MULTISET 17
#define POINTER_TAG_SET_ITERATOR 18
#define POINTER_TAG_MULTISET_ITERATOR 19
#define POINTER_TAG_EXTERNAL_BUFFER 20
#define POINTER_TAG_RANGE_ITERATOR 21
#define POINTER_TAG_SYMBOL            22   // Interned string: a perennial rope root
#define POINTER_TAG_STRING_LEAF_NODE  23   // StringLeafNode (internal AVL leaf)
#define POINTER_TAG_STRING_INTERNAL_NODE 24 // StringInternalNode (internal AVL node)
#define POINTER_TAG_LIST_SMALL          25 // ProtoListSmallImplementation — inline-slot list (size ≤ 5)
#define POINTER_TAG_SPARSE_LIST_SMALL   26 // ProtoSparseListSmallImplementation — inline (key,value) sparse list (size ≤ 3)
#define POINTER_TAG_MAP  27 // ProtoMap handle: AVL node OR Small form, told apart by CellType
#define POINTER_TAG_MPSC_QUEUE 28 // ProtoMPSCQueueImplementation - the lock-free MPSC queue handle
#define POINTER_TAG_LINKED_LIST 29 // ProtoLinkedListNode - the head cell of a ProtoLinkedList (3.3.0)

// ---------------------------------------------------------------------
// Tagged-pointer budget (platform-wide, scarce).
//
//   Pointer tags (6 bits, 64 values):   used 0-29 (30), free 30-63 (34)
//   Embedded types (4 bits, 16 values): used 0, 2, 3, 4, 5 (5),
//                                       free 1, 6-15 (11)
//
// Rules (protoScala/docs/platform/PROTOMAP-SPEC.md §3):
//   1. A new pointer tag or embedded type requires the protoCore
//      maintainer's explicit approval.
//   2. A type takes at most ONE tag, for its public handle.  Internal cells
//      (tree nodes, inline forms, iterators never exposed as words) are told
//      apart by CellType through Cell::getType(), which is not scarce.
//   3. Language-level encodings reuse existing encodings (e.g. a
//      SmallInteger word carrying a hash) and never claim a tag.
//
// Tag 27 carries two cell types (ProtoMapImplementation and
// ProtoMapSmallImplementation); code that needs the form calls
// getType(), exactly as tag 0 does for its several cell types above.
//
// Tag 28 carries exactly one cell type (ProtoMPSCQueueImplementation).
// Its node and retain cells are internal: they are told apart by
// CellType, are never handed out as ProtoObject* words, and therefore
// take no tag (protoScala/docs/platform/PMQ-SPEC.md, section 4).
//
// Tag 29 carries exactly one cell type (ProtoLinkedListNode); approved by
// the maintainer on 2026-10-25 (docs/specs/2026-10-25-linked-list-design.md,
// decision D1).  Its cursor is a C++ value and takes no tag.
// ---------------------------------------------------------------------

#define EMBEDDED_TYPE_SMALLINT 0
#define EMBEDDED_TYPE_UNICODE_CHAR 2
#define EMBEDDED_TYPE_BOOLEAN 3
#define EMBEDDED_TYPE_INLINE_STRING 4
#define EMBEDDED_TYPE_NONE 5

#define INLINE_STRING_MAX_BYTES 6       // max UTF-8 bytes in embedded pointer
#define INLINE_STRING_BYTE_COUNT_BITS 3

    /** Returns byte count of an inline string pointer (0..6). */
    inline proto_ulong inlineStringByteCount(const ProtoObject* o) {
        ProtoObjectPointer pa{}; pa.oid = o;
        return pa.inlineString.inline_byte_count;
    }

    /** Reads the i-th byte of an inline string (0-indexed, i < inlineStringByteCount). */
    inline uint8_t inlineStringByte(const ProtoObject* o, proto_ulong i) {
        ProtoObjectPointer pa{}; pa.oid = o;
        return static_cast<uint8_t>((pa.inlineString.inline_utf8_bytes >> (i * 8)) & 0xFF);
    }

#define ITERATOR_NEXT_PREVIOUS 0
#define ITERATOR_NEXT_THIS 1
#define ITERATOR_NEXT_NEXT 2

    // Helper to get the name of the type for error messages (compiler-specific, but useful for debugging)
    template<typename T>
    std::string getTypeName() {
#if defined(_MSC_VER) && !defined(__clang__)
        // "class std::basic_string<...> __cdecl proto::getTypeName<T>(void)"
        std::string name = __FUNCSIG__;
        size_t start = name.find("getTypeName<") + 12;
        size_t end = name.rfind(">(");
#else
        std::string name = __PRETTY_FUNCTION__;
        size_t start = name.find("T = ") + 4;
        size_t end = name.find("]", start);
#endif
        return name.substr(start, end - start);
    }

    // Trait to map implementation types to their expected pointer tags
    template<typename T>
    struct ExpectedTag;

    // Specializations for each implementation type
    template<> struct ExpectedTag<const Cell> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<Cell> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };

    template<> struct ExpectedTag<const ParentLinkImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<ParentLinkImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };

    template<> struct ExpectedTag<const ProtoListImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST; };
    template<> struct ExpectedTag<ProtoListImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST; };

    template<> struct ExpectedTag<const ProtoListSmallImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST_SMALL; };
    // The trie form shares POINTER_TAG_LIST with the AVL form; the two are
    // told apart by CellType (ProtoList.cpp, isTrieList).
    template<> struct ExpectedTag<const ProtoListRrbImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST; };
    template<> struct ExpectedTag<ProtoListRrbImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST; };
    template<> struct ExpectedTag<ProtoListSmallImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST_SMALL; };

    template<> struct ExpectedTag<const ProtoSparseListImplementation> { static constexpr proto_ulong value = POINTER_TAG_SPARSE_LIST; };
    template<> struct ExpectedTag<ProtoSparseListImplementation> { static constexpr proto_ulong value = POINTER_TAG_SPARSE_LIST; };

    template<> struct ExpectedTag<const ProtoSparseListSmallImplementation> { static constexpr proto_ulong value = POINTER_TAG_SPARSE_LIST_SMALL; };
    template<> struct ExpectedTag<ProtoSparseListSmallImplementation> { static constexpr proto_ulong value = POINTER_TAG_SPARSE_LIST_SMALL; };

    template<> struct ExpectedTag<const ProtoMapImplementation> { static constexpr proto_ulong value = POINTER_TAG_MAP; };
    template<> struct ExpectedTag<ProtoMapImplementation> { static constexpr proto_ulong value = POINTER_TAG_MAP; };

    template<> struct ExpectedTag<const ProtoMapSmallImplementation> { static constexpr proto_ulong value = POINTER_TAG_MAP; };
    template<> struct ExpectedTag<ProtoMapSmallImplementation> { static constexpr proto_ulong value = POINTER_TAG_MAP; };

    // D1 = (a): the iterator handle is the raw cell address (tag 0,
    // POINTER_TAG_OBJECT), never a boxed ProtoObject word offered to the
    // object model.  See ProtoMapIteratorImplementation::implAsObject.
    template<> struct ExpectedTag<const ProtoMapIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<ProtoMapIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };

    template<> struct ExpectedTag<const ProtoMPSCQueueImplementation> { static constexpr proto_ulong value = POINTER_TAG_MPSC_QUEUE; };
    template<> struct ExpectedTag<ProtoMPSCQueueImplementation> { static constexpr proto_ulong value = POINTER_TAG_MPSC_QUEUE; };

    template<> struct ExpectedTag<const ProtoLinkedListNode> { static constexpr proto_ulong value = POINTER_TAG_LINKED_LIST; };
    template<> struct ExpectedTag<ProtoLinkedListNode> { static constexpr proto_ulong value = POINTER_TAG_LINKED_LIST; };

    // Internal cells of ProtoMPSCQueue (PMQ-SPEC section 4, decision D6): the
    // handle is the raw cell address (tag 0, POINTER_TAG_OBJECT), never a
    // boxed ProtoObject word offered to the object model.  Same discipline
    // as ProtoMapIteratorImplementation above.
    template<> struct ExpectedTag<const ProtoMPSCQueueNodeImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<ProtoMPSCQueueNodeImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<const ProtoMPSCQueueRetainImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<ProtoMPSCQueueRetainImplementation> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };

    template<> struct ExpectedTag<const ProtoSetImplementation> { static constexpr proto_ulong value = POINTER_TAG_SET; };
    template<> struct ExpectedTag<ProtoSetImplementation> { static constexpr proto_ulong value = POINTER_TAG_SET; };

    template<> struct ExpectedTag<const ProtoMultisetImplementation> { static constexpr proto_ulong value = POINTER_TAG_MULTISET; };
    template<> struct ExpectedTag<ProtoMultisetImplementation> { static constexpr proto_ulong value = POINTER_TAG_MULTISET; };

    template<> struct ExpectedTag<const ProtoObjectCell> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };
    template<> struct ExpectedTag<ProtoObjectCell> { static constexpr proto_ulong value = POINTER_TAG_OBJECT; };


    template<> struct ExpectedTag<const ProtoTupleImplementation> { static constexpr proto_ulong value = POINTER_TAG_TUPLE; };
    template<> struct ExpectedTag<ProtoTupleImplementation> { static constexpr proto_ulong value = POINTER_TAG_TUPLE; };

    template<> struct ExpectedTag<const ProtoMethodCell> { static constexpr proto_ulong value = POINTER_TAG_METHOD; };
    template<> struct ExpectedTag<ProtoMethodCell> { static constexpr proto_ulong value = POINTER_TAG_METHOD; };

    template<> struct ExpectedTag<const ProtoThreadImplementation> { static constexpr proto_ulong value = POINTER_TAG_THREAD; };
    template<> struct ExpectedTag<ProtoThreadImplementation> { static constexpr proto_ulong value = POINTER_TAG_THREAD; };
    
    template<> struct ExpectedTag<const ProtoRangeIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_RANGE_ITERATOR; };
    template<> struct ExpectedTag<ProtoRangeIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_RANGE_ITERATOR; };

    template<> struct ExpectedTag<const DoubleImplementation> { static constexpr proto_ulong value = POINTER_TAG_DOUBLE; };
    template<> struct ExpectedTag<DoubleImplementation> { static constexpr proto_ulong value = POINTER_TAG_DOUBLE; };

    template<> struct ExpectedTag<const LargeIntegerImplementation> { static constexpr proto_ulong value = POINTER_TAG_LARGE_INTEGER; };
    template<> struct ExpectedTag<LargeIntegerImplementation> { static constexpr proto_ulong value = POINTER_TAG_LARGE_INTEGER; };

    template<> struct ExpectedTag<const ProtoByteBufferImplementation> { static constexpr proto_ulong value = POINTER_TAG_BYTE_BUFFER; };
    template<> struct ExpectedTag<ProtoByteBufferImplementation> { static constexpr proto_ulong value = POINTER_TAG_BYTE_BUFFER; };

    template<> struct ExpectedTag<const ProtoExternalPointerImplementation> { static constexpr proto_ulong value = POINTER_TAG_EXTERNAL_POINTER; };
    template<> struct ExpectedTag<ProtoExternalPointerImplementation> { static constexpr proto_ulong value = POINTER_TAG_EXTERNAL_POINTER; };
    template<> struct ExpectedTag<const ProtoExternalBufferImplementation> { static constexpr proto_ulong value = POINTER_TAG_EXTERNAL_BUFFER; };
    template<> struct ExpectedTag<ProtoExternalBufferImplementation> { static constexpr proto_ulong value = POINTER_TAG_EXTERNAL_BUFFER; };

    template<> struct ExpectedTag<const ProtoListIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST_ITERATOR; };
    template<> struct ExpectedTag<ProtoListIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_LIST_ITERATOR; };

    template<> struct ExpectedTag<const ProtoSparseListIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_SPARSE_LIST_ITERATOR; };
    template<> struct ExpectedTag<ProtoSparseListIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_SPARSE_LIST_ITERATOR; };

    template<> struct ExpectedTag<const ProtoSetIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_SET_ITERATOR; };
    template<> struct ExpectedTag<ProtoSetIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_SET_ITERATOR; };

    template<> struct ExpectedTag<const ProtoMultisetIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_MULTISET_ITERATOR; };
    template<> struct ExpectedTag<ProtoMultisetIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_MULTISET_ITERATOR; };

    template<> struct ExpectedTag<const ProtoTupleIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_TUPLE_ITERATOR; };
    template<> struct ExpectedTag<ProtoTupleIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_TUPLE_ITERATOR; };

    template<> struct ExpectedTag<const ProtoStringIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_STRING_ITERATOR; };
    template<> struct ExpectedTag<ProtoStringIteratorImplementation> { static constexpr proto_ulong value = POINTER_TAG_STRING_ITERATOR; };

    template<> struct ExpectedTag<const StringLeafNode> {
        static constexpr proto_ulong value = POINTER_TAG_STRING_LEAF_NODE;
    };
    template<> struct ExpectedTag<StringLeafNode> {
        static constexpr proto_ulong value = POINTER_TAG_STRING_LEAF_NODE;
    };
    template<> struct ExpectedTag<const StringInternalNode> {
        static constexpr proto_ulong value = POINTER_TAG_STRING_INTERNAL_NODE;
    };
    template<> struct ExpectedTag<StringInternalNode> {
        static constexpr proto_ulong value = POINTER_TAG_STRING_INTERNAL_NODE;
    };


    // The new, safe toImpl implementation (non-const)
    //
    // The three tag / alignment / embedded-value checks below are debug
    // assertions: in any correct program every toImpl<X> call site
    // already knows the receiver is of kind X (the type system + the
    // surrounding logic guarantees it). The checks exist to abort early
    // on programmer-introduced confusion, NOT to validate inputs that
    // could legitimately be other types.
    //
    // In release builds (NDEBUG defined) the checks therefore contribute
    // nothing but cost. Profiling on `benchmarks/comparable/fib.st`
    // surfaced `toImpl<ProtoThreadImplementation>` at 5.27 % of total
    // CPU — each `ProtoContext::allocCell()` runs one, plus several more
    // per cycle on the GC / context-switch paths. With NDEBUG gating
    // the function reduces to two loads and an `& ~0x3FUL` mask, which
    // inlines cleanly into the call site.
    //
    // Behaviour change: in release builds, a programmer error that
    // would have aborted with a diagnostic now silently returns a
    // wrong-typed pointer that subsequent code will dereference,
    // crashing or producing garbage. This is the same trade-off the C++
    // standard makes for `assert` — debug builds catch the error early,
    // release builds bet that it doesn't happen. Debug builds keep the
    // diagnostic. Tests run under whatever build type CTest is invoked
    // against (typically Release for CI, Debug for development).
    template<typename Impl, typename Api>
    inline Impl *toImpl(Api *ptr) {
        if (!ptr || reinterpret_cast<const ProtoObject*>(ptr) == PROTO_NONE) {
            return nullptr;
        }

        ProtoObjectPointer p{};
        p.oid = reinterpret_cast<const ProtoObject*>(ptr); // Cast to const ProtoObject* for union access

#ifndef NDEBUG
        proto_ulong actual_tag = p.op.pointer_tag;
        proto_ulong expected_tag = ExpectedTag<Impl>::value;

        // Check for embedded values first, as they are not Cell-derived objects
        if (actual_tag == POINTER_TAG_EMBEDDED_VALUE) {
            std::cerr << "Error: Attempted to convert an embedded value (e.g., small int, boolean) to a Cell-derived type ("
                      << getTypeName<Impl>() << "). Embedded values are not Cell objects." << std::endl;
            std::abort();
        }

        // Check if the actual tag matches the expected tag
        if (actual_tag != expected_tag) {
            std::cerr << "Error: Type mismatch in toImpl conversion. Expected tag " << expected_tag
                      << " for type " << getTypeName<Impl>() << ", but found tag " << actual_tag
                      << " for ProtoObject* " << p.oid << "." << std::endl;
            std::abort();
        }
#endif

        // Clear the tag bits (lower 6 bits) to get the raw pointer to the Cell
        uintptr_t raw_ptr_value = reinterpret_cast<uintptr_t>(p.oid) & ~PROTO_UL(0x3F);

#ifndef NDEBUG
        // Check for 64-byte alignment (lowest 6 bits should be 0)
        if ((raw_ptr_value & PROTO_UL(0x3F)) != 0) {
            std::cerr << "Error: toImpl conversion resulted in an unaligned pointer for type "
                      << getTypeName<Impl>() << ". Raw pointer value: 0x" << std::hex << raw_ptr_value << std::dec
                      << ". Expected 64-byte alignment." << std::endl;
            std::abort();
        }
#endif

        return reinterpret_cast<Impl *>(raw_ptr_value);
    }

    // Overload for const pointers — same NDEBUG-gated debug-assert
    // contract as the non-const overload above.
    template<typename Impl, typename Api>
    inline const Impl *toImpl(const Api *ptr) {
        if (!ptr || reinterpret_cast<const ProtoObject*>(ptr) == PROTO_NONE) {
            return nullptr;
        }

        ProtoObjectPointer p{};
        p.oid = reinterpret_cast<const ProtoObject*>(ptr);

#ifndef NDEBUG
        proto_ulong actual_tag = p.op.pointer_tag;
        proto_ulong expected_tag = ExpectedTag<const Impl>::value; // Use const Impl for expected tag

        // Check for embedded values first, as they are not Cell-derived objects
        if (actual_tag == POINTER_TAG_EMBEDDED_VALUE) {
            std::cerr << "Error: Attempted to convert an embedded value (e.g., small int, boolean) to a Cell-derived type ("
                      << getTypeName<const Impl>() << "). Embedded values are not Cell objects." << std::endl;
            std::abort();
        }

        // Check if the actual tag matches the expected tag
        if (actual_tag != expected_tag) {
            std::cerr << "Error: Type mismatch in toImpl conversion. Expected tag " << expected_tag
                      << " for type " << getTypeName<const Impl>() << ", but found tag " << actual_tag
                      << " for ProtoObject* " << p.oid << "." << std::endl;
            std::abort();
        }

        // Check for 64-byte alignment of the original pointer when tag is OBJECT
        if (actual_tag == POINTER_TAG_OBJECT && (reinterpret_cast<uintptr_t>(p.oid) & PROTO_UL(0x3F)) != 0) {
            std::cerr << "Error: toImpl conversion found an unaligned pointer for type "
                      << getTypeName<const Impl>() << ". Pointer value: 0x" << std::hex << (uintptr_t)p.oid << std::dec
                      << ". Expected 64-byte alignment for tag 0." << std::endl;
            std::abort();
        }
#endif

        // Clear the tag bits (lower 6 bits) to get the raw pointer to the Cell
        uintptr_t raw_ptr_value = reinterpret_cast<uintptr_t>(p.oid) & ~PROTO_UL(0x3F);

        return reinterpret_cast<const Impl *>(raw_ptr_value);
    }

    proto_ulong generate_mutable_ref(ProtoContext* context);
    bool isInteger(const ProtoObject* obj);
    bool isObject(const ProtoObject* obj);
    bool isCell(const ProtoObject* obj);

    // isObjectFast is defined later (after class Cell), once Cell's
    // member layout — in particular getCellTypeRaw() — is visible.

    enum class CellType {
        None,
        Object,
        List,
        Tuple,
        String,
        SparseList,
        Method,
        ExternalPointer,
        ExternalBuffer,
        Thread,
        LargeInteger,
        Double,
        Set,
        Multiset,
        MethodCell,
        SparseListIterator,
        ListIterator,
        TupleIterator,
        StringIterator,
        RangeIterator,
        SetIterator,
        MultisetIterator,
        ReturnReference,
        ParentLink,
        ThreadExtension,
        ByteBuffer,
        TupleDictionary,
        StringLeafNode,
        StringInternalNode,
        ListSmall,
        SparseListSmall,
        Map,
        MapSmall,
        MapIterator,
        MPSCQueue,
        MPSCQueueNode,
        MPSCQueueRetain,
        LinkedList,
        ListRrb,
        ListRrbLeaf,
        ListRrbInner,
        ListRrbSizes,
        MutableObject,
        Shape,
        AttrLeaf,
        AttrBranch,
        ShapeIndex
    };

    class Cell {
    public:
        // Layout:
        //   bit 0       : mark (GC tricolour) — owned EXCLUSIVELY by
        //                 the GC thread.  No mutator path may modify
        //                 it.  This single-writer invariant lets
        //                 setNext below stay a simple load+store
        //                 (no CAS loop) and lets sweep + post-sweep
        //                 unmark be plain atomic ops with no race.
        //   bits 1..5   : reserved, ALWAYS ZERO.  Previously held a
        //                 lazy-filled cached CellType (the now-removed
        //                 getCellTypeRaw scheme); that path fired a
        //                 fetch_or from ANY caller — mutator threads
        //                 included — and raced against sweep's
        //                 load+store setNext on the same word.  The
        //                 lost flag-bit write occasionally clobbered
        //                 the GC's mark bit on a live cell, producing
        //                 the survivor-pen UAF visible as
        //                 "'object' object has no attribute 'check'".
        //                 Removed entirely; isObjectFast falls back to
        //                 the pure tag check, which is sufficient
        //                 because every caller already filters by tag.
        //   bits 6..63  : Cell pointer (low 6 bits zero from 64-byte
        //                 alignment).
        std::atomic<uintptr_t> next_and_flags;

        explicit Cell(ProtoContext *context, Cell *n = nullptr);
        virtual ~Cell() = default;

        virtual CellType getType() const { return CellType::None; }

        /**
         * @brief Finalizer, run by the GC thread during sweep on a cell found
         *        unreachable.
         *
         * Contract: a finalizer only completes an action on an internal or
         * external structure — free an external buffer, run an external
         * pointer's callback, record a number in collector bookkeeping.  It
         * never allocates cells, never publishes to a shared structure with
         * compare-and-swap, never loops over protoCore data and never
         * dereferences other ProtoObject*.  It runs concurrently with the
         * mutators, and `context` is not a context it may allocate through.
         * Work that needs allocation belongs in a collector phase with its
         * own context (see ProtoSpace::gcContext).
         */
        virtual void finalize(ProtoContext *context) const {}

        virtual void
        processReferences(ProtoContext *context, void *self, void (*method)(ProtoContext *, void *, const Cell *)) const;

        virtual proto_ulong getHash(ProtoContext *context) const;

        virtual const ProtoObject* implAsObject(ProtoContext *context) const = 0;

        static void* operator new(size_t size, ProtoContext *context);

        // The placement delete that matches the operator new above.  C++ calls
        // it only when a Cell constructor throws after the allocation
        // succeeded; without a matching form MSVC warns (C4291) that the
        // memory would not be freed.
        // It deliberately does nothing: the cell came from the context's
        // arena (allocCell), never from the system allocator, so there is
        // nothing to return; the cell stays with that arena and its
        // collector, exactly as before this declaration existed.
        static void operator delete(void*, ProtoContext*) noexcept {}
        // Declaring the placement form hides the global one for `delete p`
        // and for the deleting destructors; this keeps them what they were.
        static void operator delete(void* p) noexcept { ::operator delete(p); }

        // Flags: bit 0 is Mark.  mark/unmark use memory_order_relaxed
        // because the GC thread is the only writer to bit 0 (mutators
        // never touch it after the getCellTypeRaw lazy-fill removal,
        // commit 51459ce7), and the GC's own phase ordering provides
        // happens-before for the next read.  isMarked is also relaxed
        // for symmetry; the caller is the GC thread sweeping a
        // segment-captured chain whose flag bits this thread itself
        // wrote earlier in the same cycle.
        inline void mark() { next_and_flags.fetch_or(PROTO_UL(0x1), std::memory_order_relaxed); }
        inline void unmark() { next_and_flags.fetch_and(~PROTO_UL(0x1), std::memory_order_relaxed); }
        inline bool isMarked() const { return (next_and_flags.load(std::memory_order_relaxed) & PROTO_UL(0x1)) != 0; }

        inline Cell* getNext() const { return reinterpret_cast<Cell*>(next_and_flags.load() & ~PROTO_UL(0x3F)); }
        inline void setNext(Cell* n) {
            // Plain load+store.  The mark bit is set/cleared via
            // fetch_or / fetch_and (atomic), and after the
            // getCellTypeRaw lazy-fill removal (commit 51459ce7) the
            // GC is the only writer to flag bits — and only during
            // STW (mark) or after STW with no concurrent setNext on
            // the same cell (sweep operates on segments captured at
            // STW; the cells inside are not touched by mutators
            // until they exit the sweep loop).  Verified empirically:
            // 100/100 pass on bench_binary_trees(10) without the CAS.
            // The 30 % flake the CAS originally protected against
            // (commit bdb63a26) was actually the lazy-fill cross-
            // thread fetch_or, removed two commits later.  See task
            // #28 of the perf investigation plan.
            uintptr_t newPtr = reinterpret_cast<uintptr_t>(n) & ~PROTO_UL(0x3F);
            uintptr_t current = next_and_flags.load(std::memory_order_relaxed);
            next_and_flags.store(newPtr | (current & PROTO_UL(0x3F)),
                                 std::memory_order_release);
        }
        // Use this for uninitialized memory or to reset everything.
        // 2026-05-23 night: the store() default is seq_cst which emits
        // an mfence on x86. Profiling saturation w=8 with `perf record
        // -e cache-misses` pinpointed this very store inside
        // getFreeCells's freelist linkage as the #1 cache-miss site
        // (8 % of samples). The cell being linked is fresh OS memory
        // that no other thread has ever seen, so relaxed ordering is
        // sufficient — no other thread can possibly race the write,
        // and the publish of the chain happens later through a CAS
        // (mutable shard root) or a plain store (per-thread freelist
        // head) that carries its own ordering.
        inline void internalSetNextRaw(Cell* n) {
            // Even in raw mode, we should ensure the pointer part is clean if it carries flags
            next_and_flags.store(reinterpret_cast<uintptr_t>(n) & ~PROTO_UL(0x3F),
                                 std::memory_order_relaxed);
        }
    };

    /** Tag-check + virtual `getType()` to identify a ProtoObjectCell.
     *
     *  Several Cell subclasses share POINTER_TAG_OBJECT (low 6 bits
     *  == 0): the base Cell, ParentLinkImplementation, and
     *  ProtoObjectCell itself.  In hot user-code paths only
     *  ProtoObjectCell reaches isObjectFast, but tests and internal
     *  GC-callback paths sometimes hand it a ParentLink, so the
     *  tag-only check is too permissive — falsely identifying a
     *  ParentLink as an Object causes the caller to dereference its
     *  `attributes` field at the wrong offset.
     *
     *  Replaces the prior `(tag check) + (cached cellType bit
     *  comparison)` two-step.  The cached cellType bits in
     *  next_and_flags were lazy-filled via a fetch_or from any
     *  caller — including mutator threads — which violated the
     *  GC-only flag-bit invariant on next_and_flags and produced
     *  the survivor-pen UAF tracked under path #1.  The cache is
     *  removed; we now pay one virtual `getType()` per call instead.
     *  In hot getAttribute-shaped paths the call is replaced inline
     *  with `(ptr & 0x3F) == POINTER_TAG_OBJECT` because that path
     *  already invariantly visits ProtoObjectCells (see the
     *  getAttribute chain-walk loop in ObjectAttributes.cpp). */
    inline bool isObjectFast(const ProtoObject* obj) {
        if (!obj) return false;
        ProtoObjectPointer pa{}; pa.oid = obj;
        if (pa.op.pointer_tag != POINTER_TAG_OBJECT) return false;
        const CellType t = reinterpret_cast<const Cell*>(obj)->getType();
        return t == CellType::Object || t == CellType::MutableObject;
    }

    /** Bodies of ProtoObject::isCellPointer and ProtoObject::asCellPointer
     *  (protoCore.h), inline for the core translation units that call them
     *  on hot paths (object-cell marking, attribute and parent writes): the
     *  public statics are out of line, and splitting ProtoObject.cpp would
     *  otherwise turn these former same-file calls into real calls. */
    inline bool isCellPointerFast(const ProtoObject* obj) {
        if (!obj) return false;
        ProtoObjectPointer pa{};
        pa.oid = obj;
        return pa.op.pointer_tag != POINTER_TAG_EMBEDDED_VALUE;
    }

    inline const Cell* asCellPointerFast(const ProtoObject* obj) {
        if (!isCellPointerFast(obj)) return nullptr;
        ProtoObjectPointer pa{};
        pa.oid = obj;
        uintptr_t raw = reinterpret_cast<uintptr_t>(pa.voidPointer) & ~PROTO_UL(0x3F);
        return reinterpret_cast<const Cell*>(raw);
    }
}

#endif // PROTOCORE_BASE_BASEINTERNAL_H

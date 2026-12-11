# Technical Analysis: ProtoCore

**Date:** 2026-01-22 · **Last updated:** April 2026  
**Project:** ProtoCore  
**See also:** [DOCUMENTATION.md](DOCUMENTATION.md) for full doc index.
**Type:** Embeddable Dynamic Object System / Runtime
**Language:** C++20

## 1. Executive Summary

ProtoCore is a high-performance, embeddable runtime library written in C++20. It bridges the gap between the flexibility of dynamic, prototype-based object systems (similar to JavaScript or Self) and the raw performance and concurrency of C++. Key features include a GIL-free architecture, true parallelism, immutable-by-default data structures, and a hybrid memory model designed for modern hardware cache locality.

## 2. Architecture & Design Philosophy

The project is built upon four pillars:
1.  **Immutability**: Core data structures are persistent and immutable using structural sharing.
2.  **Hardware-Aware Memory**: Tagged pointers, 64-byte aligned cells, and per-thread arenas.
3.  **Prototype Object Model**: Dynamic inheritance via delegation (prototypes) rather than classes.
4.  **Concurrency**: Designed for multi-core scaling without a Global Interpreter Lock (GIL).

### 2.1 Memory Model

ProtoCore employs a sophisticated memory management strategy:

*   **Tagged Pointers (`ProtoObject*`)**: A 64-bit handle that can represent either an immediate value (SmallInteger, Boolean, **Inline String**) or a pointer to a heap-allocated `Cell`. This avoids allocation for common scalar values and short strings.
*   **Cell-Based Heap**: All heap objects are stored in fixed-size 64-byte `Cell`s. This alignment matches standard CPU cache lines, eliminating false sharing between threads.
*   **Per-Thread Arenas**: Each thread allocates from a local pool, requiring no locks for the vast majority of allocations.
*   **Garbage Collection**: A concurrent Mark-and-Sweep collector with a dedicated GC thread. It uses a "stop-the-world" pause only for scanning roots, followed by concurrent marking/sweeping. It also employs an implicit generational approach by tracking new allocations per `ProtoContext`.

### 2.2 Object Model

*   **Prototypes**: Objects inherit behavior via a prototype chain.
*   **ProtoObjectCell**: The internal representation of an object, containing a `ParentLink` (prototype) and a `ProtoSparseList` (attributes).
*   **Modifiability**: While defaults are immutable, controlled mutation is possible via a thread-safe `mutableRoot` sparse list and atomic compare-and-swap operations.

### 2.3 Data Structures

The library implements persistent data structures to support efficient copy-on-write semantics:

*   **Three-Tier Strings**: `ProtoString` uses a three-tier architecture sharing a uniform public API:
    *   **Embedded** (≤6 UTF-8 bytes): stored directly in the tagged pointer — zero heap allocation, O(1) equality via pointer compare.
    *   **Symbol** (`POINTER_TAG_SYMBOL`): interned via the `SymbolTable`, a lock-free, write-once hash trie. Equal content always returns the same pointer, enabling O(1) equality for attribute keys and identifiers.
    *   **String** (`POINTER_TAG_STRING`): non-interned, heap-allocated. Backed by a persistent AVL tree (`StringLeafNode` / `StringInternalNode`). All operations compose from `strConcat` (O(log N)) and `strSplit` (O(log N)); full traversal is O(N) via byte-offset iterator.
*   **Balanced Trees**: Used for `ProtoList`, `ProtoSparseList`, and heap `ProtoString` to guarantee O(log N) structural operations.
*   **Interning**: Tuples are interned via `TupleInterner`, a 64-shard hash table whose entries are perennial GC roots. Strings are interned as Symbols via the `SymbolTable`. Embedded (inline) strings need no interning — pointer equality is content equality by construction.
*   **Sets & Multisets**: Implemented over SparseLists keyed by element hash, each slot holding a bucket of the distinct elements stored under that hash (with their counts, for multisets); elements are compared by pointer identity.

## 3. Codebase Structure

The project follows a clean separation between public API and internal implementation.

### 3.1 Directory Layout

*   `core/`: Contains the implementation files (`.cpp`) for all logic.
*   `headers/`:
    *   `protoCore.h`: Public API. Defines opaque handles and trampoline methods.
    *   `core/<family>/<Family>Internal.h`: Internal implementation details (`*Implementation` classes), one header per type family; not installed.
*   `test/`: Unit tests using Google Test.
*   `performance/`: Benchmarks for threading and data structure performance.
*   `ext/` or `_deps/`: Dependencies managed via CMake.

### 3.2 Key Classes

*   **Runtime**:
    *   `ProtoSpace`: The global runtime environment (GC, interning, thread list, `SymbolTable`).
    *   `ProtoContext`: Per-thread execution state (call stack, local memory arena).
    *   `ProtoThread`: New OS thread wrapper.
    *   `SymbolTable`: the process-wide string interning table, a lock-free, write-once hash trie (no mutex in lookup or insert).
*   **Types**:
    *   `ProtoObject`: Base handle.
    *   `ProtoList`, `ProtoTuple`, `ProtoString`: Collection types.
    *   `SmallInteger`, `LargeInteger`, `Double`: Numeric hierarchy.
    *   `StringLeafNode`, `StringInternalNode`: Internal AVL tree cells for heap strings (64 bytes each).

## 4. Build System

*   **System**: CMake (>= 3.16).
*   **Compiler Config**: strict C++20 requirement (`CMAKE_CXX_STANDARD 20`).
*   **Targets**:
    *   `proto` (Static Library): The core runtime.
    *   `immutable_sharing_benchmark`: Performance validation.
    *   `concurrent_append_benchmark`: Threading validation.
    *   `tests`: Unit test suite (enabled via `enable_testing()`).

## 5. Technology Stack

*   **Language**: C++20 (Concepts, modules support readiness, modern stdlib).
*   **Testing**: Google Test (gtest/gmock).
*   **Documentation**: Doxygen.
*   **Build**: CMake, Make.

## 6. Conclusion and Recommendations

ProtoCore is a robustly architected system suitable for embedding scripting capabilities into performance-critical applications. Its design decisions (tagged pointers, immutability) align with high-frequency trading or real-time simulation requirements where latency and safe concurrency are paramount.

**Recommendations for Contributors:**
*   Adhere strictly to the `headers/protoCore.h` vs `core/<family>/<Family>Internal.h` separation.
*   Use `toImpl` and `as...` helpers for safe type casting.
*   Respect the immutable nature of core types; use the defined mutation APIs only when necessary.

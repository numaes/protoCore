# protoCore: Architectural Design

This document outlines the core architectural principles and design decisions behind the protoCore library. For a full list of documentation, see [DOCUMENTATION.md](DOCUMENTATION.md). It is intended for developers who wish to understand the "why" behind the code, contribute to the project, or learn from its design.

## Core Philosophy

protoCore is built on a set of principles designed to unify performance, flexibility, and concurrent safety:

1.  **Immutability by Default**: Core data structures are immutable to eliminate entire classes of concurrency bugs. Modifications produce new versions via structural sharing (copy-on-write), making parallel code safer and easier to reason about.
2.  **Performance through a Hardware-Aware Memory Model**: The memory model is designed for extreme speed and low latency, using techniques like tagged pointers, per-thread allocation, and cache-line alignment to work *with* the hardware, not against it.
3.  **Flexible Prototype-Based Object Model**: Instead of class hierarchies, protoCore uses an object model based on Lieberman-style prototypes, allowing for dynamic and flexible object composition and inheritance.
4.  **Concurrency as a First-Class Citizen**: The entire system is architected for true, GIL-free parallelism. Safety is derived from the immutable data model, not from complex and error-prone locking.

---

## Implementation Rules

The code base follows these rules:

1.  **Public API vs. Internal Implementation**:
    *   The public-facing API is defined in `headers/protoCore.h`. These classes (e.g., `ProtoObject`, `ProtoList`) are opaque "handles" for users of the library.
    *   The internal implementation classes are defined in the family headers `core/<family>/<Family>Internal.h` (see rule 4) and always have the `Implementation` suffix (e.g., `ProtoListImplementation`). These classes inherit from `Cell` and contain the actual data and logic.
    *   Public API methods are, as a rule, non-virtual "trampoline" functions implemented in `core/`, which delegate the call to the corresponding internal implementation class. The exceptions are the `static inline` helpers for embedders (see "Public Inline Helpers for Embedders" below) and abstract interfaces that embedders implement, such as `ModuleProvider`.

2.  **Casting and Type Conversion**:
    *   To get from a public API object to its internal implementation, always use the `toImpl<...>()` template function. For example: `toImpl<const ProtoListImplementation>(myProtoList)`.
    *   To get from an internal implementation object back to its public API handle, use the `as...()` method (e.g., `myProtoListImpl->asProtoList(context)`).

3.  **Method Naming Convention**:
    *   Public API methods use standard camelCase (e.g., `myList->getSize(context)`).
    *   Internal implementation methods that are part of the public API's implementation are prefixed with `impl` (e.g., `myListImpl->implGetSize(context)`).

4.  **File Structure**:
    *   The code is grouped by type family, one directory per family under `core/`: `base` (tags, `Cell`, `toImpl`, primitives shared by everyone), `gc`, `object`, `numeric`, `external`, `string`, `list`, `keyed`, `concurrent`, `space` and `module`.
    *   Each family declares its internal classes in its own header, `core/<family>/<Family>Internal.h`, which includes `core/base/BaseInternal.h` and only the other family headers it is allowed to (`space` may include `object`). `core/gc/BigCell.h`, the union of every cell type, is the one header that includes all families. There is no umbrella header: a translation unit includes the family headers it uses.
    *   The implementation of a public class `ProtoFoo` and of `ProtoFooImplementation` lives in its family directory, normally `core/<family>/ProtoFoo.cpp`. A large class is split by responsibility instead (for example `core/object/ObjectAttributes.cpp`, `ObjectInheritance.cpp` and `ProtoObject.cpp`; `core/space/ProtoSpace.cpp`, `SpaceCollector.cpp` and `SpaceAllocation.cpp`).
    *   When such a split separates a hot caller from a small callee, the callee moves to a header as an inline function (a family header, or a private header of the family such as `core/object/ObjectMutableState.h`) rather than becoming a call across translation units: the library is built without LTO.
    *   Private headers of a family (e.g. `core/module/ModuleCache.h`, `core/gc/Sweep.h`) are for that family's own files; code outside `core/` uses them only where `scripts/check_internal_headers.py` lists them, with the reason.
    *   These rules are checked by `scripts/check_internal_headers.py`, run by ctest as `static.internal_header_layout`.
    *   All public API class declarations **must** be in `headers/protoCore.h`.

---

## High-Level Architecture

At a high level, the system is composed of a few key entities:

```
+-------------------------------------------------+
|                  ProtoSpace                     |
| (The Global Runtime Environment)                |
|                                                 |
| - Manages the Heap & Garbage Collector (GC)     |
| - Owns the Object Prototypes (List, String...)  |
| - Manages the list of all active threads        |
| - Holds the global interned tuple dictionary    |
| - Owns SymbolTable (lock-free interning trie)   |
|                                                 |
| +--------------------+   +--------------------+ |
| |   ProtoThread 1    |   |   ProtoThread 2    | |
| | (Native OS Thread) |   | (Native OS Thread) | |
| | - Owns a Context   |   | - Owns a Context   | |
| +--------------------+   +--------------------+ |
+-------------------------------------------------+
         |
         | Owns
         v
+-------------------------------------------------+
|                  ProtoContext                   |
| (A Thread's Call Stack & Execution State)       |
|                                                 |
| - Points to the current ProtoSpace              |
| - Tracks the call stack (previous context)      |
| - Holds local variables for the current scope   |
| - Manages a per-thread memory arena             |
+-------------------------------------------------+
```

---

## 1. The Memory Model: Performance and Safety

The memory management system is a cornerstone of protoCore's performance.

> **Sizing a process.** This section describes the mechanisms. How much memory
> a process needs — the size of the perennials, plus the sum of every
> `ProtoSpace`'s *peak* working set, plus all memory not managed by protoCore —
> and where protoCore's responsibility for memory ends, are stated in
> [docs/MemoryModel.md](docs/MemoryModel.md).

### The `ProtoObject*` Handle: Pointer or Immediate Value?

To avoid the overhead of heap allocation for simple values, protoCore uses **tagged pointers**. A 64-bit `ProtoObject*` is not just a pointer; it's a "handle" that can represent either a heap object or an immediate value. The lowest 6 bits of the address, which are always zero for 64-byte-aligned cells, are used as a tag:

*   **If the tag indicates a pointer**, the remaining bits are the memory address of a `Cell` on the heap (e.g., Objects, Lists, SparseLists).
*   **If the tag indicates an embedded value**, the remaining bits store the value directly (e.g., a signed 54-bit integer, a boolean, a Unicode character, or an **Inline String**).

#### Inline Strings (Embedded UTF-8 Pointer)

Strings up to **6 UTF-8 bytes** are stored directly within the 64-bit `ProtoObject*` handle using `POINTER_TAG_EMBEDDED_VALUE` (1) with `EMBEDDED_TYPE_INLINE_STRING` (4). The `inlineString` bitfield packs `inline_byte_count` (3 bits) and up to 48 bits of raw UTF-8 bytes (LSB = first byte), supporting any Unicode content whose encoded form fits in 6 bytes (e.g., up to 6 ASCII characters, 3 two-byte codepoints, or 2 three-byte CJK characters).

Pointer equality implies content equality for inline strings, eliminating the need for hash table lookups on the hot path. This is the single most important optimization for scalar operations: it makes common string comparisons as fast as integer equality and avoids triggering the garbage collector.

### The Memory Arena: Lock-Free, Per-Thread Allocation

*   **Fixed-Size Cells**: All heap-allocated objects reside in 64-byte memory blocks called `Cell`s. This strategy eliminates memory fragmentation and simplifies the allocator. The 64-byte size is chosen to align perfectly with the cache lines of modern CPUs, preventing "false sharing" in concurrent applications.
*   **Per-Thread Arenas**: Each `ProtoThread` maintains its own local pool of free `Cell`s. When an object needs to be allocated, the thread takes a cell from its local pool. This operation is the key to high-speed allocation: it is extremely fast and **requires no global lock**, allowing threads to allocate memory in parallel at full speed with zero contention.
*   **Global Space**: Only when a thread's local pool is exhausted does it request a new, large batch of cells from the global `ProtoSpace`. This amortization strategy minimizes global synchronization.

### The Garbage Collector (GC): Concurrent and Low-Latency

The GC is designed to minimize application pauses.

*   **Dedicated GC Thread**: The GC runs in its own background thread.
*   **Brief Stop-The-World Phase**: The GC requires a short "stop-the-world" pause. During this phase, all application threads are halted so the GC can capture the root set (thread context chains, global objects) and a snapshot of the mutable-shard roots. This is the only moment of significant synchronization.
*   **Concurrent Mark and Sweep**: Once the roots are captured, the application threads resume, and marking, sweeping and bulk unmarking run concurrently. Cells are immutable after construction and all mutable state is reached through the shard snapshot, so the marker traverses a graph that does not change during the cycle (see [docs/GarbageCollector.md](docs/GarbageCollector.md)).
*   **Cooperative GC Safepoints**: To ensure the GC can always reach a Stop-The-World (STW) state, long-running loops in embedders (like a bytecode interpreter) should periodically call `ProtoContext::safepoint()`. This is a low-overhead check (relaxed atomic load) that allows the thread to park if a GC cycle is pending. This prevents "GC starvation" where a single CPU-bound thread stalls the entire system.
*   **Implicit Generational Collection**: The `ProtoContext` object, which represents a function's scope, tracks all new cells allocated within it. When a context is destroyed (i.e., a function returns), it provides its list of newly-allocated cells to the `ProtoSpace`. This acts as a highly efficient, implicit form of generational GC, as most objects are short-lived and can be identified for collection very quickly.

### Unmanaged regions: blocking OS calls without blocking the GC

A cooperative safepoint poll works only when the calling thread is *running
managed code*. A thread suspended inside a blocking OS call — `read`,
`write`, `poll`, `accept`, `sleep`, any syscall that can take arbitrary time
— cannot reach a safepoint until the syscall returns, and the GC's
stop-the-world quorum stalls behind it. Without an explicit opt-out, a
single thread reading from a slow socket can pause every other thread in
the process for the duration of the read.

protoCore exposes a pair of context-level entry points to handle this:

```cpp
ctx->goUnmanaged();           // about to enter an OS call
ssize_t n = ::read(fd, buf, sz);
ctx->returnFromUnmanaged();   // back from the OS call
```

Or, idiomatically, via the RAII helper:

```cpp
{
    ProtoContext::UnmanagedScope u(ctx);
    ssize_t n = ::read(fd, buf, sz);
}   // returnFromUnmanaged() runs on every exit path
```

**Semantics**:

* `goUnmanaged()` increments a per-thread counter on the thread's
  `ProtoThreadExtension`. On the outermost (`0 → 1`) transition the thread
  also pre-registers itself as parked in `parkedThreads`, so the GC's
  quorum check (`parkedThreads >= runningThreads`) succeeds without
  waiting for this thread. After the bump, the GC's condition variable
  is notified — if it was waiting for exactly this thread the wait
  unblocks immediately.

* `returnFromUnmanaged()` decrements the counter. On the outermost
  (`1 → 0`) transition the thread releases its parked slot and, if a
  stop-the-world phase is currently in progress, BLOCKS until it clears
  — exactly like a normal safepoint park. The returning thread cannot
  resume touching `ProtoObject*` while the GC is still scanning roots.

* Calls **nest**. A re-entrant unmanaged region (e.g. a syscall inside a
  callback inside a syscall) increments and decrements the counter; only
  the outermost pair affects `parkedThreads`.

**Invariants while a thread is unmanaged** (counter > 0):

* The thread MUST NOT touch any `ProtoObject*` value — no reads, writes,
  allocations, attribute access, dispatch, or method calls into
  protoCore. The GC may move or reclaim cells without coordinating with
  the thread. Any pointer held across the unmanaged region is UB on
  return.
* The thread MUST NOT call `allocCell`, `setAttribute`, `getAttribute`,
  or any other protoCore API that would either allocate or read live
  state.
* The thread MUST pair every `goUnmanaged()` with a matching
  `returnFromUnmanaged()`. A missed return leaves the thread out of the
  GC quorum permanently — does not corrupt anything, but the quorum
  count will drift off the real running-thread count and STW may
  trigger "early" (correct, but not the steady-state behaviour).
* The thread MAY hold local C++ state across the region — strings,
  integers, file descriptors, anything that is NOT a `ProtoObject*`.
* The RAII helper `ProtoContext::UnmanagedScope` is the recommended
  form; it guarantees the matching return runs even if the OS call's
  surrounding code throws.

**When to use it**:

| Situation | Use `goUnmanaged`? |
|---|---|
| `::read` / `::write` on a possibly-blocking fd | **Yes** |
| `::sleep` / `::nanosleep` | **Yes** |
| `::poll` / `::epoll_wait` / `::select` | **Yes** |
| `::accept` on a listening socket | **Yes** |
| Calling into a third-party C library that may block | **Yes** |
| A tight CPU loop in user bytecode | No — use `safepoint()` instead |
| A short, non-blocking syscall (`::getpid`, fast `::write` to memory) | Optional — the overhead probably exceeds the benefit |
| Inside a protoCore `CriticalSection` (mid tree-build) | **No** — finish the construction first; the contract is that critical sections never block on the GC |

**Implementation note**: the per-thread counter lives on
`ProtoThreadExtension`, not on `ProtoThreadImplementation` — the latter
is a 64-byte `Cell` with no remaining budget. The `extension` pointer is
populated as part of normal thread construction; before the extension
exists (early bootstrap), `goUnmanaged()` / `returnFromUnmanaged()` are
no-ops, so embedders need not guard their call sites.

### The Heap Allocation Limit and Out-of-Memory Detection

*Since 2.10.0 the limits can be set by protoCore itself:
`ProtoSpace::enableAdaptiveHeap()` adjusts the soft limit at the end of every
cycle and treats the hard limit as a process-wide budget, with its own
out-of-memory rule (docs/GarbageCollector.md § "Adaptive heap controller").
What follows is the fixed-limit contract, which `setHeapLimits` keeps.*

By default protoCore grows its `Cell` heap without bound — `getFreeCells` keeps
calling `posix_memalign` and only fails once the OS itself is exhausted. An
embedder can instead impose a budget with `ProtoSpace::setHeapLimits(softCells,
hardCells)` (both counted in `Cell`s; `0` disables a limit, the default). The
feature is fully gated on `maxHeapSize > 0` — with no limit set, the allocator
is bit-for-bit the historical unbounded path.

*   **Hard ceiling**: `heapSize` (Cells obtained from the OS) never crosses
    `maxHeapSize`. `getFreeCells` clamps every OS request to the remaining
    headroom, so at the ceiling a thread keeps running purely on Cells the GC
    reclaims — reclamation moves Cells from live to free *within* the heap, it
    does not shrink `heapSize`.
*   **Soft watermark**: above `softHeapLimit` the allocator does one bounded
    reclaim-wait before growing, biasing steady state toward reclamation.
*   **What a limit does not bound**: perennial (null-context) allocations, the
    other `ProtoSpace`s in the process, and memory not managed by protoCore are
    all outside `heapSize` and therefore outside the ceiling. See
    [docs/MemoryModel.md](docs/MemoryModel.md) § 1.
*   **GC-safe waiting**: a thread that must wait for the GC first leaves the
    running set (`runningThreads--`) so the Stop-The-World quorum is computed
    without it, then waits on a condition variable with `globalMutex` released.
    It never pins the quorum. (`ProtoSpace::waitForHeapHeadroom`.) When it
    rejoins the running set it parks through the park-only path
    (`ProtoThread::synchToGC`, or the equivalent for a context without a
    thread) and never through `ProtoContext::safepoint()`, which would hand the
    context's young generation to the collector: "outermost critical-section
    boundary" means the thread holds no half-built tree *inside protoCore*, but
    native code around it may still hold a structure only in C++ locals and in
    that young chain.
*   **Enforced at critical-section boundaries**: a thread inside a critical
    section (mid tree-build, holding un-anchored cells) must *not* leave the
    running set — that is what keeps a STW cycle from sweeping its in-flight
    cells. So the blocking check runs in the `CriticalSection` constructor, at
    the outermost `0 → 1` depth transition (`ProtoContext::heapLimitCheckpoint`),
    where the thread holds no half-built tree. An allocation that drains the
    pool *inside* a critical section may overshoot by at most one OS batch.
*   **Reliable OOM detection**: out-of-memory is judged by *reclamation*, not by
    the mark-phase live count — a live context's un-submitted young generation
    fills the heap without ever entering `markedList`, so a mark-based count
    would miss it. The GC publishes `reclaimedLastCycle` (Cells swept to the
    freelist) each cycle; when the heap is at its ceiling and two consecutive
    completed cycles each reclaim zero Cells, protoCore invokes
    `outOfMemoryCallback` once (the embedder may free caches) and, if OOM still
    holds, performs a controlled `std::abort()` with a diagnostic. See
    `docs/archive/design-specs/2026-05-22-allocation-limit-oom-design.md`.

### Concurrency Primitives: Recursive Locking

To prevent deadlocks during complex operations (e.g., allocation triggering GC, which then needs to access global metadata), protoCore uses a **Global Reentrant Mutex** (`globalMutex`).
*   **Reentrancy**: The `std::recursive_mutex` allows a single thread to acquire the same lock multiple times without deadlocking. This is essential for the hybrid execution model where high-level operations (like interning or thread creation) may trigger low-level memory management tasks that also require the global lock.
*   **Granularity**: While the system avoids a GIL, the `globalMutex` protects specific global registries (Tuple Dictionary, Thread List) and orchestrates the Stop-The-World phase. String interning uses a separate `SymbolTable`, a lock-free, write-once hash trie: lookups and inserts take no lock at all.

### Keeping ProtoObjects alive across allocation boundaries the GC cannot see

A runtime built on top of protoCore (a JS interpreter, a Python interpreter, a foreign function bridge) often needs to keep a `ProtoObject*` alive across an allocation boundary that the GC cannot see. The canonical examples are an asynchronous callback whose receiver is captured into a C++ lambda registered with an external event loop, and a language symbol (an attribute name, a keyword, a cached literal) that has to outlive every individual context that ever interacts with it.

protoCore offers two complementary mechanisms for this. They cover **different lifetimes** and choosing the right one is part of the embedder's design contract:

#### Mechanism A — Perpetual allocation via `ProtoContext* = nullptr`

When an object is conceptually a permanent fixture of the runtime — a Symbol that will be referenced for the entire lifetime of the process, a per-type prototype, a one-shot canonical constant — allocate it through a **null `ProtoContext`**. The unified `ProtoContext::allocCell()` path falls through to `posix_memalign`: the resulting Cell is *never* enrolled in any thread freelist and *never* added to a context's young-generation chain, so the GC's free-and-recycle machinery cannot see it. It survives forever.

```cpp
const ProtoObject* root = buildRopeFromUTF8(/*ctx=*/nullptr, bytes, len);
// `root` and every Cell of its AVL tree are perpetual.
```

The key property is that *the entire reachable subgraph must be allocated null-context too*: a perpetual root that points to a normal GC-managed Cell is a ticking bomb because the GC sees no path to that child and will reclaim it. In practice this is enforced by passing a single `nullptr` through the construction call chain (`buildRopeFromUTF8` → `buildAVL` → `new(ctx) ...`), since every allocation site in protoCore takes its `ProtoContext*` as a parameter and forwards it.

The canonical user is `SymbolTable::intern`: every interned string (symbol) — including the implicit auto-intern that `ProtoObject::setAttribute` performs on a non-interned heap String — is allocated null-context. There is deliberately no "weak"/collectible symbol variant: a name, once interned, keeps its canonical pointer for the entire lifetime of the process, which is what makes pointer-identity symbol comparison sound. Consequently there is no per-cycle GC scan to mark symbols, and no SymbolTable slot ever points to a Cell that might be reclaimed.

**When to use it**:
* The object is a singleton or a member of a closed, source-bounded set (attribute names, language keywords, type prototypes).
* You can guarantee its entire reachable graph is also null-context.
* You will never need to free it.

**When *not* to use it**:
* The object's lifetime is bounded (for example a few milliseconds for an async callback receiver).
* The object holds references into the regular GC-managed graph (transitive perpetual allocation would explode).
* You need the option to release it explicitly.

#### Mechanism B — `ProtoRootSet` (transient pinning)

For everything that doesn't fit the perpetual case, protoCore exposes `ProtoRootSet`. An embedder calls `ProtoSpace::createRootSet(name)` once at startup, then pins each transient `ProtoObject*` with `add(obj)` and releases it with `remove(handle)`. The set is GC-traced: during the STW root-collection phase the GC iterates every registered set via `ProtoSpace::forEachRootSet` and adds the pinned objects to the same worklist as thread stacks and global registries.

* **Per-embedder isolation.** Each embedder calls `createRootSet` once. Two embedders sharing a `ProtoSpace` never see each other's pins.
* **O(1) pin/unpin.** A flat slot array with a free list of recyclable indices. A short `std::mutex` guards the slot vector; under realistic embedder rates (a few thousand pins/sec) the lock is uncontended.
* **Generational handles.** Each handle carries a 32-bit generation in addition to the slot index, so a stale handle from a freed slot cannot accidentally resolve to a different object after the slot is reused.
* **Lifetime.** The embedder may call `destroyRootSet` explicitly. If it doesn't, `~ProtoSpace` frees any orphans after the GC thread has joined.

```cpp
auto* rs = space->createRootSet("my-runtime-async");
auto handle = rs->add(callback);
event_loop.enqueue([handle, rs]() {
    auto* cb = rs->resolve(handle);
    rs->remove(handle);
    invoke(cb);
});
```

**When to use it**:
* The object's reachability is asynchronous: it must survive a window where no JS-/Python-/embedder-side reference can reach it but a C++ continuation will.
* The transitive reachable graph is GC-managed (so tracing a single root pins the rest).
* You need explicit `add` / `remove`.

#### Decision matrix

| Lifetime | Reachable graph all perpetual? | Mechanism |
|---|---|---|
| Process-perpetual | Yes (or trivially extendable) | NULL `ProtoContext` allocation |
| Bounded async (microseconds to seconds) | Doesn't matter | `ProtoRootSet` |
| Anything in between | — | `ProtoRootSet` (safer; explicit release) |

The two mechanisms are **complementary, not interchangeable**: don't try to release a NULL-context allocation, and don't lean on `ProtoRootSet` for objects that are conceptually language vocabulary.

The full `ProtoRootSet` contract — `add`, `resolve`, `remove`, `forEachRoot`, plus `ProtoSpace::createRootSet` / `destroyRootSet` / `forEachRootSet` — lives in `headers/protoCore.h`.

---

## 2. The Data Model: Immutable and Efficient

All core collection types in protoCore are implemented as persistent, immutable data structures, backed by self-balancing AVL trees. This provides efficient structural sharing and guarantees O(log n) performance for most operations.

* **`ProtoString`** — Three-tier architecture, all tiers sharing a uniform public API:

  * **Tier 1 — Embedded pointer** (`POINTER_TAG_EMBEDDED_VALUE`): strings ≤6 UTF-8 bytes encoded directly in the tagged pointer. Zero heap allocation; pointer equality implies content equality. **This is the canonical form of every spelling of at most 6 UTF-8 bytes, ASCII or not**: every constructor (`createSymbol`, `fromUTF8`, `ProtoContext::fromUTF8String`, `create(list)`, concatenation, slicing) produces it, and the `SymbolTable` never holds such a spelling (since 3.2.0; before, `createSymbol`, `fromUTF8` and `create(list)` inlined ASCII only, so a short non-ASCII name had two pointers).

  * **Tier 2 — Symbol** (`POINTER_TAG_SYMBOL` = 22): interned strings used as identifiers and attribute keys. The handle points at the root of a persistent AVL tree (see "A heap string is its rope root" below). The process-wide **`SymbolTable`** guarantees that equal content always returns the same pointer. Since 3.4.0 it is a **lock-free, write-once hash trie** (before, 64 shards of linked chains, one `std::mutex` each, never resized, so interning slowed with every symbol the process held). The key is the 64-bit FNV-1a content hash (the same over UTF-8 bytes and over a rope's leaves) finished with `fmix64`. The root has 1024 atomic slots (10 hash bits); each deeper node has 64 (6 bits per level, levels 1 to 9). A slot holds nothing, a leaf `{hash, symbol}`, a child node, or, for a full 64-bit hash collision only, a write-once chain of leaves with that hash. The index is perennial like the symbols it holds: nothing is ever removed, so it needs no lock and no reclamation scheme. Published nodes, leaves and chain entries are immutable; a slot changes from empty to a leaf, or from a leaf or chain to a child node, once (a chain slot also by prepending), always by a release compare-and-swap. A **lookup takes no lock**: an acquire load per level, a hash compare, then an in-place comparison of the symbol's rope with the key; it allocates nothing and stores nothing. An **insert** builds the perennial candidate first, then claims an empty slot with a release CAS (or replaces a leaf of another hash with a child node that already holds it, and continues); index memory built for a CAS that lost is freed at once, and a losing candidate symbol is kept reachable on a lock-free stack. The price is memory: sparse 64-slot nodes that never change (98.8 MB of index at 1M symbols, measured for 3.4.0, against roughly 32 MB of list nodes before). Every symbol is **perennial**: `intern` always builds it with a null `ProtoContext`, so it is allocated outside the GC entirely — never marked, never swept, never a root, never evicted — and a name keeps its canonical pointer for the lifetime of the process. Read-only lookups use the non-inserting `lookupByContent()` path, which allocates nothing and takes no lock.

  * **Tier 3 — String** (`POINTER_TAG_STRING` = 6): non-interned heap strings for general text. Same AVL tree cells as Symbol but not deduplicated.

  * **A heap string is its rope root** (3.2.0). The handle of a heap string or a symbol points directly at the root node of its AVL tree; there is no header cell. A string that fits in one leaf is **one Cell**, and every longer string is exactly its tree. Inside the tree, children carry the node tags (`POINTER_TAG_STRING_LEAF_NODE` = 23, `POINTER_TAG_STRING_INTERNAL_NODE` = 24). The handle keeps tag 6 or 22, because `ProtoObject::isStringTagFast` is inlined into embedders and knows only those, so both node types begin with a `node_kind` byte, their first data member (offset 16, right after `Cell`), from which `heapStringRoot()` re-tags the root. `heapStringFromRoot()` is the inverse and allocates nothing. Since the root cell is a node, a string's hash never comes from `Cell::getHash`: `ProtoObject::getHash` hashes every string by content.

  * **Persistent AVL tree** — two 64-byte Cell types:
    * `StringLeafNode`: `node_kind` (with the partial-leaf bit), `byte_count`, `char_count`, up to `MAX_PAYLOAD` (36) UTF-8 bytes, FNV-1a `content_hash`. The builder fills every leaf but the last, so B bytes are `ceil(B / 36)` leaves and `2 * ceil(B / 36) - 1` cells. `processReferences()` is a no-op.
    * `StringInternalNode`: `node_kind`, AVL `height`, `total_chars`, left/right children, `left_chars` (for O(log N) `charAt` navigation), `total_bytes`, `subtree_hash`. `processReferences()` visits both children for GC tracing.

  * **Two primitives** compose all string operations:
    * `strConcat(ctx, a, b)` — O(log |h(a)−h(b)| + 1)
    * `strSplit(ctx, node, char_index)` — O(log N)

  * **Iterators**: `RopeCharacterIterator` (internal, byte-offset based, O(1) amortized per codepoint) and `ProtoStringIteratorImplementation` (public API, leaf-caching, fits in a 64-byte Cell, `hasNext()` is O(1)).

  * **Canonical form, `ProtoString::intern`** (3.2.0): `intern(context)` returns the canonical form of any string: the same pointer for an inline string or a symbol, otherwise the symbol with the same content, looked up from the string itself (no C string is built; no allocation when the spelling is already interned) and interned on first sight. Runtimes intern the attribute names of the source once, at module initialization, with `createSymbol`, and a name computed at run time with `intern` before the access. See [the tutorial](docs/tutorials/strings/01_attribute_names.md).

  * **Auto-interning**: an attribute key is the address of an interned symbol, so the attribute path consults the `SymbolTable` **only for a name that is a non-interned heap string** (`POINTER_TAG_STRING`); a symbol or an inline string is used as it is, with no hash and no table walk. The writes (`setAttribute`, `setAttributes`, `setAttributeIfEqual`) and `removeAttribute` intern such a name (tag 6 → Symbol); the reads (`getAttribute`, `hasAttribute`, `hasOwnAttribute`) use `SymbolTable::lookupByContent()` with no insertion side effects, since a name never interned cannot be an attribute. `getOwnAttributeDirect` does neither: its name must already be canonical. Each such canonicalisation costs a content hash and a trie walk on every call, so a runtime should intern its names once (`createSymbol` at module initialization, `ProtoString::intern` for a name computed at run time). Since 3.4.0 `ProtoSpace::nonInternedNameCounts()` counts these calls per operation and `PROTOCORE_NONINTERNED_NAMES=1` (or `=<file>`) reports the 20 most frequent call sites at process exit, so an embedder can find the sites that pass heap-string names.

* **`ProtoTuple`**: Implemented as a rope of small, fixed-size leaf arrays forming a persistent AVL tree. `ProtoString` no longer uses tuples internally; tuples are interned by `TupleInterner`, so tuples built from the same elements are the same object.

* **`ProtoLinkedList`** (3.3.0): an immutable, collectable singly linked list built at the front, for the sequences a tuple must not be used for because it is perennial: returned values, Lisp lists, kept arguments. A `ProtoLinkedListNode` cell holds `counts` (elements of the cell in bits 0-2, of the whole suffix in bits 3-63), `next` and four slots, filling 64 bytes exactly. The handle is the head cell with `POINTER_TAG_LINKED_LIST` (29), so every suffix is a list. Every cell is full except the head, which holds ((n - 1) mod 4) + 1 elements; every operation keeps that form, so equal lists have the same cell boundaries. `prepend` allocates one cell, `getRest` none or one, n elements take ceil(n / 4) cells; `ProtoLinkedListCursor` walks without allocating. Nothing is interned (`asTuple` gives the interned tuple when identity is needed). The empty list is one perennial cell per process. The prototype is held by `ProtoSpaceImplementation` (`ProtoSpace::impl`) behind accessors and pinned in a root set of the space, so neither the public layout of `ProtoSpace` nor the collector's root scan changes. Design: [docs/specs/2026-10-25-linked-list-design.md](docs/specs/2026-10-25-linked-list-design.md).

* **Interning summary**:
  * **Tuples**: `TupleInterner` (64-shard hash table keyed by size and slot pointers, per-shard mutex). Interned tuples are perennial; the table is a GC root whose entries mark walks outside the STW window. A tuple is therefore for canonical constants and keys; a sequence built per operation is a `ProtoLinkedList` or a `ProtoList`.
  * **Symbols**: `SymbolTable`, a lock-free, write-once hash trie over the content hash (a 1024-slot root, then 64-slot nodes; published nodes and leaves are immutable, so a lookup is acquire loads and an in-place comparison). Holds only spellings longer than 6 UTF-8 bytes.
  * **Inline Strings**: pointer equality is content equality — no interning table needed.
  * **Public entry points**: `ProtoString::createSymbol(context, utf8)` from bytes, `ProtoString::intern(context)` from a string; both return the same canonical pointer for the same content.

*   **Sets & Multisets**:
    *   **`ProtoSet`**: Implemented using a `ProtoSparseList` where keys are element hashes and each value is a bucket: a `ProtoList` of the distinct elements stored under that hash. Membership compares pointers inside the bucket, so colliding elements are all kept and equality is identity (value equality only for tagged immediates). A language with its own equality builds its own sparse-list-of-lists structure and searches it with its own rules. Through 3.4.0 the set kept one element per hash, so distinct elements with equal hashes overwrote each other.
    *   **`ProtoMultiset`**: Implemented like `ProtoSet`: a `ProtoSparseList` keyed by element hash whose values are buckets. A bucket is a `ProtoList` of (element, count) pairs laid out flat, `[e0, c0, e1, c1, ...]`, one pair per distinct element stored under that hash, each count a `SmallInteger`. Lookup compares pointers inside the bucket, so colliding elements keep separate counts and equality is identity (value equality only for tagged immediates). `getSize` is the total of the counts and `getDistinctSize` the number of distinct elements, both O(1); iteration visits each distinct element once, with `nextCount` and `nextHash`. Through 3.4.0 the multiset stored only a count per hash, never the element: colliding elements shared one count and the iterator returned counts.

---

## 3. The Object Model: Prototypes and Controlled Mutability

protoCore implements a flexible and dynamic object model inspired by the Self programming language and JavaScript.

*   **Controlled Mutability (The Sharded Table)**: While the default is immutability, protoCore provides a mechanism for controlled mutation.
    *   **Mutable Identity**: A mutable object handle (`ProtoMutableObjectCell`, `CellType::MutableObject`) holds a unique 64-bit `mutable_ref` ID while keeping `shape == nullptr` so immutable objects (`ProtoObjectCell`, `CellType::Object`) dedicate all four inline slot words to attribute storage.
    *   **Global Side Table**: The ID refers to an entry in the process-global table `globalMutableShards`, organized into **16,384 independent shards** (`kMutableShards`, selected by `mutableShardOf(mutable_ref)`, core/space/SpaceInternal.h). Each slot is a `std::atomic<ProtoSparseList*>`; the table is dense, and the index spreads consecutive refs over different cache lines. The table is shared by every `ProtoSpace` of the process and a ref carries its space's id in its high bits, so an object resolves its own state through any space's context; every space's collector marks the whole table. See [docs/GLOBAL_MUTABLE_TABLE.md](docs/GLOBAL_MUTABLE_TABLE.md). (`ProtoSpace::mutableRoot` remains in the class for its ABI layout and is not read.)
    *   **Lock-Free Mutation**: A "mutation" is a lock-free `compare-and-swap` (CAS) operation on the shard root. This replaces the old immutable snapshot with a new one. Writers conflict only when they update mutables in the same shard.
    *   **Validation via Pointer Equality**: Because shard roots are immutable and newly allocated on change, pointer equality on a shard root guarantees content equality (no ABA problem at the snapshot level).
    *   **Release of Entries**: When a mutable object's handle is collected, its finalizer records the `mutable_ref`, and after sweep the collector removes the entry from its shard (one compare-and-swap per shard, allocating through the collector's own `ProtoSpace::gcContext`). The state is freed in the following cycle. Without `PROTOCORE_GC_REINCLUDE_SURVIVORS` a handle that survives a cycle is never collected, so its entry stays. See [docs/GarbageCollector.md](docs/GarbageCollector.md) § "Phase 5b" and, for embedders, [the mutability model](docs/Structural%20description/architecture/02_mutability_model.md) § "What a Mutable Object Costs, and When It Is Released".

*   **Attribute Storage (`ProtoShape` and $4 \times 6^d$ Value Tree)**:
    *   **Shared Shape (`ProtoShape`)**: An immutable `ProtoObjectCell` (64 bytes) stores `parent`, `shape` (`const ProtoShape*`), and 4 slot words (`values[4]` or `blocks[4]`). Each `ProtoShape` cell (64 bytes) holds `count` (total attributes in the chain), `link` (the older block, or for an indexed block its `ProtoShapeIndex`; see below), and 4 interned symbol pointers `names[4]` filled from `names[3]` down to `names[0]` (unused leading slots are `nullptr`). The slot offset of `b->names[i]` is fixed permanently at `((b->count - 1) & ~3UL) + (3 - i)`, so adding a new attribute at the head (`offset = new_count - 1`) leaves all previous attribute offsets unchanged.
    *   **Name index on long chains (3.6.2)**: Proving that a name is absent from a chain would otherwise read every block, making N adds to one object $O(N^2)$. A block whose first offset `(count - 1) & ~3` is a multiple of `SHAPE_INDEX_STRIDE` (32) and at least `SHAPE_INDEX_FIRST` (64) is *indexed*: its link field points to a `ProtoShapeIndex` cell holding the older block and a persistent AVL map from every older name to its offset. Whether a block is indexed follows from `count`, so `ProtoShape` keeps its 64-byte layout; walkers step with `nextBlock()`. A lookup reads at most 16 blocks before reaching an index (one probe, $O(\log N)$), and each name is inserted into an index once ($O(\log N)$ cells, amortized). Chains of up to 64 names, interned shapes among them, carry no index. The index is not free: every indexed block keeps its own version, so a long chain retains about 4 (1,000 names) to 11 (65,536 names) index-tree cells per name when the names' addresses are in no particular order, against 0.25 cells per name for the shape blocks; the figure grows with $\log N$. And the add that creates an indexed block (the 65th, 97th, ... name) costs about 300 cells against 4 for an ordinary add: shapes past 64 names are private, so objects extending the same large base each pay it, and a mutable write that loses its compare-and-swap pays it again on each retry.
    *   **Dense Value Representation ($4 \times 6^d$)**: When `shape->count <= 4` (depth $d = 0$), the 4 `ProtoObject*` values live inline inside `ProtoObjectCell::values[0..3]` (**0 extra cells**). When `shape->count > 4`, `ProtoObjectCell::blocks[0..3]` point to a tree of 64-byte internal cells (`ProtoAttrBranchCell` with 6 child pointers, `ProtoAttrLeafCell` with 6 `ProtoObject*` values) whose depth $d$ is determined purely by `shape->count` ($d = 1$ for $5 \dots 24$, $d = 2$ for $25 \dots 144$, $d = 3$ for $145 \dots 864$). Accessors for depths $d = 0, 1, 2, 3$ are unrolled with compile-time divisors (`6`, `36`, `216`).
    *   **Cloning with Shared Shape (`newClone` / `clone`)**: `ProtoObject::newClone(context, isMutable)` creates a sibling object sharing `parent`, `shape`, and initial slots in a single 64-byte cell. Subsequent overwrites on existing attributes reuse the same `ProtoShape*` and path-copy only the modified value path, enabling $O(1)$ per-thread shape cache hits across homogeneous object collections (such as trees or graphs).
    *   **Enumerating names**: use **`ProtoObject::processOwnAttributes(context, self, callback)`**, which reports each own attribute as a `(name, value)` pair, passing the canonical symbol for the name — so it compares equal by identity to the symbol the embedder holds, and feeding it back to `getAttribute` returns the same value. It resolves the mutable snapshot exactly as `getAttribute` does, visits own attributes only (never the prototype chain), reports a `PROTO_NONE` value like any other, allocates nothing, and runs the callback **outside** any GC critical section, so the callback may allocate, reach a safepoint and run embedder code. **The visiting order is unspecified.**

---

## 4. The Two-Tier Cache Architecture

To eliminate the cost of shape chain scans and prototype chain walks on hot paths, protoCore implements a two-tier per-thread caching system.

### Tier 1: Mutable Value Cache (Snapshot Resolution)
Every `ProtoThread` carries a 1024-entry `MutableValueCacheEntry` table. This short-circuits the resolution of a mutable ID to its current snapshot.
*   **Key**: `mutable_ref`.
*   **Validation**: The cache stores the `shard_root` pointer at the time of caching. A lookup reloads the current atomic `shard_root`; if it still matches the cached pointer, the `current_value` snapshot is returned in $O(1)$.
*   **Self-Healing**: If another thread CASes the shard root, the pointer equality check fails, forcing an authoritative lookup and a cache refresh.
*   **Not GC roots**: Neither per-thread cache is traced by the collector. Each thread clears both of its caches when it resumes after a stop-the-world (leaving the allocation poll's park, `safepoint()`, `synchToGC()` or a heap-headroom wait, or returning from an unmanaged region), so every entry a lookup sees was written after the last stop-the-world and names only cells that were marked or young then. The lookup path is unchanged. See [docs/GarbageCollector.md](docs/GarbageCollector.md) § "Concurrent Mark Without Barriers", point 7.

### Tier 2: Shape Offset Cache (Attribute Index Resolution)
A 1024-entry `AttributeCacheEntry` table (`THREAD_CACHE_DEPTH`) accelerates attribute offset lookups across all objects sharing a `ProtoShape` (or shape suffix). Each 32-byte entry maps `(shape_block, name) -> (offset, count)`, where `offset` is `0 .. count - 1` when present or `-1` when confirmed absent in that shape chain.
*   **Hash Function**: `((reinterpret_cast<uintptr_t>(shape) >> 6) ^ (reinterpret_cast<uintptr_t>(name) >> 4) ^ (reinterpret_cast<uintptr_t>(name) >> 13) ^ (reinterpret_cast<uintptr_t>(name) >> 21)) % THREAD_CACHE_DEPTH`.
*   **Chain Suffix Caching**: On a miss at the head `shape`, `findAttributeOffset` walks `b = shape; b != nullptr; b = b->next`, checking the cache at each block `b` and recording the resolved offset for every visited block in the prefix. If an object extends a known shape with a new head block, lookups of older attributes hit the cache as soon as they step to `b->next`.
*   **Zero Invalidation on Value Writes**: Because `ProtoShape` cells and interned symbols are immutable, overwriting or removing attribute values never invalidates the shape cache—both `getAttribute` and `setAttribute` reuse cached offsets directly.

### Complexity
| Access Type | Complexity |
| :--- | :--- |
| **Shape cache hit + inline read ($n \le 4$)** | $O(1)$ (0 indirect cells) |
| **Shape cache hit + indirect read ($n > 4$)** | $O(\log_6 N)$ unrolled |
| **Mutable snapshot resolution (cache hit)** | $O(1)$ |

This repository records no benchmark results for these paths; the microbenchmarks in `performance/` (for example `cache_timing_benchmark.cpp` and `microbenchmark_final.cpp`) measure them.

---

## 5. Execution Model and Method Invocation

Execution in protoCore is centered around the `ProtoContext` and the concept of "trampoline" calls.

### Method Invocation Lifecycle

1.  **Lookup**: `ProtoObject::call(context, nextParent, method, self, positionalParameters, keywordParametersDict)` looks up `method` with `getAttribute`, which first searches the object's own attributes.
2.  **Delegation**: If the attribute is not found locally, `getAttribute` searches through the `ParentLink` chain.
3.  **Invocation**: If the value found is a method, `call` invokes its native function (a `ProtoMethod`) with the context, `self`, `nextParent` and the arguments. If it is not a method and the space has a `nonMethodCallback`, that callback handles the call; otherwise `call` returns `PROTO_NONE`.
4.  **Method objects**: `ProtoContext::fromMethod(self, method)` creates a method object, a `ProtoMethodCell` that holds the receiver and the native function and is invoked through `ProtoMethodCell::implInvoke`.

### Errors: one exception type, selected by prototype

A method that fails raises: `context->raise(value)` throws a
`proto::ProtoException` carrying the value, and the caller's handler catches
that one C++ type and selects by the value's prototype chain
(`ProtoException::isInstanceOf`). Every language on protoCore throws and
catches this way, so an error type exported by a module, written in C++ or in
another language, is caught by name everywhere. protoCore's own failures
(integer division by zero, malformed literals, overflow, type mismatch,
arity) are raised through a per-space error factory, which a runtime sets so
that they arrive as the language's own classes. The value is pinned while
the exception is in flight. The type does not derive from `std::exception`:
a C++ library failure is translated into a language error at the runtime's
native-call boundary. Specification: [docs/EXCEPTIONS.md](docs/EXCEPTIONS.md).

### The `ReturnReference` Mechanism

Internally, protoCore uses a special `ReturnReference` cell. This is not exposed to the user but serves as a way for methods to return values through the `ProtoContext` while still being managed by the garbage collector. It ensures that the return value is tracked as a root if a GC cycle occurs exactly during a return operation.

---

### Public Inline Helpers for Embedders
To maximize performance in hot paths (like bytecode dispatchers), `protoCore.h` provides `static inline` helpers that allow embedders to handle the most common cases without cross-DSO function calls:
*   `proto::isSmallInt(obj)` / `proto::asSmallInt(obj)`: tag check and value extraction for signed 54-bit SmallInts.
*   `proto::smallIntInRange(v)` / `proto::makeSmallInt(v)`: range check and encoding of a SmallInt.

`ProtoContext::safepoint()`, declared in `protoCore.h`, is the cooperative GC check for loops that do not allocate. `isObjectFast(obj)`, a tag check for object handles, is internal (`core/base/BaseInternal.h`).

---

## 6. Conclusion: A Synergistic Design

No single feature of protoCore stands alone. The `const`-correct, immutable API is what makes the concurrent GC safe. The tagged-pointer system is what makes the use of `ProtoObject*` as a universal handle performant. The two-tier caching and 256-shard mutable architecture are what enable true, GIL-free concurrency with $O(1)$ amortized access. Together, these elements aim to combine the flexibility of a dynamic language with the performance of C++.

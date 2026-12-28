# protoCore: An Embeddable Dynamic Object System for C++

[![Language](https://img.shields.io/badge/Language-C%2B%2B20-blue.svg)](https://isocpp.org/)
[![Build System](https://img.shields.io/badge/Build-CMake-green.svg)](https://cmake.org/)
[![License](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

**protoCore** is a runtime library written in C++20 that brings prototype-based dynamic objects, of the kind found in JavaScript or Python, to compiled applications. It is built as a shared library and is the object model and runtime kernel of the projects listed under [The protoCore Ecosystem](#the-protocore-ecosystem).

> [!WARNING]
> protoCore is **not production ready**. It is open for community review: architectural feedback, edge-case reports and performance critiques are welcome.

protoCore is intended for developers who embed a scripting layer in a C++ application, configure systems dynamically, or build language runtimes and domain-specific languages. It provides automatic memory management, immutable collections with structural sharing, and native threads without a global interpreter lock.

## Project Status

| Item | Value |
|------|-------|
| Version | 3.7.2 (`project(... VERSION ...)` in [CMakeLists.txt](CMakeLists.txt); ABI soname 5, `libprotoCore.so.5`, unchanged since 3.4.0: an embedder built against 3.4.0 runs unrebuilt, but `ProtoSet` and `ProtoMultiset` changed behaviour in 3.5.0, see [CHANGELOG.md](CHANGELOG.md) and [docs/INSTALLATION.md](docs/INSTALLATION.md)) |
| Status | Open for review; not production ready |
| Test suite | GoogleTest, counted with `ctest -N` in your build directory — 804 cases on Linux at 3.4.0 (2026-10-31). Count it rather than quoting this line: it grows with every fix. |
| Change history | [CHANGELOG.md](CHANGELOG.md) |

### Recent kernel work (2026)

- **Object attributes via shared `ProtoShape` and $4 \times 6^d$ value trees** *(November 2026)*: `ProtoObjectCell` replaces the per-object persistent AVL attribute tree with a singly-linked list of 64-byte `ProtoShape` cells (4 interned attribute names per cell, shared across object versions and `newClone` / `clone` instances) paired with a per-thread `(ProtoShape*, ProtoString*) -> (offset, count)` shape cache and a dense value representation (inline in `ProtoObjectCell::values[0..3]` for $n \le 4$ attributes; a $4 \times 6^d$ tree of 6-slot `ProtoAttrBranchCell` / `ProtoAttrLeafCell` cells for $n > 4$, with unrolled accessors for depths $d = 0, 1, 2, 3$). Immutable attribute updates are 2.0–2.1× faster (31.9 ns and 1 cell at $n = 4$; 48.0 ns and 2 cells at $n = 16$; 71.9 ns and 2.96 cells at $n = 100$, down from 64.3, 97.2 and 152.7 ns), mutable updates are 1.6–3.3× faster, and empty objects allocate 1 cell instead of 2. Design: [docs/superpowers/specs/2026-11-17-object-shape-attributes-design.md](docs/superpowers/specs/2026-11-17-object-shape-attributes-design.md).
- **Lists as RRB trees** *(November 2026, unreleased)*: a list of more than 5 elements is a relaxed radix balanced tree with six slots per cell and an open tail; reads and appends are 2.5–26× faster than the AVL form at 100,000 elements, prepend, insertion, slicing and concatenation 1.2–2.7× slower. Design and measurements: [docs/LIST_RRB_DESIGN.md](docs/LIST_RRB_DESIGN.md).
- **Lock-free symbol table, lock-free walks, teardown that stops running threads** *(October 2026, 3.4.0, ABI break: SOVERSION 5)*: string interning uses a lock-free, write-once hash trie instead of 64 mutex-guarded chains, so interning no longer slows with the number of symbols; `ProtoSparseList::processElements` and the other callback walks hold no critical section across the callback; walk pins take no lock for threads in the space's stop-the-world quorum; `~ProtoSpace` stops threads still running in the space for good; `ProtoContext::pendingRoot` is removed. The new diagnostic `PROTOCORE_NONINTERNED_NAMES` / `ProtoSpace::nonInternedNameCounts()` finds call sites that pass non-interned attribute names. See [CHANGELOG.md](CHANGELOG.md) § 3.4.0.
- **One exception type for every language** *(October 2026, 3.0.0, breaking)*: a language error is a `proto::ProtoException` carrying a value, and a handler selects it by the value's prototype chain, so a module's error types are caught by name in JavaScript, Python, Smalltalk, Scala and Clojure alike; protoCore's own errors arrive as each language's classes through a per-space error factory. See [the specification](docs/EXCEPTIONS.md) and [the tutorials](docs/tutorials/exceptions/README.md), with compiled [examples](examples/exceptions/).
- **One method type, two call forms** *(October 2026, 3.0.0, breaking)*: a method reads its arguments through descriptors, and a caller passes either lists or arrays it owns; the array form allocates nothing. See [the calling convention](docs/CALLING_CONVENTION.md).
- **A parallel sweep** *(October 2026, 2.14.0)*: while mutators wait for heap headroom, helper threads (half the physical cores of a NUMA node by default) sweep beside the collector, and are kept only while they shorten the sweep; the hardware-sensitive parameters (helpers, the sweep's width and prefetch) are configurable. See [the report](docs/reports/2026-10-03-collector-throughput.md).
- **Heap sizing that minimises waits** *(October 2026, 2.13.0)*: the adaptive heap controller grows the soft limit only while the mutators wait and the growth reduces the waits, within the budget, from measured allocation rate and collector throughput; no fitted constant. See [the report](docs/reports/2026-10-03-collector-throughput.md).
- **Collector pacing and a faster sweep** *(October 2026, 2.12.0)*: a cycle is requested before the heap limit is reached (allocation rate × cycle duration, measured), a thread waiting for headroom wakes when cells are published, and the sweep walks several segment chains at once so its cache misses overlap: 2.7–3× cheaper per cell under concurrent allocation. See [the report](docs/reports/2026-10-03-collector-throughput.md).
- **Grouped attribute writes** *(October 2026, 2.11.0)*: `ProtoObject::setAttributes(context, count, names, values)` writes a group of attributes as one new version: one snapshot read and one mutable-table publication for a mutable receiver, atomic to other threads, with the attribute tree built in one pass. Runtimes use it to compile a run of writes to the same object (`o.x = a; o.y = b`) into immutable updates published once. See [the mutability model](docs/Structural%20description/architecture/02_mutability_model.md).
- **Adaptive heap controller** *(October 2026, 2.10.0; calibrated in 2.10.1)*: `ProtoSpace::enableAdaptiveHeap()` replaces a runtime's fixed heap limit. The soft limit that triggers collections starts at 128 MiB, rises while collection stalls the program for more than 5 % of the time but only up to 8 x the live set, never falls below 3 x the live set and never decreases; the hard limit is a process-wide safety cap at 75 % of physical memory or the process memory limit (cgroup, job object). See [docs/GarbageCollector.md](docs/GarbageCollector.md) § "Adaptive heap controller".
- **Concurrent mark** *(May 2026)*: mark, sweep and bulk unmark run outside the stop-the-world window. During the stop-the-world phase the collector copies the mutable-shard roots (16,384 pointers, 128 KB) into a per-cycle snapshot; the marker then traverses that snapshot while application threads keep running. See [docs/GarbageCollector.md](docs/GarbageCollector.md).
- **Inline small sparse lists** *(May 2026)*: `ProtoSparseListSmallImplementation` stores up to three (key, value) pairs in a single 64-byte cell; larger sparse lists use the AVL form. The public `ProtoSparseList` API is unchanged.
- **GC survivor re-chain and per-context submission** *(May 2026, on by default)*: cells that survive a sweep are examined again in later cycles, and a context hands its young cells to the collector once its allocation count crosses `ProtoSpace::maxAllocatedCellsPerContext` (default 10,000 cells, overridable with the `PROTOCORE_GC_CONTEXT_THRESHOLD` environment variable). The CMake option `PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF` disables it. Design: [2026-05-03-gc-survivor-rechain.md](docs/archive/design-specs/2026-05-03-gc-survivor-rechain.md).
- **`ProtoContext::CriticalSection`**: an RAII guard that defers stop-the-world parking while a thread holds newly allocated cells that are not yet attached to a GC root.
- **Heap allocation limit** *(May 2026)*: `ProtoSpace::setHeapLimits(softCells, hardCells)` bounds the heap and enables out-of-memory detection based on reclamation. Design: [2026-05-22-allocation-limit-oom-design.md](docs/archive/design-specs/2026-05-22-allocation-limit-oom-design.md).
- **`getAttribute` returns `PROTO_NONE` for missing attributes** *(May 2026)*; `nullptr` signals invalid input. An attribute can also hold `PROTO_NONE`, so use `hasAttribute` or `hasOwnAttribute` to test for presence.
- **Public inline SmallInt helpers** *(April 2026)*: `proto::isSmallInt`, `proto::asSmallInt`, `proto::smallIntInRange` and `proto::makeSmallInt` in `protoCore.h` let embedders handle SmallInt arithmetic without calling into the shared library.
- **Cooperative safepoint** *(April 2026)*: `ProtoContext::safepoint()` lets CPU-bound loops that do not allocate take part in the stop-the-world handshake.
- **Mutable hot path** *(April 2026)*: mutable state lives in a sharded table (256 shards in April 2026, 16,384 since 3.7.2), and each thread has a 1024-entry cache of current mutable values. Design: [docs/MUTABLE_SHARDING_AND_CACHE_REFACTOR.md](docs/MUTABLE_SHARDING_AND_CACHE_REFACTOR.md).
- **`ProtoLinkedList`** *(October 2026, 3.3.0)*: an immutable, collectable list of cells of four elements, built at the front: one cell per `prepend`, O(1) first, rest and count, a cursor that walks without allocating, and `asTuple` when a canonical value is needed. For returned values, Lisp lists and kept arguments; unlike `ProtoTuple` it is never interned. Additive: a runtime that does not use it sees no change. See [the tutorial](docs/tutorials/linked-list/01_front_built_sequences.md).
- **`ProtoString::intern`** *(October 2026, 3.2.0)*: the canonical form of a string, looked up from the string itself, so a runtime interns a name computed at run time (`obj['a' + '1']`) before the access; source names are interned once at module initialization with `createSymbol`. Every spelling of at most 6 UTF-8 bytes, ASCII or not, is now an inline string whichever constructor builds it. See [the tutorial](docs/tutorials/strings/01_attribute_names.md).
- **Three-tier strings** *(April 2026)*: strings of up to 6 UTF-8 bytes are embedded in the pointer, identifiers are interned symbols in the process-wide `SymbolTable` (a lock-free, write-once hash trie since 3.4.0; 64 mutex-guarded shards before), and other strings are heap strings backed by a persistent AVL tree. Design: [2026-03-31-string-refactoring-design.md](docs/archive/design-specs/2026-03-31-string-refactoring-design.md).

---

## The protoCore Ecosystem

Five language runtimes (protoJS, protoPython, protoScala, protoST, protoClojure) and protoCpp's C++ examples are built on protoCore; protoST, protoScala and protoClojure share their input and output through protoIO.

| Project | Role | Repository |
|---|---|---|
| protoCore | C++20 object model and runtime kernel: immutable structures, concurrent GC, GIL-free threads | https://github.com/numaes/protoCore |
| protoJS | JavaScript runtime on protoCore | https://github.com/gamarino/protoJS |
| protoPython | Python 3 runtime (protopy) and ahead-of-time compiler (protopyc) on protoCore | https://github.com/gamarino/protoPython |
| protoScala | Scala 3 dialect on protoCore: object model, pattern matching, GIL-free actors | https://github.com/gamarino/protoScala |
| protoST | Smalltalk-inspired actor language on protoCore | https://github.com/gamarino/protoST |
| protoClojure | Clojure dialect on protoCore (early stage) | https://github.com/gamarino/protoClojure |
| protoCpp | Examples and benchmarks using protoCore directly from C++ | https://github.com/gamarino/protoCpp |
| protoIO | Shared input and output for the runtimes: files, processes, TCP, UDP, TLS and HTTP/1.1 (used by protoST, protoScala and protoClojure) | https://github.com/gamarino/protoIO |

---

## Quick Start: A "Hello, World" Example

This minimal example creates a list, appends some values, and prints the list size.

```cpp
#include <iostream>
#include "protoCore.h"

int main() {
    // 1. Create the runtime space. Its root context serves the main thread.
    proto::ProtoSpace space;
    proto::ProtoContext* context = space.rootContext;

    // 2. Create objects. Collections are immutable: appendLast returns a new list.
    const proto::ProtoList* list = context->newList();
    list = list->appendLast(context, context->fromUTF8String("Hello"));
    list = list->appendLast(context, context->fromLong(12345));      // SmallInt
    list = list->appendLast(context, context->fromDouble(987.65));   // Double
    list = list->appendLast(context, context->fromLong(1LL << 60));  // LargeInteger

    // 3. Use the objects.
    std::cout << "List size: " << list->getSize(context) << std::endl;
    // Expected output: List size: 4

    return 0;
}
```

When protoCore is part of your CMake build (for example through `add_subdirectory`), link the program with `target_link_libraries(hello PRIVATE protoCore)`; the `protoCore` target adds `headers/` to the include path. For an installed library, see [docs/INSTALLATION.md](docs/INSTALLATION.md).

## Core Features

*   **Dynamic typing in C++**: booleans, strings, lists, tuples, sparse lists, sets, multisets, arbitrary-precision integers (`LargeInteger`) and 64-bit floating-point numbers (`Double`).
*   **Prototype-based inheritance**: an object model based on Lieberman prototypes. Objects inherit directly from one or more parent objects (`newChild`, `addParent`, `setParents`).
*   **Immutable collections**: lists, tuples, strings and sparse lists are immutable. Operations such as `appendLast` or `setAt` return new versions that share unchanged parts with the original.
*   **Concurrency without a global lock**: each `ProtoThread` is a native OS thread, and the runtime has no global interpreter lock. Mutable objects are updated with compare-and-swap on a sharded table.
*   **Automatic memory management**: a concurrent mark-and-sweep garbage collector. A short stop-the-world phase covers only the thread handshake and root capture; marking and sweeping run concurrently with application threads.
*   **Two GC-bridge mechanisms for embedders**: runtimes built on protoCore sometimes need to keep a `ProtoObject*` alive where the GC cannot see it, for example an asynchronous callback receiver captured in a C++ lambda, or a language symbol that must outlive every context. **Perpetual objects** (attribute names, keywords, type prototypes) are allocated with a null `ProtoContext*`: the cell comes from `posix_memalign`, is never enrolled in GC bookkeeping, and lives for the lifetime of the process. **Transient pins** use a `ProtoRootSet` created once with `ProtoSpace::createRootSet`, whose `add` and `remove` calls are O(1) and return generational handles. See [DESIGN.md](DESIGN.md) § "Keeping ProtoObjects alive across allocation boundaries the GC cannot see".
*   **`const`-correct C++ API**: the public API is declared in `headers/protoCore.h`.

## Architectural Highlights

1.  **Immutable-first object model**: operations that "modify" collections produce new versions that share the unchanged parts of the original (structural sharing). Immutability is what lets the collector mark a stable graph while threads run.

2.  **Hardware-aware memory model**:
    *   **Tagged pointers**: small integers (signed 54-bit `SmallInt`), booleans, Unicode characters and inline strings of up to 6 UTF-8 bytes are stored directly in the 64-bit `ProtoObject*` handle, without heap allocation.
    *   **Transparent promotion**: values outside these ranges are promoted to heap objects (`LargeInteger`, `Double`, or strings backed by a persistent AVL tree).
    *   **64-byte cells**: heap objects live in 64-byte `Cell`s allocated with 64-byte alignment, the cache-line size of common CPUs, so each cell occupies exactly one cache line.
    *   **Per-thread caches**: each thread has a 1024-entry attribute cache, read without locks, and a 1024-entry mutable value cache whose hits are validated with a single atomic load of the shard root. Neither cache is a GC root: each thread clears its caches when it resumes after a stop-the-world, so they keep no garbage alive.

3.  **Concurrent garbage collector with a snapshot of mutable state**: a dedicated GC thread runs mark, sweep and bulk unmark concurrently with application threads. protoCore routes all mutable state through one table of 16,384 shards, so the stop-the-world phase captures the roots and a copy of the shard roots, and no write barriers are needed. A write to a mutable object is not free, though: it builds a new version of the object and of its path in the shard (see "What a write costs" in that document). [docs/GarbageCollector.md](docs/GarbageCollector.md) breaks the pause into its components and estimates 30–250 μs for typical workloads; these are per-component estimates, not measured percentiles.

## Performance

This repository does not publish benchmark results. The `performance/` directory contains microbenchmarks (attribute access, cache timing, lists, sparse lists, string concatenation, structural sharing, concurrent appends) that are built with the project; see [Running the benchmarks](#running-the-benchmarks).

The protoCpp repository publishes a dated comparison (2026-06-15) that drives protoCore directly from C++. In whole-process wall time, protoCpp finishes before CPython on the five benchmarks with a same-size CPython measurement (1.04×–2.39× single-threaded, 14.33× on `multithread_cpu` with four threads). On three of those rows CPython's time is dominated by interpreter start-up, and the C++ and Python columns come from different harnesses and runs, so the figures do not isolate workload speed; see https://github.com/gamarino/protoCpp/blob/main/RESULTS.md for the full caveats. In the same measurement the inline SmallInt helpers cut protoCpp wall time by 58.9% on `call_recursion`. The CPython version and build used for that comparison are not recorded.

---

## The Swarm of One

protoCore is designed and maintained by a single architect, Gustavo Marino, working with AI coding agents that draft code, tests and documentation under human review. As of 2026-09-15 the kernel's `core/` and `headers/` directories hold 14,541 lines of C++, and five projects are built on it (see [The protoCore Ecosystem](#the-protocore-ecosystem)).

---

## Building the Project

### Prerequisites

*   **CMake** 3.16 or later
*   A C++ compiler with C++20 support: GCC or Clang on Linux and macOS, MSVC (Visual Studio 2022) on Windows
*   Network access during the first configuration: the test suite downloads GoogleTest 1.14.0 with CMake `FetchContent`

### Compilation

```bash
git clone https://github.com/numaes/protoCore.git
cd protoCore
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

`cmake --build build` builds the shared library, the test executable (`build/test/proto_tests`) and the benchmark executables. To build only the library, add `--target protoCore`.

On Linux the library is `build/libprotoCore.so.<version>` (`3.7.2` as of 2026-12-28), with the links `libprotoCore.so.5` (the soname, `PROTOCORE_ABI_SOVERSION`) and `libprotoCore.so`. On macOS CMake names it `libprotoCore.<version>.dylib`. On Windows the build produces `build/bin/protoCore-5.dll` (the ABI version is in the DLL's name, as it is in the soname) and the import library `build/protoCore.lib`; it is built natively with MSVC (Visual Studio 2022).

What CI runs, on every push to `master` and every pull request (`.github/workflows/ci.yml` for Linux, `cross-platform.yml` for macOS 15 and Windows): for the 3.4.0 release commit, ctest registered 804 cases on Linux, 803 on macOS and 802 on Windows (some cases are built on some platforms only: for example the sweep after a fork is POSIX-only and the job-object memory limit is Windows-only; the counts are those printed by the CI runs). All but 10 gate the build (794 on Linux, 793 on macOS, 792 on Windows), and pass on Linux (Release, AddressSanitizer with leak detection, and ThreadSanitizer), macOS (Apple clang, arm64) and Windows (MSVC x64, Release and Debug). The other 10 are excluded from the gate because their verdict is a clock: seven GoogleTest cases that assert a throughput, a pause time, an elapsed-time budget, where the adaptive heap controller settles or that a paced allocator stops waiting, and the three `conformance.isolate.*` cases whose failure mode is a deadlock caught by a timeout (the list and the reason for each are in `ci.yml`). They still run, serially and without gating, on all three platforms, and a failure there is reported in the run summary. When protoCore is built as a subproject (`add_subdirectory`), the seven GoogleTest cases skip themselves unless `-DPROTOCORE_CLOCK_DEPENDENT_TESTS=ON` ([docs/TESTING.md](docs/TESTING.md)). Platform support for macOS and Windows, including the Windows build steps, is described in [docs/INSTALLATION.md](docs/INSTALLATION.md).

## Running Tests and Benchmarks

### Running the Test Suite

The project uses **GoogleTest** with **CTest**. Build everything (or at least the `protoCore` and `proto_tests` targets), then run all tests in parallel:

```bash
ctest --test-dir build -j$(nproc) --output-on-failure
```

On systems without `nproc`, use a number (for example `-j4`). You can also use the helper script:

```bash
./scripts/run_tests.sh
```

For a full configure, build and test run, use `./scripts/ci_run_tests.sh`. See [docs/TESTING.md](docs/TESTING.md) for re-running failed tests, filters and coverage, and the [Testing User Guide](docs/Structural%20description/guides/04_testing_user_guide.md) for a short copy-paste guide.

### Test Coverage

To build with coverage instrumentation and generate an HTML report:

```bash
cmake -B build -S . -DCOVERAGE=ON
cmake --build build --target protoCore proto_tests
cmake --build build --target coverage
```

Open `build/coverage/index.html` in a browser. Requires **lcov** and **genhtml**. See [docs/TESTING.md](docs/TESTING.md) for details.

### Running the Benchmarks

The benchmark executables are written to the build directory, for example:

```bash
./build/microbenchmark_final
./build/immutable_sharing_benchmark
./build/concurrent_append_benchmark
```

The other benchmark targets are `list_benchmark`, `object_access_benchmark`, `mutable_access_benchmark`, `sparse_list_benchmark`, `string_concat_benchmark`, `cache_timing_benchmark`, `cache_pressure_benchmark` and `hash_quality_benchmark`. Build with `-DCMAKE_BUILD_TYPE=Release` before measuring.

## Runtime Configuration (Environment Variables)

protoCore reads the following environment variables. The `PROTOCORE_HEAP_LIMIT_CELLS`, `PROTOCORE_ADAPTIVE_HEAP`, `PROTOCORE_GC_PACING`, `PROTOCORE_GC_CONTEXT_THRESHOLD` and `PROTOCORE_GC_SURVIVOR_STAGGER` values are read when a `ProtoSpace` is constructed (`PROTOCORE_HEAP_LIMIT_CELLS`, `PROTOCORE_HEAP_TRACE` and `PROTOCORE_ADAPTIVE_HEAP` also when `enableAdaptiveHeap` is called); invalid values are ignored without a message and the default applies. The other variables are read when the feature they control is first used.

| Variable | Format | Default | Effect |
|---|---|---|---|
| `PROTOCORE_HEAP_LIMIT_CELLS` | `<hard>` or `<soft>,<hard>`: cell counts in decimal digits, each at most 2147483647 (one cell is 64 bytes) | unset: no limit | Calls `ProtoSpace::setHeapLimits(soft, hard)` once the space is built. A single value sets only the hard ceiling. `0`, or a hard part of `0`, means no limit. With a ceiling, the heap grows up to `<hard>` cells and a thread that needs more waits for a collection cycle to reclaim cells; if two cycles in a row reclaim nothing, protoCore reports out of memory and aborts. Above `<soft>`, the allocator waits for one cycle before growing the heap. Under a limit, each thread's refill batch shrinks so that all threads' batches together hold at most one eighth of `<hard>` (see [docs/GarbageCollector.md](docs/GarbageCollector.md) § "Memory Allocation"). When the space's embedder calls `enableAdaptiveHeap`, the value becomes the controller's hard limit H instead (and `<soft>` its initial soft limit), taking precedence over the embedder's configuration. |
| `PROTOCORE_HEAP_TRACE` | `1` (any value but `0`) | unset | Spaces with the adaptive heap controller print one line per collection cycle to standard error: live cells `L`, wait share `w`, allocation rate `r`, reclamation throughput `T` and `rho = r / T`, soft limit before and after, hard limit, heap size, cycle duration `Tc`, the probes, and the pacing signals (allocation rate `r`, cycle duration from request to completion `C`, `runway`). Spaces with fixed limits print a shorter `fixed` line per cycle, with the pacing signals and the headroom-wait counters. |
| `PROTOCORE_ADAPTIVE_HEAP` | `0` or `1` | unset | Diagnosis. `0`: `enableAdaptiveHeap` applies its hard limit H as a fixed limit (`setHeapLimits(0, H)`) instead of enabling the controller. `1`: every space enables the controller when it is created and `setHeapLimits` leaves it enabled, to measure an existing runtime binary under the controller without rebuilding it. |
| `PROTOCORE_ADAPTIVE_HEAP_START` | `budget` | unset | Under the adaptive heap controller, start the soft limit at the hard limit (the budget) instead of 128 MiB, for a run known to fit (since 2.13.0 the controller does not grow to the budget on speculation).  `AdaptiveHeapConfig::initialSoftCells` at or above the hard limit does the same in code. |
| `PROTOCORE_GC_SWEEP_THREADS` | integer from 0 to 64 | half the physical cores of one NUMA node | Since 2.14.0: the number of helper threads that sweep alongside the collector thread while mutators wait for heap headroom. `0` sweeps on the collector thread alone, as before, and creates no thread. `ProtoSpace::setCollectorHelperThreads` overrides it. |
| `PROTOCORE_GC_SWEEP_ENGAGE` | `measured`, `waiting` or `always` | `measured` | Since 2.14.0: when the helpers are offered a sweep. `measured`: while a mutator waits, and only while that shortens the sweep (otherwise they are held back for 1, 2, 4 ... 64 sweeps); `waiting`: while a mutator waits; `always`: every sweep (diagnosis, tests). `ProtoSpace::setCollectorHelperEngagement` overrides it. |
| `PROTOCORE_GC_SWEEP_CURSORS` | integer from 1 to 32 | `8` | Since 2.14.0: how many segment chains the sweep walks in lockstep, to keep several cache misses in flight; `1` is the single-chain walk. Hardware-sensitive: the default was measured on one notebook-class CPU. `ProtoSpace::setSweepCursors` overrides it. |
| `PROTOCORE_GC_SWEEP_PREFETCH` | `0` or `1` | `1` | Since 2.14.0: whether the sweep prefetches each chain's next cell. Hardware-sensitive, like the cursors. `ProtoSpace::setSweepPrefetch` overrides it. |
| `PROTOCORE_GC_PACING` | `0` | unset (pacing on) | Diagnosis. Since 2.12.0 a space with a heap limit requests a collection cycle while cells are still left before its ceiling (the runway: allocation rate × cycle duration, measured), and a thread waiting for headroom wakes as soon as cells are published. `0` turns both off for spaces created afterwards: under a fixed limit a cycle is then requested only at the ceiling and a waiting thread wakes at a cycle or on its 50 ms watchdog, as before 2.12.0. See [docs/GarbageCollector.md](docs/GarbageCollector.md) § "Pacing". |
| `PROTOCORE_GC_CONTEXT_THRESHOLD` | positive integer, at most 4294967295 | `10000` | Builds with `PROTOCORE_GC_REINCLUDE_SURVIVORS` only: once a context has allocated more cells than this, `ProtoContext::safepoint()` hands its young cells to the collector. |
| `PROTOCORE_GC_SURVIVOR_STAGGER` | integer from 1 to 256 | `1` | Builds with `PROTOCORE_GC_REINCLUDE_SURVIVORS` only: number of cycles between re-examinations of cells that survived a sweep. Higher values lower the marking cost of stable data and delay its reclamation. |
| `PROTOCORE_GC_PROFILE` | any value | unset | Builds with `PROTOCORE_GC_INSTRUMENT` only: prints cumulative per-phase collector timings to standard error after every cycle (`P1`, `P2`, `P4`, `P5`, `REL`, `P6`; see [docs/GarbageCollector.md](docs/GarbageCollector.md)). |
| `PROTOCORE_NONINTERNED_NAMES` | `1` or `stderr`, or a file path | unset | Since 3.4.0. Diagnosis. At process exit, writes how many attribute operations (get, has, hasOwn, set, setBulk, setIfEqual, remove) received a name that is a heap string rather than an interned symbol, and the 20 most frequent call sites (return addresses, symbolised with `dladdr` where available): `1` or `stderr` to standard error, any other value appended to that file. Each such call hashes the name and walks the symbol table, so a runtime uses the report to find the sites that should intern their names once. The counts alone are always available from `ProtoSpace::nonInternedNameCounts()`. |
| `PROTOCORE_TRUST_SYMBOLS` | any value | unset | Experimental. Attribute reads and presence checks treat a name that is a plain string, not a symbol, as absent instead of looking up its symbol. Used to find embedder code that passes non-symbol names. |
| `PROTO_ENV_DIAG` | any value | unset | Prints a message before exiting when a cell allocation fails. |
| `PROTO_RESOLVE_DIAG` | any value | unset | Traces module resolution to standard error. |
| `PROTO_THREAD_DIAG` | any value | unset | Prints uncaught exceptions of `ProtoThread`s to standard error. |

**Collection cycles need a heap limit, the adaptive controller or an explicit request.** Without a heap limit, protoCore starts no collection cycle by itself: the heap grows by requesting memory from the operating system. Cycles start when a thread reaches a configured heap limit, when the adaptive heap controller (`ProtoSpace::enableAdaptiveHeap()`, which every runtime is expected to call at start-up) paces one, or when the embedder calls `ProtoSpace::triggerGC()`, which starts one only when fewer than 20% of the heap cells are free.

**Adaptive heap defaults.** With `enableAdaptiveHeap()`: initial soft limit 524,288 cells (32 MiB); hard limit 75 % of the smaller of physical memory and the process memory limit (cgroup v1/v2 on Linux, job object on Windows; physical memory on macOS), at most 2,147,483,647 cells (128 GiB); growth when more than 5 % of the time is lost to collection, by a factor of 1.5; floor 1.5 x the live set. Memory is never returned to the operating system. To run an embedder under a low memory limit, for example so that its tests exercise the collector, set the variable without changing code:

```bash
PROTOCORE_HEAP_LIMIT_CELLS=500000 ctest --test-dir build --output-on-failure   # about 30 MiB of cells
```

## Installation and Packaging

To install the library and its public header into a prefix:

```bash
cmake --install build --component protoCore --prefix ./dist
```

This installs `lib/libprotoCore.so*` and `include/protoCore.h`. Running `cpack` in the build directory generates packages with the generators configured for the current platform (on Linux: TGZ, plus DEB when `dpkg` is found and RPM when `rpmbuild` is found). See [docs/INSTALLATION.md](docs/INSTALLATION.md) for package names, installed files and platform notes.

## Building the Documentation

The API reference is generated from the source comments with **Doxygen**, using the `Doxyfile` in the repository root:

```bash
doxygen Doxyfile
```

See [docs/README.md](docs/README.md) for the output location and for generating HTML.

## Documentation

**Index:** [DOCUMENTATION.md](DOCUMENTATION.md) lists all protoCore documentation.

Main documents:
- **[DESIGN.md](DESIGN.md)**: architectural design and implementation rules
- **[docs/MemoryModel.md](docs/MemoryModel.md)**: memory model and how to size a process (perennials, per-space peaks, memory not managed by protoCore)
- **[docs/GarbageCollector.md](docs/GarbageCollector.md)**: garbage collector implementation
- **[docs/CALLING_CONVENTION.md](docs/CALLING_CONVENTION.md)**: the method type and its two call forms (lists or caller-owned arrays), the argument descriptors, and migrating from 2.x
- **[docs/EXCEPTIONS.md](docs/EXCEPTIONS.md)**: normative — one exception type for every language, selected by prototype; protoCore's own errors and the error factory; obligations of a runtime
- **[docs/tutorials/exceptions/](docs/tutorials/exceptions/README.md)**: tutorials, from raising an error in a module to writing a runtime's handlers, each backed by a compiled example in [examples/exceptions/](examples/exceptions/)
- **[docs/tutorials/linked-list/](docs/tutorials/linked-list/README.md)**: tutorials on `ProtoLinkedList`, the list built at the front, each backed by a compiled example in [examples/linked-list/](examples/linked-list/)
- **[docs/tutorials/strings/](docs/tutorials/strings/README.md)**: tutorials on strings, starting with attribute names and `ProtoString::intern`, each backed by a compiled example in [examples/strings/](examples/strings/)
- **[docs/EMBEDDER-CONFORMANCE.md](docs/EMBEDDER-CONFORMANCE.md)**: normative — the participation obligations an embedder must meet, each one executable
- **[docs/FIELD-NOTES.md](docs/FIELD-NOTES.md)**: the fourteen defects of 2026-09-23 to 2026-09-25, how each was found, and a command to reproduce it; the teaching material for the ITBA course, and the evidence behind the conformance rules
- **[docs/USER_GUIDE_UMD_MODULES.md](docs/USER_GUIDE_UMD_MODULES.md)**: generating a module for Unified Module Discovery
- **[docs/MODULE_DISCOVERY.md](docs/MODULE_DISCOVERY.md)**: module system (resolution chain, providers, `ProtoSpace::getImportModule`)
- **[docs/Structural description/](docs/Structural%20description/README.md)**: guides (testing, creating modules) and architecture overviews (garbage collector, mutability model, object model)
- **[docs/TESTING.md](docs/TESTING.md)**: testing (CTest, coverage, CI scripts)
- **[docs/archive/](docs/archive/README.md)**: historical analyses and design specifications (not maintained)

The runtimes in [The protoCore Ecosystem](#the-protocore-ecosystem) are complete examples of embedding protoCore.

## Contributing

Contributions are welcome, particularly from developers interested in memory management, concurrency and language runtimes. Read [DESIGN.md](DESIGN.md) for the architecture and implementation rules, and open an issue on GitHub to discuss a change before sending it.

## License

Copyright (c) 2023-2026 Gustavo Marino. Released under the MIT License; see [LICENSE](LICENSE).

---

Review the design, run the tests, and report what you find. **Think Different, As All We.**

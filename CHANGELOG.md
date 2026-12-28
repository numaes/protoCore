# Changelog

All notable changes to protoCore are documented in this file.

## [3.7.2] - 2026-12-28

Patch release: cheaper writes to mutable objects when a program has many.
**No ABI break: SOVERSION stays 5.** The layout of `ProtoSpace` is unchanged
and `protoCore.h` changed in comments only, so embedders get the improvement
by installing the library, without a rebuild.

### Changed

- **The table of mutable states has 16,384 shards instead of 256.** A write
  copies a shorter path, and invalidates the cached state of fewer other
  objects. In a benchmark that writes objects at random, a write costs 38 to
  47 % less with 4,096 or more live mutable objects, on one thread and on six (for
  example 1190 to 712 ns with 65,536 objects); with a single object it costs
  the same. The mean stop-the-world pause grows by 20 to 35 us, the time to copy the
  larger table. Measurements and the choice of the count:
  `docs/MUTABLE_SHARDING_AND_CACHE_REFACTOR.md`, section 11.
- `ProtoSpace::MUTABLE_ROOT_SHARDS`, `mutableRoot` and `gcMutableSnapshot` are
  documented as layout only. Nothing in protoCore has read `mutableRoot` since
  2.6.0.

### Fixed

- `-DPROTOCORE_GC_INSTRUMENT=ON` builds again; it had not compiled since 3.7.0
  split `ProtoSpace.cpp` (`gcprof::freshChunks` was not declared).

### Documentation

- `docs/GarbageCollector.md` said that a mutation costs "ZERO". The collector
  adds no cost to a write, but the write allocates; a new section, "What a
  write costs", says how much.

### Acknowledgements

- Thanks to **Hernán Wilkinson**, whose independent comparison of protoCore and
  protoST with Cuis Smalltalk
  ([protoCore-Cuis-Comparison](https://github.com/hernanwilkinson/protoCore-Cuis-Comparison))
  led to this release. His benchmarks showed that writes got dearer with the
  number of live mutable objects, his report questioned the "ZERO" cost claim
  corrected above, and his published code made both reproducible.

## [3.7.1] - 2026-12-19

Patch release. **No ABI break: SOVERSION stays 5**, and `protoCore.h` is
byte-identical to 3.7.0.

### Fixed

- **`ProtoObject::setAttributes` left malformed object cells in the young
  generation** (since 3.6.1). A group that took an object past 24 attributes
  (for example 0-3 attributes plus 25 or more new ones) built one object cell
  per added name, each with the final shape. The first of them held the
  values inline under a shape of more than 4 names. They were garbage, but
  the collector traces every young cell, and `ProtoObjectCell::processReferences`
  reads the slots by the shape's count, so a cycle during the call reported
  the values as cells. With embedded values it aborted with
  `CRITICAL TAGGED POINTER (Phase4(young)): 0x141` (`0x141` is `PROTO_NONE`;
  seen about once per 100 runs of a protoBaseST test under load). An
  untagged object value would have been shaded as a cell at a misaligned
  address. The path-copy helpers now compute new slots from old ones and
  build attribute-tree cells only; the group makes one object cell, with its
  final shape. No API or ABI change.

## [3.7.0] - 2026-12-11

Minor release: an internal restructuring, the first phase of the protoCore 4
plan. **No ABI break: SOVERSION stays 5.** `protoCore.h` changed in comments
only. A binary built against 3.4.0 or later loads and runs against 3.7.0
without a rebuild. No logic changed; the code moved.

### Changed

- **`headers/proto_internal.h` is gone.** The internal model is declared in
  one header per type family, `core/<family>/<Family>Internal.h`: `base`
  (tags, `Cell`, `toImpl`), `gc`, `object`, `numeric`, `external`, `string`,
  `list`, `keyed`, `concurrent`, `space` and `module`; `core/gc/BigCell.h`
  is the one header that includes every family. The header was never
  installed, but an embedder that compiled against it from a source tree
  must include the family headers it uses instead.
- **Source files live in their family's directory** under `core/`, and each
  translation unit includes only the family headers it uses.
- **`ProtoObject.cpp` and `ProtoSpace.cpp` are split by responsibility**:
  `core/object/ObjectAttributes.cpp`, `ObjectInheritance.cpp` and
  `ProtoObject.cpp` (type dispatch); `core/space/ProtoSpace.cpp` (life of a
  space), `SpaceCollector.cpp` and `SpaceAllocation.cpp`. The library is
  built without LTO, so helpers that the new files share on hot paths moved
  inline into headers; call graphs were compared function by function with
  3.6.2 so that no mutator path gained a call.
- **Static layout rules**: `scripts/check_internal_headers.py`, run by ctest
  as `static.internal_header_layout`, checks that `protoCore.h` includes
  nothing under `core/`, that nothing includes `proto_internal.h`, that a
  family header includes only the families it is allowed to, and that code
  outside `core/` uses no family's private header unless listed with its
  reason. `DESIGN.md` rule 4 (file structure) describes the layout.

### Performance

**Corrected 2026-12-12.** As first published, this section said "no
measurable change". That held for the nine protoCore benchmarks measured
before the release, but not for one loop measured afterwards:

- **protoCpp's `attr_lookup` is 7.8 % slower in cycles on 3.7.0** (A/A
  control -2.3 %). It is a loop of `getAttribute` and `Integer::add` through
  the public API, run as the same binary against both libraries, with a
  fresh copy per run (`perf stat -r 5`, five rounds). It executes the same
  instructions on both (to 0.01 %), and its hot functions have the same size
  in both; only their addresses moved. The cause is where the restructuring
  placed the code, not the code itself. protoCpp's `multithread_cpu`
  (+5.7 %, A/A +3.3 %) and `int_sum_loop` (+3.0 %, A/A +2.5 %) are at the
  edge of their noise; its other three benchmarks are unchanged. Details:
  protoCpp `RESULTS.md`, "The kernel cost, re-measured against protoCore
  3.7.0".
- **protoCore's own benchmarks show no change.** Nine benchmarks, 3.6.2
  against 3.7.0 interleaved with an A/A control and a fresh library copy per
  run (`perf stat -r 3`, median of 3-8 rounds). Every difference lies inside
  its benchmark's A/A band: object_access -4.0 % (A/A -1.7 %),
  mutable_access -0.6 % (-4.6 %), attribute_lookup +1.4 % (+1.1 %), list
  -1.3 % (+1.6 %), sparse_list -2.5 % (-7.5 %), string_concat -0.4 %
  (+1.2 %), concurrent_append -3.7 % (+3.4 %), sweep_contention -2.3 %
  (+3.5 %), walk_pin +0.2 % (+0.8 %).

### Verification

Release ctest 902/902; ASan (leak detection on) and TSan 892/892 with the CI
flags and exclusions.

## [3.6.2] - 2026-11-24

Patch release. **No ABI break: SOVERSION stays 5.** `protoCore.h` is
unchanged from 3.6.1; both changes below are internal to `proto_internal.h`,
which is not installed. An embedder built against 3.4.0 or later loads and
runs against 3.6.2 without a rebuild. An embedder that compiles against
`proto_internal.h` from a source tree must be rebuilt.

### Added

- **Shape transition table**: objects that add the same attribute names in
  the same order now share one `ProtoShape` chain, whether they were built
  one `setAttribute` at a time or with `setAttributes`. Each space keeps a
  table of `(parent shape, name) -> child shape` transitions in 64
  mutex-protected shards, fronted by a 512-entry per-thread cache. Interned
  shapes are pinned in a root set of the space (they are perennial, like
  interned symbols) and the table is freed with the space. A shape whose
  parent already has 64 attributes is not interned, so dictionary-like
  objects keep private shapes. `PROTOCORE_SHAPE_TRANSITIONS=0` disables the
  table for A/B measurements.

### Fixed

- **Adding attributes to one object was quadratic since 3.6.1.** A
  `setAttribute` (or `setAttributes`) of a new name proved the name absent
  by reading every block of the object's `ProtoShape` chain, and the
  per-thread shape cache cannot remember the absence of a name never seen
  before, so N adds cost O(N^2) block reads. In protoJS, `Array.from` with a
  non-Array constructor took 39-53 times as long for 40,000 keys as for
  10,000. Long chains now carry a name index: a block whose first offset
  `(count - 1) & ~3` is a multiple of 32 and at least 64 links to an
  internal `ProtoShapeIndex` cell (`CellType::ShapeIndex`) holding the older
  block and a persistent AVL map from every older name to its offset. A
  lookup reads at most 16 blocks and one index probe; each index is built
  from the previous one by inserting the 32 names added since, so each name
  costs one O(log N) insert. Whether a block is indexed follows from its
  `count`, so `ProtoShape` keeps its 64-byte layout; in `proto_internal.h`
  its `next` field becomes `link`, and walkers step with `nextBlock()`.
  Chains of up to 64 names, every interned shape among them, carry no index
  and behave as before. Removing an attribute still clears its slot only,
  and re-adding the name reuses its offset.
  - Measured (one object, 1-minute load below 3.5, `perf stat -r 3`):
    40,000 adds to a mutable object take 3.44 s on 50a3d40a and 0.056 s
    now (23.8 G vs 0.27 G process cycles). The 4N/N time ratio from
    N = 10,000 falls from 82 to 9.7 (a cache-size step between 10,000 and
    20,000), and from 40,000 to 80,000 it is 2.4. Cold reads of 4,000 names
    on one object are 9.7 times faster. Cold reads on 32-attribute objects
    (128 M vs 133 M cycles) and hot reads on a shared 16-attribute shape
    (108 M vs 114 M cycles) are unchanged.
  - Cost, allocated: objects past 64 attributes allocate about 15 more
    cells per new attribute (the index insert): 21-26 cells per add at
    10,000-80,000 attributes instead of 7-8. The cost is uneven: the add that
    creates an indexed block (the 65th, 97th, 129th, ... attribute) builds a
    new index and costs about 300 cells (~19 KB; 443 for the 65th, which
    builds the first index from 64 names), against 4 for an ordinary add.
    Shapes past 64 attributes are private, so objects that extend the same
    large base each pay this separately, and a mutable write that loses its
    compare-and-swap rebuilds it on every retry.
  - Cost, retained: the extra cells are not only garbage. Every indexed
    block keeps its own version of the index, sharing structure with the
    previous one, so a chain retains the paths every batch of 32 inserts
    copied. Measured on one object, index-tree cells retained per attribute
    are 4.3 at 1,000 attributes and 8.6-10.8 at 65,536 when the names'
    addresses are in no particular order, about 37-44 MB at 65,536
    attributes against about 1 MB for the names themselves (0.25 cells per
    attribute, the shape blocks). The figure grows with log N. When the
    names are allocated in the order they are added (their addresses
    increase), the inserts share the right spine and the figure falls to
    1.3-1.5 cells per attribute. Objects with up to 64 attributes allocate
    and retain exactly as before.
  - Tests: `ShapeIndexScalingTests` count work instead of time. At
    N = 1,000 and 65,536 they assert that the walk an add makes stays within
    16 blocks (immutable objects, mutable objects and `setAttributes`), that
    the index height is O(log N) and cells per add O(log N), that removal and
    re-add keep the offset, and that the index survives forced collections.
    Without the index the walk bound fails at the 65th attribute.

## [3.6.1] - 2026-11-18

Patch release. **No ABI break: SOVERSION stays 5.** The public header only
adds `ProtoObject::newClone`; the changed cell layouts live in
`proto_internal.h`, which is not installed. An embedder built against 3.4.0 or
later loads and runs against 3.6.1 without a rebuild. An embedder that
compiles against `proto_internal.h` from a source tree must be rebuilt.

### Added

- **`ProtoObject::newClone(context, isMutable = false)`**: creates a sibling
  object sharing `parent`, `ProtoShape`, and initial attribute values in a
  single 64-byte cell. Subsequent `setAttribute` calls on existing attributes
  keep the same `ProtoShape` across all cloned instances, enabling $O(1)$
  per-thread shape cache hits across homogeneous object collections (trees,
  graphs, records).

### Changed

- **Object attributes stored via shared `ProtoShape` and $4 \times 6^d$ value
  trees instead of per-object AVL trees.**
  - `ProtoShape` (`CellType::Shape`, 64 bytes) is an internal singly-linked list
    packing up to 4 interned attribute names per cell from `names[3]` down to
    `names[0]`. The slot offset of `b->names[i]` is fixed permanently at
    `((b->count - 1) & ~3UL) + (3 - i)`, so prepending new attributes at the
    head (`offset = new_count - 1`) leaves all previous attribute offsets
    unchanged.
  - `ProtoObjectCell` (`CellType::Object`, 64 bytes) holds `parent`, `shape`,
    and 4 slot words: for `count <= 4` (depth $d = 0$), the 4 `ProtoObject*`
    values live directly inside `ProtoObjectCell::values[0..3]` (0 extra cells);
    for `count > 4`, `ProtoObjectCell::blocks[0..3]` point to a $4 \times 6^d$
    tree of 64-byte `ProtoAttrBranchCell` (6 child pointers) and
    `ProtoAttrLeafCell` (6 `ProtoObject*` values) cells whose depth $d$ is
    determined purely by `shape->count`. Accessors for depths $d = 0, 1, 2, 3$
    ($n \le 4, 24, 144, 864$) are unrolled with compile-time divisors (`6`,
    `36`, `216`).
  - Mutable object handles use `ProtoMutableObjectCell`
    (`CellType::MutableObject`, 64 bytes) with `shape == nullptr`, dedicating
    all 4 inline slots of immutable `ProtoObjectCell`s to attribute storage.
    Empty objects (`newObject(false)`) now allocate 1 cell instead of 2.
  - The per-thread attribute cache now maps `(ProtoShape*, ProtoString*) ->
    (offset, count)`, shared across all instances with the same shape and never
    invalidated by value writes or removals.
  - Measured in `protoCpp` (`costmodel_kernel`, `PROTOCORE_ADAPTIVE_HEAP=1`):
    - Immutable `setAttribute` replacement: $n = 4$: 64.25 → 31.96 ns (2.01×)
      and 3.00 → 1.00 cells; $n = 16$: 97.19 → 47.96 ns (2.03×) and 4.36 → 2.00
      cells; $n = 100$: 152.67 → 71.93 ns (2.12×, CPU 293.55 → 89.51 ns, 3.28×)
      and 6.68 → 2.96 cells.
    - `clone` + `setAttribute` ($n = 4$): 109.27 → 55.69 ns (1.96×) and 4.00 →
      2.00 cells.
    - Mutable `setAttribute` ($n = 4$): 141.93 → 64.58 ns (2.20×) and 4.00 →
      2.00 cells; at $n = 16$ (1 / 1k / 100k live mutables): 128.27 → 82.59 ns,
      488.33 → 288.63 ns, 805.61 → 242.47 ns (cells reduced by 2.37 per write).
    - `new_object_4_attrs`: 18.00 → 10.00 cells, CPU 805.85 → 372.22 ns (2.16×).
    - `getattr_cloned_nodes_1000` ($n = 16$): 15.47 → 11.97 ns (CPU 30.48 →
      11.97 ns, 2.55×).

## [3.6.0] - 2026-11-13

### Changed

- **`ProtoList` is an RRB tree beyond the inline form.** Every list of more
  than 5 elements produced by a list operation is now a relaxed radix
  balanced tree with six slots per 64-byte cell and an open tail, instead of
  the persistent AVL tree with one element per node. All operations stay
  persistent and O(log n), insertion, removal, slicing and concatenation
  included. At 100,000 elements (interleaved A/B against 3.5.2,
  `docs/LIST_RRB_DESIGN.md` section 9): random `getAt` 586 → 36 ns,
  `appendLast` 777 → 30 ns and 20 → 2 cells, `setAt` 892 → 356 ns,
  `removeLast` 297 → 83 ns, iteration 80 → 41 ns per element. Prepend,
  insertion and removal at arbitrary positions, slicing and concatenation are
  slower, 1.2× to 2.7× at 100,000 elements and up to 4.5× (`extend`) at
  1,000, with at most 1.3× the AVL's cells.
- The AVL form remains a readable input form: lists built from AVL cells
  directly are accepted by every operation. Both forms share
  `POINTER_TAG_LIST`. New `CellType` values (`ListRrb`, `ListRrbLeaf`,
  `ListRrbInner`, `ListRrbSizes`) are appended; existing values keep their
  numbers. `protoCore.h` is unchanged apart from comments.
- A list larger than 2^48 − 1 elements raises `ProtoErrorKind::Overflow`
  (`extend`, `multiply`).

### Fixed

- **Adaptive controller: a workload whose sweeps all walked one chain was
  never measured.** The collector's throughput T was taken only from wide
  sweeps; a single mutator that stalls every cycle with free cells left
  (no safepoint, the heap growing past S during the cycle) never got one,
  so the law kept S at S0 while the mutator waited 20–40 % of the time. A
  narrow sweep's throughput is a lower bound of the collector's capacity, as
  is the last wide sweep's: the controller now takes the larger of the two.
  Found by `AdaptiveHeapStorm.SoftLimitRisesUnderStall` on two cores once the
  RRB list removed the garbage whose early wide cycles used to measure T.

## [3.5.2] - 2026-11-10

Patch release. **No ABI break: SOVERSION stays 5.** The one addition to
`protoCore.h` is a new non-virtual constructor,
`ProtoContext(ProtoContext::ThreadRootTag, ProtoSpace*, ProtoThread*)`, with
its empty tag type; `ProtoContext`'s layout and every existing signature are
unchanged. A binary built against 3.4.0 or later loads and links against this
library.

### Fixed

- **Data race on `ProtoSpace::mainContext` in `ProtoSpace::newThread`.**
  Through 3.5.1 the new thread's root context was built with the general
  `ProtoContext` constructor and `previous == nullptr`. That constructor
  registers a context with no thread as `space->mainContext` (and, on the
  main thread, as the main thread's current context), so the thread
  constructor snapshotted both slots and restored them afterwards with plain,
  unsynchronised accesses. Two threads calling `newThread` at once could
  interleave read, write and restore and leave `space->mainContext` on one
  worker's root context: the collector then scanned that context as the main
  thread's roots (the real thread-less contexts went unscanned), and the
  pointer dangled once the worker exited and destroyed its root context.
  protoST's ThreadSanitizer run found it: its worker pool grows from worker
  threads that enter blocking I/O together.

  The root context is now built with the new `ThreadRootTag` constructor,
  bound to the new thread from the start. It registers only as that thread's
  current context; it never writes `space->mainContext` or the creator's
  current context, and the snapshot/restore is gone. The audit of every
  writer found no other one off the main thread: `space->mainContext` is
  written only by the general constructor and destructor of a context with
  no thread (embedder contexts on unregistered threads, which the embedding
  rules already forbid sharing between threads), and a thread's current
  context only by that thread's own contexts and by the embedder API
  `ProtoThread::setCurrentContext`, which protoCore itself never calls.

  Tests: `test/NewThreadMainContextTests.cpp`. The constructor's contract is
  checked directly on a worker (no timing); a child's root context is checked
  to be its own thread's, for children of the main thread and of a worker;
  and four workers create twelve threads each at once. Under ThreadSanitizer
  (the CI `tsan` job runs every case) the 3.5.1 code reports the race at
  `core/Thread.cpp:494` on every run, and once in five runs also failed the
  test's main-context check; 3.5.2 reports nothing.

### Documentation

- `docs/EXCEPTIONS.md` §3.1 ("Lifetime") and §4 obligation 6: a
  `ProtoException` must not outlive its `ProtoSpace`, with the usual mistake
  (a `catch` outside the scope that owns the space) and its symptom (a
  use-after-free in `ProtoRootSet::remove` from the exception's pin). protoST
  hit it in a test helper.
- `docs/EMBEDDER-CONFORMANCE.md` (rule 11) notes that `newThread` itself wrote
  `space->mainContext` until 3.5.1.

## [3.5.1] - 2026-11-10

Patch release. **No ABI break: SOVERSION stays 5**; no class layout, virtual
function, inline function or existing signature in `protoCore.h` changed.
The additions are new non-virtual functions and a typedef
(`ProtoContext::fromUTF8String(const std::string&)`,
`ProtoContext::raiseError(ProtoErrorKind, const std::string&)`,
`ProtoErrorFactoryWithLength`, `ProtoSpace::setErrorFactoryWithLength` and
`getErrorFactoryWithLength`), plus documentation comments; the new factory
is stored in the internal `ProtoSpaceImplementation`, not in `ProtoSpace`. A
binary built against 3.4.0 or 3.5.0 loads and links against this library.

### Behaviour changes

- **`ProtoTuple` and `ProtoLinkedList` hash values differ from 3.5.0** (see
  below). Hashes are not persisted by protoCore, but an embedder that stored
  or compared tuple hashes across processes, or mirrors the mix in its own
  code, must follow.
- **`ProtoList::getSlice` clamps its range.** Through 3.5.0 an out-of-range
  index was not checked. On an inline list (at most 5 elements) a `to` past
  the end padded the result with `PROTO_NONE`; on a tree list it was
  undefined behaviour (a null dereference in `implGetAt`), and so was a
  negative `from` on either form. The range is now clamped into `[0, size]`
  (no Python-style negative indexing), the rule `ProtoString::getSlice` and
  `ProtoTuple::getSlice` already follow, and documented in `protoCore.h`.
  `removeSlice` already ignored out-of-range indices (it removed one index
  at a time); its range rule is unchanged, only its cost and its output form.
  A search of the runtimes' sources found list call sites in protoJS,
  protoPython, protoST and protoScala whose bounds derive from the list size,
  and no list call sites in protoClojure; that was a reading of the call
  lines, not a test run.
- **`ProtoList::extend(nullptr)` returns the receiver;** through 3.5.0 it
  crashed.
- **`ProtoList` modifiers copy stored elements as they are.** Through 3.5.0
  `getSlice` (and `splitFirst` / `splitLast`, which call it) and `multiply`
  rebuilt their result through `getAt`, which turns a stored `nullptr` into
  `PROTO_NONE`;
  every modifier now keeps a `nullptr` element as `nullptr`. `getAt`,
  `getFirst` and `getLast` still return `PROTO_NONE` for it.
- **The single-element list modifiers pick the output form by size.**
  `removeAt`, `insertAt`, `setAt` and `appendLast` on a tree list now return
  the inline form when the result has at most 5 elements, like every other
  modifier; through 3.5.0, removing one element from a 6-element list gave a
  5-element tree. An out-of-range `removeAt` or `setAt` returns the receiver.
  Code that tests the representation tag of a list sees the difference;
  contents are unchanged.
- **`ProtoList::insertAt` clamps its index into `[0, size]` in both forms.**
  Through 3.5.0 a negative index inserted at the front of an inline list but
  at the end of a tree list (the tree path compared the index with an
  unsigned size). It now inserts at the front in both, as documented in
  `protoCore.h`.
- **`ProtoList::multiply` is built by doubling** (O(log count) concatenations
  sharing structure, instead of one append per element: repeating a
  1,000-element list 1,000 times allocates 274 cells,
  where 3.5.0 made 10^6 appends), and a result of
  more than 2^64 - 1 elements raises `ProtoErrorKind::Overflow`; through
  3.5.0 such a call never finished.
- **Error factories and the message pointer.** `raiseError(kind, const
  char*)` now copies the message before calling a `ProtoErrorFactory`: the
  factory receives a pointer valid only during the call (it used to be the
  caller's own pointer, often a string literal), and `raiseError(kind,
  nullptr)` hands it `""` instead of `nullptr`. Every factory of the
  ecosystem's runtimes copies the text synchronously and treats `nullptr` as
  `""`, so none is affected; docs/EXCEPTIONS.md states the rule.
- **`ProtoString::fromStdString` keeps every byte.** Through 3.5.0 it stopped
  at the first NUL (as documented then); it is now length-aware, as are the
  new `ProtoContext::fromUTF8String(const std::string&)` and
  `raiseError(kind, const std::string&)`. `fromCodepointTuple` no longer cuts
  the text at a U+0000 element.

### Fixed -- tuple and linked-list hashes collided on nested tuples

- `ProtoTupleImplementation::getHash` mixed elements with
  `h = (h * 1000003) ^ e`, which cancelled across nesting levels:
  `(a, (b, c))` and `(b, (a, c))` hashed alike, and a runtime keying dicts or
  sets by hash took them for one key. It now uses CPython's tuple hash
  (the xxHash round of `Objects/tupleobject.c` since CPython 3.8).
  `ProtoLinkedListNode::getHash` mixes the same way, so a linked list and its
  `asTuple` still hash alike. Test
  `HashedCollection.NestedTuplesSwappingElementsAcrossLevelsHashApart`.
  Contributed by Tobias Noceda and Tomás Raiti (PR #23, commit 4d8e4876).

### Fixed -- `createSymbol(std::string)` truncated at an embedded NUL

- `ProtoString::createSymbol(ProtoContext*, const std::string&)` forwarded
  `s.c_str()` to the zero-terminated overload, so `std::string("a\0b", 3)`
  became the symbol `"a"`. Both overloads now share one length-based helper
  (the `const char*` one measures with `strlen`). Every step of the path
  (`wellFormedUTF8Prefix`, `createInlineStringUTF8`,
  `SymbolTable::internUTF8`, `buildStringFromUTF8Bytes`) already took an
  explicit byte count; U+0000 is an ordinary one-byte code point, for inline
  (up to 6 bytes) and table spellings alike. Tests `SymbolEmbeddedNul.*`.

### Fixed -- text APIs taking a `std::string` cut it at the first NUL

- `ProtoString::fromStdString` forwarded `s.c_str()` to `fromUTF8`, and
  `ProtoString::fromCodepointTuple` re-encoded its code points into a
  `std::string` and did the same, so both stopped at the first NUL byte.
  Both now pass the bytes with their length.
- New: `ProtoContext::fromUTF8String(const std::string&)`, the length-aware
  counterpart of the zero-terminated overload.
- Errors: `ProtoErrorFactory` receives a zero-terminated message, so a
  runtime could not raise an error whose message holds a NUL. New:
  `ProtoContext::raiseError(ProtoErrorKind, const std::string&)`, the
  factory type `ProtoErrorFactoryWithLength` (message plus byte count) and
  `ProtoSpace::setErrorFactoryWithLength`. An installed length-aware factory
  takes precedence; a `ProtoErrorFactory` still sees the message up to its
  first NUL, as its signature implies; the default factory keeps every byte.
  docs/EXCEPTIONS.md (§3.2, §3.4) describes the new overload, the factory
  type, its setter and getter, and the precedence.
- Tests `TextEmbeddedNul.*` and
  `SymbolEmbeddedNul.TrailingNulBytesAreDistinctSpellings`.

### Fixed -- `ProtoList` slicing and concatenation cost O(k log n)

- `getSlice` rebuilt its result one `appendLast` at a time (O(k log n) cells
  and time for a slice of k elements); `splitFirst` and `splitLast` called
  it; `removeSlice` removed one element at a time; `extend` appended one
  element at a time. They now use the persistent-AVL join/split algebra
  (`join(l, v, r)` in O(|h(l) - h(r)|), concatenation, and the two halves of
  `split(t, k)`), all path-copying: `getSlice`, `splitFirst`, `splitLast` and
  `removeSlice` are O(log n), `extend` O(log n + log m). Slicing the middle
  half of a 131,072-element list allocates 18 cells (3.5.0: 1,179,601), and
  removing its middle third 26 (3.5.0: 601,146), measured with the context's
  allocation counter. Concatenation takes the middle element of the join
  from the shorter operand, so extending a large list by one element costs
  about one `appendLast` (131,072 elements: 17 cells, against 18 for
  `appendLast`). Results keep the
  output-form policy of every list mutator (SmallList up to `MAX_INLINE`
  elements, AVL beyond), and `getSlice` of the full range returns the
  receiver.
- Tests `ListStructuralOpsTest.*`: every split point and every range
  (including out-of-range and extreme `INT_MIN` / `INT_MAX` ones) up to 300
  elements against a naive model, a walk of every node checking size,
  height and AVL balance, tree-form inputs of at most 5 elements, `nullptr`
  elements, concatenation of trees of very different heights, a random walk
  over every modifier, collections forced between operations on lists held
  only in a root set, and the cell count of a large slice and of extending
  by one to three elements. The random walk, the forced-collection and the
  trailing-NUL tests are adapted from the 3.5.1 review.

### Known limitations of 3.5.1

- **`ProtoList::getHash` is the identity hash of the root cell**
  (`Cell::getHash`): two lists with equal content hash differently, whatever
  their shape. Unchanged from earlier releases; reported, not changed here.

## [3.5.0] - 2026-10-31

Released 2026-10-31. **No ABI break: SOVERSION stays 5** (`libprotoCore.so.5`,
`protoCore-5.dll`); a binary built against 3.4.0 loads and links against this
library. `ProtoSet` and `ProtoMultiset` now keep every element whose hash
collides with another, in per-hash buckets compared by pointer. The public
classes are opaque handles and gain only non-virtual member functions; the
changed layouts are in `proto_internal.h`, which is not installed. **The
behaviour of both collections changes, though** (see below), and a soname
cannot express that, so read "Behaviour changes" before upgrading an embedder
that uses them. The DEB declares `Breaks: protojs (<< 0.3.1)`.

### Behaviour changes

- **Equality inside `ProtoSet` and `ProtoMultiset` is pointer identity.** It
  is value equality for tagged immediates (small integers, booleans, inline
  strings of up to 6 bytes, Unicode characters), but two distinct heap
  strings with the same content, two boxed doubles of equal value, or two
  equal large integers are now two elements (two counts in a multiset).
  Through 3.4.0 they hashed alike and collapsed into one, which is also why
  unequal elements with one hash were lost. Intern strings to make equal
  content one element. A language whose equality is not identity builds its
  own structure instead (a `ProtoSparseList` keyed by its hash holding
  `ProtoList` buckets, searched with its own equality), as protoPython,
  protoJS, protoST, protoScala and protoClojure all do now.
- **`ProtoMultisetIterator::next` returns the element**, once per distinct
  element; through 3.4.0 it returned the count. The count is `nextCount`.
  The signature is unchanged, so a binary built against 3.4.0 that iterates
  a multiset links, runs and reads elements where it expected counts. No
  runtime of the ecosystem iterated a multiset.
- **`ProtoSet::addWithHash` appends** to the bucket of the hash instead of
  replacing the element stored under it, and `removeHash` drops the whole
  bucket. A caller that wants one element per hash tests `hasHash` first
  (protoPython 1.2.0 did, so its sets kept their old behaviour).
- **Released runtimes:** protoJS 0.3.0's `protoCore.Set` and
  `protoCore.Multiset` bindings called `ProtoSet` / `ProtoMultiset` directly,
  so with this library a long string built at run time or a non-integer
  number is no longer found through an equal value. protoJS 0.3.1 compares
  by SameValueZero over its own storage and works with 3.4.0 and 3.5.0. The
  other released runtimes (protoPython 1.2.0, protoST 0.8.0, protoScala
  0.6.3, protoClojure 0.0.4) give the same results with 3.4.0 and 3.5.0.

### Fixed -- ProtoSet lost elements whose hashes collided

- `ProtoSet` kept one element per hash: adding an element whose hash
  collided with a stored one replaced it, `has` answered true for any
  object with that hash, and `remove` took out whichever element held it.
  Each hash slot now holds a bucket, a `ProtoList` of the distinct elements
  stored under that hash, and membership compares pointers inside the
  bucket.  `getSize` counts elements (still O(1)); iteration visits every
  element once, and `ProtoSetIterator::nextHash` returns the hash the
  current element is stored under.  `add` of a pointer already present, and
  `remove` of an absent one, return the receiver itself.
- `addWithHash(h, v)` appends `v` to bucket `h` unless that pointer is
  already there (it no longer replaces the stored element); `hasHash(h)` is
  true while bucket `h` is non-empty; `removeHash(h)` drops the whole
  bucket.  New pointer-level variants: `hasWithHash(h, v)` and
  `removeWithHash(h, v)`.  `PROTOCORE_HAS_SET_BUCKETS` marks the change.
- **Behaviour change: equality is pointer identity.**  It is value equality
  for tagged immediates (small integers, booleans, inline strings of up to
  6 bytes), but two distinct heap strings with the same content, two boxed
  doubles of equal value, or two equal large integers are now two elements;
  before, they hashed alike and collapsed into the last one added.  Intern
  strings to make equal content one element.  A language whose equality is
  not identity builds its own structure (a `ProtoSparseList` keyed by its
  hash holding `ProtoList`s, compared by its own rules) rather than relying
  on `ProtoSet`.
- Every bucket is a `ProtoList`, including a single-element one: one extra
  cell per distinct hash.  Measured on small integers (one element per
  bucket), `perf stat -r 3`, interleaved with 3.4.0, two repetitions:
  `add` costs 11 % more cycles on a 1,000-element set and 6 % more on a
  100,000-element one; `has` costs 9 % and 6 % more.
- Tests `SetBuckets.*` and `SetBucketsGC.BucketsAndTheirElementsSurviveCollections`
  (forced collections under a small hard heap limit).  The nine that build
  against 3.4.0's headers all fail against that library.

### Fixed -- ProtoMultiset counted colliding elements together and could not be iterated

- `ProtoMultiset` stored one count per hash and never the element: distinct
  elements whose hashes collided shared one count, `count` answered for any
  object with that hash, `remove` decremented whichever element held it, and
  the iterator returned counts, so the elements could not be recovered (and
  advancing past the last one left an iterator whose `hasNext` dereferenced
  a null pointer).  Each hash slot now holds a bucket, as in `ProtoSet`: a
  `ProtoList` of (element, count) pairs laid out flat, `[e0, c0, e1, c1, ...]`,
  searched by pointer.  `add` increments the element's count or appends a
  pair with count 1; `remove` decrements, drops the pair at zero and the
  bucket when it empties, and returns the receiver itself for an absent
  pointer.
- `getSize` keeps its meaning, the total of the counts; the new
  `getDistinctSize` is the number of distinct elements.  Both are O(1).
- **API change: the iterator yields elements.**  `ProtoMultisetIterator::next`
  returns the element (it returned the count), once per distinct element;
  the new `nextCount` returns its count and `nextHash` its bucket's hash.
  No runtime in the ecosystem iterated a multiset.
- New: `has`, and the pointer-level hash variants `addWithHash`,
  `countWithHash`, `hasWithHash`, `removeWithHash` with `ProtoSet`'s
  contract.  `PROTOCORE_HAS_MULTISET_BUCKETS` marks the change.
- **Behaviour change: equality is pointer identity,** as for `ProtoSet`:
  value equality for tagged immediates, but two distinct heap strings with
  the same content, or two boxed doubles of equal value, are now counted as
  two elements (before, they hashed alike and shared one count).  Intern
  strings to count equal content together.  A language whose equality is
  not identity builds its own structure.
- Every bucket is a `ProtoList`, including a single-element one.  Measured
  on small integers (one element per bucket), `perf stat -r 3`, interleaved
  with master e1b58522, fresh library copy per run, two repetitions: `add`
  (one insert and one increment per integer) costs 10-13 % more cycles on a
  1,000-element multiset and 6-11 % more on a 100,000-element one; `count`
  (half hits, half misses) costs 44 % more at 1,000 and 27-28 % more at
  100,000.  The extra `count` cost is the read of the bucket cell on a hit;
  the sparse-list lookup is unchanged.
- Tests `MultisetBuckets.*` and
  `MultisetBucketsGC.BucketsElementsAndCountsSurviveCollections` (forced
  collections under a small hard heap limit).  The eight that build against
  master e1b58522's headers all fail against that library: five on counts,
  three by crashing in the iterator.
  `NumericCompareTest.NaNElementsDoNotAliasNumbersInContainers` now counts a
  boxed double through the same box.

### Packaging -- the DEB breaks protoJS 0.3.0

- The DEB declares `Breaks: protojs (<< 0.3.1)`, so installing it upgrades
  protoJS or stops, instead of leaving protoJS 0.3.0's `protoCore.Set` and
  `protoCore.Multiset` running with different results (see "Behaviour
  changes"). The soname could not refuse that combination, because the ABI
  is unchanged.

### Known limitations of 3.5.0

- **Every bucket is a `ProtoList`, even for one element:** one extra 64-byte
  cell per distinct hash, and the costs measured above (`ProtoSet` add +6 to
  +11 % and has +6 to +9 % cycles; `ProtoMultiset` add +6 to +13 % and count
  +27 to +44 %, on small integers, one element per bucket). Storing a lone
  element directly in the slot would be ambiguous, because an element may
  itself be a `ProtoList`; it would need a private bucket cell type.
- **A bucket is searched linearly.** Many distinct elements under one hash
  (a constant or poor hash function) make add, has, count and remove O(k) in
  the bucket size k, plus O(k) to copy the bucket on a change.
- **Pointer identity is the only equality.** Neither collection takes an
  equality or key semantics from the caller; a language with value equality
  must build its own structure, as described above.
- **No load-time protection for other embedders.** A program built against
  3.4.0 that iterates a `ProtoMultiset`, or relies on equal heap strings or
  boxed doubles being one element, keeps loading and gives different results.
  Only protoJS 0.3.0 is known to be affected, and only it is named in the
  DEB's `Breaks`.
- **Flaky test carried over from 3.4.0:**
  `ModuleRootGC.APerennialButUnrootedModuleLosesItsContents` fails under
  parallel load (9 of 100 concurrent runs locally on 3.4.0, 3 of 100 on the
  set-bucket branch, once on macOS CI). It does not involve sets; the cause is
  not established.
- **Still open from 3.4.0:** `ProtoSpace::getThreads`, `getThreadByName`,
  `allocThread` and `deallocThread` are declared without a definition, so a
  call fails to link; the 3.4.0 limitations on walk pins, the terminal stop,
  the sweep check and the symbol index memory still apply.

## [3.4.0] - 2026-10-31

Released 2026-10-31. **ABI break: SOVERSION 4 -> 5** (`libprotoCore.so.5`,
`protoCore-5.dll`). `ProtoContext::pendingRoot` is removed, which changes the
layout of `ProtoContext`; every embedder must be rebuilt against these headers,
and a binary built against 3.3.x does not load with this library (nor the
reverse). No runtime of the ecosystem referenced `pendingRoot`, so the rebuild
needs no source change. The rest of the release: collection walks that hold no
critical section, lock-free walk pins, a lock-free write-once symbol table,
teardown that stops threads still running, thread-start and thread-exit
accounting fixes, and two declared-but-undefined functions now defined.

### Fixed -- ProtoThread::getCurrentThread and ProtoSpace::getCurrentThread are defined

- Both were declared in protoCore.h but never defined, so any call failed at
  link time.  They answer `context->thread`: the ProtoThread whose body runs
  in `context` (inherited by every nested context), or the space's main
  thread; null for a null context or one with no thread.
- Test `CurrentThread.AThreadsBodySeesItsOwnThread`.

### Fixed -- a space outliving the thread that constructed it hung its destructor

- A space counts its constructing thread (its implicit main thread) in
  `runningThreads` from construction, and nothing uncounted it when that
  thread exited while the space lived on: a runtime that builds a worker's
  space on the worker thread and frees it from another thread (protoJS's
  `JSContextWrapper`).  Every later stop-the-world waited for a thread that
  no longer existed; since the terminal stop, `~ProtoSpace` did too
  (protoJS's "A worker's wrapper leaves the main thread's pools alone" timed
  out against 7a783618).  At thread exit the constructing thread now uncounts
  itself from every space it built that is still registered, and marks it,
  so `multispace::isMember` no longer matches a new thread the OS gives the
  same id.
- Test `SpaceTeardown.ASpaceOutlivingItsConstructingThreadIsStillDestroyed`:
  a space built, with a spinning ProtoThread, on a helper thread that exits;
  destroyed from another thread, under a 10 s watchdog.

### Fixed -- threads still running when their space is destroyed are stopped for good

- `~ProtoSpace` freed the space under any ProtoThread still running in it: a
  daemon thread at process exit (protoPython waits up to 5 s for daemons and
  then exits) could allocate from, or park on, freed memory.  The destructor
  now ends with a **terminal stop**: once its collector is joined it raises
  the stop-the-world flag and waits, as a collection does, until every other
  thread counted in the space's quorum is parked or out in an unmanaged
  region; then it marks the stop terminal.  Parked threads leave the space's
  park for `multispace::terminalPark`, which blocks forever on process-global
  state; the destructor frees nothing until the last one has left
  (`parkWaiters`, counted at every park site).  A thread out in an unmanaged
  region finds, when it returns, that its space is no longer registered and
  blocks the same way before touching anything of it.  A blocked thread is
  counted out of every other live space's quorum and grace periods for good.
- Contract (`~ProtoSpace` in protoCore.h, docs/EMBEDDER-CONFORMANCE.md):
  joining first is still the rule; a thread that is not joined never runs
  code of the space again, and joining it never returns.  The destructor
  waits for each such thread to reach a safepoint, an allocation or a heap
  wait, or to be out of managed code.
- Test `SpaceTeardown.ThreadsStillRunningAreStoppedForGood`: a thread
  spinning in allocation and attribute access, and one asleep in `sleepFor`
  past the destruction.  The destructor returns at once; the spinner makes no
  further iteration and the sleeper never returns.  Without the terminal stop
  the spinner ran on in the destroyed space (20,833 -> 1,783,047 iterations
  in 2.5 s) and the test fails.

### Fixed -- three ordering and identity gaps left open by 2.15-3.x work

- **A context without a thread rejoins the running set under globalMutex.**
  `reclaimWaitLocked` (the wait for heap headroom) took a context without a
  thread out of the running set and, on its way back, incremented
  `runningThreads` and read `stwFlag` with globalMutex released: an acq_rel
  increment against a seq_cst load, a store-load pair that memory order does
  not keep in order (arm64 may reorder it; x86 does not).  A collector could
  then reach its quorum without the thread and stop the world while it ran.
  The collector raises `stwFlag` and evaluates its quorum under globalMutex,
  so the rejoin now does both under it too and parks on the caller's lock.
  The race window is gone rather than narrowed, so there is no interleaving
  left for a deterministic test to pin; the heap-limit suites run it under
  ThreadSanitizer.
- **The main thread's walk-pin set is recognised by thread-local storage.**
  `walkPinSetFor` gave the single-writer set to the OS thread whose id equals
  `ProtoSpace::mainThreadId`.  Once the constructing thread exited, a new
  thread given the same id by the OS would have written that lock-free set
  without being counted in the space's quorum.  The constructor now records
  the space (and its never-reused id) in thread-local storage, which dies
  with the thread.  A thread that constructs several spaces owns the set of
  the last one and pins in the shards of the others.  Test:
  `SparseListWalk.AReusedMainThreadIdDoesNotAliasTheMainPinSet` (fails on the
  id comparison).
- **A deterministic test for a deferred-free space destroyed before its
  sweep.**  `SpaceTeardown.DeferredFreeSpaceDestroyedBeforeItsSweepWaitsForNoGracePeriod`
  holds the collector just before its sweep (a new test hook,
  `sweep::setBeforeSweepForTest`, one null check per cycle) until the
  destructor has raised `ending`, while a ProtoThread of the live space stays
  in managed code without a safepoint.  The destructor returns in ~20 ms,
  finalizes nothing, settles `mutableReleasesPending`, and the live space
  then collects and purges the destroyed space's entries.  With the
  abandoned branch disabled the destructor waits for the grace period
  (15.0 s, the blocker's bound) and the test fails.

### Changed -- the symbol table is a lock-free, write-once hash trie

- **The defect.** The process-wide symbol table was 64 shards, each one linked
  chain behind its own mutex, never resized. Lookup and insert walked
  O(symbols / 64) nodes, so `ProtoString::createSymbol` slowed with every
  symbol the process had interned and filling the table was quadratic.
  Measured by the protoJS agent against fec4394c: a new intern cost 79 / 998 /
  2,390 us at 100k / 500k / 1M symbols, a lookup 21 / 457 / 891 us, and filling
  1M symbols took about 22 minutes.
- **The design.** The table is perennial and nothing is ever removed, so the
  index needs no lock and no reclamation scheme. It is a hash trie over the
  FNV-1a content hash finished with fmix64 (same value for UTF-8 bytes and for
  a rope): a root of 1024 atomic slots (10 bits), then nodes of 64 atomic slots
  (6 bits per level, levels 1..9). A slot holds nothing, a leaf `{hash,
  symbol}`, a child node, or -- for a full 64-bit hash collision only -- a
  write-once chain of leaves with that hash. Published nodes, leaves and chain
  entries are immutable; a slot changes from empty to a leaf, or from a leaf
  or chain to a child node, once (a chain slot also by prepending), always by
  a release compare-and-swap.
  - **Lookup:** an acquire load per level, a hash compare, then an in-place
    comparison of the symbol's rope with the key (bytes or another rope; leaf
    boundaries need not match). No lock, no allocation, no store --
    `lookupUTF8` no longer copies each candidate into a `std::string`.
  - **Insert:** the perennial candidate is built first, as before; the insert
    claims an empty slot, or replaces a leaf of another hash with a child node
    that already holds it, and continues. Index memory built for a CAS that
    lost was never published and is freed at once; losing candidate symbols
    are kept reachable on a lock-free stack (LeakSanitizer stays clean).
  - **No mutex anywhere in intern or lookup**, so the table is ordered against
    no lock. `entryCount` / `globalSymbolCount` is one relaxed load.
  - A table can be built with another hash finalizer (`SymbolTable(mix)`), so
    tests force deep paths and full collisions in a private table;
    `SymbolTable::shape()` walks the trie for diagnostics.
- **Measured** (`performance/symbol_intern_benchmark`, new and
  self-verifying; mean of three rounds interleaved with master fec4394c, a
  fresh library copy per run, A/A control with a dead padding function
  appended to `core/SymbolTable.cpp`; microseconds per call; the machine was
  shared with other builds, so single figures carry +-50 %):

  | symbols | new intern, master | new intern, trie | trie + padding | lookup, master | lookup, trie | trie + padding |
  |---:|---:|---:|---:|---:|---:|---:|
  | 1,000 | 0.91 | 0.83 | 0.77 | 0.38 | 0.37 | 0.34 |
  | 10,000 | 13.3 | 0.71 | 0.76 | 4.01 | 0.50 | 0.65 |
  | 100,000 | 192.0 | 1.64 | 0.83 | 76.4 | 0.84 | 0.73 |
  | 1,000,000 | 2,390 (protoJS agent) | 1.22 | 0.90 | 891 (protoJS agent) | 0.96 | 0.85 |

  Filling 1M symbols takes ~0.9 s (0.70 -- 0.92 us per symbol from 10k to
  1M; the benchmark's linear-fill verdict: last interval 1.47x the second).
  Lookups per second (total, median of three) on a 100k table while one
  writer interns new spellings without pause:

  | readers | 1 | 2 | 4 | 6 | 8 |
  |---|---:|---:|---:|---:|---:|
  | master | 12.5k | 21.1k | 33.2k | 36.4k | 44.8k |
  | trie | 1.41M | 2.53M | 4.66M | 6.14M | 7.19M |
  | trie + padding | 1.56M | 2.65M | 4.72M | 6.20M | 6.67M |

  (two writers: master 10.7k -- 32.0k, trie 1.34M -- 6.72M.) **Index memory at 1M symbols: 98.8 MB**
  (170,989 nodes of 520 bytes, 1M leaves of 16 bytes), against roughly 32 MB
  of list nodes before: sparse 64-slot nodes are the price of nodes that never
  change. A compressed (bitmap) node would have to be copied on every insert,
  and the replaced copies could not be freed without a reclamation scheme.
- **Whole runtimes** (the five runtimes' benchmark sets built against master
  5e0df455 and against this change, interleaved, `perf stat -r 3`, results
  checked): no row moves beyond layout noise. The largest deltas (protoScala
  fib30 +3 to +8 %) execute the same instruction count on both libraries and
  flip sign when both libraries are built with `-falign-functions=64`: they
  are function placement. protoJS's structure benchmarks gain 1 -- 4.5 %
  under both layouts. Startup with an empty script is unchanged in all five.
  Details in PR #12.
- **`getImportModuleImpl` names the import wrapper's attribute with a
  symbol.** It used a heap string, so every import interned the name inside
  `setAttribute`; the new counter found it.
- **New diagnostic: `ProtoSpace::nonInternedNameCounts()`** counts the
  attribute operations (get, has, hasOwn, set, setBulk, setIfEqual, remove)
  that received a non-interned STRING-tagged name -- each such call hashes the
  name and walks the table. One relaxed increment on that already slow path.
  `PROTOCORE_NONINTERNED_NAMES=1` (stderr) or `=<file>` (appended) adds the 20
  most frequent call sites at exit.
- **Tests** (`SymbolTrie.*`): a shallow default trie at 100k spellings; hashes
  that share all but the top bits reach the last level with one node per
  level; identical hashes share one chain; two colliding hashes push a chain
  down nine levels; UTF-8 bytes and a rope of the same spelling give one
  symbol; 8 ProtoThreads interning the same spellings in different orders
  agree on every pointer; 4 readers look up while 2 writers insert (run under
  ThreadSanitizer in CI); the non-interned counter counts heap-string names
  and not symbols.

### Changed -- a space being destroyed stops the sweep in progress

- **`~ProtoSpace` waited for the whole cycle in progress**, sweep included:
  the sweep finalized and freed cells of a space nothing would allocate from
  again. It now raises `ProtoSpaceImplementation::ending` (with
  `SPACE_STATE_ENDING`) before joining the collector, and the sweep reads it
  at each claim of segments -- the collector's first segment, every
  `sweep::kClaimRun` (128) segments after it, every helper claim; never per
  cell. Once it is up no sweeper claims a further segment; each finishes the
  one it holds, and the unclaimed descriptors are freed.
- **What is not done:** the cells left unswept are treated as cells live at
  exit, whose finalizers never run -- the contract already stated in
  `docs/MemoryModel.md` ("Two further limits"). An abandoned cycle skips
  Phase 5b and, with other spaces live, the grace period and finalization of
  the dead cells it had collected; the space's entries in the global mutable
  table are purged by the next cycle of a live space (entry below).
- **What is still done:** Phase 6 clears every mark bit the cycle set
  (perennial and interned cells are shared by the process), Phase 7 clears
  its snapshot, `mutableReleasesPending` is settled and the cycle token is
  handed on. A mark in progress still runs to its end.
- **Measured** (`performance/mutable_release_benchmark 1000000 50 exit <delay>
  frames`, a new mode that allocates each mutable in a short-lived context of
  its own, as a runtime's call frames do; three runs each):

  | destroyed | master 6605f26c | this change |
  |---|---:|---:|
  | 500 ms into a cycle (sweeping) | 703 -- 716 ms | 137 -- 144 ms |
  | after the cycle ended | 22 -- 29 ms | 22 -- 23 ms |

  Without `frames` (one context: 32 segments of tens of thousands of cells),
  the check comes too rarely to cut anything: ~1.1 s either way. A per-cell
  check in the sweep loop would cover that shape too; it was not made, since
  it adds a test to the collector's hottest loop for the benefit of teardown
  only.
- **Test.** `SpaceTeardown.DestroyedDuringItsSweepStopsTheSweep` holds the
  sweep of a sole space in a finalizer at its first segment until the
  destructor has begun: 126 of the 2,000 probe segments behind it are
  finalized (all 2,000 before the change, where the test fails), and a later
  space collects and purges the destroyed space's entries. The abandoned
  path with other spaces live (deferred free) has no deterministic test: its
  dead cells are finalized only after the grace period, so no finalizer can
  hold that sweep.

### Changed -- walk pins of threads in the quorum take no lock

- **Each pinned walk still took a mutex twice** (add and remove in the
  thread's shard). For a thread counted in the space's stop-the-world quorum
  the lock protects nothing: the only reader of a root set's contents is the
  collector's Phase 2 scan, which runs while every counted thread is parked or
  out in an unmanaged region, and parking already orders the thread's writes
  against the scan (globalMutex and the seq_cst quorum counters).
- **The space's main thread now pins in a set created with the space, and a
  ProtoThread walking in the space that started it pins in a set it creates at
  its first walk and destroys when it exits** (`thread_main`). Both are
  single-writer root sets (`createSingleWriterRootSet`, internal): add and
  remove take no lock. Any other thread -- one not counted in the space's
  quorum, or a member walking in a space other than its own -- keeps the 16
  mutex-guarded shards of the entry below. `ProtoRootSet`'s layout is
  unchanged (the flag lives in its private `Impl`).
- **Measured** (`performance/walk_pin_benchmark single`, cycles per walk, mean
  of three interleaved rounds of `perf stat -r 3`, a fresh library copy per
  run; A/A control: the same branch with a dead padding function appended to
  `core/ProtoSpace.cpp`):

  | case | master fec4394c | this change | this change + padding |
  |---|---:|---:|---:|
  | sparse list, 3 entries | 141.8 | 119.8 | 120.7 |
  | sparse list, 16 entries | 266.4 | 239.9 | 253.5 |
  | mutable object, 1 attribute | 113.2 | 81.0 | 78.9 |
  | mutable object, 16 attributes | 274.6 | 244.2 | 249.1 |
  | immutable object, 1 attribute (not pinned) | 26.9 | 33.1 * | 26.1 |

  Instructions per pinned walk fall by 69-70 in every case (sparse list,
  3 entries: 496 -> 428). \* one outlier round (44.7; the others 28.1 and
  26.5); instructions are identical (115). The padding control moves the
  16-entry list by 14 cycles, so differences below that are layout, not code.
  Concurrent walks (`threads <case> 2 1,2,4,6,8`, total millions of walks/s):
  mutable, 1 attribute, 8 threads 117.1 -> 171.7; sparse list, 16 entries,
  8 threads 49.7 -> 53.8.
- **Not recovered: the small-list walk is still above its cost before the
  pin.** A 3-entry list walked in 67.5 cycles when its walk ran inside a
  critical section and pinned nothing (before the entry below); it now takes
  ~120. What remains is the pin itself (a slot of the root set's vector, its
  free list and generation) and the choice of set (a thread-local read and the
  main-thread check). Skipping the pin is not possible without weakening the
  guarantee: the receiver may be reachable only from the caller's C++ local
  (the case the pin exists for), and protoCore cannot tell that case from a
  rooted receiver without a walk of its own.
- **Tests.** `SparseListWalk.SixtyFourWalkersPinInTheirOwnSets` (64
  ProtoThreads inside walks on garbage receivers while the main thread
  collects: one own set each, no shard used, every probe survives, every set
  is gone after the threads exit), `SparseListWalk.SixtyFourWalkersShareTheShards`
  (the shared path forced, 64 walkers on 16 shards: exactly four each),
  `SparseListWalk.MainThreadPinsInItsOwnSet`.

### Fixed -- a starting thread joins the stop-the-world quorum under `globalMutex`

- **`thread_main` incremented `runningThreads` without `globalMutex`**, then
  polled for a stop-the-world with a relaxed load. A thread created by
  `ProtoSpace::newThread` is in `space->threads` before its OS thread runs, so
  every cycle's Phase 2 root scan reads its `ProtoThreadImplementation::context`.
  The collector raises `stwFlag`, evaluates its quorum and runs that scan while
  holding `globalMutex`; an increment that landed just after the quorum check
  left the starting thread out of a stop-the-world whose scan was still
  running, and nothing ordered the thread's first `ProtoContext` construction
  (which publishes the context in that field) after the scan's read.
  ThreadSanitizer reported it once in CI
  (`ProtoLazyObject.EightThreadsRealiseOneSharedChainUnderCollection`: write in
  `implSetCurrentContext`, `core/Thread.cpp`, after a read in `gcThreadLoop`'s
  thread scan with `globalMutex` held). On a weakly ordered CPU the relaxed
  poll could also read a stale "no stop-the-world" and run managed code during
  the scan.
- **The increment is now made under `globalMutex`**, as the exit path already
  makes the decrement. Whatever the interleaving, the start is ordered against
  the collector: before its stop-the-world (the collector waits for the thread
  to park), during its quorum wait (the mutex hand-off makes the raised flag
  visible, so the thread parks at its first poll), or after its scan (the mutex
  hand-off orders the scan before the thread's first write). One uncontended
  lock per thread start; no hot path changes and no field changes type.
- **Tests.** `ThreadStartQuorum.NewThreadWaitsForAStopTheWorldInProgress` holds
  `globalMutex` -- what a collector holds for its whole stop-the-world -- while
  a thread starts: before the fix the thread's method ran inside that window,
  now it runs only after it. `ThreadStartQuorum.ThreadsStartingDuringStopTheWorldsRunAndJoin`
  starts 1,200 threads while another thread requests cycles without pause (the
  ThreadSanitizer CI job runs it).

### Changed -- a cycle in progress at space destruction no longer purges the space's own table entries

- **`~ProtoSpace` records the space as destroyed before it joins the
  collector**, so a cycle still running at that moment found the space's own
  id in the destroyed list in its Phase 5b (`releaseFinalizedMutableEntries`
  -> `multispace::appendRefsOfDestroyedSpaces`): it walked the whole global
  mutable table, sorted every live entry of the space and removed them all
  with `sparseListRemoveSorted` -- O(table), at exit, while the destructor
  waited. protoJS sampled ~30 % of a 90 s macOS shutdown there (1,918 of
  6,461 samples). That cycle now keeps its own id recorded and removes only
  the entries of the handles its sweep finalized, as every cycle does; the
  next cycle of a live space purges the rest, exactly as when the space is
  destroyed with its collector idle.
- **Measured** (`performance/mutable_release_benchmark <n> <dead%> exit 1500`,
  destructor wall time, three interleaved runs against 43fae387): 4 M
  mutables, 5 % dead: 4.34 s -> 3.50 s median; 50 % dead: 3.69 s -> 3.28 s.
  The rest of the wait is the mark and sweep of the cycle in progress.
- **`sparseListRemoveSorted` itself is not per-entry**: one join-based pass
  per shard (`performance/bulk_remove_benchmark`, 4 M entries over 256
  shards: 19-23 ns per removed entry when whole runs die, 116 ns at 50 %
  random, 322 ns at 10 %, 805 ns at 1 %). A rebuild-from-survivors variant
  was measured and not adopted: 1.7x faster at 90 % random deaths, 2.4x
  slower when the oldest half dies.
- **Tests.** `SpaceTeardown.CycleInProgressLeavesTheSpacesLiveEntriesToALiveSpace`
  holds a dying space's sweep in a finalizer until its destructor has begun;
  on 43fae387 the space's 200 live entries are gone right after the
  destructor (its own cycle purged them), now they stay until a live space's
  cycle purges them.

### Changed -- walk pins are sharded by thread: concurrent walks no longer serialise

- **The walk pin serialised every walking thread.** `WalkPin` -- the pin of a
  mutable receiver's state in `ProtoObject::processOwnAttributes` (since the
  removal of `pendingRoot` below) and of the receiver of
  `ProtoSparseList::processElements` / `processValues` (entry below) -- pinned
  in one root set of the space, behind one mutex taken twice per walk. N
  ProtoThreads walking at once queued on that mutex and bounced its line: total
  throughput fell *below* the single-thread figure from two threads on.
- **The space now owns 16 root sets for walk pins**
  (`ProtoSpaceImplementation::walkPins`, created with `createRootSet` beside the
  space's own), and each OS thread pins in one of them for its whole life,
  assigned round-robin at its first walk (a constant-initialised thread-local
  index; one relaxed atomic increment per thread, ever). Same mechanism, same
  lifetime and nesting rules: the collector already visits every root set of
  the space, so no line is added to the stop-the-world root scan -- it visits
  16 more, normally empty, sets. Up to 16 concurrently walking threads never
  share a lock. **Beyond 16 walking threads, threads share shards** (thread k
  and k + 16): correctness is unaffected, contention returns only between
  threads that share a shard and only while both are inside a walk. Not
  measured beyond 8 threads (the machine has 6 cores, 12 logical).
- **Measured** (`performance/walk_pin_benchmark threads <case> 2 1,2,4,6,8`, N
  ProtoThreads each walking its own receiver for 2 s, median of three rounds
  interleaved with master 6ec3f7bf, every point self-verified; total walks per
  second, millions):

  | case | | 1 | 2 | 4 | 6 | 8 threads |
  |---|---|---:|---:|---:|---:|---:|
  | processOwnAttributes, mutable, 1 attribute | master | 30.9 | 7.9 | 9.3 | 5.1 | 3.7 |
  | | this change | 25.0 | 54.5 | 97.8 | 127.5 | 116.7 |
  | processOwnAttributes, mutable, 16 attributes | master | 12.3 | 3.4 | 4.1 | 2.8 | 2.2 |
  | | this change | 11.5 | 22.7 | 37.9 | 38.0 | 57.4 |
  | ProtoSparseList::processElements, 16 entries | master | 1.4 | 2.9 | 4.3 | 4.0 | 2.9 |
  | | this change | 12.1 | 23.2 | 40.0 | 56.7 | 58.3 |
  | processOwnAttributes, immutable, 1 (no pin; control) | master | 113.7 | 216.3 | 364.2 | 549.0 | 550.4 |
  | | this change | 115.1 | 232.3 | 425.7 | 550.7 | 548.8 |

  On master the mutable rows collapse because of the single-set pin that came
  with the removal of `pendingRoot` (entry below); the sparse-list row is the
  old walk's critical section and iterator chain.
- **Single-thread cost** (`walk_pin_benchmark single`, `perf stat -r 3`, three
  interleaved rounds, a fresh library copy per run; A/A control = this change
  rebuilt with a dead padding function, within 1.5 % of it in every case;
  cycles per walk):

  | case | master | single pin set | this change | this change + padding |
  |---|---:|---:|---:|---:|
  | processOwnAttributes, mutable, 1 | 101.1 | 102.5 | 110.6 | 109.9 |
  | processOwnAttributes, mutable, 16 | 268.5 | 250.1 | 272.4 | 268.6 |
  | sparse list, 3 (small form) | 67.5 | 136.2 | 140.4 | 141.2 |
  | sparse list, 16 | 2,420.6 | 257.0 | 265.0 | 261.3 |
  | processOwnAttributes, immutable, 1 (no pin) | 28.3 | 25.5 | 25.1 | 25.5 |

  The shard lookup is +9 instructions per pinned walk. Against the single pin
  set the 16-attribute mutable walk pays +22 cycles for those 9 instructions;
  hardware counters put the difference in instruction fetch (`ic_fetch_stall`
  +19 cycles per walk, frontend stalls +15), with instruction-cache, branch and
  data-cache misses unchanged -- the layout of `processOwnAttributes`'s loop
  around the larger inlined pin, not the lock or memory. The same walk measures
  268.5 cycles on master and 250.1 with the single pin set at the same
  instruction count (837 / 839), so layout alone moves it by that much. A
  variant with the pin out of line was measured and rejected: +21 instructions
  per walk, and the unpinned immutable walk paid the two calls too
  (25 -> 37 cycles).
- **Tests.** `SparseListWalk.ConcurrentWalkersArePinnedInTheirOwnShards`: 20
  ProtoThreads (more than the 16 shards) each walk a list only their pin keeps
  alive, all held inside their callbacks while the main thread runs
  collections; the pins are spread over every shard with at most two per
  shard, no probe is freed during the walks, all are freed after them, and
  every pin is released. With every thread forced onto one shard the
  distribution assertions fail; with the pin removed the probes are freed
  mid-walk.

### Changed -- `ProtoSparseList::processElements` holds no critical section across its callback

- **The AVL form ran the whole walk, every callback included, inside one GC
  critical section** (`core/ProtoSparseList.cpp`, 3.3.1 lines 412-419): it
  walked an iterator chain of Cells allocated on the caller's context and held
  only in a C++ local, and the critical section was what kept the chain alive.
  A thread inside a critical section never parks, so no stop-the-world could
  begin until the walk ended: a callback that waited for a collection, or for
  another ProtoThread that needed one, waited for the whole walk or forever
  (rule 12 of docs/EMBEDDER-CONFORMANCE.md, reached through protoCore's own
  API), and a callback that allocated under a hard heap limit could not wait
  for headroom, so the heap overshot the ceiling by one batch per refill.
- **The walk now allocates nothing and holds no critical section**: an
  in-order walk of the tree (`sparse_avl::inorder`, as `ProtoMap` already
  does) or of the small form's inline pairs. The callback may allocate, call
  `safepoint()`, park, wait on another ProtoThread and run arbitrary code.
- **The receiver is pinned for the duration of the walk**, with the root-set
  pin `processOwnAttributes` uses (`WalkPin`, moved to
  `headers/proto_internal.h`; no new root mechanism and no new line in the
  root scan). The critical section used to keep the receiver alive
  implicitly -- no collection could run -- and runtimes rely on that: the tree
  `getOwnAttributes()` answers for a MUTABLE object is reachable, once a write
  supersedes the state, from nothing but the caller's C++ local (protoPython
  and protoJS walk such trees). The small form held no critical section even
  before, so its receiver was unprotected; it is pinned too. Cost: one root-set
  mutex pair per walk of a non-empty list, in the walking thread's own root set
  (see the next entry).
- **`ProtoSparseList::processValues`** was declared in `protoCore.h` and never
  defined (a call failed to link). It is defined now, with the same
  guarantees. Additive symbol.
- **protoCore's own walks whose callback neither allocates nor parks**
  (copying keyword pairs out of a dict in `ProtoObject::call` and
  `ProtoSparseListKeywordArguments`, counting a dead space's table entries)
  use a new internal walker, `walkSparseListNoPark`, that pins nothing and
  allocates nothing; before, a keyword dict of more than three entries
  allocated an iterator chain per call.
- **Measured** (`performance/walk_pin_benchmark single`, `perf stat -r 3`,
  three interleaved rounds against master 43fae387, a fresh library copy per
  run; cycles per walk, whole process divided by walks):

  | list            | 43fae387 | this change | |
  |---|---:|---:|---|
  | 3 entries (small form) | 67 | 138 | +70: the pin; the small form allocated nothing before either |
  | 16 entries      | 2,420 | 262 | 9.2x fewer |
  | 64 entries      | 9,560 | 706 | 13.5x fewer |
  | 1,000 entries   | 151,000 | 13,600 | 11x fewer |

  The AVL gain is the iterator chain no longer allocated (one Cell per node
  per walk, plus its sweep, which this single-thread figure does not even
  include). The small form pays the root-set mutex pair and nothing else
  (+256 instructions per walk). `processOwnAttributes`, whose code did not
  change, measured the same on both (mutable 16 attributes 261 / 257,
  immutable 195 / 193).
- **Tests.** `test/SparseListWalkTests.cpp`. Against master 43fae387 the
  critical-section, waiting-callback, heap-ceiling, superseded-receiver and
  pin-nesting tests fail (the waiting callback times out after its bounded
  8 s wait; the heap peaked at 4.1 M cells against a 662 k ceiling), and the
  small-form garbage-receiver test fails there too (all three probes freed
  mid-walk: the small form was never protected). With the pin removed from
  this change, all four receiver tests fail (the walk reads a freed tree:
  wrong pairs, short walks).

### Removed -- `ProtoContext::pendingRoot`

- **`ProtoContext::pendingRoot` is gone, and with it the three
  `PendingRootAnchor` guards** (`ProtoContext::newList(n, items)`, the
  `ProtoLinkedList` builders, `ProtoObject::processOwnAttributes`) and the
  slot's line in the stop-the-world root scan. It was a single `Cell*` outside
  protoCore's rooting design (automatic locals, closure locals, the return
  value, each context's young generation, root sets, the mutables table,
  prototypes), and it had a defect of its own: one slot per context, so a
  nested anchor displaced the outer one for its duration. `newList(n)` called
  from a `processOwnAttributes` callback on the same context unrooted the
  walked mutable state for the length of the build; a collection in that
  window freed the tree under the walk
  (`AttributeWalkRooting.NewListInsideTheCallbackKeepsTheWalkedState` fails
  on 3.3.1).
- **`newList(n, items)` and the `ProtoLinkedList` builders** need no anchor:
  every intermediate is allocated through the building context, so it is on
  that context's young generation, which the root scan records as a root until
  the generation is submitted, and only `ProtoContext::safepoint()` and
  `~ProtoContext` submit it. The builders park with `parkForStopTheWorld`,
  which does not submit, and no path they run creates or destroys a context or
  calls `safepoint()`. Unchanged: no critical section spans the build, the
  builders still park for stop-the-world, and the heap-ceiling checkpoint
  still runs before the first allocation.
- **`processOwnAttributes`** pins the resolved state of a MUTABLE receiver in
  the space's own root set (`ProtoSpaceImplementation::roots`, the set that
  already holds the `ProtoLinkedList` prototype) for the duration of the walk,
  as `ProtoException` pins a value in flight. A superseded state is reachable
  from nothing -- states are reached only through their handle, as the entry
  of the pause's table snapshot -- so the pin is what keeps the tree alive
  when the callback lets a collection run. It allocates no Cell (the walk
  still allocates nothing), nests, and is released on every exit path. An
  immutable receiver is not pinned: its tree hangs off the receiver, which
  the caller keeps reachable. Cost, mutable receivers only: the root set's
  mutex on entry and on exit, measured at about 75 cycles (~226 instructions)
  per walk -- 38 -> 112 cycles for a one-attribute walk, +7 % cycles for a
  64-attribute walk (`perf stat -r 3`, 3 interleaved rounds, a fresh library
  copy per round). Immutable receivers pay nothing measurable beyond the
  layout shift below.
- **Measured, not claimed.** `newList(n, items)` executes 0.4-0.5 % fewer
  instructions without the anchor (n = 1,000 and 100,000), yet ran 2-3 % more
  cycles in the same runs; the immutable walk, whose code did not change, moved
  by +3.5 % cycles at +0.2 % instructions. That pattern points at code layout
  rather than at the change, but no A/A or dead-padding control was run to
  prove it.
- **ABI.** Removing a public field changes the layout of `ProtoContext`
  (`lock`, `criticalSectionDepth` and every later field move), and
  `ProtoContext::CriticalSection` is inline in the header: every embedder
  must be rebuilt against this version, and the release that carries it must
  bump SOVERSION. No runtime of the ecosystem referenced `pendingRoot`. The
  public layout of `ProtoSpace` is unchanged.
- **Tests.** `test/AttributeWalkRootingTests.cpp` (superseded state, nested
  `newList` in the callback, a concurrent writer thread with an allocating
  callback) fail when the pin is removed; `BulkListBuild.YoungGenerationRootsTheBuild`
  and `LinkedList.YoungGenerationRootsALongBuild` fail when a builder submits
  its young generation mid-build (calls `safepoint()` instead of parking).
  `BulkListBuild.PendingRootKeepsASubmittedValueReachable` is removed with the
  mechanism it tested.

### Known limitations of 3.4.0

- **The pinned walk of a small collection costs more than it did in 3.3.1.**
  A 3-entry sparse list walked in 67.5 cycles inside a critical section that
  pinned nothing; it now takes about 120 cycles, the price of the pin that
  makes the walk safe. A walk of a MUTABLE object's own attributes pays the
  same pin (about 75 cycles when it was a mutex pair, less since the
  single-writer sets). Skipping the pin would weaken the guarantee.
- **Walk pins of threads outside the stop-the-world quorum share 16 shards.**
  Beyond 16 such threads walking at once, threads k and k + 16 contend on one
  mutex. Concurrent walks were not measured beyond 8 threads.
- **The terminal stop waits for a safepoint.** A thread still running when
  its space is destroyed is stopped at its next safepoint, allocation, heap
  wait or unmanaged region; a native loop with none of these keeps
  `~ProtoSpace` waiting. A stopped thread never returns, joining it never
  returns, and its stack and thread-local storage are left as they are.
  Joining first remains the rule.
- **A space destroyed during its sweep stops the sweep only at segment
  claims.** With few, very large segments (one context holding the whole
  heap) the check comes too rarely to shorten the destructor (about 1.1 s
  either way in the benchmark). A per-cell check was not added to the
  collector's hottest loop.
- **The symbol index uses more memory:** 98.8 MB at 1M symbols, against
  roughly 32 MB of list nodes before. Sparse, never-changing 64-slot nodes are
  the price of a lock-free table with no reclamation scheme.
- **No deterministic test for the threadless rejoin under globalMutex.** The
  fix removes the race window, so no interleaving is left to pin; the
  heap-limit suites exercise the path under ThreadSanitizer.
- **A thread that constructs several spaces owns the main walk-pin set of the
  last one only**; it pins in the shards of the others.
- **Unproven layout attribution.** `newList(n, items)` ran 2-3 % more cycles
  with 0.4-0.5 % fewer instructions after the `pendingRoot` removal; it looks
  like code layout, but no A/A control was run for that measurement.
- **Still declared without a definition:** `ProtoSpace::getThreads`,
  `getThreadByName`, `allocThread` and `deallocThread`. A call fails to link.

## [3.3.1] - 2026-10-26

Released 2026-10-26. A patch release that makes unmanaged regions and
string conversion cheaper. Internal changes only: no public type, function
or contract changed, the installed headers are those of 3.3.0, and
SOVERSION stays 4. A runtime gets them by running against the new library;
it needs no rebuild and no source change.

### Changed -- cheaper unmanaged regions and string conversion

- **`UnmanagedScope` no longer wakes the collector at every entry.** The
  outermost entry of an unmanaged region (`goUnmanaged`) took the global
  mutex and notified the collector's condition variable every time, which
  woke an idle collector once per region: a futex wake and a context switch
  per region, for example per input line when a runtime reads lines through
  `blocking()`. The entry now notifies only while a stop-the-world is raised,
  the only time the collector waits for the quorum. Increment then flag
  read, both seq_cst, so no wakeup is lost; the argument is written above
  `multispace::goOut` (core/MultiSpace.cpp). With a single registered space,
  the normal case, entry and exit also skip the global mutex. With several
  spaces they take it as before.
  Empty scope, one thread: 262-284 ns -> 51-70 ns, with no system time left
  (it was 0.4 s per 2 M scopes). Four threads: 1.66-1.72 us -> 0.28-0.31 us
  per scope (`performance/unmanaged_tostring_benchmark.cpp`, 3 interleaved
  runs per library).
- **`ProtoString::toUTF8String` / `toStdString` copy leaf bytes in blocks.**
  The conversion decoded and re-encoded every code point through the rope
  iterator, about 15 ns per byte, and an inline string went through a newly
  allocated leaf. It now appends each leaf's payload with one copy when the
  leaf is ASCII, and runs the old per-code-point conversion over that one
  leaf otherwise. The output is the same byte for byte, malformed leaves
  included. 80-byte ASCII line: 1.20-1.25 us -> 73-78 ns; 45-byte non-ASCII
  line: 586-632 ns -> 128-135 ns; 3-byte inline string: 118-125 ns -> 17-18 ns;
  64 KiB rope: 17-19 ns/byte -> 0.7 ns/byte.
- Measured end to end with the same runtime binaries loading either
  library (3 interleaved rounds, load average 7-8): protoClojure's
  `examples/showcase/grep.clj` over a 115 MB log 18.7 s -> 13.2 s. The
  standard workloads of protoClojure, protoScala, protoST, protoPython and
  protoJS show no change outside the spread of an A/A control of the 3.3.0
  library against itself (0.94-1.15 on the same jobs).

## [3.3.0] - 2026-10-25

Since 3.0.0. Released 2026-10-25. Collects the 3.1.0 and 3.2.0 work, which
was not tagged on its own. Additive throughout: SOVERSION stays 4, and no
data member of a public class changed since 3.0.0 (only functions and new
types were added). Verified: a protoClojure built against 3.2.0 passes its
suite against the 3.3.0 library without a rebuild. A runtime that uses a
3.1, 3.2 or 3.3 function requires that version
(`find_package(protoCore 3.3 REQUIRED)`; Debian: `protocore (>= 3.3.0)`).

### Added -- `ProtoLinkedList`, a collectable list built at the front (3.3.0, additive: SOVERSION stays 4)

- **New type `ProtoLinkedList`**: an immutable singly linked list of 64-byte
  cells of up to four elements, for sequences built at the front, read at
  their head and dropped: returned values, Lisp lists, arguments a method
  keeps. Nothing is interned, so a list nobody references is garbage; a
  `ProtoTuple`, by contrast, is interned and perennial, and must not be built
  per operation.
  - Every cell is full except the head (the list is aligned at its end) and
    holds the count of its suffix, so every suffix is a list and equal lists
    have the same cell boundaries.
  - `prepend` (cons) allocates one cell; `getFirst`, `getSize` and `isEmpty`
    none; `getRest` none when the head holds one element, one cell
    otherwise. `getAt`, `removeFirst` and `takeFirst` walk k / 4 cells.
    `prependAll` shares its tail; `reverse`, the builders and the conversions
    are O(n). n elements take ceil(n / 4) cells.
  - `ProtoLinkedListCursor` walks a list without allocating.
  - `isEqual` compares element words; `getHash` is `ProtoTuple`'s hash of the
    same elements. `asList` returns a new `ProtoList`; `asTuple` the interned
    tuple, for when identity is needed.
  - `ProtoContext::newLinkedList`, `newLinkedListFromArray` (several returned
    values in one cell), `newLinkedListFromList`, `newLinkedListFromTuple`;
    `ProtoObject::isLinkedList` / `asLinkedList`;
    `ProtoSpace::getLinkedListPrototype` / `setLinkedListPrototype`.
- **Pointer tag 29** (`POINTER_TAG_LINKED_LIST`), approved by the
  maintainer; 34 tags remain free. `CellType::LinkedList` is appended at the
  end of the enum.
- **No change for a program that does not use the type**: no existing type,
  allocation path or collector phase changes, and the public layout of
  `ProtoSpace` is that of 3.2.0. The prototype is reached through accessors
  backed by `ProtoSpaceImplementation` (the `impl` field, unused until now)
  instead of a new public field, so a binary built against 3.2 runs against
  3.3 without a rebuild; it is pinned in a root set of the space, so the
  collector's root scan is unchanged, and the empty list is one perennial
  cell per process. `test/LinkedListTests.cpp` pins `sizeof(ProtoSpace)`
  and the offsets of its fields on libstdc++ x86-64.
- **A runtime that uses the type requires 3.3.0**:
  `find_package(protoCore 3.3 REQUIRED)`; such a binary fails to load against
  an older 3.x library with an undefined symbol at start-up; a Debian package
  declares `Depends: protocore (>= 3.3.0)`.
- Specification: `docs/specs/2026-10-25-linked-list-design.md`. Tutorial:
  `docs/tutorials/linked-list/`, with the example
  `examples/linked-list/01_front_built_sequences.cpp`. Tests:
  `test/LinkedListTests.cpp`.

### Added -- `ProtoString::intern` and one canonical form per short spelling (3.2.0, additive: SOVERSION stays 4)

- **`ProtoString::intern(context)`**: the canonical, interned form of a
  string. It returns the same pointer for a string that is already
  canonical (an inline string or a symbol); otherwise it returns the symbol
  with the same content, looked up from the string itself (no C string is
  built) and interned on first sight. A lookup of an interned spelling
  allocates nothing. A runtime interns the attribute names it knows at
  module initialization with `createSymbol`, and a name computed at run time
  (`obj['a' + '1']`) with `intern` before the attribute access. A runtime
  that calls it requires protoCore >= 3.2.0.
- **Fixed: a short non-ASCII spelling had two pointers.** A spelling of at
  most `INLINE_STRING_MAX_BYTES` (6) UTF-8 bytes is canonical as an inline
  string, whatever its codepoints. Concatenation and slicing already produced
  that form; `createSymbol`, `ProtoString::fromUTF8` /
  `ProtoContext::fromUTF8String` and `ProtoString::create(list)` produced it
  for ASCII only, so `createSymbol("año")` was a table symbol while
  `"a" + "ño"` was an inline string, and an attribute set under one was not
  found under the other. All constructors now produce the inline form, and
  the symbol table never holds a short spelling (`SymbolTable::intern` and
  `lookupByContent` return the inline form of a short heap string).
- `createSymbol` of malformed UTF-8 now interns the string `fromUTF8` builds
  from the same bytes (normalised), so both give one pointer; it used to
  intern the raw bytes.
- Embedders should be fully rebuilt: no signature changes, but which
  representation a short non-ASCII string has changed.
- Tests: `test/StringCanonicalFormTests.cpp`.

### Changed -- a heap string is its rope root (3.2.0, internal: SOVERSION stays 4)

- **No header cell.** A heap string or symbol handle points directly at the
  root of its AVL tree, a `StringLeafNode` or `StringInternalNode`;
  `ProtoStringImplementation`, which only held that root, is gone. A string
  that fits in one leaf is one Cell instead of two, and every longer string
  saves one Cell. The handle keeps `POINTER_TAG_STRING` / `POINTER_TAG_SYMBOL`
  (`isStringTagFast` is inlined in embedders), and both node types start with
  a `node_kind` byte from which `heapStringRoot` re-tags the root.
- `ProtoObject::getHash` hashes every string by content: the cell of a heap
  string is now a node, whose `Cell::getHash` is its address.
- `ProtoString::asCell` returns the root node's cell.
- The retired content-keyed intern map (`internString`, `StringInternSet`) is
  removed; `ProtoSpace::stringInternMap` stays, held null, so the layout of
  `ProtoSpace` does not change.
- Tests: `test/StringRootTests.cpp` (node_kind offset in both node types, the
  handle is the root, cell counts per string).
- **36-byte leaves, filled.** The leaf layout gave its padding to the
  payload: `StringLeafNode::MAX_PAYLOAD` is 36 (was 32). The builder splits at
  a leaf boundary instead of halving the length, so every leaf but the last
  is full: B bytes are `ceil(B / 36)` leaves and `2 * ceil(B / 36) - 1` cells
  (was `2 * ceil(B / 32)` at best; halving left a power-of-two length in
  32-byte leaves). Measured by the tests: 7 to 36 bytes are one cell (was 2, and 4 for 33 to
  36 bytes);
  467 ASCII characters are 25 cells (was 32); 1 MiB is 29,128 leaves (was
  32,768). Content, size and hash goldens are unchanged; the rope-shape
  goldens of `StringBuildTests` were updated.

### Improved -- the mutable table's states are not roots (3.1.0, no API change: SOVERSION stays 4)

- **A state is live only while the mark reaches its handle.** When the mark
  reaches a mutable handle, it marks the handle's state as found in the
  table snapshot taken at the pause; the table's own nodes are marked
  without their values. Until now every state of the table was a root until
  its handle had been swept, so a chain of mutable objects, each state
  pointing at the next handle, was freed one link per cycle, and a cycle
  among mutable objects was never freed. Both are now freed in one cycle
  (`docs/GLOBAL_MUTABLE_TABLE.md`, "States are not roots";
  `docs/GarbageCollector.md`, Phases 2, 4 and 5b).
- **Measured.** 300,000 protoClojure atoms, each pointing at the next, only the newest held, under a 1,000,000-cell ceiling: 461 -> 14 cycles (medians of three interleaved runs), 100.6 s -> 0.51 s, live set after the last cycle
  1,802,173 -> 26,591 cells, maximum resident set 157 -> 77 MB.
- **Cost.** With 500,000 live mutable objects held in a rooted list (a scratch benchmark outside the repository, five interleaved runs, medians of nine cycles, AMD Ryzen 5 5500U, remeasured with the final code on 2026-10-24), the mark phase (resume to sweep start) took
  350.0 ms against 263.4 ms before (+33 %), the whole cycle 708.1 against
  621.8 ms (+14 %), for 4.5 M marked cells in both; with the same handles
  linked in one chain from a root, 392.1 against 246.6 ms (+59 %) and
  714.7 against 571.3 ms (+25 %). At 50,000 handles: +27 % / +43 % mark,
  +11 % / +18 % cycle. The after-trace order of the earlier draft measured
  the same within noise (+30 % / +64 % mark at 500,000). The chain is the costly shape: the old trace reached
  each state from its table node, in table order, with many independent
  misses in flight; now a linked chain is followed handle by handle, one
  dependent miss after another, as an immutable linked list would be.
- **Mechanism** (`core/ProtoSpace.cpp`): before the trace one walk of the
  snapshot marks the table's nodes and indexes its entries by ref
  (`MutableStateIndex`, at most 32 bytes per entry outside the cell heap);
  `Marker::scan` follows the handle -> state edge through the index. With
  `PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF` the states stay roots: a handle
  that survived a cycle is never swept there.
- **Dead states become tombstones.** A dead mutable's table node outlives
  its state: it stays in the live table until Phase 5b, and the shard-tree
  versions mutators build meanwhile share it; those versions are young
  cells, which the next cycle scans. The first implementation freed the
  state in the sweep, so the next cycle read freed memory through them and
  kept the cells reusing it alive. Measured with instrumentation: handles
  released by Phase 5b were shaded again in the next cycle, and protoJS
  `cli/promise-rejections-bounded-memory` grew to 1.47 M live cells (about
  160,000 with the states as roots) and ran out of memory under its
  1,500,000-cell ceiling when the table's nodes were marked before the
  trace. Marking them after the trace only slowed the growth (the young walk
  then traced the snapshot's values too); that was the "unexplained"
  out-of-memory of the earlier drafts. Now the trace marks each unreached
  state without scanning it (`retireDeadStates`), and after the sweep the
  ones the sweep found among its candidates have their two references
  cleared (`emptyRetiredStates`). What a dead state held is still freed in
  the same cycle; the emptied cell is freed once nothing scanned reaches it.
  With it the nodes are marked before the trace again. protoJS's test now
  peaks at 130,000-160,000 live cells; protoPython `protopyc_gc_rooting`
  takes 12 s (35 s with the defect, 13 s with the after-trace order). New
  test: `MutableStatesNotRoots.OldTableVersionsNeverKeepReusedCells` (938
  of 60,000 probes kept alive without the fix, on every run;
  `docs/GLOBAL_MUTABLE_TABLE.md`, "Dead states become tombstones").
- **Whole-table walkers.** Between a cycle's sweep and its Phase 5b a dead
  handle's entry names a freed state. `findMutableCycles`, the one walker
  that reads the table's values, now waits for
  `multispace::mutableReleasesPending` to be zero before it scans.
- **Several spaces keep the states as roots.** A state is a cell of the
  space whose context wrote it; when a context of space B writes the state
  of a handle of space A that only A reaches, a B cycle that did not root
  the states freed it while the handle lived
  (`MutableStatesNotRoots.StateWrittenByAnotherSpaceLivesWhileItsHandleLives`).
  A cycle that starts with more than one live space therefore roots the
  states, as before; the rule is chosen per cycle at the pause, and such a
  cycle first waits for any release still pending from a cycle that did not
  root them (`docs/GLOBAL_MUTABLE_TABLE.md`, "Several spaces").
- **One space per process is the recommended model.** Several spaces stay
  supported and are documented as not recommended: while more than one is
  live the states are roots, collections wait for each other, and freed
  cells wait for a grace period (`docs/GLOBAL_MUTABLE_TABLE.md`,
  "Recommended model"; `docs/EMBEDDER-CONFORMANCE.md`). New function
  `ProtoSpace::liveSpaceCount()` (static) reports how many spaces are live in
  the process, so a runtime or a test can check that it created none of its
  own. `docs/MemoryModel.md` section 7 and conformance rule 13 are rewritten
  for the new rule.
- Tests: `test/MutableStatesNotRootsTests.cpp`;
  `ProtoLazyObject.MutableChainIsFreedInOneCycle` replaces the control
  `MutableChainControlUnravelsOneLinkPerCycle` (3,000 links: 3,000 freed by
  one cycle, 0 on the previous code); `MutableCycleDetector.UnreachableCyclicMutablesAreReleased`
  and `ReachableCyclicMutablesAreKeptAndReported` replace
  `CyclicMutablesAreNeverReleasedAndDoNotDecay`.

### Added -- lazy objects (3.1.0, additive: SOVERSION stays 4)

- **`ProtoObject::newLazyChild(context, producer)`**: an immutable child
  object with a lazy slot, a value computed at most once by `producer` and
  cached in the object (`headers/protoCore.h`, `core/ProtoLazyObject.cpp`).
  The slot is one compare-and-set state machine -- `claimLazy`,
  `unclaimLazy`, `publishLazy`, `getLazyState`, `getLazyValue`,
  `getLazyProducer`, `isLazyObject` -- with no lock and no allocation.
  Once the value is published, the collector stops tracing the producer
  from the next cycle, so what it captured is released.
- **Why.** A value cached in a mutable object lived in the global mutable
  table, whose states were roots until the handle was swept: a chain of
  such objects, each pointing at the next, was freed one link per cycle
  (fixed in this version, above). A lazy object's value is a field of an
  ordinary object cell, written once, with no table entry and no
  compare-and-swap on a shard, so an unreachable chain of lazy objects is
  freed in the cycle that finds it unreachable. protoClojure's lazy
  sequences are built on it.
- **No pointer tag and no layout change.** The cell
  (`ProtoLazyObjectCell`, `headers/proto_internal.h`) derives from
  `ProtoObjectCell`, carries tag 0 and `CellType::Object`, and fills the
  64-byte cell with three fields; `ProtoObjectCell` gains one virtual,
  declared after the existing ones. The collector-safety argument (no
  barrier under the concurrent mark) is on the class.
- Tests: `test/ProtoLazyObjectTests.cpp` (state machine, one claim and one
  publication across threads, value survival, producer release, an
  unreachable 3,000-link chain freed within three cycles).

### Added -- waiting without stalling a collection (3.1.0)

- **`ProtoThread::yield(context)` and `ProtoThread::sleepFor(context,
  microseconds)`** (`headers/protoCore.h`, `core/Thread.cpp`): the calling
  thread gives up the processor, or sleeps, outside the stop-the-world quorum
  of every space it belongs to, and on the way back parks for a
  stop-the-world in progress and clears its caches, as at a safepoint. This
  is the bracket `join` already uses. A runtime that polls for a condition
  another thread establishes -- a lazy object another thread has claimed, an
  undelivered promise -- calls these between polls instead of
  `std::this_thread::yield` / `sleep_for`: a registered thread in a bare OS
  wait reaches no safepoint and stalls every collection of its spaces.
  Inside a critical section the thread cannot leave the quorum; the call
  then waits holding it and says so once on `stderr`, as `join` does.
- Test: `ProtoLazyObject.WaiterOnClaimedLazyObjectDoesNotBlockCollection`,
  a ProtoThread polling a claimed lazy object while the space completes
  three collection cycles. With `std::this_thread::yield` in the waiter in
  their place the cycle count does not move and the test fails after 20 s.

### Fixed -- review of the lazy objects before release (3.1.0)

- **The producer is handed out only before a publication begins.**
  `getLazyProducer` answered the producer in Publishing too. With a
  publisher of another space, which this space's pause does not stop, a
  read in Publishing could follow a pause the publisher's epoch load
  preceded, and the collector would then stop tracing a producer the
  reader held one cycle early. It now answers nullptr from Publishing on,
  and the compare-and-set that leaves Unrealized/Claimed, the epoch load
  that follows it, the reader's state load and the Phase 2 epoch increment
  are sequentially consistent, which makes the epoch argument hold across
  spaces (`docs/GarbageCollector.md`, "Lazy objects without barriers").
- **`findMutableCycles` follows lazy values.** The detector walked an
  object cell's own fields and ignored the lazy slot, so a mutable cycle
  closed through a lazy value (a mutable holder whose state reaches a lazy
  object whose value reaches the holder) was missed and the report said
  "acyclic and complete". It now follows the value and producer exactly as
  the collector traces them (`ProtoLazyObjectCell::processLazyReferences`).
  A loop with no mutable handle through a lazy object (a self-referential
  lazy sequence) is an ordinary, collectable immutable cycle and is not
  reported. Tests: `MutableCycleThroughALazyValueIsReported`,
  `SelfReferentialValueIsNotAMutableCycleAndIsFreed`.
- Test: `EightThreadsRealiseOneSharedChainUnderCollection`, eight
  ProtoThreads realising one shared 1,500-link chain while cycles are
  requested continuously (run under ThreadSanitizer and AddressSanitizer).

## [3.0.0] - 2026-10-22

**Breaking API and ABI change (SOVERSION 3 -> 4).** One method type, two ways
to call it.  Reference and migration guide: `docs/CALLING_CONVENTION.md`.

### Changed

- **`ProtoMethod` receives descriptors.**  Its last two parameters are
  `const ProtoArguments*` and `const ProtoKeywordArguments*` instead of
  `const ProtoList*` and `const ProtoSparseList*`.  A descriptor reads like the
  list it replaces (`getSize`, `getAt`, `has`; `getAt(key)`,
  `processElements`), so code that only reads its arguments compiles once
  the types change; `asList` / `asSparseList` answer real lists for code that
  keeps or derives them.  The method does not depend on the call form.
- **`nonMethodCallback`** and the **`ProtoContext` constructor's** `args` /
  `kwargs` take descriptors.  The binding reads them, and now also matches a
  keyword keyed by the interned name's pointer (it matched only the content
  hash before).
- **The list form of `ProtoObject::call`** passes descriptors over the lists:
  a small list is read in place and the rest is copied into local arrays of
  the call's frame; the method no longer receives a null positional
  argument.  A thread's main method receives its argument list the same way.

- **Integers: the SmallInteger case first, in the function itself.**
  `ProtoObject::asLong`, `ProtoObject::isInteger`, `ProtoContext::fromLong`
  and `Integer::asLong` test for a SmallInteger before anything else instead
  of reaching it through up to three further out-of-line calls; `fromLong`
  makes the same word as `fromInteger`.  The library is compiled with
  `-fno-semantic-interposition` (GCC, Clang), the compile-time half of the
  existing `-Bsymbolic-functions`.  No change to the public header.
  protoClojure `fib` -7 % cycles from this alone.

### Changed — one exception type for every language

Specification: `docs/EXCEPTIONS.md`. Tutorials: `docs/tutorials/exceptions/`.
Examples, run as tests: `examples/exceptions/`.

- **`proto::ProtoException`**: the one C++ exception of every language on
  protoCore. It carries the thrown value, and the exception's type is the
  value's prototype chain (`isInstanceOf`).
  - A handler catches the base type, selects by prototype and rethrows the
    rest unchanged, so an error type exported by a module (in C++ or in
    another language) is caught by name in every language.
  - The value is pinned in a per-space root set while in flight; copies share
    the pin.
  - The class does not derive from `std::exception`, and its out-of-line
    destructor gives it one identity across shared libraries.
- **protoCore's own errors are `ProtoException`s.** `ProtoErrorKind`
  (`InvalidArgument`, `TypeMismatch`, `Overflow`, `DivisionByZero`,
  `ArityMismatch`), `ProtoContext::raise` and `raiseError`.
  - Values come from a per-space `ProtoErrorFactory`
    (`ProtoSpace::setErrorFactory`) that a runtime installs so the errors
    arrive as its own classes. The default factory builds children of
    protoCore's error prototypes (`getErrorPrototype`,
    `getErrorRootPrototype`).
  - The 35 `std::runtime_error` / `std::invalid_argument` /
    `std::overflow_error` throws of the integer operations are gone. Code
    that caught them catches `ProtoException`.
- **Too many positional arguments** raise `ArityMismatch` before the new
  `ProtoContext` registers, in the caller's context. The previous
  `std::invalid_argument` was thrown after registration, which left the
  thread's current context pointing at a dead stack object.
- **A `ProtoThread`'s entry** also stops a `ProtoException` and any foreign
  exception, and the thread leaves the space in order (one line under
  `PROTO_THREAD_DIAG`).

### Added

- **Conformance rule 14**: `exception.kernel_errors_are_proto` and
  `exception.value_pinned_in_flight` (kernel cases), and
  `exception.foreign_type_caught` and `exception.language_error_escapes`
  (new `Host` capabilities `catchForeignError` and `escapeLanguageError`). The
  reference host implements them; two mutant hosts prove the cases fail.
- **`examples/`**: `examples/exceptions/` has a UMD module in its own shared
  library (`protocore_example_geometry`) and four example programs, run as the
  tests `example.exceptions.*`.
- New tests: `ProtoExceptionTest.*`.

- **The array form of `ProtoObject::call`**: positional arguments as a
  pointer and a count, keywords as an array of `ProtoKeywordArgument` (an
  interned name and a value) and a count.  The caller chooses where the
  arrays live and how large they are; nothing is allocated.  C++ floor, one
  argument with caller and callee contexts: 209 ns with a fresh list per
  call (2.14.8) -> 63-66 ns.
- **The descriptor form of `ProtoObject::call`**, for a method that passes
  on the descriptors it received.
- **`ProtoArguments`, `ProtoKeywordArguments`, `ProtoKeywordArgument`**, and
  the bridges **`ProtoListArguments`** and
  **`ProtoSparseListKeywordArguments`** for callers that hold lists.
- New tests: `CallingConvention*` (the three forms reach one method, the
  array form allocates nothing and hands over the caller's array, read
  semantics, `asList`, binding, `nonMethodCallback`, a thread's main method,
  and arguments rooted only by the caller's slots surviving collections that
  run during the call) and `SmallIntegerFastPath.*` (the integer paths at and
  across the bounds of the SmallInteger range).

### Fixed

- **Windows (MSVC) build.** The example geometry module uses
  `std::numbers::pi` instead of the POSIX `M_PI`, which MSVC does not define
  by default, and exports its symbols on Windows so that the examples have an
  import library to link against; `attribute_lookup_benchmark` (GCC inline assembly, LP64
  `long`) is built with GCC and Clang only.
  The Windows package check's consumer asks for protoCore 3.0 (it asked
  for 2.9, which a 3.x package does not satisfy).

## [2.14.8] - 2026-10-19

No public API change; ABI compatible (SOVERSION 3): `ProtoContext`'s
private `bool ownsSlots_` became a private `uint8_t slotsSource_`, with the
same size and layout.  Report: `docs/reports/2026-10-19-context-slot-stack.md`.

### Changed

- **Context slot arrays come from a per-thread stack.**  A context built
  without external slots, or grown with `resizeAutomaticLocals`, took a
  `new[]` and a `delete[]` per call (protoClojure and protoScala construct
  every call's context empty and resize it).  The slots now come from a
  per-thread region of 2^18 slots, reserved on first use and released LIFO;
  a context destroyed out of order leaves a hole that is absorbed once
  everything above it is gone (up to 64 tracked), and the top context grows
  in place.  No thread, external slots or no room fall back to `new[]`.
  The region shares the allocation of the thread's mutable-value cache.
  protoScala `fib30` -24 % cycles, protoClojure `fib` -9 %, `assoc` -9 %,
  `tak` -6 %; protoPython and protoJS, which pass their own frames,
  unchanged.  New tests: `ContextSlotStack.*`.

## [2.14.7] - 2026-10-18

No public API change; ABI compatible (SOVERSION 3).  The write path of an
immutable update, measured against the JVM's persistent maps.

### Changed

- **A new value for an existing key copies the path without rebalancing.**
  `ProtoSparseList` (and so every object attribute update) already copied
  only the root-to-key path, but each copied node recomputed its size and
  height from both children, reading the untouched sibling, and the path
  was rebalanced.  The shape cannot change when only a value changes:
  `sparse_avl::replaceValue` copies the path keeping each node's size and
  height.  Immutable copy-update of an existing attribute: -18 % to -29 %
  with 4,096-65,536 objects, -3 % to -9 % on one hot object.  Inserts and
  removals take the general path.  New tests: `SparseListValueReplace.*`.
- **No spinlock per allocated cell.**  `addCell2Context` took the
  context's spinlock for every cell to guard the young chain against the
  collector, which reads the chain head only inside a stop-the-world after
  its quorum, when the owning thread is parked or out of the quorum.  The
  lock is gone from the push, the collector's read and the owner-side
  detaches: -9 % user cycles on a hot copy-update probe; 0 ThreadSanitizer
  reports.

### Added

- `performance/attribute_lookup_benchmark`: attribute reads (hot, over
  working sets larger than the attribute cache, inherited by depth),
  mutable reads and writes, and immutable copy-updates, against a native
  C++ baseline; every scenario verifies a checksum.
- `PROTO_CACHE_STATS` reports per `getAttribute` call (steps walked, calls
  that avoid every AVL probe, depth found, mutable steps) and
  `getOwnAttributeDirect` hits, not only per chain step.

## [2.14.6] - 2026-10-12

No public API change; ABI compatible (SOVERSION 3).  Two findings of
protoST's pre-talk audit (protoST `benchmarks/reports/2026-10-12-pre-talk-063.md`);
report: `docs/reports/2026-10-12-mark-stack-int-compare.md`.

### Fixed

- **The collector's mark work list was unbounded, outside the cell heap.**
  protoST's `(1 to: 500000) asArray` under a 10 M-cell (640 MB) limit peaked
  at 1.19 GB resident.  Three causes, measured: the young-chain walk pushed
  every reference of ~10 M young cells before the first pop (35 M entries, a
  512 MB `std::vector` after doubling); a cell was marked when popped, so
  82 % of the pops found it already marked; and the main thread's young
  chain was walked twice (through its thread and as `mainContext`).  Now:
  - a cell is marked when it is pushed (mark-on-push), so it is on the stack
    at most once; only the collector touches mark bits, so the marked set is
    unchanged;
  - each source (root, young cell, pen cell) is traced as it is visited, so
    the stack holds one traversal at a time;
  - the mark stack has a fixed capacity (1 M entries, 8 MiB, reused across
    cycles); a push that finds it full leaves the cell unmarked and the
    collector rescans the sources and the marked cells until a pass
    completes without overflow;
  - the marked list is kept in 256 KiB blocks (no copy on growth);
  - the main thread's contexts are scanned once and young chain heads are
    deduplicated.
  The K5 reproduction now peaks at 707 MB and reaches its out-of-memory exit
  in 2.45 s instead of 5.0 s.  docs/GarbageCollector.md, "Mark work list".
- **Integer operations on two SmallIntegers allocated.**  `Integer::compare`,
  `sign`, `negate`, `abs`, `divide` and `modulo` built a sign-and-magnitude
  temporary holding a `std::vector` for every operand: 2 allocations per
  compare, about 7 per divide or modulo.  protoST's demo 2 spent 18 % of its
  single-thread time in malloc/free, and its speed depended on the glibc
  version.  Two SmallIntegers are now answered from their values; results
  outside the range (`-(-2^53)`, `-2^53 / -1`) are promoted by `fromLong`
  exactly as before; division by zero throws the same error.
  A SmallInteger against a LargeInteger is decided by the LargeInteger's
  sign (a LargeInteger is never inside the SmallInteger range); protoST
  compares every divisor with +/-2^62 before each `//` and `\\`.
  `ProtoObject::compare` and `partialCompare` compare two SmallIntegers
  before any type probe.

### Tests

- `GCMarkStack.*`: a large young generation does not flood the stack; each
  young chain is walked once; a 16-entry stack overflows and still marks
  the same live set.  All three fail against 2.14.5.
- `integer.small_operations_do_not_allocate` (`test/int_alloc`, its own
  executable, counts `operator new`; not on Windows): fails against 2.14.5.
  `IntegerSmallPathTest.*` pins the results at the range's edges.

## [2.14.5] - 2026-10-11

No public API change; ABI compatible (SOVERSION 3).  An embedder exits
LeakSanitizer-clean.

### Fixed

- **LeakSanitizer reported leaks at exit in every embedder.**  The reports
  were attributed to 2.14.4, which made four process-wide collector
  structures immortal; they were not from those (each is held by a static
  pointer, which LeakSanitizer scans), and 2.14.3 reports the same leaks plus
  one more (the controller's state of a space alive at exit, whose registry
  2.14.3 destroyed).  A minimal embedder under ASan with `detect_leaks=1`
  showed three sources, all older:
  - *every new symbol left an unreferenced copy of its spelling* -- a real
    leak.  `ProtoString::createSymbol` built a perennial string from the
    bytes and `SymbolTable::intern` built a second one and kept that.  The new
    internal `SymbolTable::internUTF8` builds one copy.  A candidate that
    loses a concurrent intern race is now kept reachable as well.
  - *a destroyed space's heap blocks were referenced by nothing.*  The cell
    heap is never returned to the system, by design (docs/MemoryModel.md
    section 1), but the base pointers were dropped; they are now recorded in
    a process-wide list that is never destroyed.  The memory retained is
    unchanged: retained now means reachable.
  - *the 256 perennial initial roots of the global mutable table* became
    unreferenced once a shard was first written; they are held in an array.
  `~ProtoSpace` also deletes its free-chunk descriptors, which it never did.

### Tests

- **`embedder.exit_leak_clean.{alive,destroyed,respawn}`** (`test/embedder_exit/`):
  an embedder that keeps its space to the end, one that destroys it, and one
  that creates and destroys several, each as its own process with
  `detect_leaks=1` on Linux.  All three fail against 2.14.4 (23808, 24800
  and 92480 bytes leaked).  The CI ASan job now runs the whole suite with
  leak detection on; before the race fix one case,
  `GlobalInterning.ConcurrentInterningAcrossSpacesAgreesOnOnePointer`,
  reported the lost candidate.

## [2.14.4] - 2026-10-11

No public API change; ABI compatible (SOVERSION 3).  Three issues found by
the runtimes adopting the adaptive heap controller, and a data race the new
tests found.

### Fixed

- **False out of memory under the adaptive heap controller with small budgets
  and several threads.**  The rule compared the cells a cycle left
  unreclaimed (`heapSize - freeCellsCount` after the sweep) with the budget H
  less one refill batch per running thread.  Those cells include the
  threads' refill batches, the young generations of calls in progress and the
  cells allocated while the cycle ran: with a 64 MB budget and a few threads
  they reached 75-90 % of the budget while the live set was about 25 %
  (protoJS bounded-memory test on Windows).  The rule is now the design's
  (spec section 3.4): a strike when the live set the cycle *marked*, plus the
  other spaces' heaps, does not fit under H less the batch margin, or when the
  cycle reclaimed nothing (no progress: young generations are pinned, never
  marked, so calls in progress can fill the heap with a small live set).
  Strikes are counted per completed cycle, not per cycle start.  The abort
  message now reports the live set, the other spaces, the unreclaimed cells
  and the cycle's reclamation.  Tests: `AdaptiveHeapOutOfMemoryRule.*` (the
  decision as a pure function, `adaptive::outOfMemoryStrike`; two of four fail
  against the old rule) and `AdaptiveHeapThreadsDeathTest.*` (four threads,
  64 MB, low live set, calls in progress, heavy garbage: false out of memory
  on Windows x2 and macOS in CI run 38118654569, not reproduced on Linux;
  true out of memory still fires with a live set or with young cells that
  do not fit).
- **A process that exits while a space's collector runs could crash.**  The
  adaptive controller's registry of space states, the multi-space registry and
  destroyed-space list were static vectors, and the cycle token's condition
  variable a namespace-scope object; a collector (or a sweep helper) still
  running during static destruction reached them -- `adaptive::cellsPublished`
  for every chunk the sweep publishes -- after their destructors (SIGSEGV at
  exit in protoJS with a worker's space alive).  They are never destroyed
  now, like the sweep helper pool; `multispace::cycleCV` becomes an accessor
  so a space built by a static initializer elsewhere cannot see it
  uninitialized.  Tests: `ProcessExitDeathTest.RegistriesTheCollectorReachesOutliveStaticDestruction`
  (deterministic, SIGSEGV 6/6 before) and `ProcessExitDeathTest.ExitWhileCollectorsRun`
  (stress: 15 of 20 exits crashed before, 0 of 50 after).
- **A data race on the heap ceiling under the controller with several
  spaces.**  `waitForHeapHeadroom` read `maxHeapSize` before taking
  `globalMutex`, while another space's growth rewrote it
  (`recomputeCeilings`).  ThreadSanitizer reported it in
  `ProcessExitDeathTest.ExitWhileCollectorsRun` (CI run 38119125416); the
  read is now relaxed, like every other unlocked read of the ceiling.

### Tests

- **`AdaptiveHeapSteady.HeapStaysFarBelowTheGarbageVolume` gates
  deterministically.**  Its bound depended on how far the law grew S, i.e. on
  the collector's speed against the mutator's: on a loaded runner S reached
  the 16 M-cell budget in four cycles and the heap 15.2 M cells against a
  10 M bound (protoPython CI 38104389529 and 38113972723, first attempts).
  The budget is now a fifth of the garbage volume, so the bound (a quarter)
  holds on any machine, also with S started at the budget.  It leaves
  `CLOCK_DEPENDENT_TESTS`.
- **Clock-dependent cases skip themselves when protoCore is a subproject.**
  `AdaptiveHeapStorm.SoftLimitSettlesWithinBoundedCycles` has no
  deterministic form (S last changed at cycle 75 on a loaded runner,
  protoPython CI 38115542237) and stays informational.  protoCore's own CI
  never gated on such cases, but a runtime that adds protoCore with
  `add_subdirectory` ran them in its gating ctest.  Every case in
  `CLOCK_DEPENDENT_TESTS` now calls `PROTOCORE_CLOCK_DEPENDENT()`
  (`test/ClockDependent.h`) and skips, with a message, unless
  `PROTOCORE_CLOCK_DEPENDENT_TESTS=ON`, the default only when protoCore is
  the top-level project.


## [2.14.3] - 2026-10-11

No library code change; ABI compatible (SOVERSION 3).  The header changes
only in documentation.

### Fixed

- **`check_static.py` told a runtime that calls `enableAdaptiveHeap` that it
  never sets a heap limit.**  The `heap_policy` note looked only for
  `setHeapLimits`; `enableAdaptiveHeap` (2.10.0) is the documented way to bound
  the heap ([EMBEDDER-CONFORMANCE.md](docs/EMBEDDER-CONFORMANCE.md), "Heap
  sizing").  Either call now counts.  `--self-test` covers the note with four
  fixtures; with the old condition it fails.

### Documentation

- **`ProtoContext::safepoint()` states its rooting obligation.**  Call it only
  where every cell the context allocated and still uses is reachable from a
  root, and never on a context another activation is using.  Until the
  submission, the young chain protects a cell held only in a C++ local; from
  the submission on, nothing does.  protoPython's call frame was held this way:
  a nested function lost its enclosing variables once collections ran
  (`NameError`, 4-9 runs in 24 under pacing; fixed in protoPython, not here).
  Rule 3 and checklist C3 in
  [EMBEDDER-CONFORMANCE.md](docs/EMBEDDER-CONFORMANCE.md) now name the
  safepoint as well as the allocation, and
  [FIELD-NOTES.md](docs/FIELD-NOTES.md) case 15 records the investigation.
  It also corrects the release bisection that pointed at 2.12.0's pacing: the
  same protoPython binary fails 10 of 12 runs against 2.11.0 too.

## [2.14.2] - 2026-10-04

No public API change; ABI compatible (SOVERSION 3).  The four collector
adjustments approved after the [final re-measurement](docs/reports/2026-10-04-final-remeasurement.md)
(its section 6); evidence and data in
[docs/reports/2026-10-04-collector-adjustments.md](docs/reports/2026-10-04-collector-adjustments.md).
Synthetic workloads, medians of 3, one notebook-class CPU (Ryzen 5 5500U).

### Changed

- **The sweep walks one chain for a single allocating thread that has its
  runway** (A1).  On 2.14.1 the 8-chain walk made protoClojure
  `coll_alloc` with one task 29 % slower than on 2.10.2 (11.25 -> 14.52 s
  in one session of this work): the sweep ran far ahead of the lone mutator, whose
  allocations then wrote cells that had gone cold or sat modified in the
  collector's cache (11 G more mutator cycles and 33 M more DRAM fills;
  +26 to +54 % on every placement of the two threads).  The walk is now
  wide while a thread waits for headroom, when more than one thread
  allocated since the last cycle (`getFreeCells` notes the thread of each
  refill), when the cells left before the ceiling are below pacing's
  runway or two free chunks per running thread, or with
  `PROTOCORE_GC_SWEEP_ENGAGE=always`; one chain otherwise
  (`sweep::cursorsFor`, `sweep::mutatorsShort`).  `coll_alloc` with one
  task: 14.90 -> 11.82 s (2.10.2: 11.25).  Multi-threaded workloads walk
  wide as before (within -6 to +5 %, the run-to-run spread).  A cycle whose sweep walked one chain leaves the
  adaptive controller the throughput of the last wide sweep.
  The instrumented build prints `wide_segments` and `narrow_segments`.
- **Adaptive controller: the live-set floor** (A3).  After a cycle that
  reclaimed fewer cells than its live set -- the first cycle included,
  which the law otherwise skips -- the soft limit is raised to at least
  `min(H, 2 L + runway)`, by at least a doubling (`adaptive::liveSetFloor`).
  A program whose start-up live set sits just below S0 (protoST: 1.7 M
  cells against 2 M) ran a futile first cycle, kept S at S0, and ran the
  next one after a thin slice of allocation.  protoST `fib.st` under the
  controller: 1.56 -> 1.29 s (protoST's fixed limit: 0.42 s; the start-up
  cycle and a cycle waited for at exit remain).  Where cycles reclaim less
  than they mark the floor buys memory (`py/binary_trees` 340 -> 553 MB).

### Fixed

- `softHeapLimit` is stored with a relaxed atomic store (`setHeapLimits`,
  the controller): the sweep now reads it without the lock.

### Not changed, with evidence

- **Pacing** (A2).  The re-measurement attributed +1-6 % at six threads
  and 40 M cells to pacing's early starts.  In this session 2.14.1 was not
  slower than 2.10.2 there (`doctree` 9.85 -> 9.69 s, `wordfreq` 7.60 ->
  7.29 s), removing the early starts made those runs 2-12 % slower, and a
  shorter runway (until the sweep's first cells are back) ran 25-40 % fewer
  cycles but was up to 13 % slower and let waits back in on a CI runner.
  The runway is 2.14.1's.
- **`immutable_sharing_benchmark` +8.5 % cycles** (A4) is code layout: the
  same 4.574 G instructions, the hot functions identical in size and moved
  across 64-byte boundaries, 41 times more switches between the op cache
  and the decoder; with every function aligned to 64 bytes 2.14.1 runs in
  2.996 G cycles against 2.10.2's 3.023 G.  No code change.

## [2.14.1] - 2026-10-03

No public API change; ABI compatible (SOVERSION 3).  One test-only symbol
is added to the internal header.

### Fixed

- **An exiting thread could be walked by a stop-the-world it was not part
  of** (GitHub issue #3).  `thread_main` left the stop-the-world quorum
  (`runningThreads`) as soon as the thread's body returned, and only then
  rebuilt `space->threads` without the thread, allocating in its root
  context.  In that window a cycle could stop the world without the thread,
  scan its context and capture its young chain while it ran, and the
  concurrent young-chain walk read cells the rebuild was still constructing;
  an allocation in the window could also park the uncounted thread and let
  it stand in for a running one in the quorum count.  ThreadSanitizer
  reported it in about 3 of 40 runs of
  `GCRootScope.CandidateReachableOnlyFromAYoungCellSurvivesACycleForcedAtOnce`
  since at least 2.11.0.  The thread now leaves the quorum in the same
  `globalMutex` critical section that publishes the threads list without
  it.  New test `ThreadExitQuorum.AThreadStillInTheThreadsListHoldsTheStopTheWorld`
  (failed on every run before the fix) drives the window through a
  test-only hook in the internal header, `threadExitHook`, null in every
  build.

## [2.14.0] - 2026-10-03

Additive API; no ABI break (SOVERSION 3).  Milestone 4 of the
collector-throughput design ([spec](docs/specs/2026-10-03-collector-throughput-design.md)
§ 6 and decisions 5-6; [report](docs/reports/2026-10-03-collector-throughput.md),
"M4" and "Hardware class").  Synthetic workloads, median of 3, one
notebook-class CPU.

### Added

- **Helper threads for the sweep.**  While mutators wait for heap
  headroom, up to K helper threads of one process-wide pool sweep beside
  the collector thread, claiming runs of 128 segments; each sweeper keeps
  and publishes its own chunk, segment chains and finalized refs; the
  collector merges the refs before Phase 5b and runs the embedder
  (`ProtoExternalPointer`) finalizers the helpers left, one at a time on
  its own thread.  Built-in finalizers may run on helpers.  Helpers are
  protoCore-owned `std::thread`s (not `ProtoThread`s), never allocate,
  start lazily, stop with the last space, and a forked child gets a fresh
  pool.  One sweep at a time; a collector that finds the pool busy sweeps
  alone.  Mutex and condition variables only.
  - K defaults to half the physical cores of one NUMA node (3 on a 6-core
    notebook); `PROTOCORE_GC_SWEEP_THREADS` (0..64) and
    `ProtoSpace::setCollectorHelperThreads` set it; 0 is the serial sweep
    with no pool.
  - **Measured engagement** (default): helpers are kept only while they
    shorten the sweep; otherwise held back for 1, 2, 4 ... 64 sweeps.
    `PROTOCORE_GC_SWEEP_ENGAGE=measured|waiting|always`,
    `ProtoSpace::setCollectorHelperEngagement`.
  - **Hardware-sensitive parameters configurable**: the chains walked in
    lockstep (`PROTOCORE_GC_SWEEP_CURSORS`, default 8,
    `ProtoSpace::setSweepCursors`) and the prefetch
    (`PROTOCORE_GC_SWEEP_PREFETCH`, `ProtoSpace::setSweepPrefetch`).
  - `PROTOCORE_HAS_COLLECTOR_HELPERS`.
- **Measured**: with K = 3, the sweep's cost per cell fell 2.3-2.6x where
  the sweep is the bottleneck (protoJS `records` N = 12: 29 -> 12.5 ns),
  wall time -6 to -18 % on protoJS N = 12 workloads, -4 % / +6 % on
  protoClojure / protoScala t6, single-threaded unchanged; process CPU -2
  to +11 %.  K = 0 is 2.12.0's sweep within noise.  On aged heaps (all
  recycled memory): protoJS `records` N = 12 71.0 s (2.11.0) -> 31.0 s,
  protoClojure t6 117.1 -> 46.4 s.
- `test/ParallelSweepTests.cpp` (20 cases: claiming, equivalence with the
  serial sweep for every width/prefetch/helper setting, no mark bit left,
  embedder finalizers on the collector thread and never overlapping,
  mutable refs merged before Phase 5b, a helper that allocates aborts,
  teardown during a sweep, both destruction orders, pool stop and restart,
  exit with a live space, several spaces, fork, configuration, the
  engagement rule), and the GC suites re-run as ctest entries with three
  helpers engaged on every sweep.
- `.github/workflows/sweep-hardware.yml`: the sweep's tests and benchmark
  on arm64 Linux, macOS arm64 and x64 runners (informational).
- Compiled-out instrumentation: cells handed out from fresh OS blocks
  against recycled chunks.

### Fixed (before release)

- With K = 0 the first version of the parallel sweep was 8-70 % slower
  than 2.12.0's (its cursors drained at every claimed run; a claim walked
  128 links in a row); and ThreadSanitizer found an unlocked read of the
  shared list's head.  All three fixed and measured (report, M4).

### Changed

- `AdaptiveHeapFastAllocator.SoftLimitGrowthIsBoundedByTheBudgetAndTheProbes`
  gates on invariants only and prints the change count (it depended on
  sample noise).

## [2.13.0] - 2026-10-03

No ABI change (SOVERSION 3).  Milestone 3 of the collector-throughput
design ([spec](docs/specs/2026-10-03-collector-throughput-design.md) § 4.5
and the decisions of § 14;
[report](docs/reports/2026-10-03-collector-throughput.md), "M3").

### Changed

- **The adaptive heap controller minimises the mutators' waits within the
  budget**, from measurements only, and the 2.10.1 fitted constants
  `k_live`, `k_cap` and `p_high` are gone.  At each cycle end: the live set
  L, the allocation rate r while not waiting, the collector's reclamation
  throughput T and the wait share w.  While the mutators wait and
  rho = r / T < 1, S becomes `L + rho L / (1 - rho) x 1.25`, the headroom a
  cycle needs to run behind them; while they wait and rho >= 1, S doubles as
  long as each doubling reduces the waits and stops after two that do not; a
  change of L or r by a factor of 2 re-arms growth, and voids a probe whose
  verdict it straddles.  The first cycle under the controller is not used.
  S never decreases and never exceeds H.  Without waits S does not change.
- **Measured** (synthetic, median of 3): under the controller the wait
  share fell to a third on two protoJS N = 12 workloads (24 -> 9 %) and the
  wall time stayed within +0.4 to +7 %: the time went to collector CPU.
  Against fixed limits of 10-200 M cells (one run per point) the controller
  uses 0.55-1.4 GB where large limits take 4-13 GB and matches the fixed
  limit at its knee; it is slower (up to 40 %) only where a large fixed heap
  never collects.  **The controller may now use more memory than 2.10.1's**
  (the single-threaded benchmark: 531 -> 858 MB): memory below the budget
  that removes a wait is used.
- `AdaptiveHeapStats::lastPressure` reports the wait share w.
  `AdaptiveHeapConfig::highPressure`, `growthFactor` and `liveHeadroom`
  are ignored (kept: the struct's layout is ABI).

### Added

- Start at the budget, for a run known to fit (decision 2: the controller
  never grows there on speculation):
  `AdaptiveHeapConfig::initialSoftCells` at or above H, or
  `PROTOCORE_ADAPTIVE_HEAP_START=budget`.
- `PROTOCORE_HEAP_TRACE` prints w, r, T, rho, the probes and whether growth
  stopped.
- Tests: the law as a pure function (regime 1 in one step; rho towards 1
  bounded by H; doubling while waits fall; two non-improving probes stop
  growth, one does not; a probe across a workload change is void; a factor
  of 2 re-arms; 200 random runs never decrease, never exceed H and change
  at most log2(H / S0) + 1 times); on real spaces, the budget at every heap
  growth with two spaces (a new peak tracker), bounded changes under a fast
  allocator and a storm, start at the budget.  The expectations tied to the
  removed constants are replaced (listed in the commit).
  `AdaptiveHeapRate.SteadyAllocatorBelowCapacityStopsWaiting` (P1) is
  clock-dependent.
- The memory-as-only-variable experiment (`docs/reports/data/.../matrix.py`).

## [2.12.0] - 2026-10-03

No API or ABI change (SOVERSION 3), no change to the object model.  The
collector-throughput design, milestones 1 and 2
([spec](docs/specs/2026-10-03-collector-throughput-design.md), approved
2026-10-03; [report](docs/reports/2026-10-03-collector-throughput.md)).
Every number below is from synthetic workloads, median of 3.

### Changed

- **A wait for heap headroom ends when cells arrive.**  Every publication
  of free cells wakes one waiting thread, and the wait also ends on a
  non-empty freelist.  Before, a wait that began inside a running cycle
  lasted until the 50 ms watchdog: the mean wait was 48.6-50.2 ms on every
  multi-threaded run.
- **Pacing under fixed limits and the controller.**  Every space measures,
  at each cycle end, the mutators' allocation rate r and the cycle duration
  C from request to completion; a refill requests a cycle once the cells
  left before the ceiling fall below `min(headroom, r x C x 1.25)`.  A
  fixed limit requested a cycle only at the ceiling, so the mutators stopped
  for the whole cycle even when the collector kept up: on the protoJS
  N = 6 runs at 40 M cells the wait share fell from 19-21 % to 3 %.  This
  replaces the controller's fixed quarter of S - L.  Pacing starts cycles
  with less garbage, so there are more of them (5 -> 8 on one workload,
  where that ate the gain).  `PROTOCORE_GC_PACING=0` turns pacing and the
  early wake off (diagnosis).
- **The sweep walks 8 segment chains in lockstep, with prefetch.**  The
  per-cell cost under concurrent allocation was memory latency: about one
  serialized DRAM miss per swept cell (IPC 0.08 on the collector thread).
  Sweep cost per cell: 139 -> 46 ns (protoClojure, 6 tasks),
  84 -> 29 ns (protoJS `records`, 12 threads), 157 -> 91 ns (protoScala,
  6 tasks); wall time -63 %, -43 %, -26 %.  On a quiet machine with
  freshly built garbage the micro-benchmark shows about +2 ns per cell.
- **The sweep hands processed segments back in batches** (one
  compare-and-swap per 1,024 segments, and one per sweep for the survivor
  pen, instead of one per segment of about 6 cells), **unmarks and relinks
  a survivor with one store**, and **Phase 6 tests a mark bit before
  clearing it**.  Together about 10 % of the per-cell cost.
- The collector thread is named `protocore-gc` on Linux.
- `PROTOCORE_HEAP_TRACE` prints the pacing signals (r, C, runway) and, for
  fixed limits, the headroom-wait counters.

### Fixed (before release)

- With the early wake, the controller's soft-zone checkpoint returned at
  once while its pending flag stayed set, so every outermost critical
  section took `globalMutex` until the cycle ended: about 2 million empty
  waits per run, the single-threaded adaptive benchmark 4.2 -> 14.5 s.  A
  publication of cells now clears the flag (2.66 s).

### Added

- `test/CollectorPacingTests.cpp`: the pure runway function; a wait at the
  ceiling ends on a publication of cells (wake-reason counters); fixed
  limits request cycles before the ceiling; `PROTOCORE_GC_PACING=0`
  restores the old behaviour, which is also how these cases were seen to
  fail.  `CollectorPacingRate.*` (a steady allocator below capacity stops
  waiting) is clock-dependent and joins `CLOCK_DEPENDENT_TESTS`.
- `performance/sweep_contention_benchmark`: the sweep's ns per cell under
  the conditions that separate the spec's hypotheses (loaded DRAM, the
  shared segment pool, other cores' cache lines, readers of survivors,
  fresh against recycled memory).  Self-verifying.
- Always-on cycle measures (pause, mark, sweep, busy time, swept and freed
  cells): three clock reads per cycle and a counter per swept cell.
- The compiled-out per-phase instrumentation of `measure/gc-phases`
  (`-DPROTOCORE_GC_INSTRUMENT=ON`, `[GC-PHASES]`).

### Measured, not changed

- Single-threaded protoCore benchmarks: identical instruction counts;
  cycles -1.2 % to +1.8 % on four of six, `hash_quality` +3.5 to +6.8 %
  (150 ms; its hot code is unchanged: layout).
- The parallel sweep's gate (per-cell cost at 6-12 threads within 1.5x of
  one thread) is not met (2-3x): the helper threads come next.

## [2.11.0] - 2026-10-03

Additive API; no ABI break (SOVERSION 3), no change to the object model.

### Added

- **`ProtoObject::setAttributes(context, count, names, values)`**: a group of
  attribute writes published as one version.  `o.f1 = a; o.f2 = b; o.f3 = c`
  on a mutable object is three publications into the mutable table (three
  snapshot cells, three shard-root path copies, three compare-and-swaps).
  `setAttributes` is the same program in immutable style: read the current
  snapshot once, derive the new version from it, publish it once.
  - The result is what the chained `setAttribute` calls produce, in array
    order: a later entry for the same name wins, a `nullptr` value removes
    the name, a `nullptr` name is skipped, heap-string names are interned.
  - Immutable receiver: answers the new version (identical to the chained
    calls).  Mutable receiver: one compare-and-swap on the shard root,
    answering `this`; on a lost race the whole group is reapplied onto the
    newer snapshot (every entry is "set to value", so the retry is correct
    and other writers' names are kept).  The group is atomic to other
    threads: a reader sees all of it or none of it.
  - The new attribute tree is built in one pass
    (`sparse_avl::setSorted`, the update counterpart of the collector's
    join-based `removeSorted`): each changed path is copied once, and keys
    that land in an empty subtree are built into a balanced subtree
    directly instead of through every intermediate tree.  Measured, attribute
    tree plus the new object cell, on an immutable receiver:

    | existing attributes | writes | chained `setAttribute` | one-pass `setAttributes` |
    |---:|---:|---:|---:|
    | 0 | 5 | 19 cells | 6 cells |
    | 0 | 10 | 48 | 11 |
    | 20 | 5 | 29 | 17 |
    | 100 | 5 | 32 | 19 |

    Building the same tree by chaining `implSetAt` inside the call (one
    publication, intermediate trees kept) measured 18, 48, 23 and 28 cells
    for those rows, so the one-pass build is kept.  On a mutable receiver
    the saving adds one snapshot cell and one shard-root path copy per name
    after the first: a fresh 5-field mutable object costs 52 cells written
    field by field and 16 with one group.
- `test/SetAttributesTests.cpp` (12 cases): equivalence with the chained
  calls (including 1,500 random groups with removals and repeated names,
  each checked against the AVL invariants), exactly one publication per
  group, concurrent writers on one object from several protoCore threads
  with snapshot readers (no lost update, no partial group seen; the
  sequential form shows about 200,000 partial groups in the same test), and
  fresh values surviving collection cycles forced during the calls.

## [2.10.2] - 2026-10-03

Test-only release: the library is unchanged from 2.10.1 (SOVERSION 3).
Report: [docs/reports/2026-10-03-gcrootscope-macos-flake.md](docs/reports/2026-10-03-gcrootscope-macos-flake.md).

### Fixed

- **`GCRootScope.AllocationDuringConcurrentMarkIsSafe` failed about once in
  110 runs on macOS arm64** with one data mismatch.  The test, not the
  collector, was wrong: it built the young list that references the old
  list after the old list's context had died, so for the length of that
  allocation the old list was a candidate held only by a C++ local, which
  EMBEDDER-CONFORMANCE rule 3 forbids, and a cycle whose stop-the-world fell
  there freed it.  A probe that forces a cycle in that window fails on
  macOS arm64, Linux arm64, Linux x64 and under ThreadSanitizer, and passes
  on all four once the young list is built first.  The test, and
  `ObjectReachableOnlyThroughAYoungCellSurvives`, which had the same shape,
  now build the young list while the old list's context is alive: 0
  failures in 3,600 repetitions where macOS failed 9 times in 1,000.

### Added

- `GCRootScope.CandidateReachableOnlyFromAYoungCellSurvivesACycleForcedAtOnce`:
  the deterministic form of that test.  Two threads each force a whole
  cycle right after the context of an old list dies, so every old list is a
  candidate of a cycle that can reach it only through a young chain.

## [2.10.1] - 2026-10-03

Calibration of the adaptive heap controller on the runtimes' own programs.
No API or ABI change (SOVERSION 3); the controller is still opt-in, and the
runtimes have not adopted it.  Report:
[docs/reports/2026-10-03-adaptive-heap-calibration.md](docs/reports/2026-10-03-adaptive-heap-calibration.md);
design: section 7 of
[docs/specs/2026-10-02-adaptive-heap-controller-design.md](docs/specs/2026-10-02-adaptive-heap-controller-design.md).

### Changed

- **Pressure grows the soft limit only up to 8 x the live set** (or S0, or
  the floor).  In 2.10.0 a fast allocator took S to about 20 x the live set
  (1.2 GB against 672 MB under a 640 MB fixed limit on
  `adaptive_heap_benchmark` with a 1 M-cell live set): its stall was the
  collector's sweep throughput, which no soft limit removes, and each stall
  grew S by 1.5x.  Now 544 MB on that case (17 % slower than the fixed
  limit; 2.10.0 was 17 % faster).
- **Defaults:** `liveHeadroom` (k_live) 3 (was 1.5), initial soft limit
  128 MiB (was 32 MiB); `highPressure` 0.05 and `growthFactor` 1.5 are
  unchanged.  A configuration compiled against the 2.10.0 header passes
  `liveHeadroom = 1.5` explicitly and keeps it.
- **Pacing:** the next cycle is requested when a quarter of the headroom
  `S - L` is left (half in 2.10.0); fewer cycles for the same garbage.
- `PROTOCORE_HEAP_TRACE` lines carry the cycle's duration `Tc`, and spaces
  with fixed limits print a `fixed` line per cycle.

### Added

- `PROTOCORE_ADAPTIVE_HEAP=1` (diagnosis): every space enables the
  controller when it is created and `setHeapLimits` leaves it enabled, so an
  existing runtime binary can be measured under the controller against a
  development library without rebuilding it.

### Tests

- `AdaptiveHeapLaw.*` rewritten for the calibrated law, with new cases for
  the live cap (`PermanentStormStopsAtTheLiveCap`,
  `LiveCapIsNeverBelowS0NorTheFloor`, `NeverExceedsTheLiveCapThroughPressure`,
  `StormWithALargeLiveSetReachesH`, `DefaultsAreTheCalibratedOnes`).
- `AdaptiveHeapFastAllocator.SoftLimitStaysWithinTheLiveCap` (gating): a
  1.2 M-cell live set and 60 M cells of garbage at full speed; failed on
  2.10.0 (S = 30.2 M cells against a cap of 10.4 M).
- `AdaptiveHeap.AdaptiveOnEnablesTheControllerAtCreation`,
  `AdaptiveHeap.AdaptiveOnHonoursTheLimitVariable`.
- `AdaptiveHeapStorm.PressureFallsWithinBoundedCycles` became
  `SoftLimitSettlesWithinBoundedCycles`: pressure falls below p_high, or S
  reaches the live cap, within 60 cycles (clock-dependent list).
- `AdaptiveHeapSteady.HeapStaysFarBelowTheGarbageVolume` bound loosened from
  a quarter to half of the garbage volume (measured 13.6 % in ten runs; the
  2.10.0 bound failed once on macOS at 25.1 %).

## [2.10.0] - 2026-10-02

The adaptive heap controller: one call, `ProtoSpace::enableAdaptiveHeap()`,
lets protoCore size a space's heap instead of a fixed limit chosen by each
runtime.  New API, additive; the ABI is unchanged (SOVERSION 3: two new
structs, two new non-virtual members, no class layout changed).  Also a fix
for a deadlock at space destruction with several spaces.

### Adaptive heap controller

Design: [docs/specs/2026-10-02-adaptive-heap-controller-design.md](docs/specs/2026-10-02-adaptive-heap-controller-design.md)
(approved 2026-10-02; section 6 lists the implementation decisions).
Documentation: docs/GarbageCollector.md § "Adaptive heap controller".

- **API.**  `AdaptiveHeapConfig` (hard limit, initial soft limit, pressure
  threshold, growth factor, live headroom; every field has a default),
  `ProtoSpace::enableAdaptiveHeap(const AdaptiveHeapConfig& = {})`,
  `AdaptiveHeapStats` and `ProtoSpace::adaptiveHeapStats()`.  Feature macro
  `PROTOCORE_HAS_ADAPTIVE_HEAP`.  `setHeapLimits` keeps its meaning and
  disables the controller of its space.  Without the call nothing changes.
- **Soft limit S.**  Starts at 524,288 cells (32 MiB).  At the end of every
  cycle the collector applies the control law: S grows by 1.5x when the
  mutators lost more than 5 % of the interval since the previous cycle to
  collection (stop-the-world pause plus waits for a cycle), never falls
  below 1.5x the live set, never decreases, never exceeds H.  The law is a
  pure function (`core/AdaptiveHeap.cpp`) with deterministic unit tests.
- **Hard limit H.**  A safety cap on the sum of all spaces' heaps: 75 % of
  the smaller of physical memory and the process memory limit (cgroup v2
  `memory.max` / v1 `memory.limit_in_bytes` of the process's cgroup and its
  ancestors on Linux; the job object's limits on Windows; physical memory
  on macOS), clamped to `INT_MAX` cells (128 GiB) because cell counts are
  `int` in ABI 3.  `PROTOCORE_HEAP_LIMIT_CELLS` overrides it.
- **Pacing.**  A cycle is requested when the cells left before S fall below
  half of `S - L`, so the mutators keep a runway while the collector runs,
  and whenever the heap grows to S.  At S with an empty freelist a refill
  waits for the pending cycle, or, inside a critical section, takes one
  batch and waits at the thread's next critical-section checkpoint.
- **Out of memory** only when, after a full cycle, the cells it could not
  reclaim (plus the other spaces' heaps) exceed H less one refill batch per
  running thread, twice in a row; the callback and the controlled abort are
  unchanged.  Fixed limits keep the "two cycles reclaimed nothing" rule.
- **Environment.**  `PROTOCORE_HEAP_LIMIT_CELLS` sets H (and, with a soft
  part, S0) when the controller is enabled; `PROTOCORE_HEAP_TRACE=1` prints
  one line per cycle (`L`, `T`, `P`, `p`, S before and after, H,
  `heapSize`); `PROTOCORE_ADAPTIVE_HEAP=0` applies H as a fixed limit.
- **Tests.**  `AdaptiveHeapControlTests.cpp` (control law: steady, growing
  and storm sequences, monotonicity and the H bound over random sequences;
  cgroup v1/v2 parsing from a fake root, ancestors, containers, hybrid; the
  default H; a Windows job object, in a child process) and
  `AdaptiveHeapTests.cpp` (configuration and environment, a cycle at S with
  no waiting thread, steady and storm workloads, true out-of-memory, a
  retained set at 60 % of H with heavy garbage, the process budget across
  spaces and its return when a space dies).
  `AdaptiveHeapStorm.PressureFallsWithinBoundedCycles` asserts a ratio of
  measured times and joins the clock-dependent list in CI.
- **Measured** (`adaptive_heap_benchmark`, Release, Linux x86-64, three
  runs): with a 100,000-element live list and 200,000 calls of 100 objects,
  maximum RSS 237 MB, 30-31 cycles, 1.28-1.40 s with the controller, against
  646 MB, 5 cycles, 2.01-2.13 s under the 640 MB fixed limit runtimes used;
  with no live set 35 MB against 644 MB.  With a 1,000,000-element list the
  controller used more, 1.21-1.26 GB against 672 MB (2.5 s against 3.9 s):
  building the list stalled the program for 13-58 % of several intervals,
  so S grew to 20 x L.  Six benchmarks (`microbenchmark_final`,
  `mutable_access_benchmark`, `cache_timing_benchmark`,
  `hash_quality_benchmark`, `object_access_benchmark`,
  `immutable_sharing_benchmark`; `perf stat -r 3`, Release, against 2.9.6):
  user-space instructions +0.00 % on all six.  Cycles moved from -4.2 % to
  +5.8 % in both directions; an interleaved re-run put `mutable_access` and
  `cache_timing` at +3.5 % and `hash_quality` within noise.  With identical
  instruction counts this is code layout: every hot function moved (for
  example `getAttribute` from offset 48 to 0 within its cache line).
- **Runtimes** adopt it with `space.enableAdaptiveHeap()` in place of
  their own default limit (docs/EMBEDDER-CONFORMANCE.md § "Heap sizing").
- **Conformance.**  `heap.ceiling_progress` and `gc.host_stress` impose
  their ceiling with `setHeapLimits` and used to restore the saved values
  the same way, which on a controller-enabled space left fixed limits behind
  and read the soft limit without the lock the collector writes it under.
  They now save and restore through `adaptiveHeapStats()` and give the
  controller back (`SavedHeapLimits`, conformance/CycleDriver.h).  Test:
  `ConformanceSelfCheck.ACaseWithItsOwnCeilingRestoresTheAdaptiveHeap`.

### Fixed

- **Destroying a space no longer deadlocks with its collector when another
  space is live.**  `~ProtoSpace` joins its collector thread; with several
  spaces, a cycle ends with a grace period that waits for every registered
  thread of the process, including the destroying thread blocked in the
  join.  The thread is now marked out of grace periods for the join.
  Found by the controller's multi-space test (about one run in three hung).
  Test: `MultiSpaceTeardown.DestroyingASpaceWhileItsCollectorWaitsForAGracePeriod`
  (hung 3 runs out of 3 before the fix).
- **Test: the attribute-walk writer reaches safepoints.**  The writer thread
  of `AttributeEnumerationTest.ConcurrentMutationDuringWalkIsSafe` allocated
  only inside `setAttribute`'s critical section and called no safepoint, so
  a stop-the-world raised by the test's collector kicker could never
  complete: the walking thread parked for it, and the writer allocated until
  macOS killed the process (once in CI; usually the walk ended first).  A
  forced stop-the-world during the walk hung every run before the change.

## [2.9.6] - 2026-10-02

An allocation fix; the ABI is unchanged (SOVERSION 3, no class layout changed).

- **External buffers no longer call `aligned_alloc` with a size that is not a
  multiple of the alignment.**  `ProtoExternalBuffer` requested its 64-byte
  aligned segment with the caller's size unchanged, e.g.
  `aligned_alloc(64, 12)`: undefined behaviour per C11/C17, which glibc
  happens to accept and AddressSanitizer aborts on
  (`invalid-aligned-alloc-alignment`).  The rounding now lives in the internal
  `alignedAlloc` helper, so every caller is covered on every platform (the
  Windows `_aligned_malloc` path allocates the same rounded size): the request
  is rounded up to a multiple of the alignment, a zero-byte request becomes
  one alignment unit, and a size whose rounding would overflow `size_t`
  returns `nullptr` like any failed allocation.  `getSize` still reports the
  logical size the caller asked for.  Audit: the other `alignedAlloc` caller
  (the per-thread attribute cache) already requested a multiple of 64;
  `alignedArenaAlloc` uses `posix_memalign` / `_aligned_malloc`, which have no
  size requirement.  New test:
  `SwarmTest.ExternalBufferOddSizesAreFullyAddressable` (sizes 0, 1, 12, 63,
  64, 65, 4097; every byte zeroed, written and read back), which aborts under
  ASan before the fix.  The gating ASan CI job never reached the bug because
  the existing external-buffer tests used only 128 and 4096 bytes.

## [2.9.5] - 2026-10-02

A conformance-case fix; the library is unchanged (ABI SOVERSION 3).

- **Conformance: `join.parks` no longer reports an early-returning host as a
  rule-2b failure.**  When the runtime's joined thread finished before the
  case demanded its collection (150 ms in), the case's main thread waited in a
  bare `std::thread::join` of its 10 s timer, held the stop-the-world quorum
  itself, and reported "no collection cycle could complete" -- blaming a join
  it never observed blocking (protoScala's CI, 2026-09-30 to 2026-10-02).  The
  case now snapshots, at the moment the join returns, whether a cycle
  completed, whether the collection had been demanded and whether the release
  flag was up.  A join that returned on its own before any of that is a
  **Fail** headed "host contract violation, rule 2b not measured", with
  `joinReturnedAtMs` and `collectionRequestedAtMs`.  The timer is detached
  (never joined), the case's remaining wait runs in an `UnmanagedScope`, and
  the release flag is raised as soon as a cycle completes, so a conforming
  run takes ~0.2 s instead of 10 s.  `stw.quorum_completes` now also waits for
  its driver thread inside an `UnmanagedScope`.  New self-checks:
  `ConformanceSelfCheck.JoinParksReportsAHostThreadThatReturnsBeforeTheProbe`
  and `JoinParksPassesAClockBoundedHostThread` (the contract's
  wall-clock option stays legal).  The `Host::joinBlockingThread` contract in
  `protoCoreConformance.h` and docs/EMBEDDER-CONFORMANCE.md states the timing.
- **Correction to the 2.9.4 entry** (fixed in place there).  It said protoPython's and protoScala's
  conformance hosts "still read the flag plainly and should switch".  Neither
  host has ever read the flag: both ignore it and bound their thread by the
  clock, so they had no data race and need no change for the atomic read.

## [2.9.4] - 2026-10-02

The whole test suite now runs clean under ThreadSanitizer, and CI runs it
there.  One library field changed how it is accessed; the ABI is unchanged
(SOVERSION 3, no class layout changed).

- **`ProtoSpace::freeCellsCount` is updated atomically.**  Its writers hold
  `globalMutex`, but the conformance library's heap sampler reads it without
  the mutex -- and must, since the collector holds that mutex while it waits
  for the stop-the-world quorum.  TSan reported the read in
  `conformance.isolate.stw.quorum_completes`.  The field stays a plain `int`
  and gets `heapSize`'s treatment: atomic writes (`relaxedFetchAdd` /
  `relaxedStore`), and `relaxedLoad` for lock-free readers.
- **Conformance: the `joinBlockingThread` release flag is read and written
  atomically.**  It was a `volatile bool` shared between threads, a data race
  in `join.parks`, `stw.quorum_completes` and three `ConformanceSelfCheck`
  cases.  New `proto::conformance::releaseFlagRaised()` in
  `protoCoreConformance.h` is the read a host must use; the virtual's
  signature is unchanged, so existing hosts still build (protoPython's and
  protoScala's hosts never read the flag, so neither had the race; corrected
  in 2.9.5).
- **Conformance: detached helper threads no longer write to a returned stack
  frame.**  `stw.quorum_completes` detached a releaser that set the flag on the
  case's frame 25 s later, normally after the case had returned; `join.parks`
  detached a requester that wrote two stack atomics and may outlive the case
  while it waits on `globalMutex`.  Both now share heap-owned state.
- **Tests: every thread that holds a `ProtoObject*` is a protoCore thread.**
  Eight tests ran raw `std::thread`s with thread-less contexts (or, in
  `RootSetTest.ConcurrentAddRemoveIsSafe`, the main thread's `rootContext`
  shared by five threads), which races on `ProtoSpace::mainContext` and
  violates EMBEDDER-CONFORMANCE rule 11.  They use `ProtoSpace::newThread` and
  `ProtoThread::join` now.  `NewThreadRoots.AThreadLessContextSurvivesAThreadCreatedElsewhere`
  joins the thread it creates (TSan reported a thread leak).
- **Tests: the one deliberate race is excluded precisely.**
  `ConcurrentMarkSafety.ThreadCacheSlotFlipsDuringMark` writes the owner's cache
  slots from a helper thread on purpose; only that helper thread is excluded
  from TSan checking (`__tsan_ignore_thread_begin/end`).  There is no
  suppression file.  `StringBuildHeapLimitTest`'s resident-set bound is
  compiled out under TSan, whose shadow memory it would measure.
- **CI: new `tsan` job** (`.github/workflows/ci.yml`), the full suite minus the
  clock-dependent cases, gating.  docs/TESTING.md, "ThreadSanitizer", has the
  recipe and the rules the suite follows.

## [2.9.3] - 2026-10-02

A patch release with one thread-registration fix and one test made
independent of machine speed.  The ABI is unchanged (SOVERSION 3, no class
layout changed).

- **The threads list is snapshotted under `ProtoSpace::globalMutex`.**  Every
  update of `space->threads` (thread start, the adopted main thread, thread
  exit, the thread destructor) rebuilds the immutable list outside the mutex
  and publishes it under the mutex only if the list is still the snapshot it
  started from.  The publish was a plain store under the mutex, but the
  snapshot was a plain load taken without it.  ThreadSanitizer reported both
  consequences when threads exit together (19 warnings in 10 runs of
  `BulkListBuild.ConcurrentBuildersSurviveForcedCollections`): a data race on
  the non-atomic `space->threads` pointer, which is undefined behaviour, and
  `removeAt` reading the fields of list nodes built by another thread with no
  happens-before edge to their construction, which a weakly ordered CPU may
  show stale.  The snapshot is now taken under the mutex (`snapshotThreads`,
  core/Thread.cpp).  Nothing allocates or parks while the mutex is held for
  that load, so the rule that the rebuild must not allocate under the
  recursive mutex still holds.  New test
  `ThreadExitRelease.SimultaneousExitsLeaveTheThreadsListConsistent` releases
  eight threads at once for twenty rounds: under ThreadSanitizer it reported
  races in 5 of 5 runs before the fix, and it and the `BulkListBuild` suite
  ran 20 times with no report after.
- **`ConcurrentMarkSafety.ThreadCacheSlotFlipsDuringMark` is bounded by
  cycles, not by time, and gates CI again.**  It ran two fixed 2-second phases
  and then required 100 collection cycles, a throughput floor that MSVC Debug
  (61 cycles) and AddressSanitizer (31) failed with no defect involved.  Each
  phase now runs until it has observed 50 cycles, under a 300-second hang
  detector, and the case left the clock-dependent list in `ci.yml` and
  `cross-platform.yml`, so it now gates in every job, ASan and Windows Debug
  included.  It still detects the defect it guards: with the pre-2.6.0 mark
  of the thread caches restored (two loads per slot, no null skip in the mark
  loop) it crashes in 5 of 5 runs.
- Test counts in README and docs/INSTALLATION.md: 526 registered, 519 gating,
  7 clock-dependent.

## [2.9.2] - 2026-10-02

A patch release with one garbage-collector fix.  The ABI is unchanged
(SOVERSION 3, no class layout changed).

- **A context's return value is anchored before the context is popped.**
  `~ProtoContext` made `previous` the thread's current context (or
  `space->mainContext`, for a thread-less context) and only then allocated the
  `ReturnReference` that anchors the return value in `previous`.  That
  allocation can block for a collection -- at a stop-the-world poll, or in a
  refill at the hard heap limit -- and that collection's root scan then
  reached neither the return value nor the dying context's young chain.  A
  return value that was already a sweep candidate was freed while the caller
  was about to receive it: an object built in a nested call (whose context's
  destruction submitted it) and passed up, or objects reachable only through
  the young chain, such as the nodes of a list built in the context that an
  earlier `safepoint()` had submitted.  The destructor now anchors the return
  value while the context is still registered, then pops the context, then
  submits its young generation.  `ContextReturnAnchor.ReturnValueSurvivesACollectionInsideTheDestructor`
  forces that collection deterministically (hard limit at the current heap,
  every freelist drained); it failed in 50 of 50 runs before the fix and
  passes in every run after.  Found while investigating protoPython's
  Windows-only crash under `PROTOCORE_HEAP_LIMIT_CELLS`: with a protoPython fix
  and this one, its heap-limit test went from 9 crashes in 100 runs to none on
  Windows CI.

## [2.9.1] - 2026-10-02

A patch release.  No library code changed: the ABI and behaviour are those of
2.9.0.

- **The Windows hang of `MutableRootReclaim.ConcurrentWritersLoseNoUpdateDuringRelease`
  (the known issue of 2.8.0 and 2.9.0) is explained and fixed.**  It was not a
  deadlock and not corruption: the test ran four allocating writer threads
  without a heap limit, the configuration in which protoCore never makes an
  allocating thread wait for the collector.  A cycle sweeps every cell
  allocated during the previous one, and four threads allocating without pause
  produce cells faster than one collector thread sweeps them, so cycle times
  and the heap grow geometrically from wherever they start -- about twofold
  per cycle, measured on Linux too: with 11 cycles of writing instead of 5,
  2.9.0's test peaks at 0.25-1 GB resident instead of 40-80 MB.  Linux passed because its five cycles finish
  while they are a few milliseconds long.  On the 4-CPU Windows Server runners
  the four writers and the collector exceed the CPUs, and the thread that
  requests the cycles slept 150-200 ms instead of 2 ms after the first one (a
  woken thread waits a whole Server scheduling quantum for a CPU).  The writers
  allocated 11-15 million cells meanwhile; from that start the writers reached
  their iteration bound with 250-420 million cells (16-27 GB), the runner
  paged, and the cycle the test then waited for ran for minutes -- which a
  stack dump showed as a collector busy in mark, sweep or unmark.  The test now
  runs under a hard limit of 2^21 cells, at which a writer waits for the
  collector, and checks that the heap stays within twice that limit.  Windows
  CI, the test alone in a loop: 0 failures in 240 Release and 80 Debug runs,
  none longer than 1 s (run 36982874964), where 2.9.0 hung in 8 to 12 of 40
  Release runs and passing runs took up to 48 s.
- `docs/GarbageCollector.md` states the consequence for embedders: threads
  that allocate faster than the collector sweeps need a hard heap limit, or
  the heap grows without bound however often cycles are requested.

## [2.9.0] - 2026-10-02

A minor release from the review of the Windows port. One function is added
(`ProtoSpace::currentThreadStackBytes`); nothing is removed or changed for
existing code, and on Linux and macOS the ABI is unchanged (SOVERSION 3, no
class layout changed). On Windows the DLL is renamed (see below).

- **`setThreadStackBytes` is honoured on Linux and Windows too.** In 2.8.0
  only macOS created a thread of the requested size; elsewhere the value was
  stored and ignored, so a runtime that asked for 8 MiB on Windows ran on the
  default 1 MiB with no sign of it. `newThread` now runs the thread on a
  native thread created with that stack on every platform
  (`_beginthreadex` with `STACK_SIZE_PARAM_IS_A_RESERVATION` on Windows,
  `pthread_create` with `pthread_attr_setstacksize` elsewhere); with no size
  set (the default) nothing changes. If the platform refuses the size,
  `newThread` says so once on stderr and uses the default stack. New:
  `ProtoSpace::currentThreadStackBytes()` reports the calling thread's stack
  (`PROTOCORE_HAS_CURRENT_THREAD_STACK_BYTES`). The test asks for 32 MiB, checks
  the size from inside the thread and then recurses through 16 MiB; it failed
  on Linux (8 MiB) and on Windows (1 MiB) before the change.
- **Windows: the DLL is `protoCore-3.dll`** (the SOVERSION in the file name,
  the counterpart of `libprotoCore.so.3`); the import library is still
  `protoCore.lib` and names it, so consumers link as before and load the ABI
  they were built against. `protoCoreConfig.cmake` now checks for that file on
  Windows, where its ABI check used to be disabled. A program that copies the
  DLL by name must copy `protoCore-3.dll` (`$<TARGET_FILE:protoCore::protoCore>`
  already does).
- **Windows: the ZIP and the NSIS installer ship the Visual C++ runtime**
  app-local in `bin\` (`InstallRequiredSystemLibraries`), so they work without
  the redistributable; the Universal CRT is part of Windows 10 and later. NSIS
  is a generator only where `makensis` is found. CI unpacks the ZIP, builds a
  consumer against it, runs it from a clean directory, and checks that
  `find_package` refuses the prefix once `protoCore-3.dll` is removed.
- **No MSVC-internal 128-bit type.** `Integer.cpp` used `std::_Signed128` from
  MSVC's internal `<__msvc_int128.hpp>`. The bignum code now uses
  `core/WideArith.h`: `unsigned __int128` on GCC/Clang, `_umul128`/`_udiv128`
  on MSVC x64, and portable half-digit code elsewhere, all tested against
  values computed with Python. Knuth's Algorithm D is driven through its rare
  steps (trial quotient 2^64, rhat overflow, the D6 add-back) by operands
  found with a model of the algorithm; removing the add-back fails the test.
- **MSVC warning level 3** (it was the compiler's /W1 default) for
  protoCore's own targets, with every C4244/C4267 truncation, C4477 format,
  C4291 placement-delete, C4146, C4099 and C4624 warning fixed rather than
  disabled; `_CRT_SECURE_NO_WARNINGS` silences only the C4996 advice to use
  Microsoft-only `getenv`/`fopen` replacements.
  `PROTOCORE_MSVC_WARNINGS_AS_ERRORS=ON` adds /WX, and the Windows CI jobs
  use it.
- `PROTO_PREFETCH` is `_mm_prefetch` on MSVC (it compiled to nothing). The
  Windows `posix_memalign` stand-in is no longer a global function in an
  included header: it is `proto::alignedArenaAlloc`. `Cell` has the
  placement `operator delete` matching its `operator new` (a no-op, as the
  memory belongs to the context's arena).
- **CI:** a Windows Debug job (MSVC checked iterators) runs the suite; the
  clock-dependent cases run on macOS and Windows as a non-gating step, as on
  Linux. `ResolutionChain_DefaultEntriesPerPlatform` checks the default
  module resolution chain on every platform (it was empty on Windows).

## [2.8.0] - 2026-10-01

- **`ProtoSpace::setThreadStackBytes` / `threadStackBytes`** (new; test with
  `PROTOCORE_HAS_THREAD_STACK_BYTES`). macOS gives a secondary thread 512 KiB
  and has no process-wide default, so a runtime's deep recursion in a future
  or an actor ran out of stack there, while glibc
  (`pthread_setattr_default_np`) and Windows (`/STACK`) let the embedder set
  it. On macOS `newThread` now runs the thread's body on a pthread of at
  least the requested size. Linux and Windows are unchanged: the value is
  only stored there. Additive: two new exported functions, SOVERSION 3.

## [2.7.0] - 2026-10-01

A minor release: the API gains the names `proto::proto_long`,
`proto::proto_ulong`, `PROTO_L`, `PROTO_UL` and `PROTO_FMT_U`, so code written
against them needs 2.7.0. Nothing is removed or changed for existing code, and
the ABI (SOVERSION 3) is unchanged.

- **Windows: native MSVC build.** protoCore builds with Visual Studio 2022
  and passes its whole suite on Windows 11 (517/517); `cmake --install` and
  `cpack -G ZIP` work. The API's 64-bit integers are now spelled
  `proto::proto_long` / `proto::proto_ulong` (`PROTO_L`, `PROTO_UL`,
  `PROTO_FMT_U`): `long long` on Windows, where `long` is 32 bits, and exactly
  `long` / `unsigned long` everywhere else, so on Linux and macOS the types,
  the mangling and the ABI do not change (`libprotoCore.so` exports the same
  1053 symbols as 2.6.2, and the suite passes 517/517 on both). Platform shims
  cover `__int128`, aligned allocation, `__PRETTY_FUNCTION__` and
  `__builtin_prefetch`; static data read across the DLL boundary is marked
  `PROTOCORE_DATA`. The NSIS registry commands were double-escaped so
  CPackConfig.cmake parses them. No change for existing embedders on Linux
  or macOS.
- **macOS: builds and passes on Apple clang (arm64).** Apple's libc++ before
  LLVM 19 has no `std::atomic_ref`; the four relaxed `int` accesses that used
  it go through `relaxedLoad` / `relaxedStore` / `relaxedFetchAdd`, which are
  `std::atomic_ref` wherever the library has it. The residency tests measure
  resident memory through the Mach task on macOS (there is no `/proc`).
- **CI on macOS and Windows** (`.github/workflows/cross-platform.yml`), next
  to the Linux `ci.yml`.

## [2.6.2] - 2026-09-30

- **The heap ceiling holds while the collector releases dead mutables.**
  Each cycle the collector removes the entries of dead mutable objects from
  the process-wide mutable table. It did so with one `removeAt` per entry,
  path-copying the shard's tree once per dead object: about 20 cells each,
  over a million cells per cycle for a program that creates mutables in a
  loop. The collector cannot wait for its own cycle, so once the mutators had
  taken the reclaimed cells it took that garbage from the OS, past the
  ceiling, cycle after cycle (protoST's `cli_memory_bounded` reached 1.6-1.9
  GB under a 640 MB ceiling on a CI runner; 11.9M cells under a 10M ceiling
  on a workstation). The entries are now removed per shard in one join-based
  pass that shares every untouched subtree and drops wholly-dead ones without
  allocating: removing 16,000 of 20,000 dense keys costs 25 cells instead of
  178,292, and the heap ends exactly at its ceiling. The collector and other
  callers exempt from waiting are also clamped at the ceiling to one refill
  batch, no longer a whole OS block. Tests: `SparseListBulkRemove.*`.
  No API or ABI change.

## [2.6.1] - 2026-09-29

- **Creating a thread no longer detaches a live context's roots.**
  `ProtoSpace::newThread` builds a temporary context with no previous context,
  which the constructor registered as the calling main thread's current
  context or, on any other thread, as `ProtoSpace::mainContext`; neither was
  put back. A thread-less context in use while another thread created a
  thread stopped being scanned, and a later cycle freed the objects only it
  held (found by protoST, whose worker pool grows while actors block in I/O:
  the main program's variables were freed). The temporary context is now
  built with the collector's never-registered constructor, so there is no
  window in which it replaces either root, and it is destroyed at the end,
  returning its allocation batch (created from any thread but the main one,
  it used to leak that batch). Thread handles stay
  out of every collection until joined, as before. Tests: `NewThreadRoots.*`,
  `ThreadExitRelease.*`. No API or ABI change.

## [2.6.0] - 2026-09-29

Several ProtoSpaces in one process now share objects correctly: one table of
mutable states per process, a thread shared by several spaces no longer
stalls their collections, collection cycles are serialized, and a
multi-space cycle frees its dead cells only after a grace period. Also:
integer arithmetic fixes (multi-word division, negative bitwise operations,
shiftLeft overflow) and four data races found by ThreadSanitizer. With a
single space behaviour is unchanged and six benchmarks show no regression.
No API or ABI change: `PROTOCORE_ABI_SOVERSION` stays 3, so binaries built
against 2.5.0 run unchanged.

### Integer arithmetic

Found by a differential run of protoCore's integer operations against
Python's arbitrary-precision integers (100,000 random cases, operands from 1
to 1,000 bits, both signs); every case now matches.

- **Division and remainder by a divisor of two or more 64-bit words answered
  wrong values.** The multi-word path aligned the divisor with at most one
  corrective shift, so a quotient wider than one word lost its high bits:
  `2^140 / 2^70` gave `2^65 - 1`. It is replaced by Knuth's Algorithm D on
  64-bit digits, which also stops allocating a LargeInteger per quotient bit
  (the old loop shifted through `fromTempBignum(nullptr, ...)`).
- **`bitwiseAnd`/`bitwiseOr`/`bitwiseXor` lost the sign of a negative
  LargeInteger operand.** The two's-complement conversion pre-filled the high
  words with ones and then inverted them to zeros, so `-1 | x` answered
  `2^64 - 1` for any LargeInteger `x`.
- **`shiftLeft` of a negative SmallInteger overflowed silently** when the
  result exceeded 64 bits (`-7410793187882849 << 35` answered a positive
  number). The fast path now computes the exact product in 128 bits.
- **LargeInteger construction runs inside a GC critical section.** The 2.x
  critical-section audit (9f4ede54) placed the guard in an unused duplicate of
  `fromTempBignum` in `LargeInteger.cpp`; the live copy in `Integer.cpp` had
  none. The duplicate helpers (which also used a wrong SmallInteger bound of
  2^55) are removed.

Test: `NumericTest.ArbitraryPrecisionMatchesReferenceValues`.

### Several ProtoSpaces in one process

Design, rules and limitations: [docs/GLOBAL_MUTABLE_TABLE.md](docs/GLOBAL_MUTABLE_TABLE.md).

- **One table of mutable states per process.** A mutable object of one space
  read or written through another space's context answered the state of the
  other space's object with the same `mutable_ref`, or its own birth state,
  and never an error: each space had its own table and its own ref counter,
  both starting at 1. The 256 shard roots are now process-global
  (`globalMutableShards`), a ref carries its space's id in its high bits (the
  first space keeps the refs it always had), and every space's collector marks
  the whole table. `ProtoSpace::mutableRoot` stays in the class for the ABI 3
  layout and is not read; `findMutableCycles` reports the space's own entries.
- **A thread shared by several spaces no longer stalls their collections.** The
  thread that constructs a space counts in its quorum, so a thread that built
  two spaces was a member of both, but it only answered the stop-the-world of
  the space whose code it ran and only left the quorum of the space it blocked
  through: the other space's collection waited for it indefinitely (reproduced
  in `MultiSpaceThread.*`). Safepoints now answer any member space's
  stop-the-world, and unmanaged regions and heap waits leave every member
  quorum.
- **Collection cycles are serialized in the process** (a process-wide token
  from Phase 1 to Phase 6). Two spaces' cycles ran at once, and a marker that
  reaches another space's cells shares their single mark bit.
- **With more than one space live, a cycle's dead cells are freed after a grace
  period**: once every registered thread has passed a safepoint outside a
  critical section, or is parked or out of its quorum. A thread of another space
  could still be reading them; before, the sweep rewrote and reused them at once
  (302,398 corrupt reads in `AValueHeldByAnotherSpacesThreadSurvivesUntilItsSafepoint`).
  No thread is stopped and the lookup paths are unchanged.
- **The cache epoch is process-wide** (`multispace::gcEpoch`); threads clear
  their caches at their first quiescent point after any space's cycle.
- **A destroyed space's table entries are removed** by the next cycle of a live
  space.

With one space in the process every rule reduces to the previous behaviour.
No public API change; `PROTOCORE_ABI_SOVERSION` stays 3.

### Data races found by ThreadSanitizer (single-space as well)

- **A shard root was read with `memory_order_relaxed` and then dereferenced**
  (`resolveMutableState`). A reader could see a sparse-list node published by
  another thread's compare-and-swap before the node's fields: harmless on x86,
  a torn read on weakly ordered CPUs (arm64). Now `acquire`, free on x86.
- **The DirtySegment free pool's lock-free pop could hand one segment to two
  threads** (ABA: a popper read `segment->next` of a head that another thread
  popped and the collector pushed back before the first popper's CAS). Pops are
  now serialized by a small spin lock; pushes stay lock-free.
- **`triggerGC()` read and wrote `heapSize`, `freeCellsCount` and `gcStarted`
  without `globalMutex`**, although its only callers are embedders on arbitrary
  threads. It now takes the (recursive) mutex.
- **The heap-limit fast path read `heapSize`/`maxHeapSize` unsynchronized**
  while `getFreeCells` wrote them; both sides now use `std::atomic_ref` (relaxed;
  the value is still re-validated under the mutex). Layout unchanged.

Remaining TSan reports come only from tests that use a `ProtoContext` on an
unregistered `std::thread` (EMBEDDER-CONFORMANCE rule 11).

### Packaging

- **The DEB now ships a `DEBIAN/shlibs` file** (`libprotoCore 3 protocore (>= 2.5.0)`),
  so a consumer's ABI dependency is derived from the binary instead of hand-written.
  This closes a hole that was measured: the runtimes declare a `Depends` version
  *range* on `protocore`, and a range is not an ABI check — a decoy protoCore 2.1.0
  was accepted by dpkg for all five runtimes, and every binary then died at startup
  with `libprotoCore.so.3: cannot open shared object file`, because
  `PROTOCORE_ABI_SOVERSION` went 2 → 3 in 2.2.0 while their `find_package` floors
  are 2.0 and 2.1. The RPM never had this hole, since `rpm` derives
  `Requires: libprotoCore.so.3()(64bit)` from the library itself.

  The five runtimes had already set `CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON`, which by
  itself produced nothing: `dpkg-shlibdeps` resolves the SONAME to this package and
  then reads its `shlibs` control file, which did not exist, and CPack passes
  `--ignore-missing-info`, so the dependency was dropped **silently** rather than
  failing the build. The missing piece was in the producer.

  The policy is `>=`, not CPack's default `=`, which would pin a consumer to the
  exact protoCore it was built against and break every installed runtime on a
  2.5.1 bugfix release. The SONAME remains the compatibility statement.

- **The DEB now refreshes the shared-library cache.** Generating `shlibs` also makes
  CPack emit `postinst`/`postrm` scripts that run `ldconfig`. Previously no protoCore
  DEB did, so `libprotoCore.so.3` was absent from `ldconfig -p` immediately after
  installation; binaries still ran, via their `RUNPATH`, but any consumer relying on
  the cache could not find the library.

No source, API or ABI change; `PROTOCORE_ABI_SOVERSION` stays 3.

## [2.5.0] - 2026-09-25

Documents a retention property of the collector, and ships the exact detector
for it as a public diagnostic. **The collector is not changed.**

> **A cycle among mutable objects is never collected.**

**Why 2.5.0 and not 2.4.1, and why `PROTOCORE_ABI_SOVERSION` stays 3.** This
release adds a public API -- `ProtoSpace::findMutableCycles`, the structs
`proto::MutableCycle` and `proto::MutableGraphReport`, and two virtual methods on
`proto::conformance::Host` -- so it is not a patch: a consumer can now call
something it could not call before, and a header a runtime compiles against has
changed. It is nevertheless purely **additive**: `ProtoSpace` gained no data
member and no virtual, so every embedder's compiled layout and call sites are
byte-identical and a stale binary keeps working. A minor bump is the exact
statement of that. Note also that 2.4.0's "no public header change" claim
described 2.4.0's commits; this one does change `headers/protoCore.h`, and
embedders should rebuild to see the new API.

### Added

- **`ProtoSpace::findMutableCycles(ProtoContext*, cellBudget = 0)`**
  (`headers/protoCore.h`, `core/MutableCycles.cpp`) -- an **exact** detector for
  cycles in the mutable-reference graph, reporting the participating handles and
  a closed walk through them that names the attribute at every hop it can name.

  It can be exact rather than heuristic because the mutables table enumerates
  every written handle in the space and every cell field is `const` after
  construction, so the only edge in the heap that can close a loop is the
  handle-to-state indirection the table implements. The scan builds the
  *augmented cell graph* -- each cell's ordinary references plus one synthetic
  edge per handle to its current value -- and runs one Tarjan pass:
  O(cells + references). It allocates no `Cell`, and it holds a
  `ProtoContext::CriticalSection` for the walk, which is what makes it safe
  (a thread in a critical section does not park, so no new stop-the-world can
  begin and no new sweep can free a cell under the scan). The corollary is that
  it stalls the collector, so it belongs at a quiescent point.

  **Only cycles are reported.** An acyclic handle-to-handle edge is not a
  violation -- the downstream handle's entry is released a cycle after the
  upstream one dies -- and reporting them would mean one line per object in the
  program.

- **`PROTOCORE_MUTABLE_CYCLE_CHECK`** -- set the environment variable and every
  `ProtoSpace` prints one cycle report as it is destroyed, from any binary that
  links `libprotoCore`. The value selects the destination: `1` or `stderr` writes
  to stderr, anything else is a file path the report is appended to, one block
  per space, tagged with the process id. The file form is what makes the useful
  recipe work -- `PROTOCORE_MUTABLE_CYCLE_CHECK=<file> ctest` sweeps a whole
  suite in one run -- because a suite that diffs a script's stderr fails the
  moment a diagnostic appears there. One `getenv` when unset. This exists so a runtime with no conformance Host adaptor can still ask
  the question without writing any code. It is deliberately not hooked into the
  end of a GC cycle: the walk is O(live mutable graph), and a per-cycle hook
  would need a frequency policy and would stall the collector on a schedule
  nobody chose.

- **Conformance rule 13** (`mutable.graph_cycles`,
  `conformance/CaseMutables.cpp`), with `Host::makeMutableGraph()` and
  `Host::declaredMutableCycles()`. The verdict is a **declaration verified
  against a measurement**, not "no cycles": a cycle can be an oversight (a
  diagnostic back-pointer) or exactly what the program means (a captured
  variable that refers to itself, a doubly-linked list of mutable nodes, two
  actors referencing each other), and protoCore cannot tell those apart. A
  runtime declares how many of its cycles are structural and the case fails on
  the ones it did not declare. Self-checked in both directions
  (`ConformanceSelfCheck.MutableGraphCycles*`): it fires on a cycle and stays
  silent on the acyclic instance-to-class edges every runtime in this family
  builds by the thousand.

### Documented

- **`docs/MemoryModel.md` § 7** -- the property, with the two collector sites
  that combine to produce it (`core/ProtoSpace.cpp:519-524`, Phase 2's
  unconditional per-shard root push, and `core/ProtoSpace.cpp:992-1000`, Phase
  5b's release only of finalized handles); the acyclic case, which works; the
  rule, and the two shapes where it does **not** apply and the retention simply
  stands; and the two fixes considered and rejected -- an ephemeron pass, which
  would put a fixpoint into a concurrent mark phase whose failure mode is a
  use-after-free rather than a leak, and splitting assignment by destination,
  which would make `x = y` alias or freeze depending on what `x` is and would
  silently freeze legitimate cyclic structures.

- Two things the code contradicted a first reading of, both found by writing the
  detector: **a table entry exists only from a mutable's first write**, not from
  its creation (so a bare `ProtoSpace` has zero entries even though
  `objectPrototype` is created mutable); and **a handle references other handles
  through the `parent` chain and `attributes` it was born with**, which are
  traced, so a cycle can be closed without passing through any state.

- Cross-references in `docs/GarbageCollector.md` beside the mutable-shard table,
  Phase 2's root capture and Phase 5b's release, and rule 13 plus checklist item
  C13 in `docs/EMBEDDER-CONFORMANCE.md`.

### Tests

`test/MutableCycleDetectorTests.cpp`, 9 cases. The mutation matrix is one line
wide: the same builder either captures the mutable handle (the detector fires,
and the reported path names both closing attributes) or the handle's current
value (it is silent, while still counting the reference, so its silence is not
the silence of a scan that saw nothing). The property itself is measured on
table entries against the count the workload created, never against `> 0`: 400
acyclic mutables dropped in a child context fall to under 10% of what was
created after 8 cycles, while 200 two-handle cycles retain all 400 entries and
the retained count is **identical** after a second round of 8 cycles -- the "no
monotone progress" half of the claim.

## [2.4.0] - 2026-09-25

Two kernel defects, on the maintainer's instruction to *"fix both without fail
even though they touch the kernel"*. Both were found by the P4 embedder
conformance work; neither was reachable from the embedders' own test suites.

**`PROTOCORE_ABI_SOVERSION` stays 3.** No class gained or lost a member, no
virtual was added or removed, no signature and no return convention changed.
The two new symbols (`proto::returnUnusedCellBatch` and
`proto::pmqTakeAllWindowHook`) are additive and declared only in
`headers/proto_internal.h`, so no embedder's compiled layout or call sites
move, and `SameMajorVersion` consumers keep working.

**Why 2.4.0 and not 2.3.1.** A patch release would say "nothing here you need
to know about", and that is not true of the second fix. It removes a
documented Known Issue from `docs/GarbageCollector.md` -- an exiting thread now
gives its allocation batch back -- which is a new guarantee an embedder may
rely on, and it gives `ProtoThread` new post-conditions after a completed
`join`: `getCurrentContext()` now returns `nullptr` instead of a stale pointer
to a context nobody owned, and the `std::thread` object is gone. Reading a
finished thread's context was never defined, but it used to return something;
that is a behaviour change, so it gets a minor bump.

### Fixed

- **`ProtoMPSCQueue::takeAll` could lose the last message of a batch**
  (`core/ProtoMPSCQueue.cpp`). Silent data loss, shipped. `takeAll` published
  its retain cell with the chain it had **loaded**, then detached a possibly
  **longer** chain -- every node a producer prepended in between was in the
  detached chain and in no retain cell. The file's own argument for those nodes
  was that they "were allocated after S, so they are young cells of the pushing
  context and are not candidates of the running cycle", which is true and
  insufficient: it covers only the cycle running when the window closed, and
  the walk that follows parks for stop-the-world every 64 nodes, so the call
  routinely spans a cycle **boundary**. For the next cycle those nodes are
  ordinary candidates, hanging off nothing but a C++ local, and the collector
  has no view of C++ locals. Observed signature, in the field: of a 182-message
  batch exactly one element lost every own attribute, and always the **last** --
  the chain is LIFO, so the node prepended inside the window is the last item
  out.

  The fix is one store: after the detaching exchange, publish the chain that
  was actually detached into the same retain cell. It cannot narrow anything
  (only prepends happen, so the loaded chain is a suffix of the detached one),
  it leaves the publish-before-detach ordering the GC-safety proof depends on
  untouched, and it is still inside the window, so it is visible before this
  thread can park and therefore before any cycle for which those nodes are
  candidates can begin. The window's ABA argument is also intact: a store is
  neither an allocation nor a protoCore call, so nothing there can complete a
  sweep between the `head` load and the CAS that races it.

  **Reproduced deterministically before being fixed.** Racing a producer
  against a consumer gave 4 failures in 40 runs against 0 in 40 -- p ~ 0.12,
  which cannot distinguish a fix from luck, and this project does not ship on
  that. `test/ProtoMPSCQueueWindowTests.cpp` instead **enters** the window
  through a test-only hook (`proto::pmqTakeAllWindowHook`, null in every build,
  one relaxed load per `takeAll`) and asserts two things: that every node the
  detach took is reachable from `retained`, and -- with a pause armed from
  inside the window, so the candidate set is always fixed with the walk in
  flight -- that a canary `Cell` reachable only through the window node is
  traced and never finalized. Removing the widening store fails both, 10 runs
  out of 10, with identical numbers.

- **An exiting thread no longer leaks its allocation batch**
  (`core/Thread.cpp`, `core/ProtoSpace.cpp`). Measured in a bare `ProtoSpace`
  with no runtime at all: `freeCellsCount` fell by **4,096 cells per
  empty-bodied thread** and **8,192 per allocating one**, while `heapSize` and
  `liveCellsLastCycle` stayed constant -- the signature of memory that is
  neither live nor free. The thread's root `ProtoContext` (and with it its
  entire un-submitted young generation, and its `automaticLocals` array), the
  two per-thread caches (32 KiB `aligned_alloc` + 24 KiB `malloc`, invisible to
  `heapSize`) and the `std::thread` object leaked with it. After the fix,
  200 threads through a bare space leave `heapSize` unchanged and `inUse`
  **lower** than the baseline.

  **The release is not in `finalize`, and that is the point.** Sweep calls only
  `finalize()`, and `ProtoThreadImplementation::finalize` is empty, so the
  obvious fix is to fill it in. It is illegal three times over.
  `docs/GarbageCollector.md` section 7 forbids a finalizer from blocking,
  allocating or publishing with compare-and-swap -- and returning the batch
  blocks on `globalMutex`, destroying the context publishes a young generation,
  and joining the `std::thread` blocks outright. A finalizer is also no proof
  that the OS thread has stopped, since sweep runs with the world going, so it
  could free caches a live thread is still reading. And it would never run at
  all: the thread cells live in the young chain of the scratch `ProtoContext`
  that `ProtoSpace::newThread` never destroys, so they are never sweep
  candidates.

  So the release happens where the owner gives the resource up. On the exiting
  thread, in `thread_main`'s tail (`releaseExitingThread`), after it has left
  `runningThreads` and the threads list -- so it can block freely without
  holding the stop-the-world quorum, and no root scan can be walking its
  context. Order is load-bearing: the root context is destroyed **first**,
  because `~ProtoContext` is what submits the young generation (including the
  cells `removeAt` just allocated for the new threads list, which are reachable
  from `space->threads` and so were never garbage, merely unaccounted); the
  batch goes back **last**, via the new `returnUnusedCellBatch`, because until
  the context is gone the thread could still allocate from it. The
  `std::thread` object is released by `ProtoThread::join` -- the only place
  that can, since a thread cannot join itself and a completed join is the only
  proof protoCore ever gets that the OS thread is gone. A thread that is never
  joined still leaks its `std::thread`; that is the embedder's side of the
  contract.

  This also closes a latent GC hazard that the fix would otherwise have turned
  into a use-after-free. `ProtoContext`'s constructor registers every context
  it builds as the current context of its thread, or as `ProtoSpace::mainContext`
  when it has none; a new thread's root context has `previous == nullptr`, so it
  looked like a thread root and silently took over one of the **creating**
  thread's root slots. That was merely wrong while nothing deleted the context.
  `ProtoThreadImplementation`'s constructor now snapshots both slots and puts
  them back.

  Regression cover: `test/ThreadExitReleaseTests.cpp`, asserting the
  per-thread cell delta against a denominator and, one by one, that a joined
  thread holds no context, no batch, neither cache and no `std::thread`.

### Changed

- `ProtoThread::join` releases the `std::thread` object once the join has
  completed, and nulls it, so a second `join` on the same `ProtoThread` returns
  at the existing null check instead of touching a freed object.
- `ProtoThreadExtension::clearCachesAfterStopTheWorld` returns immediately when
  either cache is null, which is the state of a thread that has exited.

### Documentation

- `docs/GarbageCollector.md` section 7 gains a worked example of what the
  finalizer contract rules out, using the thread release as the case, and
  names the Phase 5b record-then-drain pattern as the escape hatch for release
  work that must publish.
- `docs/GarbageCollector.md` Known issues: the exiting-thread batch leak is
  struck out and its fix described; the `newThread` scratch-context leak, which
  remains, is written down for the first time -- it is a handful of cells per
  thread rather than a batch, and it is the reason a thread's release cannot be
  driven from a finalizer.

## [2.3.0] - 2026-09-25

Phase P4. Maintainer's instruction of 2026-09-25: *"add an audit phase for all
embedders that checks protoCore's rules"*, delivered as an executable suite
rather than a review; plus the maintainer's ruling, given during the phase, to
fix `ProtoThread::join` in the kernel instead of auditing every embedder for it.

**`PROTOCORE_ABI_SOVERSION` stays 3.** No class gained a member, no signature
changed, no return convention changed. The version moves 2.2.0 -> 2.3.0 for one
behaviour change and one new artefact, and `SameMajorVersion` consumers keep
working. But read the behaviour change below before linking an old embedder
binary against this library and assuming nothing moved.

### Fixed

- **`ProtoThread::join` now leaves protoCore's running set while it blocks**
  (`core/Thread.cpp`). This closes a **deadlock**, not slow shutdown.
  `runningThreads` starts at 1 -- the main thread is counted from `ProtoSpace`
  construction -- and every managed thread adds one, while a stop-the-world
  phase cannot begin until `parkedThreads >= runningThreads`. A bare
  `std::thread::join` reaches no safepoint, so a registered thread blocked there
  still counted as running: the quorum could never be met, no cycle could start,
  and every thread that then needed memory waited for a cycle that could not
  begin -- usually including the thread being joined, which is why the join never
  returned either. Measured in protoClojure: four blocking joins each hung to a
  90-second timeout and each completed in about three seconds once bracketed.

  No documentation stated the obligation **for a join**: `ProtoThread::join`
  carried no doc comment at all before this fix. The general rule was written
  down -- `DESIGN.md`, "Unmanaged regions" (pre-fix `:126-202`), documents
  `UnmanagedScope` and the quorum formula with a "when to use it" table -- but
  that table's rows are `read`/`write`, `sleep`, `poll`, `accept` and
  "third-party C library that may block", and **there was no row for a thread
  join**. (This entry first said no documentation stated the obligation at all;
  corrected 2026-09-25, `docs/FIELD-NOTES.md` case 3.) `join` is protoCore's own
  blocking call, so an embedder had no way to know it had to bracket a kernel API
  against the kernel's own quorum. Wrapping the call in an `UnmanagedScope` as
  well remains harmless and idempotent (`unmanagedDepth` is a counter; only the
  outermost pair moves `parkedThreads`), so existing embedder guards need not be
  removed -- and four runtimes in this family have them.

  **The one exception, and it is the caller's bug:** inside a
  `ProtoContext::CriticalSection` (`criticalSectionDepth > 0`) `join` does NOT
  leave the running set, because the caller holds cells reachable only from C++
  locals and a root scan would miss them. Leaving would trade a deadlock for
  memory corruption, which is the worse trade. The join still happens, the quorum
  is still held for its duration, and a one-time diagnostic names
  `docs/EMBEDDER-CONFORMANCE.md` rule 12. Pinned by
  `ConformanceSelfCheck.JoinInsideCriticalSectionStillJoinsAndDoesNotPark`.

  This covers `ProtoThread::join` only. A runtime that calls `std::thread::join`
  or `pthread_join` directly on a thread it registered is still broken, and the
  kernel cannot see it -- which is why that stayed a conformance rule.

### Added

- **`libprotoCoreConformance` and `protoCore::conformance`** -- the embedder
  conformance suite: twelve executable cases driven through a
  `proto::conformance::Host` adaptor each runtime implements itself. Framework-free
  (cases return results as data), and protoCore never names a runtime -- both
  asserted by tests rather than intended.
- **`headers/protoCoreConformance.h`**, plus three-line GoogleTest and Catch2
  adapters and `PROTOCORE_CONFORMANCE_ISOLATE_MAIN`, all installed.
- **`scripts/conformance/check_static.py`** and `rules.json` -- the static half,
  as a per-repository ratchet with written justifications and a hash of each
  allowlisted line. The script tests itself: eight positive fixtures must fire
  and four negative fixtures must stay quiet -- run
  `python3 scripts/conformance/check_static.py --self-test` and count, rather
  than trusting this line. (It said seven until 2026-09-25, when running the
  self-test printed eight positive and four negative.)
- **`docs/EMBEDDER-CONFORMANCE.md`** -- the twelve rules as normative text, the
  per-function absent-value sentinel table, the three conforming shapes of rule
  11, and the three judgement items with what IS mechanised beside what is not.
- **`test/ConformanceSelfCheckTests.cpp`** -- rule 10 applied to the suite
  itself. Six deliberately non-conforming hosts each break exactly one rule and
  each must turn its case red; four more tests police the harness.

### Documented

- **`ProtoContext::safepoint()` is the only place a context's young generation is
  submitted.** The header documented it as the stop-the-world handshake hook and
  said nothing about submission, yet under `PROTOCORE_GC_REINCLUDE_SURVIVORS` it
  is the sole submission point. An embedder reading only that paragraph would
  conclude that a CPU-bound loop needs a safepoint and an allocating loop does
  not, which is the opposite of the truth for reclamation. That omission is a
  plausible contributing cause of two measured bugs: one runtime reclaimed 0
  cells of 2,748,398 across its whole history with 848 tests green, and another's
  apparent live set was 90.8x its real one -- 196,519 cells against 2,164 at a
  400,000-cell ceiling (`protoClojure/tests/cli/loop-garbage-is-reclaimed.sh`).
  Corrected on 2026-09-25: this entry first said 833 tests, which was that
  suite's size at an earlier fix, and 110x, for which no operand pair was ever
  recorded (`docs/FIELD-NOTES.md`, cases 1 and 2).

### Known, and reported rather than fixed

- **`ProtoThread::getCurrentThread` and `ProtoSpace::getCurrentThread` are
  declared in `headers/protoCore.h` and defined nowhere.** An embedder that calls
  either gets an undefined reference at link time. Found while writing the
  rule-11 case, which now reads `space->threads` directly.

## [2.2.0] - 2026-09-25

Phase P3. Maintainer's ruling of 2026-09-24: *"hacer la internación global y la
lista de módulos como raíz"*, and, separately, that a module's identity in that
list is provider + path + version.

### Added

- **`globalSymbolTable()` and `globalSymbolCount()`** (`headers/proto_internal.h`,
  `core/SymbolTable.cpp`). One `SymbolTable` for the lifetime of the process,
  created on first use and deliberately never destroyed.
- **`ModuleIdentity`** (`headers/protoCore.h`, `core/ModuleIdentity.cpp`): a
  module's identity as provider GUID + logical path + version, rendered as one
  canonical string with `\x1F` between the components. `unversioned()`,
  `getProviderGUID()`, `getLogicalPath()`, `getVersion()`, `asKey()`,
  `operator==`.
- **`ModuleRootTable`** (`headers/proto_internal.h`, `core/ModuleRoots.cpp`) and
  `globalModuleRootTable()`: the process-global module list, and a GC root. 8
  shards, append-only chunks that never move, a per-shard published count, the
  `TupleInterner` capture/walk split, and `purgeSpace()` for teardown.
- **Four additive `ProtoSpace` methods**: `addModuleRoot`, `moduleRootCount`,
  `registerModule`, `findModule`. Non-virtual; no vtable and no layout change.

### Changed

- **All string interning is process-global.** `ProtoString::createSymbol` returns
  the same address for the same bytes in every `ProtoSpace` of the process.
  `ProtoSpace::symbolTable` keeps its type and slot and is now a **borrowed**
  pointer to the one global table, so all eleven existing
  `ctx->space->symbolTable` call sites are untouched and the mid-construction
  sentinel that six null checks in `core/ProtoObject.cpp` rely on still fires
  exactly when it used to.
- **`~ProtoSpace` no longer frees the symbol table.** The first space to die
  would otherwise free the table every other space of the process is still
  using. This fixes a leak rather than creating one: `~SymbolTable` frees only
  the `Bucket` nodes, never the symbol cells, so every destroyed space already
  leaked its whole symbol set. `delete tupleInterner` stays.
- **`SharedModuleCache` is keyed by `ModuleIdentity::asKey()`**, not by the bare
  logical path.
- **The cache probe moved INSIDE the resolution-chain loop**, one probe per
  entry, because the provider is not known until an entry is selected. Chain
  order is therefore now respected: a module already loaded from a later chain
  entry no longer shadows an earlier entry that can serve the same path.
- **The O(modules) stop-the-world module loop is gone.** GC Phase 2 calls
  `ModuleRootTable::captureForGC()` — 8 counter reads, no entry dereferenced —
  and GC Phase 4 pushes the captured entries after the world resumes, filtered to
  the collecting space's own entries. Measured on the same test with 2000 module
  roots: cumulative Phase 2 over three cycles 329 μs before, 138 μs after.
- **`ProtoSpace::moduleRoots` and `moduleRootsMutex` are retired** — held empty,
  never iterated, retained only so the layout does not change. Use
  `addModuleRoot()` for a module, or `createRootSet()` for anything that must be
  unpinned.
- **`getImportModuleImpl` builds its wrapper once**, for both the cache hit and
  the fresh load, and parents it to `space->objectPrototype` in both. The two old
  branches differed on that, so the same call returned a wrapper with a different
  prototype chain depending on whether the module happened to be cached already.
- **The `"Absolute fall back (rare or error)"` comment in
  `ProtoContext::allocCell` is corrected.** That branch is the perennial
  allocation path that `SymbolTable::intern` and `ProtoString::createSymbol`
  depend on by contract; describing it as an error path invited a future reader
  to delete it. The comment now also states the distinction the phase rests on: a
  perennial cell is never swept but also never **scanned**.

### Fixed

- **The same attribute name had a different address in each `ProtoSpace` unless
  it fitted in the pointer word.** An attribute key is the address of an interned
  symbol, and protoCore embeds a short ASCII string in the pointer word
  (`INLINE_STRING_MAX_BYTES == 6`), so a 5-byte name matched across spaces by
  accident while a 7-byte one missed with **no error at all** — `getAttribute`
  returned `PROTO_NONE`, which is also a legitimate value. Half-global identity
  with silent partial failure.
- **A module loaded through a provider called directly was rooted only inside the
  providing runtime.** It reached neither `SharedModuleCache` nor any
  `moduleRoots`, so destroying that runtime while an importer still held its
  values dropped the only anchor. `ProtoSpace::registerModule` closes it.
- **`provider:st/counter_lib` and a local `counter_lib` were one module**, because
  the cache key was the path with the provider prefix stripped, with the first
  load winning for both.
- **A `ModuleRootTable` entry could outlive the `ProtoSpace` it names**, and the
  allocator can hand a later `ProtoSpace` the same address, whose collector would
  then match the dead space's entries by owner and trace cells in a heap with no
  owner. `~ProtoSpace` calls `purgeSpace()` after its GC thread has been joined.
  Found by a test, not by argument.

### Unchanged, on purpose

- **Tuple interning stays per space**, with a test that keeps it that way
  (`GlobalInterning.TupleInternerStaysPerSpace`) and the reasoning in
  `TupleInterner`'s doc block. Intern globally what is keyed by **content**; keep
  per-space what is keyed by **address**. A symbol's key is its bytes, which are
  space-independent; a tuple's key is its element **addresses**, which are not, so
  a global tuple table would deliver no cross-space identity for the ordinary
  case at all — and the one case where it would alias (a tuple of
  now-globally-interned symbols built in two spaces) would put one collector into
  another's heap for no benefit.
- **Global interning does not make objects portable across spaces.** It fixes
  attribute *keys*. Prototypes, `PROTO_NONE`, the mutables tree and every
  per-space callback remain per space.

### ABI

`PROTOCORE_ABI_SOVERSION` **2 → 3**.

The `ProtoSpace` layout is **byte-for-byte identical** — no field added, removed
or reordered, and the public additions are one class and four non-virtual
methods. An `offsetof` program compiled against this tree's headers and against
the base commit's produces an empty diff.

The soname nevertheless moves, and that is the point: unlike every previous
protoCore change, **a stale embedder binary here links successfully and runs, and
is simply wrong about symbol identity in a multi-space process.** There is no
load-time error, no crash and no diagnostic — just a `getAttribute` that returns
`PROTO_NONE`. A soname bump converts that into a load-time error.

**A clean rebuild of every embedder is mandatory.** A stale binary links.

## [Unreleased]

### Added

- **CMake package configuration.** `install(EXPORT protoCoreTargets)` with the
  namespace `protoCore::`, a `protoCoreConfig.cmake` generated from
  `cmake/protoCoreConfig.cmake.in`, and a `SameMajorVersion`
  `protoCoreConfigVersion.cmake`. Consumers now use
  `find_package(protoCore 2.0 REQUIRED CONFIG)` and link
  `protoCore::protoCore`; the configuration also asserts that the library
  matching `SOVERSION` is present in the prefix, so a prefix whose CMake files
  outlived its library fails with a message instead of a link error. Before
  this, `install(TARGETS ... EXPORT protoCoreTargets ...)` named an export set
  that was never written out, so no consumer could tell 1.x from 2.x.
- **`lib/pkgconfig/protoCore.pc`**, generated from `cmake/protoCore.pc.in`,
  including a `soversion` pkg-config variable for consumers that are not CMake
  projects.
- **The NSIS installer records `Version`, `Soversion` and `InstallDir` under
  `HKLM\SOFTWARE\protoCore`**, so dependent Windows installers have something
  to test — a DLL carries no soname. Configured but unverified: no Windows host.

### Changed

- **`SOVERSION` is derived from the new `PROTOCORE_ABI_SOVERSION` variable**,
  which is also what the package configuration and `protoCore.pc` report, so a
  consumer's check and the file on disk cannot disagree.
- **The exported interface include directory uses `CMAKE_INSTALL_INCLUDEDIR`**
  instead of the hardcoded `include`, matching the install destination.
- **`CPACK_DEBIAN_PACKAGE_NAME` (`protocore`) and `CPACK_RPM_PACKAGE_NAME`
  (`protoCore`) are set explicitly** instead of relying on each generator's
  default casing. The resulting package names are unchanged.
- The Linux CPack branch now also prints a `STATUS` line when the DEB or RPM
  generator is *disabled*, so a packaging run that produced fewer artefacts
  than expected says why.

- **The two `ProtoMPSCQueue` stress tests now apply backpressure.** Both aborted
  on protoCore's OOM guard, and the diagnosis is that the tests, not the queue,
  were at fault: they pushed 8 x 1,000,000 (and 400,000) messages with no flow
  control at all, so the backlog — which is live, and which only the consumer
  can release — grew past whatever heap ceiling it was given.

  The evidence that decides it:

  * **The wall is not the queue's.** A control program with no queue anywhere,
    doing nothing but `ProtoContext::newList(n, items)` under the same
    412,144-cell ceiling, completes at n = 20,000 and runs out of memory at
    n = 30,000 — the same boundary, and the same reported live set (348,469
    cells), as the queue stress with the same in-flight bound. One `takeAll` of
    N items transiently allocates about `N*log2(N)` cells, because the bulk
    builder appends element by element and the whole path-copy trail stays in
    the consumer's young generation until the build ends.
  * **The failure tracks the ceiling, not the producer count.** Given 1.76 M
    cells the live set stops at 2.00 M; given 6.26 M it stops at 5.89 M. With
    the in-flight set bounded at 30,000, one producer fails exactly as eight do.
  * **Rate-limiting the producers removes it entirely.** The full 8 x 1,000,000
    run completes under the *same* 412,144-cell ceiling in 11.6 s with 398 GC
    cycles, 8,000,000 items consumed, none lost, none duplicated, per-producer
    FIFO intact.

  Recorded for the record, because it is real and shapes how an embedder must
  size a mailbox: once the backlog has filled the heap the system is in a
  genuine circular wait, and the OOM abort is the only exit. At the abort
  (gdb, `thread apply all bt`) all eight producers were parked in
  `ProtoSpace::waitForHeapHeadroom` inside `push`, the consumer was parked in
  the same wait inside `newList` inside `takeAll` — unable to allocate the list
  whose completion was the only thing that could have released the backlog —
  and the GC thread was idle with nothing to reclaim. **The heap-ceiling
  protocol is unchanged; sizing is the caller's job.** The rule the numbers
  give is that a mailbox's in-flight set must stay well under the point where
  `N*log2(N)` approaches the heap ceiling.

  Both tests now bound the in-flight set (10,000 items for the 8 x 1M stress,
  250 for the heavier mark-race probes), wait inside an `UnmanagedScope` so a
  throttled producer never delays a pause, and carry an abort flag so a
  consumer that gives up can never leave a producer blocked and hang the join.
  The in-loop `ASSERT`s that could return from the test body with producers
  still running are replaced by counters checked after the join. Two new guards
  keep the result honest: the collector must complete at least ten cycles, and
  the in-flight bound must actually have bound at least once — a bound raised
  until it stops binding would silently restore the unbounded test.

### Fixed

- **`ProtoMPSCQueue::takeAll` no longer holds the world stopped for the length
  of the batch it drains.** With `newList(n, items)` fixed (below), what was
  left of the pause was `takeAll`'s own chain walk and reversal: two O(batch)
  loops that make no protoCore call, and therefore never reach a
  stop-the-world poll, however far outside a critical section they run. The
  pause was still linear in the batch — measured medians of **338 us** at
  50,000 items and **3,731 us** at 400,000, against a flat 27-34 us for a
  plain bulk build of the same sizes. PMQ-SPEC section 3 constraint 1 (no
  stop-the-world work proportional to queue length) was not met.

  Both loops now call `parkForStopTheWorld` every 64 nodes — the park-only
  half of `safepoint()` that the `newList` fix factored out, matching
  `allocCell`'s every-64-allocations cadence. After the fix the same medians
  are **32 us** at 50,000, 32 us at 100,000, 31 us at 200,000 and **27 us** at
  400,000: flat, and level with the plain bulk builder. Constraint 1 is met.

  The poll is placed strictly *after* the publish window (read epoch → maybe
  release → load `head` → fill and publish the retain cell → detach) and after
  its `CriticalSection` has been destroyed. Nothing was added inside that
  window, which is what keeps ABA impossible by construction (PMQ-SPEC section
  7): reusing the address loaded from `head` would still require a sweep
  between that load and the CAS, hence a pause, hence this thread parking
  between them — which it still cannot do. Parking in the walk is safe because
  nothing the walk needs lives only in a C++ local: the nodes hang off the
  retain cell this `takeAll` already published onto `retained`, and the items
  hang off the nodes.

  `MPSCQueueGC.LargeDrainDoesNotBlockStopTheWorld` now measures two batch
  sizes a factor of four apart in one run and asserts the pause does not grow
  with the batch, which is what constraint 1 actually forbids; the previous
  single-size bound is kept as a sanity check. `parkForStopTheWorld` moved
  from an anonymous namespace in `core/ProtoContext.cpp` to a protoCore-
  internal declaration in `headers/proto_internal.h`. No public API or ABI
  change.

- **`ProtoContext::newList(n, items)` no longer holds the world stopped for the
  length of the list it builds.** The bulk builder wrapped its whole O(n) AVL
  construction in a `ProtoContext::CriticalSection`. A thread inside a critical
  section never parks, so the collector could not begin its stop-the-world
  phase until the last element was in: the pause grew with the size of the
  list. Measured on a 100,000-element build with a collection requested against
  it, the stop-the-world pause (phases P1 + P2) falls from a median of **39 ms**
  to **31 us**; the collector's own instrumented P1 total over a run falls from
  about 48 ms per cycle to under 0.25 ms per cycle. No embedder API changes and
  no ABI change.

  The section is replaced by an anchor: every intermediate of the build is
  parked in `ProtoContext::pendingRoot`, which the stop-the-world root scan
  reads, so a collection landing mid-build traces the spine the loop is
  standing on from a real root. The slot's previous occupant is saved and
  restored, the same discipline `ProtoObject::processOwnAttributes` uses. The
  heap-ceiling backpressure the section's constructor took at depth 0 is kept,
  at the same point in the control flow — before the first allocation, with
  nothing half-built — exactly as `newStringFromUTF8` keeps it.

  Callers are unaffected in what they may pass, with one contract made
  explicit: a collection can now run while `newList` is executing, so elements
  the caller supplies must be reachable from a GC root, as they must be around
  any other allocation. Elements freshly built in a live context are on that
  context's young chain and therefore already safe.

  Cost: within 1% at 10,000 and 100,000 elements; about 6% on a 1,000-element
  build (least-contended sample of 144), for the anchor store per element and a
  stop-the-world poll every sixteen.

  New tests in `test/BulkListBuildTests.cpp` cover both halves: elements
  survive collections forced during the build (single-threaded under a hard
  heap limit, and with three concurrent builders), a value named by
  `pendingRoot` survives once its context's young generation has been
  submitted, and the stop-the-world pause during a large build is bounded well
  below the duration of the build.

## [2.1.0] - 2026-09-23

### Added

- **`ProtoMPSCQueue`** — a mutable, lock-free, multi-producer /
  single-consumer FIFO of `ProtoObject*` items whose contents the collector
  traces (spec `protoScala/docs/platform/PMQ-SPEC.md`). `push` is lock-free,
  O(1) and allocates one cell; `takeAll` returns every queued item in push
  order as an immutable `ProtoList`; `isEmpty` is a snapshot. One pointer
  tag (28) for the handle, three `CellType`s, a dedicated prototype, and
  `ProtoContext::newMPSCQueue` / `ProtoObject::isMPSCQueue` /
  `ProtoObject::asMPSCQueue`.

  It is the shared actor mailbox of protoScala Phase 5, protoClojure and
  protoST, and it closes protoClojure's unrooted-payload defect: a queued
  message, its arguments and its reply future become GC roots.

  **It adds nothing to the stop-the-world pause** beyond one O(1) global
  prototype root, needs no write barrier and changes no collector phase.
  Correctness under concurrent marking rests on two orderings, proved and
  documented in `core/ProtoMPSCQueue.cpp` and `docs/GarbageCollector.md`:
  `processReferences` loads `head` before `retained`, and `takeAll`
  publishes its retain cell before it detaches a chain.

  Caller contract worth repeating: the queue must stay reachable for the
  duration of a call, and each producer turn should use its own
  `ProtoContext`, exactly as every other protoCore allocation does — a
  context owns its young generation until it is destroyed.

  > **SUPERSEDED — both open items below were closed in the same merge
  > (`f60baf11`).** The two blocks that follow are kept as the record of what
  > was true when `ProtoMPSCQueue` first landed, but neither still holds:
  > `takeAll`'s pause is no longer proportional to the batch (see "`takeAll` no
  > longer holds the world stopped for the length of the batch it drains" under
  > *Unreleased → Fixed*; PMQ-SPEC §3 constraint 1 is now **met**), and the two
  > stress tests no longer abort on the OOM guard (see "The two
  > `ProtoMPSCQueue` stress tests now apply backpressure" under *Unreleased →
  > Changed*; the fault was in the tests, not the queue). Read both blocks
  > below as history, not as current status.
  >
  > Note for the maintainer: the entries currently under `[Unreleased]` are all
  > ancestors of `f60baf11` and so shipped *as part of* 2.1.0. Whether to fold
  > them into this section or cut a 2.1.1 is a release-numbering decision left
  > to you; nothing in the code depends on it.

  **Known limitation (recorded when the queue first landed; now fixed — see the
  note above).** With the
  bulk-builder fix above in place, the stop-the-world pause during a
  200 000-item drain falls from a median of 88 ms (min 82 ms, max 330 ms
  over 9 samples) to about 2 ms (min 22 us, max 5.3 ms) —
  `MPSCQueueGC.LargeDrainDoesNotBlockStopTheWorld`. What remains is in the
  queue, not in the builder: `takeAll` walks the detached node chain into a
  vector and reverses it without making any protoCore call, so that loop
  never polls the stop-the-world flag and the pause is still linear in the
  batch (340 us at 50 000 items, 3.67 ms at 400 000, a flat ~0.7% of the
  drain, against a flat 27-34 us for a plain bulk build of the same sizes).
  PMQ-SPEC §3 constraint 1 was therefore **not met yet at this point**. `push`
  is unaffected, and a consumer that drains often keeps its batches small.
  (Closed later in the same merge: the two loops now poll every 64 nodes and
  the pause is flat at 20-36 us from 50,000 to 400,000 items.)

  **Also open at this point (since closed — see the note above).** On top of
  the new builder,
  `MPSCQueueConcurrency.EightProducersOneConsumerLoseNothingAndDuplicate-
  Nothing` and `MPSCQueueGC.PushAndTakeAllDuringConcurrentMarking` abort
  with protoCore's out-of-memory guard. The consumer stops draining (the
  probe in `.agent_scratch` shows `consumed` frozen at 5 732 while
  `produced` runs to 54 600) and the backlog fills whatever heap it is
  given: the live set at the abort tracks the ceiling (320 k cells at a
  302 k ceiling, 1.25 M at a 1.26 M ceiling). Before the builder fix these
  tests passed, but they were not testing what they claimed — with the old
  builder the collector completed **zero** cycles at 10 000 and 50 000
  pushes per producer and the heap ran to 2.5 M cells against a declared
  302 k ceiling, so the ceiling was never enforced. Whether the fix belongs
  in the queue, in the tests' unbounded mailbox under a hard cap, or in the
  heap-headroom back-pressure is a maintainer decision.

### Changed

- `ProtoSpace` gains one field (`mpscQueuePrototype`). The soname stays
  `libprotoCore.so.2`, so **every embedder must still be rebuilt from
  clean**: a stale binary would use the old layout.
- Pointer-tag budget: used 0-28 (29), free 29-63 (35).

### Verified

- **The mandatory clean rebuild of every embedder was carried out against this
  merge (`f60baf11`) on 2026-09-23** (PMQ-SPEC §6 step 2), each one confirmed by
  `ldd` to resolve `libprotoCore.so.2` from the workspace build and not the
  stale 1.0.0 in `/usr/local/lib`:

  | Project | Result | Baseline |
  |---|---|---|
  | protoCore | 438/438 | 438/438 |
  | protoPython | 582/583 | 560/561 (count has since grown) |
  | protoJS | ctest 34/34, conformity 5/5, test262 `built-ins/{Object,Reflect,Proxy}` 3619 passed | 33/33, 5/5, 3619 |
  | protoST | 833/833 | 833/833 |
  | protoClojure | 383/383 | 383/383 |
  | protoScala | 694/694 | 694/694 |

  No regressions. protoPython's single failure is the pre-existing
  `protopy_import_site`, which a `.pth` in a sibling `venv/` triggers. The
  test262 subset matches its baseline exactly with **no newly failing test**;
  two tests newly pass, from protoJS's own integrity-levels fix.

- **protoScala's mailbox seam now selects the queue.** With `newMPSCQueue`
  present in `headers/protoCore.h`, protoScala's configure reports "actor
  mailboxes on protoCore ProtoMPSCQueue", `protoscala --version` reports
  `(actor mailboxes: ProtoMPSCQueue)`, and `nm -uC` shows the binary
  referencing `ProtoMPSCQueue::push`, `takeAll`, `isEmpty`, `asObject`,
  `ProtoContext::newMPSCQueue` and `ProtoObject::asMPSCQueue`. The CAS-list
  fallback is no longer compiled in. PMQ-SPEC §6 step 3 is unblocked.

## [2.0.0] - 2026-09-23

A major release that merges two independent lines of work:

- **`ProtoMap`** and the shared hashed-collection helper — the persistent map
  from language objects to values every runtime on the platform was building
  for itself (`feature/pslo-p1`, spec
  `protoScala/docs/platform/PROTOMAP-SPEC.md`).
- **The parent-chain lookup fixes** — `isInstanceOf`, `hasParent`,
  `hasAttribute`, `getAttributes`, `getAttribute`, `newChild` and `setParents`
  (`feature/descendant-of`, spec
  `protoScala/docs/platform/ISINSTANCEOF-FIX.md`).

### Upgrading from 1.2.0 — read this first

**The ABI version goes from `SOVERSION 1` to `SOVERSION 2`** (library
`libprotoCore.so.2.0.0`, soname `libprotoCore.so.2`). The `ProtoSpace` layout
changed (a new `mapPrototype` root and the concurrent-mark tables) and the
lookup and `setParents` semantics changed, so **every embedder must be rebuilt
from clean**. The soname bump is deliberate: a stale embedder binary now fails
to load with a missing-soname error instead of linking against an
incompatible layout and crashing at some later, unrelated point.

Four behaviour changes are visible to embedder code that was correct against
1.2.0. None of them is a bug being reintroduced; each is a previously wrong
answer becoming right, and each can change what an embedder observes:

1. **`setParents` flattens the chain.** The installed chain is now the listed
   parents, de-duplicated and in the given order, followed by every ancestor
   of each listed parent that is not already present (each parent's own chain
   order, in listed-parent order). Previously the chain held only what the
   caller listed. Consequences: `getParents()` on the result returns MORE
   entries than were passed (a caller that compares its list against
   `getParents()` for equality will now see a longer list); attribute
   precedence between two ancestors that were previously only reachable
   through different intermediate parents is now decided by this flattened
   order; and an object's ancestors are all directly visible to
   `hasParent`/`isInstanceOf` without a recursive walk. A list that already
   contains every ancestor of every listed parent (a full linearization)
   installs exactly as given — for those callers the change is a no-op.
2. **`setParents` with the receiver among the new parents is a silent no-op
   for that entry** instead of throwing `std::invalid_argument`. Nothing in
   the embedders catches that exception, and the check it replaced only ever
   caught a direct one-hop self-reference, never a longer cycle — skipping is
   exactly as complete a guard, without an exception embedders must catch.
3. **`isInstanceOf` and `hasParent` see all parents, with no step cap, and
   resolve a mutable receiver's current snapshot.** The old `isInstanceOf`
   gave up after 50 steps and answered `PROTO_FALSE`, and both read a mutable
   object's birth-state chain, so parents added later through
   `addParent`/`setParents` were invisible. Deep hierarchies and mutable
   receivers now answer correctly; code that relied on the old `false` (for
   example as a depth guard) will see `true`. The same cap removal applies to
   `getAttribute`, `hasAttribute` and `getAttributes`, which now merge the
   whole flattened chain.
4. **`newChild` captures the prototype's CURRENT chain.** A child of a mutable
   prototype used to inherit the prototype's birth-state ancestors; it now
   captures whatever the prototype's chain is at the moment `newChild` is
   called.

**Known embedder breakage, to be fixed in those repositories, not here:**

- **protoJS** — its parent-chain integrity markers assume `setParents`
  installs exactly the list it was given, so the flattened chain trips them.
- **protoPython** — its metaclass isolation relies on `newChild` capturing the
  prototype's birth-state chain and on `setParents` not flattening; with the
  corrected semantics a metaclass's ancestors become visible on instances that
  previously did not see them.

Both are consequences of protoCore answering correctly where it used to answer
wrongly; the fixes belong in protoJS and protoPython.

### Added
- **`ProtoMap`** — a persistent AVL map
  identical to `ProtoSparseList` except that its key is a `const ProtoObject*`
  the garbage collector traces: an object referenced only as a key stays
  alive. Keys are ordered and compared by their word (identity, tag included);
  embedded values (SmallInteger, booleans, chars, None) are valid keys and are
  never traced; `nullptr` is not a valid key. `getAt` returns `nullptr` for an
  absent key, so a stored `PROTO_NONE` stays distinguishable. Small inline
  form up to three entries, AVL beyond, exactly like `ProtoSparseList`, whose
  algorithms it shares through `core/SparseListAlgorithms.h`
  (`ProtoSparseList`'s behaviour, API, ABI and performance are unchanged).
  New API: `ProtoContext::newMap`,
  `ProtoObject::isMap` / `asMap`,
  `ProtoSpace::mapPrototype`, `ProtoMapIterator`.
  Uses one new pointer tag (27); the tag table now records the platform tag
  budget and the maintainer-approval rule. ABI change: every embedder must be
  rebuilt. Specification: protoScala/docs/platform/PROTOMAP-SPEC.md. The
  performance gate and the ASan run, left pending on the branch, were both
  run at merge time — see "Performance gate and sanitizer run (2026-09-23)"
  under Performance below.
- **Hashed-collection helper** — `KeySemantics`, `hashedPut`, `hashedGet`,
  `hashedRemove`, `hashedForEach` over `ProtoMap`: identity keys
  are stored directly; value-equality keys are stored under a SmallInteger
  hash word with a flat `[k0, v0, k1, v1, …]` bucket list for collisions.
  Language callbacks run outside GC critical sections.
- **`ProtoObject::processOwnAttributes`** — walks an object's OWN attributes
  as `(name, value)` pairs, the enumeration the public API was missing.
  Attribute keys are stored as the interned symbol pointer reinterpreted as
  an integer (`getAttribute` computes `reinterpret_cast<uintptr_t>(name)`),
  so `getOwnAttributes()` returns a sparse list whose keys are opaque
  numbers: an embedder could read an object's own values but could not
  recover their names. That is what blocked protoJS from copying or stamping
  an object's own attributes. The callback receives the canonical symbol for
  each name, so it compares equal by identity to the symbol the attribute was
  set with, and `getAttribute` on it returns the value the callback was
  handed. Casting the stored key back to a symbol is sound because symbols
  are perennial: interned with a null `ProtoContext`, allocated outside the
  GC, never marked, swept, moved or evicted.

  The walk resolves the mutable snapshot exactly as `getAttribute` does,
  visits own attributes only (never the prototype chain), reports a
  `PROTO_NONE` value like any other and a removed attribute not at all,
  allocates nothing (`ProtoContext::allocatedCellsCount` is unchanged by it),
  and runs the callback OUTSIDE any GC critical section — so the callback may
  allocate, reach a safepoint and run arbitrary embedder code. For the
  duration of the walk the snapshot is anchored in
  `ProtoContext::pendingRoot` (saved and restored around the call), which is
  what keeps the attribute tree reachable while the callback runs. **The
  order in which attributes are visited is unspecified.**

  Tests: `test/AttributeEnumerationTests.cpp` (12 cases).
- **`PROTOCORE_HEAP_LIMIT_CELLS` environment variable** — a `ProtoSpace` reads
  it once it is fully constructed and calls `setHeapLimits(soft, hard)`:
  - `<hard>` sets the hard ceiling only;
  - `<soft>,<hard>` sets both limits, in cells;
  - unset, `0` or a hard part of `0` means no limit, which stays the default;
  - any other value is ignored without a message.

  Without a limit protoCore starts no collection cycle by itself, and
  embedders do not call `setHeapLimits`. This variable is how an embedder
  (protopy, protost, protoclj) runs under a low memory limit, for example so
  that its GC-stress tests exercise collection:
  `PROTOCORE_HEAP_LIMIT_CELLS=500000`. The README gains a "Runtime
  Configuration" table of every environment variable protoCore reads.

  Tests: `test/HeapLimitEnvTests.cpp`.
- **`ProtoObject::partialCompare`** — an IEEE partial-order comparison that
  returns `std::partial_ordering`. Numbers compare by exact value across
  SmallInteger, LargeInteger and double (-0.0 is equivalent to 0.0 and to 0);
  any NaN is unordered with everything, itself included, so `<`, `<=`, `==`,
  `>=` and `>` against 0 are false and `!=` is true; strings compare by
  content; other pairs are equivalent when identical and unordered otherwise.
  `compare` now delegates to it and keeps its behaviour: an unordered numeric
  pair (a NaN) still compares as 0, and non-numeric pairs still order by
  address. Embedders that implement comparison operators with `compare`
  (where `NaN = 1` and `NaN <= 1` are true) can switch to `partialCompare`.
  The public header now includes `<compare>`; adding a non-virtual member
  does not change any layout.
- **Unmanaged-region API for blocking OS calls** — new pair of methods on
  `ProtoThread` and `ProtoContext`: `goUnmanaged()` /
  `returnFromUnmanaged()`. Bracket a blocking OS call (`read`, `write`,
  `poll`, `sleep`, network I/O, third-party C library calls) with this
  pair and the GC's stop-the-world quorum will NOT wait for that thread
  to reach a real safepoint — the thread is pre-counted as parked in
  `ProtoSpace::parkedThreads` for the duration of the region. Without
  this, a single thread blocked in a slow syscall could pause every
  other thread in the process behind the GC quorum until the syscall
  returned. Calls nest (depth counter per thread; outermost pair manages
  the quorum slot). `returnFromUnmanaged()` blocks if a STW phase is in
  progress at the moment of return, matching the behaviour of a normal
  safepoint park. A `ProtoContext::UnmanagedScope` RAII helper
  guarantees the matching return runs on every exit path including
  exceptions. The per-thread counter lives on `ProtoThreadExtension`
  (not on the 64-byte `ProtoThreadImplementation` Cell). See DESIGN.md
  §"Unmanaged regions: blocking OS calls without blocking the GC" for
  the full contract — particularly the rule that NO `ProtoObject*`
  access is permitted while unmanaged.
- **Caller-supplied element hash for `ProtoSet`** — `ProtoSet::addWithHash`,
  `hasHash` and `removeHash` take the hash explicitly, and
  `ProtoSetIterator::nextHash` returns the hash an element is stored under,
  so set operations (union, intersection, subset tests) can combine sets
  without hashing elements again. This lets a runtime whose equality differs
  from protoCore's use `ProtoSet`: in Python, `1`, `1.0` and `True` are one
  set element and a class's `__hash__` decides membership. A set must be
  accessed through one hash function only.
- **`PROTOCORE_TRUST_SYMBOLS` environment variable (experimental)** — when the
  variable is set (to any value), `getAttribute`, `hasAttribute` and
  `hasOwnAttribute` no longer resolve a non-interned string name through
  `SymbolTable::lookupByContent`; they report the attribute as absent. It is a
  measurement aid for embedders that always pass interned symbols: on the
  protoJS standard benchmark suite it reduced times by 4–22%, while call sites
  that pass non-interned names read back `PROTO_NONE` and take slower fallback
  paths. Write paths (`setAttribute`, `setAttributeIfEqual`,
  `deleteAttribute`) still intern string names. The default behaviour is
  unchanged.
- **Attribute-cache benchmarks and statistics** — new benchmark targets
  `hash_quality_benchmark`, `cache_pressure_benchmark` and
  `mutable_access_benchmark`, and optional instrumentation of the attribute
  cache (hits, collisions and cold misses, printed at exit) compiled in only
  when `PROTO_CACHE_STATS` is defined.

### Changed
- **Concurrent mark via a per-cycle mutable-shard snapshot** — the GC mark
  phase now runs outside the stop-the-world window, concurrently with mutator
  threads. During root collection the collector loads each of the 256
  mutable-shard roots into the new `ProtoSpace::gcMutableSnapshot[]` table,
  and the marker consults only that snapshot. Because every mutation goes
  through a shard-root compare-and-swap and cell fields are immutable after
  construction, the snapshot takes the place of a write barrier: mutators pay
  no per-write cost. The pause is bounded by root collection plus the 2 KB
  snapshot capture, independent of heap size and live-object count; floating
  garbage survives at most one extra cycle. Mark bits are now cleared by a
  bulk unmark over the marked list after sweep (Phase 6), replacing the
  pre-mark unmark pass introduced in 1.2.0, and Phase 7 clears the snapshot.
  Root collection also no longer iterates the unused `stringInternMap`, and
  interned tuples are traced by the concurrent mark instead of inside the
  pause. See `docs/GarbageCollector.md` § "Concurrent Mark Without Barriers".
- **`ProtoSpace` layout** — `ProtoSpace` gains the `gcMutableSnapshot[]` table
  and a `tupleInterner` pointer. Embedders built against 1.2.0, or against an
  earlier build of this release, must be rebuilt; no source change is required.
- **No GC trigger on free-list exhaustion without a heap limit** —
  `getFreeCells` refills from the OS without waking the collector. With no
  heap limit configured (the default), collections are started by
  `triggerGC()` and at shutdown; configured soft and hard limits drive
  collections as before. Previously every exhaustion woke the collector, which
  then waited in the stop-the-world quorum for threads that never reached a
  safepoint: in a protoST actor benchmark with 8 workers it waited 2.27 s of a
  2.49 s run and swept once, at the end.
- **`toImpl` debug checks are compiled out of release builds** — the
  embedded-value tag, expected-tag and 64-byte alignment checks in `toImpl<>`
  now run only when `NDEBUG` is not defined, so release builds reduce the
  conversion to a null check and a mask. In a release build, a wrong-typed
  conversion that used to abort with a diagnostic is now undefined behaviour.
  The protoST `fib` benchmark went from about 500 ms to about 440 ms (median).
- **Install and packaging rules only in a top-level build** — when protoCore
  is included through `add_subdirectory()`, its install and CPack rules no
  longer run as part of the parent project's package. The RPM package license
  is declared as MIT.
- **Documentation restructure** — design specifications moved to
  `docs/archive/design-specs/` and the step-by-step implementation plans were
  deleted; five dated analyses moved to `docs/archive/` with a banner stating
  that their "production ready" assessment is superseded; `DOCUMENTATION.md`
  and `docs/README.md` are now indexes of the current documentation.
  `docs/GarbageCollector.md` documents the concurrent mark, the anatomy of the
  stop-the-world pause and a comparison with other production collectors, and
  `docs/STW_ELIMINATION_RESEARCH.md` records the research on bounding the
  pause. The README lists protoClojure and protoCpp in the ecosystem.
- **Repository hygiene** — build trees, in-source CMake and test outputs,
  static libraries and benchmark executables, generated Doxygen XML, a Python
  virtualenv, performance logs, IDE settings and unreferenced media files are
  no longer tracked and are ignored by `.gitignore`.

### Removed
- `ProtoThread::setManaged()` / `setUnmanaged()` — declared but never
  implemented and without callers; superseded by the unmanaged-region API.
- The unmaintained Sphinx documentation site (`docs/conf.py`, the `.rst`
  pages, `docs/Makefile`, `docs/make.bat` and the Doxyfiles under `docs/`).
  API reference generation uses the root `Doxyfile`. Guides and tutorials that
  described APIs and tools that do not exist were removed as well.

### Fixed
- **`ProtoObject::setParents` self-reference is now a silent no-op
  (the offending entry is skipped) instead of throwing
  `std::invalid_argument`; the true termination argument was corrected
  in every place it was documented.**

  Two separate problems, one fix. First: nothing in the embedders this
  branch was validated against catches `std::invalid_argument` from
  `setParents`, and it is reachable from ordinary code — e.g.
  protoPython's metaclass-resolution fallback does not re-check
  `metacls != targetClass` before a `setParents`-based rebuild, so a
  pattern that ends up there can raise uncaught. Second: the check this
  replaces was never a complete cycle guard to begin with — it only ever
  caught a DIRECT reference back to the receiver (a listed parent equal
  to it, or an ancestor found while walking a LISTED parent's own
  one-level chain). It does not, and structurally cannot without
  unbounded work, catch a longer chain of references built up across
  several SEPARATE `setParents` calls on different mutable objects:
  `a.setParents(ctx,[b])`, then `b.setParents(ctx,[c])`, then
  `c.setParents(ctx,[a])` — none of these three individual calls sees
  enough to reject the third. Continuing to throw for only the narrower,
  directly-detectable case was therefore incomplete protection with all
  of the uncaught-exception downside.

  Skipping the offending entry — omitting it from the flattened list,
  while every OTHER listed parent/ancestor is still applied normally —
  is exactly as complete a guard as throwing was (it prevents THE SAME
  set of direct cases; the longer, cross-call case was never caught
  either way), without the exception. It also matches `addParent`, which
  already tolerates `obj->addParent(ctx, obj)` as a silent no-op (via
  `hasParent`'s `target == this` short-circuit). A single-entry list
  whose one entry is the receiver itself ends up empty, same as passing
  an empty list directly — already-documented `setParents` behaviour, not
  a new case.

  **The true termination/safety argument** (corrected everywhere the old,
  false one was written down — the header doc comments for
  `getAttribute`/`setParents` and this file): every chain-lookup method
  (`getAttribute`, `hasAttribute`, `isInstanceOf`, `hasParent`,
  `getAttributes`) is a single-level walk of ONE receiver's own,
  already-built `ParentLinkImplementation` list — built once, forward
  only, by `newChild`/`addParent`/`setParents`, never mutated afterward —
  and none of them ever follows a visited entry into THAT entry's own
  separate chain. Termination therefore never depended on "no
  self-reference of any shape can exist" (false, as the three-object
  example above demonstrates); it depends only on each individual list
  being finite, which is guaranteed by how it was built, regardless of
  what any OTHER object's chain happens to reference.

  Tests: `test/SetParentsFlattenTests.cpp` — the direct and
  two-mutable-object self-reference cases now assert a skip, not a
  throw (`MutualMutableSelfReferenceIsSkipped`,
  `DirectSelfReferenceIsSkippedLeavingAnEmptyChain`,
  `SelfReferenceAmongOtherParentsOnlySkipsItself`,
  `ImmutableReceiverInItsOwnNewParentsListIsNotSkipped`), plus a new
  `ThreeObjectCycleIsNotDetectedButCausesNoHarm` reproducing the
  three-`setParents`-call case above and confirming it does not crash,
  hang, or make any of the four lookup methods report a false ancestor.

- **`ProtoObject::getAttributes` aborted the process on a non-object
  parent — e.g. a heap `ProtoString` added via `addParent`, or a
  SmallInteger installed via `setParents` (neither is rejected at
  construction time: `addParent` only rejects an EMBEDDED value, and
  `setParents`'s own flattening has no tag filter at all). Its rewrite
  (an earlier round in this branch) called
  `toImpl<const ProtoObjectCell>(ancestor)` on every chain entry with no
  tag check first; a non-object tagged pointer does not address a
  `ProtoObjectCell`-shaped `Cell`, so dereferencing it through that cast
  aborted the process (a debug-build `toImpl` type assertion, `SIGABRT`;
  a release build would corrupt memory instead).**

  Fixed by mirroring `getAttribute`'s own, already-correct policy for
  this case (its chain-navigation loop already redirects a non-object
  `currentPointer` to `currentPointer->getPrototype(context)`, one hop,
  rather than dereferencing it as an object): a non-object chain entry in
  `getAttributes()` now contributes its OWN prototype's OWN attributes —
  one hop, not the prototype's further chain — instead of crashing.
  `isInstanceOf`/`hasParent` were never at risk (they only ever compare
  chain-entry pointers, never dereference one as a `ProtoObjectCell`);
  `hasAttribute` already had the same non-object handling `getAttribute`
  has, being a direct port of its chain-navigation loop.

  `flattenParentsOrder`'s own policy is stated explicitly where the
  asymmetry lives: step 1 (the listed parents) accepts any entry
  regardless of tag, matching `addParent`/`setParents`; step 2 (walking
  each listed parent's OWN chain) cannot walk a non-object entry's chain
  (it does not have one), so it is skipped as a source of further
  ancestors there — but is NOT removed from the flattened list step 1
  already added it to.

  Tests: `test/NonObjectParentTests.cpp` (8 cases) — a heap-string
  parent via `addParent` and a SmallInteger parent via `setParents`, then
  `getAttributes`/`getAttribute`/`hasAttribute`/`isInstanceOf` against
  both, confirmed not to crash and to answer through the entry's own
  prototype, plus a not-found lookup past a non-object entry still
  terminating cleanly.

- **`ProtoObject::newChild` resolved a mutable prototype's snapshot
  BEFORE opening its `ProtoContext::CriticalSection`, leaving the
  resolved snapshot unprotected across a GC park.**

  `CriticalSection`'s constructor calls `heapLimitCheckpoint()` at the
  outermost nesting depth, which can block waiting for a GC cycle when
  the heap is over its configured limit (`PROTOCORE_HEAP_LIMIT_CELLS`).
  `newChild` called `resolveOwnCell(context, this)` — which can itself
  resolve a mutable snapshot — and held the result in a C++ local (`oc`)
  across that constructor call. If a GC cycle ran during that park and
  nothing else kept the resolved snapshot reachable, `oc` could be left
  dangling by the time the critical section's body dereferences
  `oc->parent`. `getParents`/`getFirstParent`/`getAttributes` already
  open their `CriticalSection` before resolving anything, precisely to
  avoid this; `newChild` now does too — the same three-cell allocation
  it always protected is still covered, just with the mutable-snapshot
  resolve moved inside the section as well.

  This needs `PROTOCORE_HEAP_LIMIT_CELLS` set low enough to actually
  trigger a checkpoint park during the window between resolve and use to
  manifest, which made it impractical to turn into a deterministic
  regression test in the time available for this round; flagging this
  here rather than shipping a flaky or non-reproducing one.

- **`ProtoObject::getAttribute` no longer caps its chain walk at 500
  steps — no lookup or traversal method in protoCore has a depth cap any
  more.**

  `getAttribute` gave up (`iterationCount > 500`) and returned
  `PROTO_NONE` ("not found") for an attribute living further than 500
  own-chain entries from the receiver — a false negative for a perfectly
  good hierarchy, the same class of bug `isInstanceOf`'s old 50-step cap
  and `hasAttribute`'s old 50-step cap both had (both already fixed in
  earlier rounds). This was the one depth cap left in any lookup path,
  and the one remaining place `getAttribute` could disagree with
  `isInstanceOf`/`hasParent`/`hasAttribute`/`getAttributes` (all already
  uncapped). It is gone: all five now always agree, at any depth.

  Termination without a cap is guaranteed by construction, not by a
  limit, and was already true before this fix — removing the cap adds no
  new risk: every one of these walks only ever follows ONE receiver's
  own, already-built `ParentLinkImplementation` list (built once, forward
  only, by `newChild`/`addParent`/`setParents`, never mutated afterward),
  and never follows a visited entry into THAT entry's own separate
  chain — so it is always a single forward pass over one strictly finite
  list, regardless of what any OTHER object's chain references. (This
  replaces an earlier, incorrect version of this paragraph that claimed
  `setParents` rejects any input that could create a cycle at all — it
  does not; see the self-reference entry above for what it actually
  catches. The argument this paragraph needs never depended on that
  claim: it only needs that a single walk never crosses from one chain
  into another, which was true throughout.)

  Surveyed every lookup/traversal path in `core/*.cpp` for any other
  step/depth-limit constant: none remain. The one numeric bound left
  anywhere near an attribute walk is `processOwnAttributes`'s
  `kMaxDepth = 64` stack for its OWN in-order AVL traversal — a
  different kind of bound entirely: it is not a parent-chain depth cap
  (it never gives up on the SEARCH; it bounds the recursion-free
  in-order walk of ONE object's own attribute tree), and it is not
  arbitrary — the sparse list's `size` field is 24 bits, so a balanced
  tree of that many entries is at most ~35 deep, making 64 a
  mathematically safe upper bound, never an approximation that could be
  exceeded by a legitimately larger hierarchy.

  Tests: `test/GetAttributeNoCapTests.cpp` (5 cases) — the old cap pinned
  first (depths 501 and 2000 both returned `PROTO_NONE` for a root
  attribute against the pre-fix code, confirmed before removing the
  cap), then found at depth 501 and depth 2000, agreement with
  `hasAttribute`/`isInstanceOf`/`getAttributes` on the same 900-level
  chain, a not-found lookup on a 2,000-level chain still terminating as
  `PROTO_NONE`, and shallow own/inherited baselines. Also updated
  `test/HasAttributeChainTests.cpp`'s `DivergesFromGetAttributeBeyond500
  Levels` (renamed `AgreesWithGetAttributeBeyond500Levels`) now that the
  divergence it pinned no longer exists.

- **`ProtoObject::getAttributes` (the merged-attribute-view snapshot) now
  walks the receiver's whole flattened chain instead of recursing into
  only the first parent link — a second or later DIRECT parent's
  attributes are no longer silently dropped from the merge.**

  `getAttributes()` recursed as `pl->getObject(context)->getAttributes
  (context)` on `oc->parent` — the FIRST link of the receiver's own
  chain — and never followed `pl->getParent(context)` (the chain's
  remaining entries) at all. For an object built via more than one
  `addParent` call (a diamond) or via `setParents` with more than one
  listed parent, every attribute that lived only on the second-or-later
  parent was invisible through `getAttributes()`, even though
  `getAttribute`/`hasAttribute`/`isInstanceOf` (all fixed in earlier
  rounds to walk the receiver's own chain directly) already saw it — the
  three disagreed.

  `getAttributes()` is now the same iterative walk of the receiver's own
  chain those methods use, with an explicit **merge order (shadowing
  rule)**, stated in its header doc comment: own attributes first, then
  the chain head to tail; a key already set by a nearer entry is never
  overwritten by a farther one. This is exactly `getAttribute`'s/
  `hasAttribute`'s own "first match wins" precedence, so all three always
  agree on which value a key resolves to — including the ordering
  divergence between `addParent` (interleaves a parent's own ancestors
  right after that parent) and `setParents` (batches all missing
  ancestors after all listed parents), which now produces the same
  `getAttributes()` result as `getAttribute` in both cases. No step cap
  (unlike `getAttribute`'s 500-step one — the chain is walked in full),
  and no more C++ recursion depth proportional to chain length either
  (the old recursive-into-first-parent shape, applied to a very deep
  single-parent-per-level chain, would recurse once per level).

  Tests: `test/GetAttributesMergeTests.cpp` (10 cases) — the old
  first-parent-only bug pinned first (an `addParent` diamond and a
  multi-parent `setParents` list both dropped the second parent's
  attribute against the pre-fix code, confirmed before writing the fix),
  then own-attributes-only and single-parent-chain baselines, the
  shadowing precedence (own over any ancestor, nearer over farther), the
  exact `addParent`-vs-`setParents` ordering-divergence case agreeing
  with `getAttribute`, a 1,000-level single-parent chain, a mutable
  receiver, and agreement with `getAttribute`/`hasAttribute` on a
  diamond.

- **`ProtoObject::hasAttribute` now walks the flattened chain the way
  `getAttribute` does, allocation-free and with no step cap — fixing the
  same class of false-negative bug `isInstanceOf` had.**

  `hasAttribute` used a fixed-size (64-slot) sibling-stack DFS with an
  arbitrary 50-step cap and returned `PROTO_FALSE` — a false negative —
  for any hierarchy deeper than 50 links. It is now the same linear
  chain-navigation loop `getAttribute` uses (own attributes, then the
  chain head to tail), minus `getAttribute`'s attribute cache and its
  500-step cap: `hasAttribute` has no cap at all, and resolves a mutable
  receiver (and every mutable object visited along the chain) to its
  current snapshot exactly as `getAttribute` and the already-fixed
  `isInstanceOf`/`hasParent` do.

  At the time of this fix `getAttribute` still had its own separate
  500-step cap, so the two were not guaranteed to agree for very deep
  hierarchies; that cap is gone too now (see the later entry in this
  file) and they always agree, at any depth.

  Surveyed the other attribute-lookup helpers for the same defect:
  `hasOwnAttribute`, `getOwnAttributeDirect` and `processOwnAttributes`
  only ever probe the receiver's OWN attributes — no chain walk, no
  defect possible. `getAttributes()` (the merged-view snapshot) does walk
  the chain, but via true recursion into only the FIRST parent link — a
  different bug shape (missing siblings, not a step cap), fixed in a
  later round (see the entry near the top of this section, which also
  covers a separate crash the same rewrite introduced).

  Tests: `test/HasAttributeChainTests.cpp` (13 cases) — the old cap
  pinned first (a 60- and a 520-level chain both returned `PROTO_FALSE`
  against the pre-fix code, confirmed before writing the fix), then own/
  inherited/absent/`None`-valued baselines, an `addParent` diamond, chains
  past 50 and past 500 levels, agreement with `getAttribute` within its
  cap, the documented divergence beyond it, a mutable receiver (plain and
  via `newChild`), and a non-object receiver answered through its
  prototype.

- **`ProtoObject::newChild` now captures a MUTABLE prototype's CURRENT
  chain, not its birth-time chain — fixing instances of a mutable class
  that was re-parented after the class was made mutable.**

  `newChild` read the prototype handle cell's own `parent` field directly.
  For a mutable object that field is fixed at `newObject(true)` time and
  never updated in place (`addParent`/`setParents` publish a fresh state
  into the mutable shard instead), so `cls = newObject(true);
  cls->setParents(ctx, [base]); inst = cls->newChild(ctx)` silently built
  `inst` with NO ancestors at all: `inst->isInstanceOf(ctx, base)` was
  `PROTO_NONE` and `inst->getAttribute` never found any of `base`'s
  attributes. `newChild` now resolves the prototype to its current
  snapshot first (the same resolution `getAttribute`/`getParents`/
  `hasParent`/`isInstanceOf` already used), matching how every other
  chain-reading method treats a mutable object.

  The child's chain tail is still captured BY VALUE, once, at the moment
  of the `newChild` call: an instance created BEFORE a later re-parenting
  of its class does NOT retroactively gain the new ancestor; only
  instances created AFTER do. This is ordinary "capture at creation time"
  semantics, and matches the shape protoST's `addBehavior:` mechanism
  documents relying on for its own "future instances" contract
  (`protoST/src/primitives/object_prims.cpp`, the D21 "DOCUMENTED
  LIMITATION" comment) — that mechanism rebuilds the class as a fresh
  object rather than mutating an existing one, so it never depended on
  `newChild` observing a mutation of an EXISTING class object and is
  unaffected by this fix either way. What this fix DOES retire is the
  narrower "PROTOCORE CONSTRAINT" documented a few lines above that
  comment in the same file: mutating an EXISTING mutable class directly
  via `addParent`/`setParents` used to be invisible to instances created
  AFTER the mutation too (not only ones created before) — that half of the
  documented constraint no longer holds.

  Tests: `test/InstanceOfHasParentTests.cpp` — a `setParents`-built mutable
  class seen by a `newChild` instance, protoPython's own pattern
  (`newObject(true)` → `addParent` → `newChild`, both immutable and
  mutable children), and a mutable class re-parented after an instance
  already exists (the existing instance keeps the old ancestor, a new
  instance created afterwards gets the new one).

- **`ProtoObject::isInstanceOf` lost the "parentless object is an instance
  of `objectPrototype`" answer when its DFS-removal rewrite stopped
  bootstrapping from `getPrototype()` — restored.**

  A plain object with no parent chain of its own (never `newChild`'d,
  `addParent`'d or `setParents`'d anything) is, by convention, considered
  a descendant of the universal root `space->objectPrototype` —
  `getPrototype()` has always returned `objectPrototype` for exactly this
  case. The linear-walk rewrite searched the receiver's own chain directly
  and, for a chain-less receiver, found nothing and answered `PROTO_NONE`
  instead. `isInstanceOf` now applies the same fallback `getPrototype()`
  does, but ONLY at the top level for the receiver itself (an object WITH
  an explicit chain of its own is not implicitly rooted at
  `objectPrototype` unless its own construction put it there), and never
  for `objectPrototype` asking about itself (an object is not its own
  instance).

  Test: `test/InstanceOfHasParentTests.cpp` (`ParentlessObjectIsInstanceOf
  ObjectPrototype`, `ObjectPrototypeIsNotItsOwnInstance`,
  `ObjectWithExplicitChainIsNotImplicitlyRootedAtObjectPrototype`).

- **`setParents`'s DEDUPLICATION check is no longer O(n²), and flattening
  no longer allocates or re-runs inside the mutable CAS retry loop.**
  **Correction: this is narrower than an earlier version of this entry
  claimed** — see the numbers below; a `setParents` call whose listed
  parents each carry substantial ancestry of their own is still
  quadratic overall, just with a far smaller constant factor.

  The de-duplication check the flattening algorithm added (an entry
  equal to one already kept is dropped) was a linear scan of the
  accumulator built so far — O(n) per candidate, O(n²) total for n
  candidates that share no ancestry — running inside a GC critical
  section, and for a mutable receiver, inside its CAS retry loop (so a
  contested retry redid the whole O(n²) computation from scratch, even
  though the flattened chain never depends on the receiver's own current
  state). Measured before this fix: roughly 3 ms for a 4,000-entry list
  of independent (no shared ancestry) candidates.

  Fixed by: (1) a small open-addressing pointer set for the dedup check —
  O(1) amortised per candidate instead of O(current-size); (2) an inline-
  capacity-then-heap-fallback buffer (`SmallVector`/`ObjectPointerSet`,
  256/512 inline slots) for both the ordered accumulator and the dedup
  set, so the common case (a parent list of a few dozen to a couple
  hundred entries) never touches the heap at all; (3) moving the entire
  flattening computation (both the dedup pass and the ancestor-walk pass)
  OUTSIDE any GC critical section — it allocates no Cell, so it needs no
  GC protection — and outside the mutable receiver's CAS retry loop
  entirely, so a contested retry only rebuilds the cheap wrapping
  `ProtoObjectCell`, not the flattened chain.

  **What this fixes, and what it does not.** For N listed parents that
  share NO ancestry (step 2 does ~no work; the old cost was almost
  entirely the dedup scan in step 1), re-measured after this fix
  (average of 3 runs, `newObject(false)` release build):

  | N (listed parents) | before (reported) | after, immutable | after, mutable |
  |---:|---:|---:|---:|
  | 100  | — | ~0.008 ms | ~0.007 ms |
  | 1000 | — | ~0.12 ms  | ~0.10 ms  |
  | 4000 | ~3 ms | ~0.6–0.9 ms | ~0.5–0.7 ms |

  This shape is now roughly linear (a 4–6× improvement at N=4000). But
  step 2 itself — walking every LISTED parent's own chain to collect its
  ancestors — is inherent work: it must visit every (parent, own-chain-
  entry) pair at least once, and each check is now O(1) instead of O(n),
  but the NUMBER of pairs is not reduced. For N listed parents that
  together already form a complete linearization (e.g. N objects
  P₁..P_N with Pᵢ = Pᵢ₋₁.newChild(), listed in full as
  [P_N, ..., P₁] — every entry's own ancestors already listed elsewhere,
  the realistic "pass an existing MRO to setParents" shape), the total
  work is Σᵢ (i-1) = Θ(N²) checks regardless of the dedup fix. Measured
  (average of 3 runs, same build):

  | N (full linearization) | setParents time |
  |---:|---:|
  | 250  | ~0.56 ms |
  | 500  | ~2.1 ms  |
  | 1000 | ~8.5 ms  |
  | 2000 | ~43.5 ms |

  Each doubling of N costs roughly 4×: quadratic, as expected — the dedup
  fix made each of the Θ(N²) checks O(1) instead of O(current-size), a
  large constant-factor win (illustrated by the independent-parents
  table above), but it did not, and could not, change the Σᵢ shape this
  input pattern inherently requires.

- **Documented, explicitly, that `setParents` and `addParent` place a
  listed parent's own missing ancestors in DIFFERENT positions, which can
  flip attribute lookup precedence.** `setParents` appends ALL missing
  ancestors AFTER ALL listed parents; `addParent`, called once per parent,
  interleaves each call's own missing ancestors immediately after that
  call's parent — so `d.addParent(ctx, b); d.addParent(ctx, c);` and
  `d.setParents(ctx, [c, b])` (same listed parents, same order) can
  produce chains that disagree on which of two candidate ancestors'
  attributes wins. See `addParent`'s and `setParents`'s header doc
  comments for the worked example, and
  `test/SetParentsFlattenTests.cpp`'s
  `OrderingDiffersFromAddParentAndAffectsAttributePrecedence` for a case
  where the two constructions produce different `getAttribute` results
  for the exact same set of parents and ancestors.

- **Corrected the "`hasParent` doesn't see a mutable object's children's
  full ancestry" gap** — that gap was exactly the `newChild` bug fixed
  above; `hasParent` itself was already correct (it resolves a mutable
  receiver's current snapshot, and always did), it was just fed an
  incomplete chain by the old `newChild`. With that fixed, `hasParent`
  (like `isInstanceOf`) now answers the full, transitive ancestry
  question for every object, including instances of a mutable class. (At
  the time of this entry `getAttribute` still had a separate 500-step
  cap that was the one remaining gap; removed in a later round (see
  the entry near the top of this section).)

- **`ProtoObject::setParents` now flattens the chain it installs, so
  `ProtoObject::isInstanceOf` is a pure linear walk with no recursion, no
  cap and no allocation — for every object, with no exceptions.**

  This supersedes the entry below: `setParents` was, until now, the one
  construction path that did not flatten (it installed exactly the given
  list, without copying in each listed parent's own ancestors), which is
  why `isInstanceOf` originally needed a recursive fallback for chains it
  had touched. It no longer does.

  **`setParents`'s new chain**, in order: (1) the entries of the given
  list, in the given order, de-duplicated; (2) every ancestor of each of
  those listed parents — walking each parent's own chain in that parent's
  own order, in the same order the parents were listed — that is not
  already present. A list that already contains every ancestor of every
  listed parent (e.g. a full linearization) is unaffected by step 2 and
  installs exactly as given, in the exact same order — a no-op relative to
  the old verbatim behaviour.

  **Behaviour change**: `getAttribute` (and `hasParent`, and
  `isInstanceOf`) can now see a grand-parent's attribute through a
  `setParents`-built object that could not see it before — e.g.
  `x = obj.setParents(ctx, [p])` where `p` has its own ancestor `g` with
  attribute `a`: `x.getAttribute(ctx, a)` used to return `PROTO_NONE`
  (only `p`'s own attributes were visible) and now finds `g`'s value,
  because `g` is flattened into `x`'s own chain alongside `p`. This is
  intended: it is the same completeness `newChild`/`addParent` already
  guaranteed, now extended to `setParents`, and it is why
  `isInstanceOf`/`hasParent`/`getAttribute` now agree on what an object
  inherits, regardless of which construction path built its chain — WITH
  ONE EXCEPTION, corrected in a later round (see the entry near the top
  of this section): `getAttribute` used to still cap its walk at 500
  steps, so it could still disagree with the other two for a very deep
  chain.

  **Self-reference handling** (this originally threw
  `std::invalid_argument`; corrected to a silent skip in a later round —
  see the entry near the top of this section for why): a mutable object's handle is stable
  across mutation, so it is the only case where `setParents` could be
  asked to make an object its own ancestor — directly
  (`a.setParents(ctx, [a])`) or through another mutable object's chain
  (`a.setParents(ctx, [b])` then `b.setParents(ctx, [a])`, where `a`'s
  chain now contains `b`). An immutable `setParents` call can never
  create a real self-reference this way — it always builds a brand-new
  handle nothing could have referenced yet.

  Tests: `test/SetParentsFlattenTests.cpp` (10 cases: the no-op
  linearization property, a non-flat list being flattened, listed-parent
  order preservation with overlapping ancestors, de-duplication of a
  repeated listed parent, the `getAttribute` visibility change, agreement
  between `isInstanceOf`/`hasParent`/`getAttribute`, a mutable object
  after `setParents`, self-reference handling (a two-mutable-object case
  and a direct case), and an immutable receiver listing its own old
  handle — not a self-reference).

- **`ProtoObject::isInstanceOf` and `ProtoObject::hasParent` now walk the
  flattened parent chain directly instead of allocating or capping the
  search.**

  `isInstanceOf` used a depth-first walk with a fixed-size (64-slot)
  sibling stack and gave up after an arbitrary 50-step cap, returning
  `PROTO_FALSE` (a third, distinct value, never documented as part of the
  found/not-found contract) instead of the correct answer for any hierarchy
  deeper than 50 links. `hasParent` allocated a `ProtoList` via
  `getParents()` on every call just to test membership.

  `newChild`, `addParent` and (as of the entry above) `setParents` all
  guarantee that an object's own chain already contains every one of its
  ancestors as a direct entry, so `isInstanceOf` is now a single
  allocation-free linear scan of that chain, the same one `getAttribute`
  walks, with **no length limit and no recursion**. `hasParent` keeps its
  existing single-level contract (`target == this`, or a direct entry in
  the receiver's own chain) and is now just that scan without the
  `ProtoList` allocation — which, now that every chain is flat by
  construction, agrees with `isInstanceOf` on every ancestor, not only a
  direct one.

  Fixing this surfaced and corrected two bugs the old implementation had:
  `isInstanceOf` explored a receiver's own chain only through
  `getPrototype()`, which returns just the first entry, so a second or
  third parent added via `addParent` (e.g. the classic diamond,
  `chain=[C,B,A]`) was silently unreachable even though `hasParent`
  correctly reported it present; and `isInstanceOf` never resolved a
  mutable receiver's current snapshot (`getPrototype()` does not), so it
  answered false for every parent ever added to a mutable object. Both are
  an unavoidable consequence of scanning the receiver's own resolved chain
  directly instead of bootstrapping from `getPrototype()`.

  Tests: `test/InstanceOfHasParentTests.cpp` (15 cases, covering every
  chain-shaping construction path: `newChild`, `addParent` including the
  diamond case, `setParents`, `clone`, mutable objects after
  `addParent`/`setParents`, non-object receivers, and a 1,000-level
  `newChild` chain that used to hit the 50-step cap and now correctly
  returns `PROTO_TRUE`).
- **`ProtoObject::isByte` is now defined and exported.** It was declared in
  the public header but had no definition anywhere, so an embedder that
  called it failed to link. `nm -D --defined-only` on the shipped library
  listed 18 `ProtoObject` type predicates and `isByte` in neither the defined
  nor the undefined table; no commit in the repository ever added a body, and
  protoJS had already documented the workaround in
  `ProtoCoreNativeBindings.cpp` ("several others are declared in protoCore.h
  but not defined in the library").

  It answers **true for a SmallInteger whose value fits in one byte** — an
  EMBEDDED_VALUE of embedded type SMALLINT whose value is in the closed range
  `[-128, 255]`. protoCore has no distinct byte type (no `POINTER_TAG_BYTE`,
  no `EMBEDDED_TYPE_BYTE`; `fromByte(char)` is `fromInteger(char)` and
  `asByte` reads the low 8 bits of a SmallInteger), so the predicate answers
  "would this value survive the byte round trip", and that range is exactly
  the set that does: every `char` `fromByte` can encode plus the unsigned
  0..255 reading byte buffers use. `isByte(fromByte(c))` holds for every
  `char c`. It is false for integers outside the range, LargeIntegers,
  booleans, unicode chars, `PROTO_NONE`, strings, symbols, byte buffers
  (`isByteBuffer` is unrelated), doubles, methods and objects, and is safe on
  a null receiver.

  Tests: `test/AttributeEnumerationTests.cpp` (4 cases).
- **`ProtoObject::clone` now carries the own attributes and parents a MUTABLE
  receiver holds at the time of the call**, instead of the ones it was created
  with.

  **Cause.** A mutable object never writes back into its handle cell:
  `setAttribute` publishes a fresh state cell into the mutable shard table
  (built with `mutable_ref = 0`) and returns the SAME handle. `clone` read
  `oc->attributes` and `oc->parent` straight off that handle, skipping the
  `resolveMutableSnapshot` step that `getAttribute`, `getOwnAttributeDirect`,
  `getAttributes` and `isInstanceOf` all perform. The copy therefore carried
  the object's birth-time state — for a freshly created mutable object, an
  empty attribute table. protoJS's `protoCore.ImmutableObject({a:1})` came
  back as `{}`; `MutableObject`, `MakeImmutable` and `MakeMutable` share the
  same call and the same breakage, since all four use `clone` as a
  freeze / thaw operation.

  The documented contract — "new instances with the same attributes" — was the
  correct one, so the behaviour was fixed rather than the documentation.
  `clone` had neither header documentation nor a single test referencing it,
  which is how the gap survived; it now has both.

  Note: `newChild` carries the same unresolved-snapshot pattern for its parent
  link and is deliberately NOT changed here.

  Tests: `test/AttributeEnumerationTests.cpp` (4 cases).
- **`Integer::asLong` no longer returns 0 for values above the second 64-bit
  digit.**

  **Cause.** A `LargeInteger` cell holds
  `LargeIntegerImplementation::DIGIT_COUNT` (4) 64-bit digits, chained through
  `next`. `asLong` rejected only `next != nullptr` or `digits[1] != 0`, so a
  value whose only non-zero digit was `digits[2]` or `digits[3]` passed the
  check and was returned as `digits[0]`. 2^128, 2^192 and 2^200 all read back
  as 0, while 2^64 (`digits[1]`) and 2^256 (a second chunk) were rejected
  correctly, which is why the window between them looked arbitrary. protoCore's
  own bitwise operations, which call `asLong` on their operands, were affected
  as well. Reported from protoClojure, where such literals evaluated to 0.

  **Change.** `asLong` throws unless `next` is null and every digit above
  `digits[0]` is zero. Parsing, printing and arithmetic were already correct:
  a probe covering 2^(64k) for k = 1..8, the values on either side, both signs
  and round trips through `asIntegerString` in bases 10 and 16 had 11 failures,
  all of them `asLong`, and now has none.

  **Tests.** `test/LargeIntegerRangeTests.cpp`.
- **`ProtoString::createSymbol` of an existing symbol no longer allocates.**

  **Cause.** For a name longer than `INLINE_STRING_MAX_BYTES`, or with
  non-ASCII bytes, `createSymbol` built a `ProtoStringImplementation` with a
  null `ProtoContext` and only then called `SymbolTable::intern`, whose
  `normalizeForSymbol` built a second such copy. Both are perennial: their
  cells come from `posix_memalign`, belong to no young generation and no
  freelist, and no cycle ever reclaims them. When the spelling was already
  interned, both copies were dropped on the re-check inside the shard lock and
  leaked. Every protoClojure map operation on a string key longer than 6 bytes,
  and every global access with such a name, paid it.

  **Change.** Both entry points look the spelling up before building anything:
  - new `SymbolTable::lookupUTF8(ctx, bytes, len)` finds a symbol from raw
    UTF-8 bytes without allocating, hashing them exactly as
    `computeContentHash` does, so it lands in the same shard and matches the
    same bucket as a lookup keyed by a `ProtoString`;
  - `createSymbol` calls it after the inline-string path;
  - `intern` calls `lookupByContent` before `normalizeForSymbol`, which also
    covers the auto-interning of attribute names in `setAttribute`.

  Interning semantics are unchanged: symbols stay unique and perennial.

  **Measured.** 1,000,000 `createSymbol` calls for an existing 20-byte name:
  resident memory grew by 132 KB instead of 500,132 KB (about 500 bytes per
  call), and the loop took 644 ms instead of 2,615 ms. The returned pointer was
  the canonical symbol in every call, before and after.

  **Tests.** `test/SymbolInternTests.cpp`.
- **The per-thread caches are no longer GC roots.**

  **Problem.** `ProtoThreadExtension::processReferences` traced every
  `AttributeCacheEntry` (object, result, name) and every
  `MutableValueCacheEntry` (shard_root, current_value) in the concurrent
  mark. A cached old shard root kept a whole old version of its shard alive.
  After mutables-tree entries started being released, that kept released
  states alive: a probe that writes and drops 1,000,000 mutable objects kept
  256,581 cells live after settling, against 437 for an immutable control. The
  marker also read slots that their owning threads rewrite concurrently.

  **Change (maintainer's option Q).**
  - The caches are no longer traced.
  - Each thread clears both of its caches when it resumes after a
    stop-the-world, before it can look anything up again. It does so when it
    leaves the allocation poll's park, `ProtoContext::safepoint()`,
    `ProtoThread::synchToGC()` or a heap-headroom wait, and when it returns
    from an unmanaged region.
  - A per-thread copy of `gcCycleCount`
    (`ProtoThreadExtension::lastClearedEpoch`) limits the clear to once per
    cycle.
  - Parking itself does not change: when threads park, the stop-the-world
    quorum and what runs under stop-the-world are unchanged. Only what a
    thread does right after it resumes changes.
  - Entry layouts and lookup paths are unchanged.

  **Why it is sound.** Every entry a lookup sees was written after the last
  stop-the-world, so the cells it names were marked or young then, and none is
  freed or has its address reused before the next stop-the-world clears the
  entry. A thread inside a critical section delays the stop-the-world, so it
  cannot miss a clear.

  **Note for embedders.** A value read from shared mutable state and held in
  C++ across allocations was sometimes kept alive, incidentally, by the
  reading thread's own cache entry. That is no longer the case. The existing
  rule applies unchanged: root such values or keep them inside a critical
  section.

  **ABI change.** `ProtoThreadExtension` (internal) uses its last free 8 bytes
  for `lastClearedEpoch`, and stays within its 64-byte cell. Embedders must
  rebuild.

  **Tests.** New `test/ThreadCacheClearTests.cpp`:
  - both caches are empty once their owner resumes from a cycle;
  - new objects at reused addresses never get a stale cached attribute;
  - a thread returning from an unmanaged region across cycles has its caches
    cleared;
  - a thread whose heap-headroom wait spans a cycle has its caches cleared.

  `ConcurrentMarkSafety.ThreadCacheSlotFlipsDuringMark` now checks that the
  marker never reads the caches.

  **Measured.** A probe that writes and drops 1,000,000 mutable objects now
  settles at 437 live cells, equal to the immutable control, with no cache
  refresh of any kind; it settled at 256,581 before. Maximum RSS 107 MB.

  Hot paths are unchanged. `perf stat -r 5` instructions, the same binaries
  run against the library at `e0793341` and against this commit:

  | Benchmark | e0793341 | this commit | Change |
  |---|---:|---:|---:|
  | `microbenchmark_final` | 8,704,375,885 | 8,703,402,870 | −0.01% |
  | `mutable_access_benchmark` | 17,048,728,009 | 17,045,648,828 | −0.02% |
  | `cache_timing_benchmark` | 4,627,674,728 | 4,626,199,150 | −0.03% |
  | `hash_quality_benchmark` | 1,692,479,243 | 1,694,592,140 | +0.12% |
  | `object_access_benchmark` | 60,376,632,041 | 60,377,961,373 | +0.00% |
  | protoPython `attr_lookup` | 18,282,758,398 | 18,277,865,604 | −0.03% |
  | protoPython `richards_lite` | 240,453,130 | 240,306,415 | −0.06% |
  | protoClojure `fib` | 4,835,137,649 | 4,832,224,960 | −0.06% |
  | protoST `attr_lookup` | 692,787,317 | 689,030,577 | −0.54% |

  Instruction stddev is at most 0.09% on every row.

  **Cost of the clear.** One clear of both tables (57,344 bytes) takes about
  800 ns. In a probe with 16 threads and forced cycles under a heap limit, 16
  cycles produced 248 clears, about 0.2 ms of a 1,183 ms run.
- **Per-thread refill batches are sized to the heap limit.**

  **Cause.** A thread allocates from a private freelist that `getFreeCells`
  refills in batches of up to 65,536 cells when several threads run, or a whole
  8,192-cell chunk. Those cells count against the heap limit, but no cycle can
  reclaim what a thread holds. Under `PROTOCORE_HEAP_LIMIT_CELLS=500000`, eight
  worker threads' batches alone exceeded the limit, so protoST aborted with
  "out of memory" while the live set was 48,000–350,000 cells.

  **Change.** Only when a hard limit is configured, each refill is capped at
  `maxHeapSize / (8 × runningThreads)` cells, never below 512, so all threads'
  batches together use at most one eighth of the limit. A larger free chunk is
  split. An OS request keeps its usual size, and the surplus is published as
  free chunks. Without a limit, batch sizes and the path are unchanged.

  **Constants.** `kLimitBatchFraction = 8`, the suggested starting point.
  `kMinLimitedBatchCells = 512`, so a tiny limit or many threads do not turn
  every few allocations into a refill under `globalMutex`. The cap uses
  `runningThreads` at each refill. That count dips while a thread waits for
  headroom, but a waiting thread holds almost nothing, so the sum stays bounded.
  A free chunk is split only when it is larger than the cap. When the cap does
  not bind, as with a single thread under a generous limit, chunks are handed
  out whole as before.

  **Tests.** `test/HeapLimitBatchTests.cpp`:
  - Eight threads start together under a 500,000-cell limit. The sum of the
    cells held in their freelists stays within a quarter of the limit, and live
    data survives. Without the cap, the sum reached 466,392 cells, with 65,423
    in a single thread.
  - Without a limit, a refill still hands out a full chunk.

  **Measured.** `perf stat` user-space instructions, same binaries, uncapped
  against capped library:

  | Benchmark | No limit | `PROTOCORE_HEAP_LIMIT_CELLS=64000000` |
  |---|---|---|
  | Single-thread allocation probe (5,000,000 objects) | unchanged (−0.01%) | unchanged (±0.001%) |
  | `immutable_sharing_benchmark` | unchanged (−0.02%) | unchanged (±0.001%) |
  | `concurrent_append_benchmark` | ±8% run-to-run noise, no usable signal | same |

  **protoST at 500,000 cells.** The out-of-memory aborts with small live sets
  are gone. The remaining aborts report live sets of 406,000 to 583,000 cells.
- **A snapshot read from the mutables tree is never held across a
  park point** — preparation for the per-thread caches no longer being GC
  roots.

  **Why.** Three kinds of code resolve a mutable object's current state, then
  keep using it, or the shard root they read, across allocations that can
  park for a stop-the-world. Only C++ locals reference those cells. If
  another thread publishes a new state meanwhile, nothing else keeps the old
  one alive. Until now the thread's own mutable value cache entry happened to
  keep them alive, because the collector traced the caches.

  **Changes.**
  - `ProtoObject::getParents` and `ProtoObject::getAttributes` open their
    outermost critical section before resolving the snapshot and keep it until
    the result is built. Their heap checkpoint now runs before the resolve, not
    during the build.
  - No thread parks inside a critical section in any configuration:
    - `ProtoContext::allocCell`, `ProtoContext::safepoint()`,
      `ProtoThread::synchToGC()` and the headroom wait now skip parking inside
      a critical section even with `PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF`, as
      they already did with it ON;
    - in that configuration, the `setAttribute` family could previously park
      while path-copying a shard root it had read;
    - the stop-the-world quorum now waits for critical sections to end in
      every configuration.
  - This also removes a documented known issue of the OFF configuration: an
    exiting thread, parked inside `removeAt`'s critical section, could be
    counted twice by the quorum.
- **Waiting for heap headroom no longer hands the waiting context's young
  generation to the collector** — under a hard heap limit, a thread that
  reaches the ceiling waits in `ProtoSpace::waitForHeapHeadroom`, called from
  the heap checkpoint at the entry of an outermost critical section. After the
  wait, `reclaimWaitLocked` called `ProtoContext::safepoint()`. With
  `PROTOCORE_GC_REINCLUDE_SURVIVORS`, once the context had allocated more than
  `maxAllocatedCellsPerContext` cells (10,000 by default), that call submitted
  its young chain.

  The wait runs inside native code, where the caller may hold a half-built
  structure only in C++ locals and in that chain, so the next cycle freed
  cells still in use. For example, protoClojure's `vector` primitive builds a
  list and passes it to `newTupleFromList`: the list was freed while the tuple
  was being built, and protoClojure's `cli/large-program` test crashed with
  SIGSEGV in about half the runs at `PROTOCORE_HEAP_LIMIT_CELLS=2000000`. This
  contradicted the rule that a young generation is submitted only when its
  context is destroyed or at a `safepoint()` the embedder calls.

  The wait now parks through the thread's park-only entry
  (`ProtoThread::synchToGC`); a context without a thread parks the same way.
  No public API changes. The only other place protoCore calls `safepoint()`
  itself is `thread_main`, on a new thread's fresh context before its method
  runs; that context holds no cells, and the call is unchanged.

  Test: `test/HeapHeadroomWaitTests.cpp`. It fails before the change in 3 of 3
  runs: a 1,000-element list read back with size 0.
- **A mutable object's state is released after the object is collected** —
  every update of a mutable object (`newObject(true)`,
  `newChild(context, true)`, `clone(context, true)`) stores its state in
  `ProtoSpace::mutableRoot`, keyed by its `mutable_ref`, and no code ever
  removed an entry. The last state of every mutable object that was ever
  written, and everything it referenced, therefore stayed reachable after the
  object became garbage, and every cycle marked it again. The collector now
  releases the entry:
  - `ProtoObjectCell::finalize` of a collected handle only records its
    `mutable_ref`;
  - after sweep, the GC thread removes the recorded refs shard by shard with
    one compare-and-swap per shard, redone from the new root when a mutator
    published to the shard meanwhile;
  - the path copies are allocated through the collector's own context,
    `ProtoSpace::gcContext`, built with a new `ProtoContext::GCOwnedTag`
    constructor that never registers as `mainContext`.

  The entry disappears in the cycle that collects the handle, and the state is
  freed in the next cycle. Two limits remain, both documented:
  - With `PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF`, a handle that survives a cycle
    is never collected, so its entry stays. This is the expected behaviour of
    that configuration.
  - A thread's mutable value cache keeps a pre-release shard root alive until
    its slot is reused.

  Finalizers now have a written contract: they complete an action on a
  structure, and never allocate, publish or process
  (`docs/GarbageCollector.md` § "Finalizer contract"). Embedder guidance on
  when to use mutable objects is in
  `docs/Structural description/architecture/02_mutability_model.md`.

  Measured with a probe that writes and drops 1,000,000 mutable objects, each
  with one attribute holding a fresh object, in batches of 50,000 with one
  cycle per batch:

  | | Before | After |
  |---|---|---|
  | Entries left | 1,000,000 | 0 |
  | Live cells after settling | 5,009,397 | 256,581 (1,737 once the thread's 1,024 cache entries are replaced; immutable control: 437) |
  | Maximum RSS | 479 MB | 107 MB |
  | Wall time | 14.4 s | 5.2 s |
  | Mark, per settling cycle | 404–649 ms | 24–29 ms |
  | Sweep, per settling cycle | 367–640 ms | 31–36 ms |
  | Bulk unmark, per settling cycle | 92–114 ms | 3.4–3.6 ms |

  The release itself took 17.6 ms on average and 24.2 ms at most per cycle
  that released 50,000 entries. It is reported in the new `REL=` field of the
  `PROTOCORE_GC_PROFILE` line.

  **ABI change:** `ProtoSpace` gains the trailing members `gcContext` and
  `gcFinalizedMutableRefs`, and `ProtoContext` gains a constructor and a
  private flag. Embedders must rebuild.

  Tests: `test/MutableRootReclaimTests.cpp`.
- **Stop-the-world collects only roots** — Phase 2 of the collector walked
  every context's young chain and called `processReferences` on each young
  cell while all threads were stopped, so the pause grew with the number of
  young cells. With `PROTOCORE_GC_REINCLUDE_SURVIVORS` it also scanned every
  survivor-pen cell on non-fold cycles and relinked a folded pen one segment
  at a time under the pause. Stop-the-world now records one handle per
  context, the head of its young chain, and captures the survivor pen in
  O(1); the chains, the pen cells and the pen fold are handled by the
  concurrent mark. In a probe with one thread holding 20,000,000 young
  cells, P1 + P2 per cycle fell from 299–373 ms to 10–70 µs (20,000 young
  cells: from 244–508 µs to 13–98 µs). With `PROTOCORE_GC_INSTRUMENT`, P2
  now ends when the world resumes rather than when mark starts.
- **The collector no longer dereferences a null work-list entry** — the
  concurrent mark crashed with a segmentation fault at address 0x8 (reading
  `Cell::next_and_flags` of a null `Cell*`, `gcThreadLoop+0xdf8`), seen in
  0.2–0.3 % of protoPython runs in a stress configuration with very frequent
  collection cycles.
  `ProtoThreadExtension::processReferences` read every per-thread cache slot
  twice, once for `ProtoObject::isCellPointer` and once for `asCellPointer`,
  while the owning thread kept rewriting the slot; a slot that changed to
  `nullptr` or an embedded value between the two reads was reported as a null
  child and pushed on the work list. Every `processReferences` implementation
  now loads each reference field once (`if (const Cell* c =
  ProtoObject::asCellPointer(field)) method(ctx, self, c);`), which also stops
  a tagged null (a non-embedded tag with no pointer bits) from being reported.
  The mark loop skips null entries at its single pop site, which also covers
  roots holding a tagged null. In builds with `PROTOCORE_GC_INSTRUMENT` or
  without `NDEBUG`, a `processReferences` that reports `nullptr` aborts with a
  message naming the reporting cell's type.
- **A double's hash agrees with equality** — `DoubleImplementation::getHash`
  hashed the bit pattern, so NaNs of different sign or payload (x86
  `0.0/0.0` is a negative NaN, `std::nan("")` a positive one) were different
  `ProtoSet`/`ProtoMultiset` elements, and whether `-0.0` and `0.0` collided
  depended on the standard library. All NaNs now hash as the canonical quiet
  NaN and `-0.0` hashes as `0.0`; other doubles keep their hash. Hashes still
  differ across numeric kinds (`1` and `1.0`), as documented for `ProtoSet`:
  a language whose equality crosses kinds supplies its own hash.
- **`ProtoList::has` with integers beyond `long long`** — both list forms
  compared integer elements with `asLong`, which throws
  `std::overflow_error` for a `LargeInteger` outside that range, so `has`
  threw on a list holding such an element (or when asked for one). Integers
  are now compared by value with `Integer::compare`, as `ProtoTuple::has`
  already did.
- **The GC cycle counter advances in every build configuration** — the only
  increment of `gcCycleCount` sat inside the `PROTOCORE_GC_REINCLUDE_SURVIVORS`
  block, so with `-DPROTOCORE_GC_REINCLUDE_SURVIVORS=OFF` `getGCCycleCount()`
  stayed at zero and heap-limit reclamation waits, which wait for the counter
  to advance, never saw a cycle complete. The counter is now incremented for
  every cycle; the survivor re-chain still uses the same cycle number to decide
  fold cycles.
- **String hashes depend on content, not rope shape** — `getHash` on a heap
  string returned a cached hash that mixed its children's hashes, so equal
  content split differently by concatenation hashed differently (a 47-byte
  literal and the same text built as 37 + 10 bytes). Every structure keyed by
  `getHash` missed equal strings, including sparse lists and tuple hashes.
  Heap strings now hash with the structure-independent FNV-1a content hash
  that string interning already uses, and inline strings use the same FNV-1a
  over their bytes, so a string hashes the same whether it is inline or
  heap-backed.
- **`LargeInteger` hashing covers every digit** — the hash used only the
  lowest digit, so every multiple of 2^64 collided and hash-keyed structures
  kept a single entry for 2^64, 2^65 and 2^70.
- **`ProtoObject::asDouble` on large integers** — no longer throws for a
  `LargeInteger` beyond the range of `long long`; the value is converted
  through its decimal digits, and out-of-range values become ±infinity.
- **Exact integer/double comparison** — `ProtoObject::compare` converted the
  integer to `double`, which threw beyond `long long` and rounded above 2^53
  (`2**70 + 1` compared equal to `2.0**70`). The integer is now compared with
  `floor(d)` as integers. NaN compares as before; ±infinity is handled
  explicitly.
- **`objectPrototype` is mutable** — `ProtoSpace::objectPrototype` was created
  immutable, so the first `setAttribute` on it returned a new object and left
  every previously stored reference stale (in protoJS,
  `Object.prototype.foo = 1` was silently lost). `getPrototype` on
  `objectPrototype` itself now returns `nullptr` instead of looping back to
  itself, and `ProtoObject::clone(ctx, true)` now returns a mutable clone (the
  flag was ignored). Across ten protoJS test262 families, passing tests went
  from 8397 to 8451 of 9823.

### Performance
- **Performance gate and sanitizer run (2026-09-23)** — measured at merge
  time on the release host with `perf stat -e cycles,instructions -r 3`,
  baseline `e43fa2e4` versus this release, with the SAME benchmark sources on
  both sides (the branch's rewritten, self-verifying `sparse_list_benchmark`
  was compiled against the baseline library too, so the two columns run the
  same program). The host was loaded throughout (1-minute load average 6.5 to
  7.9 on 12 cores), so the three interleaved rounds below are reported in
  full and the conclusion rests on retired instructions, which are
  load-independent; cycles are given for completeness and their spread across
  rounds is larger than the difference between the two columns.

  | Benchmark | Round | Instructions, baseline | Instructions, 2.0.0 | Delta |
  |---|---|---|---|---|
  | `sparse_list_benchmark` | 1 | 561,955,175 | 558,644,067 | −0.59% |
  | `sparse_list_benchmark` | 2 | 559,208,979 | 559,064,235 | −0.03% |
  | `sparse_list_benchmark` | 3 | 562,104,844 | 558,678,437 | −0.61% |
  | `object_access_benchmark` | 1 | 60,374,194,360 | 60,332,010,971 | −0.07% |
  | `object_access_benchmark` | 2 | 60,370,335,560 | 60,333,693,343 | −0.06% |
  | `object_access_benchmark` | 3 | 60,373,632,245 | 60,322,191,846 | −0.09% |

  Cycles, same runs: `sparse_list_benchmark` 535.8M / 537.2M / 545.1M
  (baseline) against 530.6M / 531.6M / 545.8M; `object_access_benchmark`
  24.99G / 24.78G / 25.25G against 25.97G / 25.10G / 25.09G. The one outlier
  (round 1, +3.9% cycles) carried a ±3.29% run-to-run spread of its own and
  did not reproduce in rounds 2 and 3, whose instruction counts are flat.
  **Conclusion: no measurable regression on either benchmark.** Both
  benchmarks self-verify (`VERIFIED` / `Checksum verified.`), so a crash
  could not be counted as a fast run.

  AddressSanitizer (`-fsanitize=address`, RelWithDebInfo): the full 412-case
  suite ran with **zero AddressSanitizer reports**. Three cases fail under
  ASan and all three fail identically at the `e43fa2e4` baseline, so they are
  pre-existing and not caused by this release:
  `ConcurrentMarkSafety.ThreadCacheSlotFlipsDuringMark` (asserts that at
  least 100 GC cycles run inside a fixed 4-second budget — throughput
  sensitive, it also fails in a plain Debug build at the baseline, 31 cycles
  there and here) and the two `SymbolIntern` cases that cap resident-set
  growth at 4 MiB (ASan's shadow memory and redzones exceed that cap by
  construction).
- **Tuple interning uses a sharded hash table** — the interner was a binary
  search tree under `ProtoSpace::globalMutex` that never rebalanced and, keyed
  by allocation-ordered pointers, degenerated into a linked list walked twice
  per tuple creation. `TupleInterner` uses 64 shards, each with its own hash
  index and a mutex that is never held across an allocation; lookup runs
  before allocation. Interned tuples remain perennial. Interning 100,000
  distinct tuples timed out after 120 s before and now takes 0.03 s, as does
  the 4-thread concurrent test (previously 82 s).
- **`getOwnAttributeDirect` consults the attribute cache** — it resolved the
  mutable snapshot and then walked the attribute tree on every call; it now
  checks the per-thread `(snapshot, name)` attribute cache first, like
  `getAttribute`. No behavioural change.
- **Better attribute-cache slot distribution** — cell pointers are 64-byte
  aligned, so their low 6 bits are always zero; the cache index now shifts
  them out. `object_access_benchmark` used 6.6% fewer cycles and
  `hash_quality_benchmark` 16% fewer.
- **Attribute-cache entries padded to 32 bytes** — two entries now fit in one
  64-byte cache line and the table is allocated 64-byte aligned, at a cost of
  8 KB per thread. `object_access_benchmark` used 3.6% fewer cycles with 27%
  fewer L1 data-cache misses.
- **One codepoint pass per byte when building a string** — `buildAVL` counted
  the codepoints of its whole byte range on entry, then discarded the count
  whenever the range was larger than a 32-byte leaf and it recursed, so the
  scan ran once per recursion level: 15 redundant full passes over a 1 MiB
  buffer. The count is now taken in the leaf branch only, the one place that
  uses it; `StringInternalNode`'s constructor already derives `total_chars`
  and `left_chars` from its children in O(1). Every byte is scanned exactly
  once and the rope is unchanged — same leaves, same internal nodes, same
  depth, same per-node counts, same content hash. This is the path taken by
  every bulk constructor (`ProtoString::fromUTF8Buffer`,
  `ProtoStringImplementation::fromUTF8Bytes`, `ProtoString::create`,
  `ProtoString::createSymbol`), so it speeds up every file read and every
  embedder that builds a string from a buffer. Measured with `fromUTF8Bytes`
  on ASCII, cells identical at every size: 9.37 to 6.82 ns/char at 467 B,
  11.63 to 5.88 at 4 KiB, 17.25 to 6.14 at 64 KiB and 16.32 to 6.38 at 1 MiB
  (2.6x; 17.1 ms to 6.7 ms for the whole build).
- **String construction no longer builds a list of code point objects** —
  `ProtoContext::fromUTF8String`, and therefore `ProtoString::fromUTF8`,
  `fromUTF8String`, `fromStdString` and `fromCodepointTuple`, built an
  N-element `ProtoList` of code point objects one `appendLast` at a time,
  re-encoded that list into a `std::string` and then called the bottom-up rope
  builder anyway. Every append copied a root-to-leaf path, so construction
  cost O(N log N) cells of which all but the final rope were dead before the
  constructor returned: at 1 MiB, 23.1 million cells to produce a 65,536-cell
  rope, 99.7% garbage. It now decodes the bytes once and builds the rope
  directly, allocating exactly the cells the rope needs — the theoretical
  minimum of `2 * ceil(B / 32)`, about 4 bytes of heap per ASCII character,
  with no garbage at any size. Measured on ASCII:

  | length | before | after | speedup | cells before | cells after |
  |---|---|---|---|---|---|
  | 7 B | 194.4 ns/char | 11.8 ns/char | 16x | 32 | 2 |
  | 467 B | 554.5 ns/char | 7.28 ns/char | 76x | 5,108 | 32 |
  | 4 KiB | 720.4 ns/char | 6.80 ns/char | 106x | 57,576 | 256 |
  | 64 KiB | 931.7 ns/char | 6.52 ns/char | 143x | 1,183,712 | 4,096 |
  | 1 MiB | 1138.3 ns/char | 6.55 ns/char | 174x | 23,134,168 | 65,536 |

  The resulting string is unchanged in every observable way — same bytes, same
  size, same content hash, same rope (leaves, internal nodes, depth), same
  inline-versus-heap representation, same symbol behaviour — including for
  malformed UTF-8, which is still decoded and re-encoded so that a truncated
  sequence degrades to its lead byte and an overlong sequence collapses to its
  shortest form.

  The construction also no longer holds a GC critical section across the
  per-character loop. That section suppressed this thread's stop-the-world
  parking for the entire build (1.38 s for 1 MiB) while protecting nothing:
  cells allocated during the build sit on the context's young chain, which the
  collector records as a root and which can only become a sweep candidate once
  `ProtoContext::safepoint()` or context destruction submits it — neither of
  which the builder calls. The heap-ceiling backpressure the section's
  constructor performed is kept, as an explicit `heapLimitCheckpoint()` before
  the first allocation. Repeated builds of a 467-character value under a hard
  ceiling now run collections and stay inside it.

  Elsewhere the two string changes are neutral or better:
  `immutable_sharing_benchmark`, `list_benchmark` and
  `object_access_benchmark` move by +0.8%, +0.2% and -0.6% of cycles with
  instruction counts flat. One microbenchmark is slower:
  `string_concat_benchmark` (10,000 rope joins through `appendLast`, a path
  neither change touches) takes 2.8% more wall clock and 3.8% more cycles
  while executing 0.3% more instructions — a code-layout effect of the new
  functions in `core/ProtoString.cpp`, not extra work.

### Tests
- `test/MapParentChainTests.cpp` (nine cases) — the one place where this
  release's two halves meet. A `ProtoMap` handle is a NON-OBJECT cell
  pointer, so every rule the parent-chain rewrite states for a non-object
  receiver or a non-object chain entry has to hold for it through
  `ProtoSpace::mapPrototype`. The cases pin: `getPrototype` answers
  `mapPrototype` for tag 27; `isInstanceOf` on a map answers through that
  prototype and walks the prototype's own flattened chain;
  `getAttribute`/`hasAttribute`/`getAttributes` on a map receiver reach
  `mapPrototype`'s attributes and a missing key still terminates; `newChild`
  on a map childs its prototype; a map stored as a parent is kept by
  `addParent` and by `setParents`' flattening, contributes no ancestors of
  its own, preserves the listed order around it, and is found by
  `hasParent`/`isInstanceOf`; a mutable receiver sees a map parent added
  after creation; and a map reachable ONLY through a parent-link chain (the
  child pinned in a root set, single-root pinning) survives forced collection
  cycles with its 64 entries intact. Neither half needed a code change to
  satisfy them — the file exists so a later change to either half cannot
  quietly drop the map case.
- `StringBuildTests` (eleven cases) pins what string construction *produces*,
  so that changes to how it is built cannot change what is built. A 42-entry
  golden corpus — the well-formed ladder from empty to 64 KiB, 2/3/4-byte
  sequences, combining marks, and 18 malformed-UTF-8 cases — was captured from
  the library before the change and is checked for content bytes, codepoint
  size, content hash, inline-versus-rope representation and rope shape (leaf
  count, internal count, depth). The same corpus is compared, node for node,
  against a reference implementation of the old code-point-list construction
  kept in the test file. Every leaf's `char_count` is recounted from its own
  payload and every internal node's
  `total_chars` / `left_chars` / `total_bytes` is checked against its
  children; multi-byte sequences are built at every length around the 32-byte
  leaf boundary. Further cases bound the cells one build may allocate to the
  size of the rope it produces (a bound the list construction misses by two
  orders of magnitude); run a thousand 467-character builds under a hard heap
  ceiling and check that collection cycles run and that both the heap and the
  resident set stay bounded; and build 1 MiB through the public and the bulk
  entry points. Plus the inline boundary, symbol interning and identity, and
  `fromStdString` agreeing with `fromUTF8` over the whole corpus.
- `GCRootScope` (five cases, cycles forced with a small heap limit): a probe
  cell in a live young chain and one in the survivor pen are traversed by the
  collector but never while `stwFlag` is raised (each failed against the
  library before the corresponding fix); an object referenced only by a
  young cell, and one referenced only through the mutables tree, survive
  cycles; four threads allocate and check young cells over old candidates
  while cycles run.
- `ConcurrentMarkSafety.ThreadCacheSlotFlipsDuringMark` flips the main
  thread's attribute-cache and mutable-value-cache slots between a cell and a
  non-cell from a helper thread while a hard heap limit just above the
  startup heap forces repeated cycles; it crashed before the null work-list
  fix.
  `GCMark.NullReferenceIsSkipped` pins a tagged null in a root set (it crashed
  before the fix), and
  `GCMarkDeathTest.NullReferenceFromProcessReferencesIsReported` checks that
  instrumented and debug builds name a cell type whose `processReferences`
  reports `nullptr`.
- `NumericCompareTest` (four cases): every NaN is unordered in both operand
  orders against NaNs, ±0.0, ±inf, SmallIntegers and ±2^70; for ordered
  numbers from -inf to +inf (including -2^70, -0.0/0/0.0, 2^53+1 and 2^70)
  the sign of `partialCompare` matches `compare` and the expected order;
  strings, objects and mixed pairs; and NaN elements do not alias numbers in
  `ProtoSet`, `ProtoMultiset`, `ProtoList` and `ProtoTuple`.
- `NumericTest.DoubleHashAgreesWithEquality` checks that quiet, negative and
  payload NaNs hash alike, that `-0.0` and `0.0` hash alike, and that a set
  treats them as one element (the NaN cases failed before the fix).
- `ListTest.HasComparesLargeIntegersByValue` checks `has` on inline and AVL
  lists holding 2^70 against an equal distinct object, neighbours and small
  integers (it threw `std::overflow_error` before the fix).
- New suites and cases: `ConcurrentMarkSafety` (mutation during mark, no lost
  mutable references), `UnmanagedRegionTest` (six cases), three `TupleTest`
  interning cases, `StringTest.EqualContentHashesEqualWhateverTheRepresentation`,
  `SetTest.ExplicitHashKeysElementsByTheCallersHash` and three `NumericTest`
  cases for large-integer hashing, conversion and comparison.
- `SwarmTest.OneMillionConcats` and `SwarmTest.LargeRopeIndexAccess` are
  enabled again (the rope GC failures they were disabled for no longer
  reproduce), and `SwarmTest.LargeRopeIndexAccessUnderHeapPressure` builds a
  large rope under a tight heap limit so reclamation runs during
  construction.

## [1.2.0] - 2026-05-22
### Added
- **`ProtoObject::setAttributeIfEqual` — public attribute compare-and-swap** —
  `setAttributeIfEqual(ctx, name, expected, newValue)` writes `newValue` only
  if the receiver's current OWN value for `name` is still pointer-identical to
  `expected`, returning whether the swap happened. It exposes the shard-root
  CAS loop that `setAttribute` already runs internally, so an embedder can
  build a lock-free read-modify-write (e.g. appending to a list held under an
  attribute) with a CAS-retry loop instead of an external mutex. `expected ==
  nullptr` means "the attribute is currently absent". Requires a mutable
  receiver; an immutable receiver is a no-op returning `false`. This is the
  protoCore primitive that lets protoST drop its per-actor mailbox mutex.
- **Configurable heap allocation limit with reliable OOM detection** — a new
  `ProtoSpace::setHeapLimits(softCells, hardCells)` lets an embedder cap the
  `Cell` heap instead of growing it unbounded until the OS is exhausted. Both
  limits are in `Cell`s; `0` (the default) disables them and the allocator is
  bit-for-bit the previous unbounded path — the entire feature is gated on
  `maxHeapSize > 0`.
  - `getFreeCells` clamps every OS request to the remaining headroom, so
    `heapSize` never crosses the hard ceiling for ordinary allocations.
  - A thread that must wait for the GC leaves the running set first
    (`ProtoSpace::waitForHeapHeadroom` → `reclaimWaitLocked`), so it never
    stalls the Stop-The-World quorum.
  - The blocking check runs at outermost critical-section entry
    (`ProtoContext::heapLimitCheckpoint`, called from the `CriticalSection`
    constructor): a thread mid tree-build holds un-anchored cells and must stay
    in the running set, so it cannot wait there. An allocation that drains the
    cell pool *inside* a critical section may overshoot by at most one OS batch.
  - OOM is detected from per-cycle *reclamation*: the GC publishes
    `reclaimedLastCycle`; two consecutive completed cycles that each reclaim
    zero cells while the heap is at its ceiling are genuine OOM. A mark-phase
    live count would miss a live context's un-submitted young generation, which
    fills the heap without entering `markedList`. On confirmed OOM,
    `outOfMemoryCallback` is invoked once, then protoCore performs a controlled
    `std::abort()` with a diagnostic.
  - `getFreeCells(const ProtoThread*)` → `getFreeCells(ProtoContext*)`; new
    `ProtoSpace` members `softHeapLimit`, `reclaimedLastCycle`,
    `liveCellsLastCycle`, `memoryReclaimedCV`; new `ProtoContext` method
    `heapLimitCheckpoint`.
  - See `DESIGN.md` § "The Heap Allocation Limit and Out-of-Memory Detection"
    and `docs/archive/design-specs/2026-05-22-allocation-limit-oom-design.md`.

### Changed
- **Interned strings are always perennial** — `SymbolTable::intern` now builds
  every symbol with a null `ProtoContext` unconditionally; the `is_strong`
  parameter and the never-called `removeWeak()` weak-eviction path are removed.
  Previously a "weak" symbol could be allocated against a `ProtoContext` and
  collected by the GC — but every caller already interned strong, so the weak
  path was dead code, and it was unsound to keep: a perennial symbol whose
  bucket got evicted would lose its canonical pointer and break pointer-identity
  symbol comparison. Now, when a symbol is created — or a non-interned string is
  converted to one — the interned string is allocated outside the GC and lives
  for the lifetime of the process. No public API change
  (`ProtoString::createSymbol` is unchanged). See `core/SymbolTable.cpp` and
  DESIGN.md § "Mechanism A — Perpetual allocation via `ProtoContext* = nullptr`".

### Fixed
- **GC stale-mark bug** — Mark phase set the per-cell mark bit on every reachable
  cell, but Sweep only cleared that bit on cells inside the captured
  `segmentsToProcess` snapshot. Cells reachable from a root that lived outside
  that snapshot (young cells whose owning context never submitted, perpetual
  prototypes, tuple/string interner entries) carried `mark=1` over from the
  previous cycle. The next cycle's mark drain skipped them via the
  `if (!isMarked())` guard and never traced their children, so any candidate
  reachable exclusively through that path was freed by Sweep while still live.
  Reproduced 100% with `PROTOCORE_GC_REINCLUDE_SURVIVORS` enabled and a
  16k-node mutable-object workload (protoJS `tree_traversal` benchmark crashed 0/5).
- **Fix** — Added a pre-mark unmark pass that walks the live graph from all
  roots and clears the mark bit on every reachable cell before Phase 4 begins.
  Cost is `O(reachable cells)`, comparable to Mark itself, in exchange for a
  clean tricolor invariant at the start of every cycle. This pass was later
  replaced by the bulk unmark of the concurrent mark (see the concurrent mark
  entry above); its `docs/GarbageCollector.md` section no longer exists.

### Tests
- 196/196 protoCore tests pass — including the `AllocationLimit*` suite
  (hard-limit reclamation, soft limit, `setHeapLimits` validation and an
  unrecoverable-OOM death test) and the `AttributeCas*` suite (compare-and-swap
  match / mismatch / absent / immutable, plus an 8-thread no-lost-update
  concurrency proof).

## [1.1.0] - 2026-04-02
### Added
- **Performance Benchmarking Suite**: Integrated micro-benchmarks for List, SparseList, Object Access, and String Concatenation into the CMake build system.
- **JIT Impact Analysis**: Comprehensive performance grounding for the "Mechanism over Policy" strategy, validating structural sharing efficiency and identifying attribute lookup bottlenecks.
- **String Handling Refactor**: Introduced **Inline Strings** (up to 6 UTF-8 bytes) stored directly in `ProtoObject*` tagged pointers.
- Optimized hybrid data model for `ProtoString` (Inline + Rope).
- Enhanced `RopeCharacterIterator` and `ProtoStringIteratorImplementation` for performance.
- Direct bitwise comparison and hashing for inline strings.

### Fixed
- **API contract: PROTO_NONE for missing keys** — Align `getAttribute` and `ProtoSparseList::getAt` with the documented API: return `PROTO_NONE` instead of `nullptr` when an attribute or key is not found.
- **ProtoObject::getAttribute** — Returns `PROTO_NONE` instead of `nullptr` when the attribute does not exist (ObjectTest.GetMissingAttribute).
- **ProtoObject::hasAttribute** — Correctly treats `PROTO_NONE` as "not found" when checking attribute existence.
- **ProtoSparseList::getAt** — Returns `PROTO_NONE` instead of `nullptr` when the key is not in the map (ContextTest.LocalVariableAllocation).
- **ProtoMultiset** — `add`, `count`, and `remove` now treat `PROTO_NONE` as a missing entry, fixing MultisetTest.AddAndCount, MultisetTest.Remove, and MultisetTest.RemoveNonExistent.

### Tests
- All 136 tests pass (100% pass rate) following the performance infrastructure integration.

## [1.0.0] - 2024-01-22
- Initial release of protoCore shared library.

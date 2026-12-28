# Garbage Collector Implementation in protoCore

This document describes the design and implementation of the Garbage Collector (GC) in the `protoCore` project.

## Overview

The `protoCore` GC is a **concurrent Mark & Sweep collector** with a short cooperative **Stop-The-World (STW)** phase that captures the roots and a per-cycle **snapshot of the mutable-shard table**.  After the STW window closes, **mark, sweep, and bulk-unmark all run concurrent with user threads** — workers continue allocating, mutating, and progressing without any per-mutation write barrier.

The architectural reason this works without barriers is documented in
[`STW_ELIMINATION_RESEARCH.md`](./STW_ELIMINATION_RESEARCH.md) § 13 and in §
"Concurrent Mark Without Barriers" below: protoCore concentrates all
mutability in the `kMutableShards` = 16,384 shards of one table.  A 128 KB copy of those
shard roots is a complete snapshot of every mutable in the system, and the
marker reads only that snapshot.  Workers may CAS-swap shards freely;
the marker never reads the live table during mark.

Stop-the-world collects roots only: each thread's stack roots (automatic
locals, closure locals, return value, and one handle per context for its
young generation), the space's root sets (embedder sets and protoCore's own
walk pins), the shard snapshot of the mutables tree
(not a root: since 3.1.0 a state is marked only through its handle) and the
roots of the global structures.  Everything reachable
from those roots is immutable, so the depth traversal, the references of
young cells included, runs in the concurrent mark.  The pause therefore
depends on the number of threads and their stack depth, not on the size of
the heap, the live set or the number of young cells.  This is why protoCore
is soft real time.

## Key Components

### 1. ProtoSpace
The `ProtoSpace` manages the global heap, the free list, the GC thread, the
mutable-shard table, and the per-cycle mutable-shard snapshot.  It
coordinates the Stop-The-World synchronization and the mark-and-sweep cycle.

### 2. ProtoContext
Each `ProtoContext` (representing a call stack frame) tracks objects allocated within its execution scope.  It maintains a linked list of "young" cells (`lastAllocatedCell`).  Young cells are pinned from collection until the owning context is destroyed (or until the context's allocator threshold submits the young chain), at which point they migrate to a `DirtySegment`.

### 3. DirtySegment
When a context is destroyed upon function return, its "young generation"
chain (`lastAllocatedCell`) is submitted to `ProtoSpace` as a
`DirtySegment`.  This ensures that objects remain safe and local to the
context while the method is executing, and only become candidates for
collection once the context is gone.  `space->dirtySegments` is a lock-free
LIFO stack.  Workers push segments; the GC drains the stack atomically at
the start of each cycle.

`~ProtoContext` runs three steps in a fixed order.  (1) It anchors the return
value in `previous` with a `ReturnReference` cell while the context is still
registered (the thread's current context, or `space->mainContext`): that
allocation can block for a collection, and the collection must still reach
the return value and the dying context's young chain.  (2) It pops the
context.  (3) It submits the young chain, now that the return value is
anchored in `previous`'s.  Before 2.9.2 the pop came first, and a collection
inside step 1 could free a return value that was already a candidate.

### 4. The mutable-shard table — protoCore's *concentrated mutability*
Every mutable in protoCore is identified by an integer `mutable_ref`.
Mutation is implemented by a CAS on `space->mutableRoot[mutable_ref %
MUTABLE_ROOT_SHARDS].root`, swapping the AVL `SparseList` that maps each
`mutable_ref` in that shard to its current immutable value.  See
`core/object/ObjectAttributes.cpp` `setAttribute` / `setAttributeIfEqual` (~11 sites)
for the runtime CAS discipline.

This design is **the** architectural pivot that allows concurrent mark
without write barriers.  See § "Concurrent Mark Without Barriers" below.

**The table's states are not roots** (since 3.1.0,
[GLOBAL_MUTABLE_TABLE.md](GLOBAL_MUTABLE_TABLE.md), "States are not roots").
A state is live only while the mark reaches its handle: the mark follows an
edge from each handle it reaches to the handle's state in the pause snapshot
(Phase 4).  An unreachable chain or cycle of mutable objects is therefore freed
in one cycle.  Until 3.1.0 the table was a root unconditionally and an entry was
released only once its handle had been finalized, so a chain was freed one link
per cycle and **a cycle among mutable objects was never collected**
([MemoryModel.md](MemoryModel.md) § 7 records that property and
`ProtoSpace::findMutableCycles`, the detector written for it).

### 5. The per-cycle mutable-shard snapshot — `gcMutableSnapshot[]`
A plain-pointer array of `MUTABLE_ROOT_SHARDS` entries on `ProtoSpace`.
Captured atomically at STW Phase 2; consumed by the concurrent mark phase;
cleared at end of cycle.  Outside a cycle, every entry is `nullptr`.

Plain pointers (not atomics) because it is written and read **only by the
GC thread**: writes happen under STW (workers parked), reads happen during
mark (the only GC-thread-driven phase that traverses the heap).  No other
thread observes the snapshot.

### 6. The collector's allocation context — `gcContext`
`ProtoSpace::gcContext` is a `ProtoContext` built with
`ProtoContext::GCOwnedTag`.  It has no thread and no previous context, and
it allocates from its own freelist under its own spinlock, so the GC thread
never touches a mutator thread's freelist or critical-section counter.
Unlike every other context it does not register itself as
`ProtoSpace::mainContext` and belongs to no thread's context chain, so the
stop-the-world root scan never visits it.

Only the GC thread allocates through it, and only after sweep, when it
releases mutables-tree entries (Phase 5b).  No stop-the-world can start
while it holds a half-built structure, because the GC thread is the only
thread that starts one.  When the release ends the collector submits the
context's young generation, so every cell allocated through it is a
candidate of the next cycle.

### 7. Finalizer contract
`Cell::finalize` runs on the GC thread during sweep, concurrently with the
mutators.  A finalizer only **completes an action on an internal or
external structure**: free an external buffer, run an external pointer's
callback, record a number in collector bookkeeping.  It **never allocates
cells, never publishes to a shared structure with compare-and-swap, never
loops over protoCore data and never dereferences other `ProtoObject*`**.
The `ProtoExternalPointer` callbacks passed to
`ProtoContext::fromExternalPointer` are finalizers and follow the same
contract.  Work that needs allocation runs in a collector phase with its own
context instead (see Phase 5b).

A finalizer must also not **block**: it runs on the collector's threads inside
the sweep, so a wait there stalls collection for the whole space.

**Which thread** (since 2.14.0, with the sweep's helper threads).  Built-in
finalizers (external buffers, byte buffers, a mutable object's handle) may
run on any of the collector's threads -- the collector thread and its sweep
helpers -- concurrently with each other; they are thread-safe (`alignedFree`,
`delete[]`, and a mutable handle's ref goes to its sweeper's own vector,
merged by the collector thread before Phase 5b).  A future built-in
finalizer must be thread-safe too.  **Embedder finalizers**
(`ProtoExternalPointer` callbacks) still run on the space's collector
thread, one at a time: a helper that meets one leaves it, and the collector
runs it after the sweep, before the cell is reused.  Finalizers never run
on a mutator thread.  The finalizer is
the most protoCore can offer for memory it does not manage, and
[MemoryModel.md](MemoryModel.md) § 5 states that boundary — what an external
buffer or wrapped pointer costs, why protoCore cannot account it, and what the
embedder does instead.

**What this rules out, by worked example.**  Releasing an exiting
`ProtoThread` needs to give back an allocation batch, destroy a
`ProtoContext` and join a `std::thread`.  Every one of those is forbidden
here: returning the batch takes `ProtoSpace::globalMutex` (blocks), destroying
the context submits a young generation (publishes to a shared structure), and
joining blocks outright.  A finalizer is also not proof that the OS thread has
stopped, since sweep runs with the world going.  So a resource whose release
blocks, publishes, or depends on another thread having finished does **not**
belong in `finalize`: it belongs at the point where the owner itself gives it
up — for a thread, its own exit path and its `join` (see Known issues).  The
one escape hatch for release work that must publish is the Phase 5b pattern:
the finalizer records a number, and a post-sweep phase with the collector's
own context does the work (`gcFinalizedMutableRefs`).

## The GC Cycle

The GC runs in a dedicated background thread (`gcThreadLoop` in
`core/space/SpaceCollector.cpp`) and follows these phases:

### Phase 1 — Stop The World
- Sets the `stwFlag` to `true`.
- Waits for all application threads to reach a "parked" state (allocation
  safepoints, explicit `synchToGC` calls, or threads inside
  `UnmanagedScope`).
- Application threads check this flag in their allocation path and park
  on `stopTheWorldCV`.

**A thread that blocks reaches none of those three, and the consequence is a
deadlock rather than a delay.** `runningThreads` starts at 1 — the main thread is
counted from `ProtoSpace` construction — and every managed thread adds one. The
quorum is `parkedThreads >= runningThreads`, so a registered thread blocked in a
condition variable, a socket read or a thread join still counts as running: the
quorum can never be met, no cycle can start, and every thread that then needs
memory waits in `waitForHeapHeadroom` for a cycle that cannot begin. One of those
threads is usually the one being waited for.

So **every blocking call on a registered thread must be bracketed in
`ProtoContext::UnmanagedScope`**, which announces the thread as parked for quorum
purposes without it reaching a safepoint. Two clarifications that have each cost
this project real debugging time:

- **`ProtoThread::join` brackets itself** as of protoCore 2.3, so an embedder
  joining through protoCore's own API needs no guard. Adding one anyway is
  harmless and idempotent. A direct `std::thread::join` or `pthread_join` is NOT
  covered — the kernel cannot see it.
- **Never enter an `UnmanagedScope` while holding a
  `ProtoContext::CriticalSection`.** The section exists to protect cells that are
  reachable only from C++ locals; the scope tells the collector to stop waiting
  for this thread. Together they let a root scan proceed without those cells, and
  the sweep frees them. `ProtoThread::join` refuses to leave the running set at
  `criticalSectionDepth > 0` for exactly this reason, and says so on `stderr`.

`docs/EMBEDDER-CONFORMANCE.md` states these as rules 2, 2b and 12, with runnable
checks: the cases `stw.quorum_completes` and `join.parks`, and the static check
`blocking_join_unbracketed`.

**A thread counts in the quorum for as long as it is in `space->threads`.**
Phase 2 scans the context of every thread in that list, so a thread in it must
be parked when the world is stopped.  A managed thread therefore increments
`runningThreads` when its OS thread starts, before it allocates, and decrements
it on exit in the same `globalMutex` critical section that publishes the
threads list without it — after the rebuild of that list, whose allocations
poll for a stop-the-world like any other.  Until 2.14.0 the decrement came
before the rebuild, and a cycle could stop the world and walk the exiting
thread's context while that thread was still constructing cells in it
(GitHub issue #3; `test/ThreadExitQuorumTests.cpp`).

### Phase 2 — Root collection + mutable-shard snapshot
While the world is stopped, the GC:

1. Scans every thread's context chain for roots (automatic locals, closure
   locals, return value) and records one root handle per
   context for its young generation: the head of its young chain
   (`lastAllocatedCell`), read under the context spinlock.  The chains are
   walked in Phase 4.  `space->mainContext` is scanned only when no
   thread's chain went through it: the main thread's contexts are on its
   `ProtoThread`'s chain once the main thread is adopted, and until 2.14.6
   they were scanned twice (their roots twice in the pause, their young
   chain walked twice in Phase 4).
2. Adds the per-process global roots (prototypes, root object, resolution
   chain, embedder-registered `ProtoRootSet` instances).
3. **Captures the mutable-shard snapshot** —
   `gcMutableSnapshot[s] = mutableRoot[s].root.load(acquire)` for each
   shard.  This is the formal "snapshot at the beginning" that lets mark
   run concurrent.

   **The shard roots are not roots** (since 3.1.0).  The snapshot is the
   table mark reads states from: when the mark reaches a mutable handle, it
   marks the state the handle's ref names in this snapshot (Phase 4).  A
   state whose handle nothing reaches is not marked.  This is not the
   ephemeron fixpoint MemoryModel.md § 7.4 rejected: there is no iteration
   and no pass that decides not to mark; the handle-to-state edge is one
   more edge of the frozen graph the mark walks, read from an immutable
   snapshot.  Until 3.1.0 each non-null shard root was pushed as a root,
   unconditionally, and **a cycle among mutable objects was never
   collected** (MemoryModel.md § 7).  With
   `PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF` the shard roots are still roots:
   a handle that survived a cycle is never swept there, so its entry would
   never be released.  From here to the end of Phase 5b the cycle counts in
   `multispace::mutableReleasesPending` (see Phase 5b).
4. Records the **tuple interner snapshot**: `TupleInterner::captureForGC`
   stores each of its 64 shards' published entry count (O(shards)).
   Interned tuples are perennial and the table is a root, but the entries
   are pushed in Phase 4 mark, NOT here — they live in append-only chunks
   that never move, so mark walks exactly the captured entries while
   mutators keep interning.  A tuple interned after the snapshot is a
   young cell of its creating context and protected by it.
5. Records the **module-root snapshot**: `ModuleRootTable::captureForGC`
   stores each of its 8 shards' published entry count (O(shards)).  The
   module list is process-global and is a root — a module's contents are
   ordinary collectable objects, so an unfreed list would not keep them
   alive — but the entries are pushed in Phase 4 mark, NOT here.  Each
   entry records the `ProtoSpace` whose heap holds the module, and the
   Phase-4 walk visits only the collecting space's own entries: the table
   is global, the tracing is not.

   Until protoCore 2.2.0 this was a `for (mod : space->moduleRoots)
   addRootObj(mod)` loop **inside the pause**, holding `moduleRootsMutex`,
   O(modules) — and it was missing from the cost table below.  It was also
   only half of retention: `SharedModuleCache` was already process-global
   and was never scanned, so a module survived only because some space had
   pushed it into its own `moduleRoots`, and a cross-runtime import that
   called a provider directly reached neither mechanism.

   `~ProtoSpace` calls `ModuleRootTable::purgeSpace(this)`, after its GC
   thread has been joined, to retire its entries.  The table is
   append-only, so without that an entry would outlive the space it names —
   and the allocator can hand a LATER `ProtoSpace` the same address, whose
   collector would then match the dead space's entries by owner and trace
   cells in a heap with no owner.  O(entries) at teardown, never at a
   pause.

6. Drains the lock-free `dirtySegments` stack into a local
   `segmentsToProcess` snapshot via atomic exchange.  Segments pushed by
   workers after this exchange are not in this cycle's snapshot and
   survive to the next cycle.
7. With `PROTOCORE_GC_REINCLUDE_SURVIVORS`, captures the survivor pen in
   O(1).  On a fold cycle it takes the whole pen (`exchange`); its segments
   join this cycle's `segmentsToProcess` after the world resumes.  On other
   cycles (`survivorStagger > 1`) it records the pen head, and Phase 4 walks
   the references of the pen cells.

**Not scanned during Phase 2:**

- **`SymbolTable` (canonical interned strings, a lock-free trie).**  Every
  interned string is **perennial**: `SymbolTable::intern` allocates with
  a null `ProtoContext`, so symbol Cells live via `posix_memalign`
  directly — never in a freelist, never in a context young chain.  The
  GC's mark/sweep machinery never sees a symbol Cell as a candidate,
  there is nothing to protect, and walking the table on every cycle
  would be pure overhead.  See `SymbolTable` in `core/string/StringInternal.h`.

  **Since protoCore 2.2.0 there is ONE table for the whole PROCESS**,
  reached through `globalSymbolTable()`.  `ProtoSpace::symbolTable` is a
  **borrowed** pointer to it and `~ProtoSpace` does **not** free it: the
  first space to die would otherwise free the table every other space of
  the process is still using.  Going global changes the table's
  *residency*, not whether the collector reads it, so the Phase-2 cost
  stays exactly **0**.

  A perennial cell is never swept, but it is also never **scanned**, so the
  references it holds do not keep their targets alive.  That is sufficient
  for a symbol, whose nodes are all perennial too, and **insufficient** for
  anything pointing at ordinary heap objects — which is why the module list
  is a real root and not merely unfreed memory.
- **`stringInternMap` (legacy, dead).**  Existed for content-keyed string
  dedup; abandoned because `computeContentHash` walks the entire rope
  O(N), making `s += 'x'` loops O(N²).  `internString()` is no longer
  called from any path (verified by grep).  The field stays for ABI
  stability but is held empty and never iterated by the GC.

**Important.** The cells of a context's young chain are not candidates of
the cycle and are never marked for it.  Phase 4 walks each chain captured
in Phase 2 and shades only the objects its cells reference.
This pins the young objects while keeping them unmarked, so they can be
reclaimed in the first cycle after their context is destroyed.  The walk
runs while mutators allocate, over a stable view: a chain grows only by
prepending, so no link behind the captured head changes; submitting a
chain hands its head to a segment of the next cycle without touching
links; and this cycle's sweep, which runs after mark, touches only the
segments captured in Phase 2.

### Phase 3 — Resume The World (now *before* Mark)
- Once the snapshot and roots are safely captured, the `stwFlag` is
  cleared and `globalMutex` is released.
- Application threads are resumed.  They may allocate, mutate
  (CAS-swap shards), submit destroyed-context young chains — all
  concurrent with the mark and sweep that follow.

The STW window thus contains **only Phase 1 + Phase 2** — root collection,
whose duration is bounded by the number of running threads, their stack
depth, the embedder root-set pins and the per-shard snapshot capture (16,384
atomic reads of a dense table).  Independent of heap size, live-object count and the number
of young cells.

### Phase 4 — Mark (concurrent with mutators)
- **Module roots recorded by Phase 2** are added to the roots here,
  filtered to this space's own entries.  The walk is sound for the same four
  reasons the tuple interner's is: entries live in append-only chunks that
  never move; an entry's words are written before its count is published with
  release ordering; a module added after the capture is a young cell of the
  loading context and protected by it; and appending only ever extends past
  the captured count.
- Traces from three kinds of source: the roots collected in Phase 2, the
  cells of the young chains captured there and, on non-fold cycles, the
  cells of the survivor pen (whose references are traced; the young and pen
  cells themselves are not marked).  On a fold cycle the captured pen is
  linked in front of `segmentsToProcess` instead.  Each source is traced
  depth-first as soon as it is visited — see "Mark work list" below.
- Uses the `processReferences` virtual method on each `Cell` to discover
  reachable cells.  Every `processReferences` implementation in the
  codebase traverses only `const`-qualified Cell fields, which are immutable
  after construction — so the marker walks a stable graph even though
  workers are running.  The one exception is the collector's own: after a
  cycle's sweep it clears the two references of a dead mutable's state
  (Phase 5b, "When memory is returned"), a cell no mutator can reach, while
  no mark runs.
- Reachable cells are marked using a bit-flag in the
  `Cell::next_and_flags` atomic member (bit 0).  The mark bit is
  **GC-exclusive**: workers never call `mark()` / `unmark()` /
  `isMarked()`.
- The marker records every cell it marks in the marked list, for the bulk
  unmark in Phase 6 (replaces the older pre-mark unmark pass) and the
  overflow rescan.
- **The table and the handle-to-state edge** (since 3.1.0).  Before the
  trace, one walk of the snapshot's shard trees indexes the entries by ref
  in an open-addressing table (`indexSnapshot`, `MutableStateIndex`),
  reading keys and value pointers, never a value.  Each scan of a mutable
  handle (`Marker::scan`, a `ProtoObjectCell` with `mutable_ref > 0`) shades
  the handle's state from that index; the index slot is prefetched when the
  handle is shaded.  The same walk marks the table's nodes, without
  scanning them, before the trace: every other path into the snapshot (a
  young path copy of an older version of a shard tree) stops at its nodes,
  and the overflow rescans skip them.  After the trace has closed, each
  state of the snapshot that no handle reached is marked without being
  scanned (`retireDeadStates`); after the sweep, the ones the sweep found
  among its candidates are emptied (`emptyRetiredStates`).  The reason is
  in GLOBAL_MUTABLE_TABLE.md, "Dead states become tombstones": a table node
  outlives its dead state, and the next cycle scans versions of the table
  that still name it.
- **Snapshot discipline.**  Any GC code path that needs to dereference a
  `mutable_ref` to its current immutable value MUST consult
  `gcMutableSnapshot[shard]` (or the index built from it), never
  `mutableRoot[shard].root.load()`.

### Mark work list

The mark phase keeps two structures outside the cell heap
(`core/gc/MarkStack.h`), both owned by the collector thread.  Until 2.14.6
neither was bounded.

**Shading.**  A cell is *shaded* when the marker reaches it: if it is not
marked yet, it is marked, appended to the marked list and pushed on the mark
stack, in one step (mark-on-push).  A grey cell is therefore on the stack at
most once, and `drain()` pops grey cells and shades their references until
the stack is empty.  Until 2.14.6 a cell was marked when it was *popped*, so
a cell reached through N references sat on the stack N times; the marked set
is the same either way, because only the collector thread reads or writes
mark bits.

**Each source is traced as it is visited.**  Each root is shaded and the
stack drained; each young or pen cell is scanned (its references shaded) and
the stack drained.  The stack therefore holds one depth-first traversal at a
time.  Until 2.14.6 the young-chain and pen walks pushed every reference of
every young cell before the first pop: protoST's `(1 to: 500000) asArray`
under a 10 M-cell limit walked about 10 M young cells per cycle and pushed
35 M entries before marking anything (a 512 MB `std::vector` after doubling,
resident 1.19 GB under a 640 MB cell limit), and 82 % of the 51 M pops found
the cell already marked.

**The stack has a fixed capacity** (`kDefaultMarkStackEntries`, 1 M entries,
8 MiB), allocated on the first push and reused by every cycle of the space;
only the pages a cycle reaches are touched.  A shade that finds it full
leaves the cell **white** and raises an overflow flag.  After the first
pass, while the flag is up, the marker clears it, traces every source again
and scans every cell marked before the pass began, draining after each.  A
cell left white is referenced by a root, a young or pen cell, or a marked
cell, so a pass that completes without overflow has shaded every reference
of every source and marked cell with room on the stack: the marked set is
closed.  A pass that overflows has first filled the stack with cells it
marked itself, so each one marks at least `capacity` new cells and the
passes end.  This is the overflow recovery of Boehm's collector and of
HotSpot's mark stacks, with the marked list in place of a heap scan.  It
costs a full rescan per pass, which is why the capacity is large: with
tracing per source and mark-on-push the stack holds one traversal of
distinct cells (19 entries on `adaptive_heap_benchmark`, 1 M live cells), so
overflow needs a single traversal with over a million pending siblings.
`GCMarkStack.OverflowRescanMarksTheSameLiveSet` forces it with a 16-entry
stack and checks the marked set against a cycle with room.

**The marked list** holds one pointer per marked cell, in 256 KiB blocks:
it grows without copying, with at most one block of slack, and keeps four
blocks (1 MiB) for the next cycle.  It is 8 bytes per live cell, an eighth
of the live cells' own bytes, and it is not bounded: the bulk unmark and the
overflow rescan need it.

**Memory outside the cell heap during a cycle**, per space: the mark stack,
at most 8 MiB; the marked list, at most one eighth of the live set's bytes
plus 256 KiB; the roots vector (bounded by the program's roots); since 3.1.0
the index of the mutable table's states, at most 32 bytes per table entry,
kept for the next cycle.  None of
it is counted in the cell budget (`maxHeapSize`, or the controller's H): a
fixed limit bounds the cells, not the process, and the controller's default
H of 75 % of the memory leaves the rest for this and for everything else
the process holds ([MemoryModel.md](MemoryModel.md) § 3).

**Each young chain is walked once.**  The heads captured in Phase 2 are
deduplicated, and the main thread's contexts are scanned once (Phase 2,
item 1).

The instrumented build's `[GC-PHASES]` line reports `mark_stack_peak`,
`mark_rescans` and `marked_list_max_kb`.  Since 2.14.6 its `young` field is
the whole trace from the sources and `trace` the overflow rescans; compare
`young + trace` across versions.

### Phase 5 — Sweep (concurrent)
- Iterates through `segmentsToProcess` (captured atomically in Phase 2).
- For each cell in a segment, one load of its header word gives the link
  and the mark bit:
  - If it was **not** marked, it is finalized and chained into a free
    chunk; a chunk is published to the space's freelist when it reaches
    `CELL_CHUNK_SIZE` (8,192) cells, and the trailing one at the end.
  - If it was marked, it is unmarked and prepended to its segment's
    survivor chain with **one** release store of the header word (the
    collector is the only writer of a candidate's link during sweep).  The
    segment then goes to the survivor pen, folded back into the next
    cycle's candidates (every cycle with `survivorStagger == 1`, every Nth
    otherwise).
- **Multi-cursor walk** (since 2.12.0).  A segment's chain is a dependent
  pointer chase with one cache miss in flight.  The sweep walks 8 chains
  in lockstep, each prefetching its next cell before the others are
  processed, so several misses are in flight on one thread.  Each cursor
  keeps its own batch and survivor chain, merged when its segment ends: the
  cells freed and re-chained are the ones a single-chain walk produces.
  - **One chain for a single allocating thread that has its runway**
    (since 2.14.2, `sweep::cursorsFor` and `sweep::mutatorsShort`).  The
    walk is wide (all the chains) while a thread waits for heap headroom;
    when more than one thread of the space allocated since its last cycle
    end (`getFreeCells` notes the thread of every refill,
    `adaptive::noteRefill`; the collector reads it at sweep start); when
    the cells left before the ceiling -- the freelist plus the room below
    the soft limit, or the hard limit without one -- are below pacing's
    runway or two free chunks per running thread; and always with
    `PROTOCORE_GC_SWEEP_ENGAGE=always`.  Otherwise it walks one chain.  The
    width is re-read at every segment a cursor ends.  A wide sweep that
    nobody needs soon runs far ahead of a single mutator and leaves the
    cells it frees to go cold, or modified in the collector's cache, before
    they are reused: protoClojure `coll_alloc` with one task ran 26 % slower
    with eight chains than with one on 2.14.1, on any pair of cores (same
    core, same core complex, the other complex: +28, +26 and +54 %), and
    its mutator spent the extra cycles initialising new cells.  The mutator
    takes the chunk published last first, so a walk just ahead of it hands
    it cells the sweep has just touched.  But the one-chain walk takes about
    twice the CPU time per cell and frees cells about as fast as one
    mutator takes them: several mutators outrun it (protoJS `records` with
    six threads, 4-16 % slower with it), and a walk paced to one mutator
    ends with most of its cells already taken, so the next cycle would start
    without its runway -- hence the conditions.  A cycle whose sweep walked
    one chain for most of its segments measured the mutator's pace, not
    the collector's capacity, which is at least that: the adaptive
    controller then takes the larger of that T and the last wide sweep's
    (since 3.6.0; before, a workload whose sweeps were all narrow was left
    unmeasured and S stayed at S0).  The one-chain walk keeps its
    prefetch.  `sweep::walkStats()` counts the segments taken by wide and by
    one-chain walks, and the instrumented build prints them
    (`wide_segments`, `narrow_segments`).  Measured in
    [the adjustments report](reports/2026-10-04-collector-adjustments.md).
- **Batched segment recycling** (since 2.12.0).  Processed segments are
  chained locally and handed back with one compare-and-swap per 1,024
  segments (the free pool) or per sweep (the survivor pen), instead of one
  per segment of about 6 cells: the free pool's head is the line every
  mutator pops at each context destruction.
- **Helper threads** (since 2.14.0).  While mutators wait for heap
  headroom, up to K helper threads of one process-wide pool sweep alongside
  the collector thread.  The segment list captured in Phase 2 is claimed in
  runs of 128 segments under a mutex, so each segment (and each cell) is
  swept by exactly one sweeper; each sweeper keeps its own free chunk,
  segment chains, counters and finalizer sink, and publishes them itself.
  The collector starts alone and offers the rest of the list to the pool
  only when a claim leaves segments behind and a mutator is waiting: a
  small cycle, or a cycle nobody waits for, never touches the pool.  It
  never waits for a helper to arrive, only for helpers that claimed work to
  finish it; then it merges their finalized mutable refs (before Phase 5b),
  their dead cells (several spaces) and runs the embedder finalizers they
  left.  Phase 5b, the bulk unmark, the token and the cycle end stay on the
  collector thread.
  - K defaults to half the physical cores of one NUMA node
    (`(cores / nodes) / 2`: 3 on a 6-core notebook).
    `PROTOCORE_GC_SWEEP_THREADS=<K>` (0..64) or
    `ProtoSpace::setCollectorHelperThreads(K)` sets it; 0 is the serial
    sweep, with no pool.
  - **Measured engagement** (the default): helpers are kept only while they
    shorten the sweep.  A sweep with helpers whose wall time per cell is not
    below the last sweep without them holds the helpers back for the next
    1, 2, 4 ... 64 sweeps that want them; the first of those is the new
    comparison.  `waiting` engages them whenever a mutator waits, `always`
    on every sweep (`PROTOCORE_GC_SWEEP_ENGAGE`,
    `ProtoSpace::setCollectorHelperEngagement`).
  - **Hardware-sensitive parameters are configurable**: the chains walked in
    lockstep (`PROTOCORE_GC_SWEEP_CURSORS`, default 8), the prefetch
    (`PROTOCORE_GC_SWEEP_PREFETCH`, default on), the helper count and the
    engagement, by environment and by `ProtoSpace`'s static API.  The
    defaults were measured on one notebook-class CPU only; see the report's
    "Hardware class" section before relying on them elsewhere.
  - Helpers are `std::thread`s owned by protoCore, like the collector
    thread, and are not `ProtoThread`s: they take no part in stop-the-world
    quorums or grace periods (the collector would otherwise wait for its own
    helpers), hold no cell between sweeps, and never allocate
    (`getFreeCells` aborts on a helper).  They are created when a sweep first
    wants them, never during static initialisation, and stopped by the
    destructor of the last `ProtoSpace`; a later space starts a new pool.  A
    forked child starts with no helper (`pthread_atfork`).
  - One job at a time: a collector that finds the pool busy with another
    space's sweep sweeps alone and never waits for the pool, so the pool adds
    no wait between collectors.
- The sweep's code is `sweepSegments`, `SweeperLocal`, `claimRun` and
  `sweepCycle` in `core/gc/Sweep.cpp`.
- New dirty segments pushed by workers after Phase 2's exchange are
  ignored this cycle and processed in the next.
- Finalizers follow the finalizer contract (§ 7 above).  The only finalizer
  with collector work is `ProtoObjectCell::finalize`: for a mutable
  object's handle (`mutable_ref > 0`) it appends the `mutable_ref` to
  `ProtoSpace::gcFinalizedMutableRefs`, a GC-thread-only
  `std::vector<unsigned long>`.  It does not allocate cells and does not
  touch `mutableRoot`.

### Phase 5b — Release of mutables-tree entries (concurrent)
A mutable object keeps its current state in `mutableRoot`, keyed by its
`mutable_ref` (§ 4).  The handle cell does not reference its state; the mark
reaches the state through the handle (Phase 4).  Once the handle is garbage
its entry names a state nobody can read and that this cycle's sweep has
freed, so the entry must be removed.  This phase is where that happens.
(Until 3.1.0 the entry also kept the state reachable, which is why a
state outlived its handle by one cycle.)

- The GC thread sorts the refs recorded during sweep by shard.
- For each shard it loads the live root, removes each recorded ref that is
  present (`sparseListGetRaw` probe, then `removeAt`; absent refs are
  skipped), and publishes the result with **one** compare-and-swap.  If a
  mutator published to the shard meanwhile, the CAS fails; the GC reloads
  the root and redoes that shard's batch.  At most one publication per shard
  and cycle, however many mutables died.
- The path copies are allocated through `gcContext` (§ 6), whose young
  generation is then submitted.
- The list is cleared; its capacity is kept for the next cycle.
- Instrumented builds report the time of this phase as `REL=` in the
  `PROTOCORE_GC_PROFILE` line (cumulative, like `P5` and `P6`).

**When memory is returned** (since 3.1.0).  A handle that is unreachable at
the stop-the-world of cycle N is not marked, and neither is its state unless
something else reaches it.  The handle and everything the state held are
freed in cycle N's sweep, and the entry is released at the end of cycle N.  A
whole unreachable chain or cycle of mutables goes in the same cycle.  The
state cell itself is kept, emptied: the mark keeps it without scanning it
(`retireDeadStates`), and right after the sweep, before Phase 5b, its parent
and attribute references are cleared if the sweep found it among its
candidates (`emptyRetiredStates`; a state that was not a candidate, a young
cell for instance, was not going to be freed and is left whole).  It is freed
in a later cycle that no longer reaches it.  The reason: until Phase 5b the
table node that names it is in the live table, and the versions of the shard
tree that mutators build meanwhile share that node or copy its value; those
versions are young cells, which cycle N+1 scans.  A freed state would be read
through them (GLOBAL_MUTABLE_TABLE.md, "Dead states become tombstones").
Until 3.1.0 the state was reached through the table in cycle N, survived it,
and was freed in cycle N+1, so a chain drained one level per cycle and a cycle
never did.

**The window between the sweep and the release.**  Until Phase 5b the live
table still holds the entries of the handles the sweep finalized; their states
are emptied, and what they held is freed.  Nothing reaches them through a
handle (see below).  The walkers of the whole table must not read through
their values: the purge of a destroyed space's refs reads keys only, the next
cycle's index build reads value pointers only, and `findMutableCycles`, which
starts from the values, waits for `multispace::mutableReleasesPending` to be
zero: a cycle counts in it from its stop-the-world to the end of its Phase 5b
(after the grace period, with several spaces).

Note also that an entry exists only from a mutable's **first write**:
`newObject(true)` publishes nothing, so a never-written mutable has no entry for
this phase to release and originates no marking of its own.

**Per-thread caches.**  The per-thread caches are not GC roots, and each
thread clears them when it resumes after a stop-the-world (see "Concurrent
Mark Without Barriers", point 7).  An entry that names a released state or an
older shard root therefore keeps nothing alive: the state is freed in the next
cycle regardless of what the caches held.

**Without survivor re-inclusion.**  With
`PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF` a cell that survives one cycle is
never a candidate again.  A mutable handle that survives a cycle is
therefore never finalized and its entry is never released; the release
covers only mutables that become unreachable before their first cycle, and
their states, which survive that cycle through the snapshot, are not freed
either.  This is the expected behaviour of that configuration, the same as
for every other cell.

**Why the release is sound.**
- *Nothing live can reach a finalized handle's `mutable_ref`.*  Finalize
  runs only on unmarked candidates.  A mutator can only obtain cells that
  were reachable at stop-the-world (marked) or allocated after it (young,
  not candidates), so an unmarked handle is never used again.  Exactly one
  cell carries a given ref: `clone(true)`, `newChild(true)` and
  `newObject(true)` take a fresh value from `nextMutableRef`, an atomic
  counter that is never decremented or reset, and every state cell is built
  with `mutable_ref = 0`, so only the handle records its ref.
- *The snapshot.*  `gcMutableSnapshot[]` still holds the entry, and mark has
  finished; the release changes only the live table, after mark.
- *Concurrent writers.*  Every writer derives its new root from the root it
  passes as the CAS's expected value, and so does the release.  Neither can
  publish a root that was not derived from the currently published one, so
  no update is lost on either side.  The removal changes the shard root,
  which invalidates the per-thread cache entries for that shard.
- *No ABA.*  Only the GC thread frees cells, and a root loaded after the
  stop-the-world is marked or young, never a candidate of this cycle, so no
  root can be freed and its address reused while a CAS is pending.

### Phase 6 — Bulk unmark
- Walks the marked list from Phase 4 and clears the mark bit on every
  entry that still carries it.  It tests before it writes (since 2.12.0):
  a survivor the sweep already unmarked is only read, so the mutators'
  shared copies of its cache line stay valid.  Each entry is one miss on a
  cell header; since 2.14.6 the loop prefetches 16 entries ahead.
- This restores the tricolour invariant for the next cycle without
  paying the old pre-mark unmark pass's cost.
- Safe to run concurrent with mutators: `unmark()` is a single atomic
  `fetch_and(~0x1)`, and fresh cells allocated by workers have
  `mark=0` already.

### Phase 7 — Clear mutable-shard snapshot
- Zeros every entry of `gcMutableSnapshot[]`.
- The snapshot is per-cycle.  Outside the cycle, entries are `nullptr` so
  any stray read observes the absence of a snapshot instead of a stale
  shard root.

## Concurrent Mark Without Barriers

This is the architectural section that documents *why* protoCore can run
mark concurrent with mutators without the classical Dijkstra incremental-
update or SATB-by-mutation write barriers used by G1, Shenandoah, ZGC,
and similar collectors.

### The architectural insight
Most concurrent GCs assume **mutability dispersed across the heap**: every
object can hold mutable references, and any pointer slot can be CAS'd at
any time.  In that world, the marker must coordinate with every mutator
on every pointer write — hence write barriers.

protoCore takes the opposite path.  **All mutability is concentrated in
the shards of one process-wide table.**  Each Cell is immutable; the only
state that can change is `globalMutableShards[s].root` — a `std::atomic<
ProtoSparseList*>` per shard, swapped by CAS in `setAttribute` and
`setAttributeIfEqual`.

A snapshot of the shard roots is therefore **a complete snapshot of
all mutability in the system**.

### The mechanism
At STW Phase 2 (workers parked), the GC reads every shard atomically into
`mutableSnapshot`, a table the collector thread allocates once: 16,384 atomic
loads and stores, 128 KB (`kMutableShards`; 256 shards up to 3.7.1).  The snapshot is taken once per cycle.

The mark phase then runs OUTSIDE the STW window, using only the snapshot.
Workers resume and may CAS-swap shards as they please — the marker
never reads the live `mutableRoot` table again during this cycle.

### Why this is sufficient
1. The graph reachable through the snapshot is fully **immutable**.  Every
   `ProtoObjectCell::processReferences` (and every other Cell's
   `processReferences`) traverses only `const`-qualified fields.  No
   worker can mutate the fields the marker reads.  The two exceptions,
   the lock-free queue and the lazy object, each carry their own proof
   (below).
2. The mark bit is GC-exclusive.  Workers never touch it.
3. Workers cannot free cells.  Sweep (GC-only) is the only path that
   frees, and sweep runs after mark.
4. `segmentsToProcess` is captured atomically under STW.  Post-STW
   submissions go to a fresh `dirtySegments` and survive to next cycle.
5. New cells allocated by workers post-STW live in their per-context
   young chain, never in this cycle's `segmentsToProcess`.  Sweep does
   not see them.
6. Mutable shard CAS by workers is invisible to the marker (snapshot
   discipline).
7. The per-thread `attributeCache` and `mutableValueCache` are not GC
   roots, and the marker never reads them
   (`ProtoThreadExtension::processReferences` reports nothing from them),
   so their owning threads may rewrite entries at any time without racing
   the mark.  Instead, **each thread clears both of its caches when it
   resumes after a stop-the-world**, before it can look anything up again:
   on leaving the allocation poll's park, `safepoint()`, `synchToGC()`, a
   heap-headroom wait, and on returning from an unmanaged region
   (`ProtoThreadExtension::clearCachesAfterStopTheWorld`, which clears only
   when `gcCycleCount` changed since the thread's last clear).  A thread
   inside a critical section delays the stop-the-world, so it cannot miss a
   clear.  Every entry a lookup can see was therefore written after the last
   stop-the-world: the cells it names were marked or young then, and none is
   freed or reused before the next stop-the-world clears the entry.  The
   lookup path itself does no extra work.

### Cost
- **STW pause:** O(threads × stack depth + root-set pins + shards),
  independent of heap size, live-object count and young cells.  In absolute terms this is microseconds-to-low-
  milliseconds depending on how many threads must reach a safepoint.
- **Snapshot table:** `kMutableShards * sizeof(ptr) = 128 KB`.  Allocated
  once by the collector thread; cleared between cycles.
- **Floating garbage:** objects that became unreachable post-STW but
  were reachable at STW survive this cycle (the snapshot still
  references them).  Reclaimed next cycle.  Bounded by one cycle.
- **Per-mutation cost added by the collector:** none.  `setAttribute` has no
  write barrier and no fence beyond its own CAS.  This is not the cost of the
  write: see "What a write costs".

### What a write costs
The collector needs no barrier because a write never overwrites: it allocates.
`setAttribute` on a mutable object builds the object's new version (one cell up
to four attributes) and a copy of the path from its shard's root to its entry
(one cell per level), and publishes the root with a compare-and-swap.  The
price is paid by the mutator, in allocation, instead of by a barrier.  On the
machine of section 11 of
[MUTABLE_SHARDING_AND_CACHE_REFACTOR.md](MUTABLE_SHARDING_AND_CACHE_REFACTOR.md)
a write takes about 100 ns with one live mutable object and 1.1 µs with 262,144
written at random, against about a nanosecond for a store in place.  Several
threads that write the *same* object also retry each other's compare-and-swap.
An independent comparison with a generational collector
(github.com/hernanwilkinson/protoCore-Cuis-Comparison, December 2026) reports
both sides of the trade: slower writes, shorter pauses.

### Comparison with classical SATB-by-barrier
G1, ZGC, and Shenandoah all use some flavor of snapshot-at-the-beginning,
but maintain the snapshot via a **write barrier** that fires on every
pointer store: the old pointer (or the overwritten field) is logged so the
marker eventually sees it.  Per-write cost; complex barrier code; entire
classes of subtle bugs (missed barriers, lost log entries) become
possible.

protoCore's approach is **SATB-by-snapshot** instead of SATB-by-barrier.
The snapshot is materialized once upfront in a tiny table; no per-write
coordination.  The mechanism is dramatically simpler at the cost of
writes that allocate, floating garbage bounded by one cycle and a 128 KB table.

The trade-off is favorable specifically because protoCore concentrates
mutability.  For a runtime where every object slot can be a mutable
reference, the snapshot would have to be O(num_mutables) and the
trade-off would invert.

### What about an extension that adds new mutable state?
The architectural contract: **any embedder that needs to add a new kind
of mutable state must route it through `mutableRoot[]`**.  Direct
mutation of a Cell field — outside the shard table — would break the
snapshot discipline and re-introduce the race the snapshot was designed
to close.

See [`STW_ELIMINATION_RESEARCH.md`](./STW_ELIMINATION_RESEARCH.md) § 11
(the "static root-discipline contract") for the dual rule that extension
authors must follow at the root side.

There is exactly one sanctioned alternative, and it is not an exemption
from the discipline but a different way of earning the same property: see
"Lock-free queues without barriers" below.

### Lock-free queues without barriers

`ProtoMPSCQueue` (protoCore 2.1.0, `core/concurrent/ProtoMPSCQueue.cpp`, spec
`protoScala/docs/platform/PMQ-SPEC.md`) is the first protoCore type whose
cell holds state that changes after publication without going through
`mutableRoot[]`.  It is allowed to, because it does not ask the collector
to trust a lazily-read mutable word: it makes that read provably a
**superset** of what the pause saw.

**Why a lazily-read mutable word is normally unsound here.**  Suppose the
queue cell simply reported `head.load()` from `processReferences`.  The
mark loop runs *after* the world resumes (Phase 3 precedes Phase 4).  A
`takeAll` that runs before the marker reaches the queue cell moves the
items into a fresh `ProtoList` `L`.  `L` was allocated after the pause, so
it sits in front of the young-chain head captured in Phase 2 and **its
references are not walked in this cycle**.  `L` itself is not a candidate
and survives — but the items are older cells inside the segments captured
at the pause, now unmarked and unreachable from any root the marker will
read.  Sweep frees them under a live `ProtoList`.

**The two orderings that close it.**

1. `takeAll` publishes a *retain cell* carrying the chain onto the queue's
   `retained` stack **before** it detaches that chain from `head`.
2. `processReferences` loads `head` **before** it loads `retained`.

Let `S` be the instant the world resumed and `H_S` the chain at `head` at
`S`.  Producers only ever CAS-*prepend*, so the chain is fully linked at
every instant and every node of `H_S` stays in `chain(h)` for the `h` any
later `takeAll` loads.  A node therefore either is still under `head` when
the marker reads it, or was removed by a `takeAll` that had already put it
under `retained` — and `retained` only grows during a cycle.  The union of
the two reads, taken in that order, covers `H_S`.  Swap either ordering
and an item pushed before the pause and consumed during the mark is freed
under a live `ProtoList`.

Nodes pushed *after* `S` need no protection at all: they are young cells of
the pushing context, and a young cell is not a candidate of the running
cycle.

**What this costs the collector: nothing.**  No write barrier, no card
marking, no new phase, no registry, no capture.  The only addition to the
stop-the-world window is one `addRootObj` for the queue prototype — O(1),
a global-structure root, the same addition `ProtoMap` made.  The queue's
`push` is one cell and one CAS; `takeAll` adds one retain cell per *batch*
and one relaxed read of `gcCycleCount`.

**Reclamation of the retain chain.**  The single consumer releases
`retained` at its first `takeAll` in a new GC cycle, inside a
`CriticalSection` window that contains no allocation and no safepoint —
so the cycle number it read cannot go stale before the publish.
`gcCycleCount` is bumped under the pause at the *start* of a cycle and the
collector is one sequential thread, so observing `C` proves the mark and
sweep of cycle `C - 1` finished.  The price is that a consumed chain's
nodes stay reachable for at most one extra cycle.

This release is deliberately **not** done by `processReferences`: the
Phase 4 young-chain walk calls `processReferences` as well, so a
destructive read there would be a second, silent consumer — and any future
heap dumper or diagnostic that called it would drop untraced chains.

### Lazy objects without barriers

`ProtoObject::newLazyChild` (protoCore 3.1.0, `core/object/ProtoLazyObject.cpp`,
`ProtoLazyObjectCell` in `core/object/ObjectInternal.h`) is the second type whose
cell changes after publication outside `mutableRoot[]`.  A lazy object holds
a `producer`, written once at construction, a `value`, written once at
publication, and a `stateEpoch` word (the slot state, and the process epoch
read at publication).  The marker traces the value once the state is
Publishing or Realized, and the producer until the state is Realized with an
epoch older than the current cycle's.

**Adding a reference is safe.**  A value published during the mark is either
a young cell allocated after the pause (not a candidate) or an older object
the publisher reached through paths the pause already covered.  A marker
that reads the slot before the publication traces the producer, which is
what the value was built from.  This is the first path by which the marker
can reach a cell allocated after the pause; such a cell is marked, scanned
and unmarked with the others at the end of the cycle, and is not a
candidate, so nothing changes for it.

**Dropping a reference is the hazard, and the epoch closes it.**  The
producer stops being traced, which is the unsound lazily-read word of the
queue section unless no thread can still hold it unseen by the pause.
`getLazyProducer` returns the producer only while the slot is Unrealized or
Claimed, and `publishLazy` reads the epoch after the compare-and-set that
leaves those states; both, the reader's state load and the Phase 2 epoch
increment are sequentially consistent.  So when a cycle's marker finds
Realized with an older epoch, every read of the producer preceded that
cycle's pause, and a reader that still uses it holds it in a root the pause
scanned.  In the cycle during which the publication happens the producer is
still traced.  The argument holds for a publisher of another space, which
this space's pause does not stop.

**A loop without a handle.**  Because the value is written after
construction, it can reach the lazy object itself (a self-referential lazy
sequence).  Such a loop is an ordinary immutable cycle, which the tracing
collector frees once unreachable; `ProtoSpace::findMutableCycles` does not
report it (core/gc/MutableCycles.cpp).

## Several spaces in one process

The mutable-shard table is process-global and every space's collector marks
all of it, so a marker reaches cells of other spaces.  Three rules keep that
sound; with a single space each reduces to the behaviour described above.
Full design and limitations: [GLOBAL_MUTABLE_TABLE.md](GLOBAL_MUTABLE_TABLE.md).

- **Cycle token.** Before Phase 1 a cycle takes a process-wide token and keeps
  it until the end of Phase 6, so two collectors never share a cell's mark bit.
- **Shared threads.** A thread that constructed several spaces, or was started
  by one and constructed another, answers any member space's stop-the-world at
  its safepoints and leaves every member quorum while unmanaged or waiting for
  heap.  The allocation poll reads `multispace::attention`, one process-wide
  counter, instead of its own space's flag.
- **One helper pool.** The sweep's helpers serve every space, one sweep at
  a time (the cycle token already serialises cycles); a collector that finds
  them busy sweeps alone.  Helpers have no quiescence record, so a grace
  period never waits for them.
- **Grace period.** With more than one space live, Phase 5 only collects the
  dead cells.  After the token is released the collector waits until every
  registered thread has passed a safepoint outside a critical section, or is
  parked or out of its quorum; then it finalizes the dead cells, returns them
  to the freelist and runs Phase 5b.  Threads clear their caches at that point
  when the process-wide epoch (`multispace::gcEpoch`, advanced in Phase 2 of
  every cycle) has moved.
- **Process exit with a live space.**  A process may exit while a space is
  alive (a worker's space pinned by a thread that is never joined, a space in
  a static, `exit()` from a callback); its collector and the sweep helpers
  keep running while `exit()` runs the static destructors, until the OS
  kills them.  So the process-wide structures they reach are never
  destroyed: the sweep helper pool, the multi-space registry and
  destroyed-space list, the cycle token's condition variable
  (`multispace::cycleCV()`) and, since 2.14.4, the adaptive controller's
  registry of space states.  Until 2.14.3 the last four were ordinary
  statics, and a collector that published swept cells
  (`adaptive::cellsPublished`) after their destruction crashed the exit
  (`ProcessExitDeathTest.*`).  Destroying the space before exit is still the
  clean shutdown: it joins the collector.  Since 3.4.0 it also ends with a
  **terminal stop** for ProtoThreads still running in the space (a daemon
  thread at process exit): once the collector is joined, the destructor
  raises the stop-the-world flag and waits, as a collection does, until every
  other thread counted in the space's quorum is parked or out in an unmanaged
  region, then marks the stop terminal.  Those threads block for good
  (`multispace::terminalPark`, on process-global state) at their next
  safepoint, allocation or heap wait, or when their unmanaged region returns;
  they never run code of the space again, and joining one never returns.  The
  destructor frees nothing until the last parked thread has left the space's
  park.  It waits for each thread to reach such a point, so a native loop with
  no safepoint, allocation or unmanaged region keeps it waiting.  Joining the
  threads first remains the rule ([EMBEDDER-CONFORMANCE.md](EMBEDDER-CONFORMANCE.md)).
  A space also counts the OS thread that constructed it (its implicit main
  thread) in its quorum from construction; since 3.4.0 that thread uncounts
  itself, at thread exit, from every space it built that is still registered,
  so a space that outlives its constructing thread is still destroyed without
  waiting for it.  A cycle in progress finishes its
  mark if it is marking, but its sweep claims no further segment once the
  destructor has begun (`ProtoSpaceImplementation::ending`, checked at each
  claim of `sweep::kClaimRun` segments): the cells it leaves unswept are
  treated as cells live at exit, whose finalizers never run.  The cycle still
  clears the mark bits it set, clears its snapshot and hands on the cycle
  token.  No final cycle is run: garbage no cycle has swept is never
  finalized (docs/MemoryModel.md).  The cycle in progress leaves the space's
  entries in the global mutable table to the next cycle of a live space, as
  an idle collector does.

## Synchronization Mechanisms

- `globalMutex`: protects access to shared structures like `freeCells`,
  `dirtySegments`, the thread list, and the GC bookkeeping.  Held during
  STW only; released before Mark.
- `stwFlag` & `parkedThreads`: manage the cooperative Stop-The-World
  quorum.  Cleared as part of Phase 3, before Mark.
- `gcCV`: condition variable to trigger the GC thread and coordinate
  parked workers.
- `stopTheWorldCV`: condition variable workers wait on while parked.
- `memoryReclaimedCV`: condition variable workers wait on when blocked
  by `waitForHeapHeadroom` waiting for sweep to refill the freelist;
  notified once per publication of free cells while a thread waits (2.12.0).
- The sweep's helper pool (2.14.0): one `std::mutex` and two
  `std::condition_variable`s (job start, job completion), and a mutex per
  sweep for claiming segment runs.  No spinning, no timed wait, and no
  `std::counting_semaphore`, `std::latch` or `std::barrier` (libstdc++ 13
  loses wakeups in the semaphore).

## Memory Allocation

- The heap never shrinks: reclamation moves cells from live to free *within*
  the heap, and no memory is returned to the OS.  Resident size therefore
  converges to the process's high-water mark, which is what makes it
  computable; [MemoryModel.md](MemoryModel.md) states the sizing rule and its
  terms.
- Threads request batches of cells from `ProtoSpace` (`getFreeCells`).
- Allocation alone does not start a collection unless a heap limit is
  configured with `ProtoSpace::setHeapLimits`, or the adaptive heap
  controller is enabled (`ProtoSpace::enableAdaptiveHeap`, see
  "Adaptive heap controller" below).  Without either (the default), a
  cycle starts when `ProtoSpace::triggerGC()` is called and fewer than 20%
  of the heap's cells are free; the comment on the GC trigger sources in
  `core/space/SpaceCollector.cpp` lists every path.
- **Concurrent Allocation**: threads can continue to allocate memory from
  the OS (growing the heap) even if a GC cycle is currently running.
  This ensures that a high allocation rate does not stall the entire
  system.  The other side of it: without a heap limit nothing slows an
  allocating thread down, even when cycles are requested back to back.  A
  cycle sweeps every cell allocated since the previous one, so threads that
  allocate faster than the collector thread sweeps make each cycle longer
  than the last and the heap grows without bound (four writer threads of
  `MutableRootReclaimTests`: about twofold per cycle on Linux, 16-27 GB
  after four cycles on a 4-CPU Windows runner, 2.9.1).  Such workloads need
  a hard limit, under which an allocating thread at the ceiling waits for
  the collector.
- If no free cells are available, `ProtoSpace` allocates a new chunk of
  memory from the OS using `posix_memalign`, within the heap limit when
  one is set.
- **Waiting for heap headroom parks without submitting.**  With a hard
  limit, a thread that reaches the ceiling with an empty freelist waits in
  `ProtoSpace::waitForHeapHeadroom`, called from the heap checkpoint at the
  entry of an outermost critical section.  The wait requests a cycle,
  leaves the stop-the-world running set, and when the cycle has finished
  rejoins it and parks if another stop-the-world is pending.  That park
  uses the thread's park-only entry (`ProtoThread::synchToGC`; a context
  without a thread parks the same way).  It never runs
  `ProtoContext::safepoint()`, whose per-context threshold hands the
  context's young generation to the collector.  The wait happens inside
  native code, where the caller may hold a half-built structure only in
  C++ locals and in that young chain; submitting the chain there would
  make those cells candidates while nothing references them, and a later
  cycle would free them.  Young generations are submitted only when a
  context is destroyed or at a `safepoint()` the embedder calls.
- **Pacing: a cycle starts before the ceiling** (since 2.12.0).  Every
  space measures, at each cycle end, the mutators' allocation rate *r*
  (cells handed out per second of mutator time not spent waiting) and the
  cycle duration *C* from request to completion.  A refill requests a
  cycle when the cells left before the ceiling -- the freelist plus the
  room between the heap and the hard limit (the soft limit S under the
  adaptive controller) -- fall below the runway
  `min(headroom, r × C × 1.25)`, *r* and *C* being the larger of the last
  two cycles' values.  The cycle then runs behind the mutators instead of
  starting when they are out of cells.  Before the first cycle the runway is
  0, the earlier behaviour.  `pacing::runway` in `core/gc/AdaptiveHeap.cpp` is
  the pure function; `PROTOCORE_GC_PACING=0` turns pacing and the early
  wake below off (design: docs/specs/2026-10-03-collector-throughput-design.md
  § 4.3).  Pacing roughly doubles the cycles of a run whose runway is half
  its headroom (protoJS with six threads at 40 M cells: 2 -> 4).  The
  2.14.2 work measured that this pays: with no early start (the early wake
  kept) those runs were 4-18 % slower, and a shorter runway (the time until
  the sweep's first cells are back instead of the whole cycle) ran 25-40 %
  fewer cycles but was up to 13 % slower, from the waits it let back in.
  The runway is unchanged ([the adjustments report](reports/2026-10-04-collector-adjustments.md), A2).
- **A wait for headroom ends when cells arrive** (since 2.12.0).  Every
  publication of free cells (the sweep's chunks, a returned batch, an OS
  refill's surplus) wakes one waiting thread while any waits, and the wait
  also ends on a non-empty freelist.  Before, a wait ended at the next cycle
  start (fixed limits) or completion (controller), or on a 50 ms watchdog:
  a thread that began waiting inside a running cycle slept the whole 50 ms
  while the sweep published cells (the mean wait measured 50.2 ms on every
  multi-threaded run of the phase report).  The watchdog remains, as a
  bound on a missed notification.
- **Refill batches adapt to a heap limit.**  A thread allocates from a
  private freelist that `getFreeCells` refills in batches.  Those cells
  count against the heap limit as soon as they are handed out, but no cycle
  can reclaim cells a thread holds.  Without a limit a batch is
  `blocksPerAllocation` (8,192) cells, or 60,000–65,536 with several running
  threads, and a recycled chunk hands out up to 8,192 cells.  With a hard
  limit, each refill is capped at
  `maxHeapSize / (8 × runningThreads)` cells, never below 512: all running
  threads' batches together use at most one eighth of the limit.  A free
  chunk larger than the cap is split, and an OS request keeps its usual size
  with the surplus published as free chunks.  Without a limit the sizes and
  the code path are unchanged.  A smaller batch means more refills, each
  taking `globalMutex`; the constants are `kLimitBatchFraction` and
  `kMinLimitedBatchCells` in `core/space/SpaceAllocation.cpp`.

### OS allocation cap (16 MiB)

Each request to the OS in `getFreeCells` is capped at **16 MiB** per call
(`kMaxBytesPerOSAllocation` in `core/space/SpaceAllocation.cpp`).  The number of
blocks requested is computed from `blocksPerAllocation` and the current
policy (single-threaded vs multi-threaded batch size), then clamped so
that `blocksToAllocate * sizeof(BigCell)` does not exceed 16 MiB.  This
limits the size of a single `posix_memalign` call and avoids excessively
long critical sections when chaining cells under the global lock.

## Adaptive heap controller

Since 2.10.0.  Design and decisions:
[specs/2026-10-02-adaptive-heap-controller-design.md](specs/2026-10-02-adaptive-heap-controller-design.md).
Code: `core/gc/AdaptiveHeap.h`, `core/gc/AdaptiveHeap.cpp`, and the hooks in
`core/space/SpaceAllocation.cpp`, `core/space/SpaceCollector.cpp` and `ProtoContext::heapLimitCheckpoint`.

A fixed limit is a guess about the program's working set: too tight gives
collection storms or a false out-of-memory, too loose lets a small program
grow its resident size to the limit before its first cycle.  With

```cpp
space.enableAdaptiveHeap();          // AdaptiveHeapConfig{} defaults
```

the working set is discovered at run time instead, the same way for every
runtime.

**Two limits.**

- The **hard limit H** is a safety cap, in cells, on the sum of the heaps
  of all spaces of the process.  Default: 75 % of the smaller of physical
  memory and the process memory limit, divided by the 64-byte cell.  The
  process limit is the cgroup v2 `memory.max` or v1
  `memory.limit_in_bytes` of the process's cgroup and its ancestors on
  Linux, the job object's process or job memory limit on Windows; macOS
  has none, so physical memory applies.  Cell counts are `int` in ABI 3,
  so H is clamped to `INT_MAX` cells (128 GiB) until the next SOVERSION.
  `PROTOCORE_HEAP_LIMIT_CELLS` overrides it (and `AdaptiveHeapConfig::
  hardCells`).
- The **soft limit S** starts at 128 MiB worth of cells (2,097,152; or H
  if smaller; 32 MiB in 2.10.0) and is kept in `softHeapLimit`, where the
  allocator already reads it.  S never decreases and never exceeds H.

**Objective** (since 2.13.0; design:
[specs/2026-10-03-collector-throughput-design.md](specs/2026-10-03-collector-throughput-design.md)
§ 4 and the decisions of § 14): minimise the time the mutators lose to
collection, within the budget H.  2.10.x minimised memory within a time
tolerance, with three fitted constants (`k_live = 3`, `k_cap = 8`,
`p_high = 0.05`); they are gone.  Memory is never returned to the
operating system, so memory below H that removes a wait is worth using;
the heap does not grow for nothing: S changes only while the mutators wait.

**Measurement** (per space, at each cycle end, on the collector thread;
nothing on the allocation path):

| Signal | Meaning |
|---|---|
| L | live set (`liveCellsLastCycle`) |
| r | the mutators' allocation rate while not waiting: cells handed out in the interval (from the occupied-cell accounting), divided by the interval less the mean wait per thread |
| T | the collector's reclamation throughput: cells freed per second of collector busy time (token taken to cycle end); since 2.14.2, after a sweep that walked one chain for most segments, the T of the last wide sweep; since 3.6.0 the larger of that and the narrow sweep's own |
| w | the wait share: time in `reclaimWaitLocked` summed over threads, over the interval times the threads (`AdaptiveHeapStats::lastPressure` since 2.13.0) |
| C | the cycle duration from request to completion (pacing) |

**Control law** (a pure function, `adaptive::nextSoftLimit`, over
`LawInputs` and a `LawState`):

```
rho = r / T
if w > 0 and rho < 1:            regime 1: the collector keeps up at this size
    G*     = rho L / (1 - rho)   the runway a cycle needs to run behind the mutators
    S'     = max(S, min(H, L + G* (1 + m)))          m = 0.25
if w > 0 and rho >= 1 and growth not stopped:
    S'     = min(H, 2 S)          regime 2: a probe
after a probe: a wait share not below the one before the probe is a
    non-improving probe; two in a row stop growth (S is held)
a change of L or r by a factor of 2 since the stop re-arms growth
after a cycle that reclaimed fewer cells than L, the first included (since 2.14.2):
    if S' < min(H, 2 L + runway):  S' = min(H, max(2 L + runway, 2 S))
```

- **The live-set floor** (since 2.14.2, `adaptive::liveSetFloor`).  A cycle
  paced to start `runway` cells before S finds `S - runway - L` cells of
  garbage; below `S = 2 L + runway` it marks the whole live set to reclaim
  less than the live set.  The floor applies after a cycle that reclaimed
  fewer cells than its live set -- the evidence -- with or without waits,
  and to the first cycle, which the law otherwise skips: a
  program whose start-up live set sits just below S0 (protoST, about 1.7 M
  cells against S0 = 2 M) ran its first cycle at once, kept S at S0, and
  ran the next one after a thin slice of allocation; pacing hid those
  cycles from the waits, so rule 4.1 (no wait, no growth) alone never
  raised S.  The factor is structural: the point where a cycle reclaims as
  many cells as it marks.  The runway is the one pacing uses, before the
  ceiling caps it; it is measured and noisy, so S is raised to the floor
  by at least a doubling, and the floor's changes count with the probes'
  in the bound below.

- **Regime 1** gets the headroom of the condition `G (1 - rho) >= rho L`
  (spec § 2), not a fitted multiple; pacing then starts each cycle with
  that runway.  As rho approaches 1, G* diverges, and H bounds it.
- **Regime 2** gets probes: a larger heap cuts the fixed work per cycle
  (the mark of the live set, the re-sweep of survivors), which may bring
  rho below 1, or lets the whole run's garbage fit.  Two doublings that do
  not reduce the waits are the signature of a collector slower than the
  allocation: growth stops, and memory is not spent where it buys no time.
- **Bounded convergence.**  S never decreases and never exceeds H; it
  changes at most `log2(H / S0)` times by doubling (probes and live-set
  floor raises together), plus regime-1 jumps after a change of the
  inputs, plus re-arms (at most `log2` of the range of L or r).  The constants are structural: m, doubling, two probes, a factor
  of 2.
- **No speculative growth to the budget.**  An embedder that knows its run
  fits starts S at H: `AdaptiveHeapConfig::initialSoftCells` at or above
  H, or `PROTOCORE_ADAPTIVE_HEAP_START=budget`.
- `highPressure`, `growthFactor` and `liveHeadroom` of
  `AdaptiveHeapConfig` are ignored since 2.13.0 (the struct's layout is
  ABI).

**When cycles run.**

- *Pacing*, as for fixed limits ("Memory Allocation"): a refill requests a
  cycle when the cells left before S fall below the runway
  `min(S - R, r × C × 1.25)`.  (2.10.1 used a quarter of `S - L`, 2.10.0
  half of it.)
- A cycle is also requested whenever a refill grows the heap to S or
  beyond, whether or not a thread waits.
- *At S with an empty freelist*, a refill waits for the cycle requested or
  running; if none is pending (one was waited for and the freelist is still
  empty), it grows the heap by one OS block.  A refill inside a critical
  section cannot wait: it takes one batch and marks a wait pending, and the
  thread waits at its next outermost critical-section checkpoint
  (`ProtoContext::heapLimitCheckpoint`).  The checkpoint's extra cost is
  one relaxed load of a process-wide counter, made only by spaces with a
  hard limit and only while their heap is below it.
- Under the controller a wait ends when a cycle *completes* or cells are
  published (since 2.12.0); a publication also clears a pending
  checkpoint wait.

**Out of memory** (spec section 3.4; the rule since 2.14.4).  With the
controller, a thread at the ceiling with an empty freelist after a
completed cycle counts a strike when either

- the live data does not fit: the cells the cycle *marked* in its space
  (L), plus the whole heaps of the other spaces, exceed H minus one refill
  batch per running thread; or
- the cycle reclaimed nothing (no progress: the fixed-limit rule, kept as a
  backstop).

Two consecutive strikes -- the second after one more completed cycle --
call `outOfMemoryCallback` once, and two more abort with

```
protoCore: adaptive heap hard limit <H> cells (process budget) reached; live set <L> cells
after a full cycle, other spaces <O> cells, <U> cells not reclaimed, last cycle reclaimed <R> — out of memory
```

The cells a cycle leaves unreclaimed in its space (`heapSize -
freeCellsCount` right after the sweep, U above) are reported but are not
the test.  Besides the live set they hold the threads' refill batches, the
young generations of calls still in progress and the cells the mutators
allocated while the cycle ran -- none of them live data.  Until 2.14.3
they were the test: with a 64 MB budget and a few allocating threads they
reached 75-90 % of the budget while the live set was about 25 %, and the
rule declared a false out of memory on Windows and macOS
(`AdaptiveHeapThreadsDeathTest.LowLiveSetWithHeavyGarbageDoesNotRunOutOfMemory`,
fail-first in CI run 38118654569; on Linux it did not trip locally).  The
no-progress backstop covers the case the marked set cannot see: young
generations are pinned by their contexts and never marked, so calls in
progress can fill the heap with a small live set, and no cycle reclaims
their cells until a call returns -- which the waiting threads cannot do.
Strikes are counted per *completed* cycle (before 2.14.4, per cycle start,
so a check during the next cycle could read one cycle's figures twice).

The other spaces count with their whole heap, not their live set, because
memory never moves between spaces: a space cannot use another's free
cells.  With fixed limits (`setHeapLimits`) the rule is unchanged: two
consecutive cycles that reclaim nothing.

**Several spaces.**  Each space has its own controller and its own S; H is
the process budget.  Whenever any space's heap grows, each enabled space's
ceiling (`maxHeapSize`) becomes its own heap plus what is left of the
budget, so all the existing ceiling paths enforce the budget unchanged.  A
destroyed space returns its share.  With one space the ceiling is H and
the bookkeeping is one addition per OS allocation.

**Fixed limits still work.**  `setHeapLimits(soft, hard)` disables the
controller of that space and restores the fixed-limit behaviour, including
its out-of-memory rule.

**Environment.**

| Variable | Effect with the controller |
|---|---|
| `PROTOCORE_HEAP_LIMIT_CELLS=<hard>` or `<soft>,<hard>` | H, and S0 when a soft part is given; takes precedence over `AdaptiveHeapConfig` |
| `PROTOCORE_ADAPTIVE_HEAP_START=budget` | S starts at H (since 2.13.0) |
| `PROTOCORE_HEAP_TRACE=1` | one line per cycle on stderr: `L`, `w`, `r`, `T`, `rho`, S before and after, H, `heapSize`, cells left unreclaimed, the cycle's duration from the token `Tc` and from the request `C`, the runway, the probes so far and whether growth stopped, the pause; spaces with fixed limits print a `fixed` line (cycle, L, limits, `heapSize`, pause, pacing signals, wait counters) |
| `PROTOCORE_ADAPTIVE_HEAP=0` | `enableAdaptiveHeap` applies H as a fixed hard limit (`setHeapLimits(0, H)`), for diagnosis |
| `PROTOCORE_ADAPTIVE_HEAP=1` | diagnosis: every space enables the controller (default configuration) when it is created, and `setHeapLimits` leaves it enabled, so an existing runtime binary is measured under the controller without rebuilding it (run it against the library under test with `LD_LIBRARY_PATH`, and check with `ldd` that it is the one loaded) |

**For runtimes.**  Replace the runtime's own default limit with one call
after constructing the space, before running the program:

```cpp
#if defined(PROTOCORE_HAS_ADAPTIVE_HEAP)
    space->enableAdaptiveHeap();
#else
    space->setHeapLimits(0, legacyHardCells);   // protoCore < 2.10
#endif
```

An explicit `PROTOCORE_HEAP_LIMIT_CELLS` keeps working.  The controller
relies on the mutators reaching safepoints (`ProtoContext::safepoint()`
between bytecodes, as every runtime already does for the stop-the-world):
a cycle requested while the mutators run can only stop the world there,
and a mutator that reaches none turns every cycle into a wait.
`adaptiveHeapStats()` returns S, H, L, `heapSize`, the cycles completed
and the last pressure.

**Measured** (`adaptive_heap_benchmark`: a live list in a root set, then
200,000 calls of 100 objects each with a safepoint between calls, 20-50 M
cells/s; Release, Linux x86-64, median of three runs in a 10 GB cgroup,
so H = 126 M cells):

| Live list | Fixed 640 MB limit | 2.10.0 controller | 2.10.1 controller |
|---|---|---|---|
| none | 645 MB, 2.36 s | 36 MB, 1.34 s | 116 MB, 1.42 s (S stays at S0) |
| 100,000 elements | 647 MB, 2.56 s | 221 MB, 1.52 s | 152 MB, 2.48 s |
| 1,000,000 elements | 671 MB, 4.10 s | 1,161 MB, 3.40 s (S = 20.2 M cells) | 544 MB, 4.80 s (S = 8.4 M cells) |
| 5,000,000 elements | 742 MB, 25.8 s (thrashes) | 2,876 MB, 9.2 s | 2,559 MB, 12.4 s |

The runtimes' own programs, measured the same way against today's
policies (a 640 MB fixed limit for protoST, no limit for protoPython,
protoClojure and protoScala, 75 % of memory for protoJS), are in
[reports/2026-10-03-adaptive-heap-calibration.md](reports/2026-10-03-adaptive-heap-calibration.md).
In short: memory at or below today's policy on 40 of 44 workloads; time
within +5 % on 28 of them; where today's policy never collects, collecting
costs time the soft limit cannot recover (protoJS structure benchmarks
+12 to +31 %, +75 % with six allocating threads), because the cost is the
single collector thread's sweep of every garbage cell.

## Measured behaviour (October 2026)

This section keeps the conclusions of the measurement reports where the
design is described, so they are not lost in dated files.  The last
subsection, "The final picture", is the current state; the earlier ones
record how it was reached.  The reports hold
the method, every table and the raw data
([reports/README.md](reports/README.md)).

### Where collector time goes

From [reports/2026-10-03-gc-phase-breakdown.md](reports/2026-10-03-gc-phase-breakdown.md)
(protoCore 2.10.2, instrumented with `-DPROTOCORE_GC_INSTRUMENT=ON` on
branch `measure/gc-phases`; one run per configuration, 6-core / 12-thread
machine):

| Workload (threads) | GC busy / wall | Sweep / mark share of GC time | Mutator time waiting for headroom | Sweep throughput |
|---|---:|---:|---:|---:|
| core benchmark, 1 M live, fixed 640 MB (1) | 56 % | 69 / 26 % | 35 % | 52 M cells/s |
| protoJS `records` (12) | 89 % | 73 / 20 % | 46 % | 15 M cells/s |
| protoJS `graph` (12) | 92 % | 66 / 27 % | 50 % | 16 M cells/s |
| protoScala persistent trees (6) | 92 % | 84 / 14 % | 45 % | 6 M cells/s |
| protoClojure assoc / cons (6) | 94 % | 98 / 2 % | 66 % | 7 M cells/s |
| protoJS CAD model, 20 k parts | 89 % | 65 / 28 % | — | 8 M cells/s |

1. **The pause is not the cost.**  Stop-the-world is at most 0.23 ms per
   cycle; Phase 5b and the bulk unmark together are at most 14 % of the
   collector's time.
2. **The sweep is the dominant phase**: 41–99 % of collector time in 30 of
   the 32 runs that collected and completed.  Mark leads only when most of
   the heap is live (near a full heap).
3. **With many allocating threads the single collector is the
   bottleneck.**  At 12 threads it is busy 56–95 % of wall time and the
   mutators spend 17–63 % of their thread time waiting for headroom.
4. **Sweep cost per cell rises 3–4× under concurrent allocation**
   (protoClojure 45 → 143 ns, protoScala 40 → 158 ns, protoJS 17 → 85 ns
   from 1 to 12 threads) although the collector thread is on the CPU
   99–100 % of the sweep.  The suspected cause is cache-coherence
   traffic: the swept cells were last written on other cores.  It is not
   yet measured (`perf c2c` is the next step).  If that is the cause, more
   sweeping threads share the same traffic and will not scale linearly; a
   sweep that runs where the cells were allocated attacks the cost itself.
5. **Part of the waiting is timing, not throughput.**  With a fixed limit a
   cycle is requested only at the ceiling, so the mutators stop for its
   whole length even when the collector would keep up (10–22 % of mutator
   time at 6 threads with a 40 M-cell limit).  Requesting the cycle before
   the ceiling (pacing) fixes this; a faster sweep does not.
6. **Amdahl bound.**  Removing every wait would cut wall time by at most
   17–66 % at 6–12 threads.  On every completed workload a sweep 1.2–3.9×
   faster reaches that bound with mark unchanged; parallelising mark pays
   only near a full heap.

### What the adaptive controller showed

From [reports/2026-10-03-adaptive-heap-calibration.md](reports/2026-10-03-adaptive-heap-calibration.md)
(44 workloads from every runtime, median of 3):

- A soft limit driven only by pressure runs away for fast allocators
  (2.10.0 grew S to 20× the live set): the cycle time grows with S, so the
  collector never catches up.  The calibrated law (2.10.1) caps the growth
  at 8× the live set.
- The controller keeps memory at or below each runtime's previous policy
  on 40 of 44 workloads, but wall time is within +5 % on only 28.  Where
  the previous policy never collected, collecting costs time that no soft
  limit recovers; at 12 allocating threads it ran more cycles of an
  already saturated collector and was slower than the fixed limit on all
  five protoJS structure workloads.
- Conclusion: the controller's remaining cost is the collector's
  throughput (points 2–4 above), not the control law.

### What the measurements mean for the design

- **Collector throughput is central to the paradigm, not a side issue.**
  Programs written in protoCore's style (new immutable versions instead
  of in-place updates: Scala's `copy`, Clojure's `assoc`, a JS spread)
  produce more garbage than in-place mutation, and several threads produce
  it in parallel.  The sweep's throughput, not the pause, decides how far
  that style scales.
- **The cost of a mutable write is the price of the model, not a defect.**
  A write publishes a new immutable snapshot through the mutable-shard
  table (§ 4); that is what gives lock-free sharing between threads and a
  concurrent mark without write barriers.  The improvement that preserves
  the model is to publish less often (one publication for a run of writes
  to the same object, `setAttributes`), not to make the publication
  cheaper by mutating in place.
- **Comparisons with mutable-style runtimes must be read as such.**  The
  protoJS structure benchmarks of 2026-10-03 (protoJS
  `benchmarks/reports/2026-10-03-structure-benchmarks.md`) run
  mutable-style JavaScript, V8's home ground: Node.js is 60–140× faster per
  task, while protoJS shares data between threads without copies and
  Node's workers spend most of their time cloning (and cannot send a
  graph at all).  Benchmarks meant to show the platform are written in its
  own style.
- **A destroyed `ProtoSpace` does not return its memory**
  ([issue #2](https://github.com/numaes/protoCore/issues/2)): it
  does not affect a program that keeps one space, but a test or a host that
  creates and destroys many spaces grows by each space's peak.

The design that follows from points 2–5 is
[specs/2026-10-03-collector-throughput-design.md](specs/2026-10-03-collector-throughput-design.md)
(approved 2026-10-03).

### After 2.12.0: pacing, early wake and the multi-cursor sweep

From [reports/2026-10-03-collector-throughput.md](reports/2026-10-03-collector-throughput.md)
(synthetic workloads, median of 3):

- **The per-cell cost under concurrent allocation was memory latency.**
  The collector thread took about one DRAM miss per swept cell, one at a
  time (IPC 0.08, about 1.1 demand DRAM fills and 0.3 fills from other
  cores' caches per cell on protoClojure with 6 tasks).  Contention on
  shared lines (the segment pool, `globalMutex`) was a minor part:
  batching the segment recycling moved the per-cell cost by about 10 %.
- **Walking 8 chains at once fixes most of it.**  The multi-cursor sweep
  keeps several misses in flight: 139 -> 46 ns per swept cell
  (protoClojure, 6 tasks), 84 -> 29 (protoJS `records`, 12 threads),
  157 -> 91 (protoScala, 6 tasks); wall time -63 %, -43 %, -26 %.  On one
  thread it is neutral to slightly positive.
- **Waits end when cells arrive** (the mean wait was the 50 ms watchdog on
  every multi-threaded run) and **fixed limits pace their cycles**: on the
  N = 6 runs where the collector keeps up, the wait share fell from about
  20 % to 3 %.
- **Not yet**: the cost per cell at 6-12 threads is still 2-3 times the
  single-threaded one, so the sweep's helper threads (spec section 6) are
  the next step.

### After 2.14.0: helper threads, and fresh against recycled memory

Same report, section M4 (synthetic, median of 3, one session):

- Helpers (K = 3, engaged while mutators wait and only while they pay) cut
  the sweep's cost per cell 2.3-2.6x where the sweep is the bottleneck, and
  the wall time 6-18 % on the protoJS N = 12 workloads; they hardly help
  the protoClojure and protoScala t6 workloads (-4 % / +6 %) and cost up to
  11 % more process CPU.  K = 0 is 2.12.0's serial sweep within noise.
- After their first heap turn the multi-threaded workloads allocate almost
  only from recycled chunks; the per-cell sweep cost on that aged heap is
  2-25 % above the run's average, and the gains hold there.  Heaps aged for
  hours are not measured.
- All of this is from one notebook-class CPU (6 cores, 8 MB L3, two
  channels).  The walk's width and prefetch, the helper count and the
  engagement are configurable for other hardware.

### After 2.13.0: the control law minimises waits within the budget

Same report, section M3 (synthetic, one run per point in the matrix):

- Under the controller the mutators' wait share fell to a third (24 -> 9 %
  on two protoJS N = 12 workloads), but wall time did not improve (+0.4 to
  +7 %): the time went to the collector's CPU beside the mutators.  The
  objective counts waits only.
- Against fixed limits of 10-200 M cells the controller holds 0.55-1.4 GB
  where large fixed limits take 4-13 GB, is within noise of the fixed limit
  at the knee, and is slower (up to 40 %) only where a large fixed limit
  lets the whole run's garbage fit and never collects: the controller does
  not grow to the budget on speculation (an embedder that knows its run
  fits starts at the budget).

### The final picture (2.14.1, October 2026)

From [reports/2026-10-04-final-remeasurement.md](reports/2026-10-04-final-remeasurement.md):
the 2026-10-03 runtime binaries on 2.10.2 against the runtime masters of
2026-10-04 (with write coalescing) on 2.14.1, interleaved in one session,
medians of 3.  **Synthetic workloads, one notebook-class machine** (Ryzen 5
5500U: 6 cores, 8 MB L3, two memory channels); no server was measured.

| Workload (threads) | Wall s | Mutator wait share | Sweep ns per cell |
|---|---|---|---|
| protoClojure `coll_alloc` (6) | 117.8 -> 45.1 | 66.6 -> 10.0 % | 136 -> 45 |
| protoScala `tree_alloc` (6) | 88.9 -> 57.7 | 46.3 -> 35.8 % | 162 -> 122 |
| protoJS `records` (12), 40 M cells | 37.4 -> 21.5 | 47.2 -> 5.6 % | 59 -> 20 |
| protoJS `records` (12), controller | 46.4 -> 21.7 | 61.6 -> 7.7 % | 66 -> 21 |
| protoJS CAD model, 20 k parts | 234 -> 145 | 23.6 -> 14.6 % | 121 -> 21 |
| protoClojure `coll_alloc` (1) | 11.4 -> 14.4 | 27.5 -> 0 % | 40 -> 33 |

1. **The collector is no longer the bottleneck it was.**  27 of 32
   collecting workloads got faster (median about 20 %, up to 62 %); the
   sweep costs 2-7 times less per cell at 6-12 threads, and the gain holds
   on aged heaps, where 95-100 % of refills come from recycled memory.
   What remains: waits of 19-36 % at 12 threads on a 10 M-cell heap and
   for protoScala with 6 tasks, whose sweep is still the most expensive
   per cell (122 ns).
2. **Pacing costs cycles.**  Most workloads now run 30-100 % more cycles
   (protoScala 14 % fewer) and mark more; where the collector already kept
   up (6 threads, 40 M cells) that is a net cost of 1-6 % wall time.
3. **The multi-cursor walk can slow a lone mutator.**  On a one-task
   workload the 8-chain sweep made the run 26 % slower although each swept
   cell is cheaper; one chain restores the old time.  The chain count is
   hardware-sensitive and configurable; engaging the walk only when it pays
   is an open item.
4. **Write coalescing** (`setAttributes`) removes 25-69 % of the cells of
   the operations it targets and nothing else changed on those paths.
5. **Stop-the-world stays below 0.2 ms** in every run.
6. **The adaptive controller** is now faster than or equal to the fixed
   limit with the same budget at 12 threads, and bounds the runtimes that
   set no limit (protoScala and protoClojure with six tasks exceed 16 GB
   without it).  Its cost remains on sequential programs that the default
   never collects (+13 to +36 % on protoJS's sequential structure
   benchmarks) and on very short programs whose start-up live set sits near
   its initial soft limit (protoST `fib.st` 3.4x slower).  The report gives
   the per-runtime recommendation; no runtime has adopted it.

### After 2.14.2: the four adjustments

From [reports/2026-10-04-collector-adjustments.md](reports/2026-10-04-collector-adjustments.md),
2.14.1 against 2.14.2, interleaved, medians of 3, synthetic, the same
notebook-class machine:

- **The sweep walks one chain for a single allocating thread that holds
  pacing's runway** (Phase 5, "Multi-cursor walk").  protoClojure
  `coll_alloc` with one task 14.90 -> 11.82 s (2.10.2: 11.25); every
  multi-threaded workload walks wide as before, within -6 to +5 %.
- **Pacing is unchanged**: at six threads and 40 M cells its early starts
  pay (without them 2-12 % slower), and the re-measurement's +1-6 % did not
  reproduce.  With one mutator they cost: `coll_alloc` with one task runs
  twice the cycles of an unpaced run, the 5-7 % it still lags 2.10.2.
- **The controller's live-set floor** raises S after a futile cycle:
  protoST `fib.st` 1.56 -> 1.29 s (still 3x its fixed limit: a start-up
  cycle and a cycle waited for at exit); where cycles reclaim less than
  they mark it buys memory (`py/binary_trees` 340 -> 553 MB).
- **`immutable_sharing_benchmark`'s +8.5 % cycles are code layout**
  (identical instructions; op-cache/decoder switches x41; gone with every
  function aligned to 64 bytes).

### After 2.14.6: a bounded mark work list

The mark phase's work list became bounded (§ "Mark work list").  On the
collector workloads mark time fell 9-33 % where the young generation is
large or shared (protoJS `graph` and `wordfreq` at 12 threads, the CAD
model) and stayed within the spread elsewhere; on a heap with no young
pressure each marked cell costs about 4 % more (the header miss moved from
the prefetched pop to the push).  Peak RSS fell on 34 of 39 rows; protoST's
K5 reproduction went from 1,165 to 690 MB under a 640 MB cell limit.
[reports/2026-10-12-mark-stack-int-compare.md](reports/2026-10-12-mark-stack-int-compare.md).

## Optimization Features

- **Inline Caching**: per-thread attribute caches
  (`ProtoThreadExtension::attributeCache`) speed up prototype chain
  traversals.
- **Per-thread mutable-value cache**: `MutableValueCacheEntry` short-
  circuits the "load `mutableRoot[shard]` + AVL `implGetAt(mutable_ref)`"
  path on the hot getAttribute path.  Cache invalidation is implicit:
  the cached entry is considered valid only while the cached
  `shard_root` pointer still equals the current shard root pointer; any
  CAS on the shard naturally invalidates stale entries on the next
  lookup.  Neither per-thread cache is a GC root: each thread clears
  both of its caches when it resumes after a stop-the-world (point 7 of
  "Concurrent Mark Without Barriers"), which is what makes the
  pointer comparison safe against a freed and reused address.
- **Bit-Marking**: efficient marking using the low bit of aligned
  pointers in the cell chain.
- **Atomic References**: thread-safe `mutable_ref` generation using an
  atomic counter in `ProtoSpace`.
- **Prefetching in mark**: the mark loop prefetches the next cell pop
  to overlap cache-line misses with the current cell's work.

## How to use

Collection runs on the GC thread; embedders request cycles with
`triggerGC()`, configure a heap limit (see "Memory Allocation"
above), or enable the adaptive heap controller
(`space.enableAdaptiveHeap()`, see "Adaptive heap controller").
**Without a heap limit or the controller, no cycle starts by itself.**  A limit can
be set in code with `ProtoSpace::setHeapLimits(soft, hard)`, or without
changing code through the environment variable
`PROTOCORE_HEAP_LIMIT_CELLS=<hard>` or `<soft>,<hard>` (cells), read when
the `ProtoSpace` is constructed; for example
`PROTOCORE_HEAP_LIMIT_CELLS=500000` runs an embedder's tests under about
30 MiB of cells.  The README's "Runtime Configuration" table lists every
environment variable protoCore reads.  Threads must be "managed" by
`ProtoSpace` to participate in the STW protocol.  Use `ProtoThread` and
its synchronization methods to ensure proper GC behavior in custom
threading scenarios.

```cpp
// Explicit synchronization if needed
thread->synchToGC();

// Request a cycle: one starts when fewer than 20% of heap cells are free
space.triggerGC();

// Wrap a long blocking syscall so it does not stall the STW quorum
{
    proto::ProtoContext::UnmanagedScope u(ctx);
    // ... blocking I/O ...
}
```

## STW Pause Anatomy and Latency Profile

The combined effect of (a) concurrent mark via per-cycle mutable-shard
snapshot and (b) Phase 2 trim (tuple interner walk moved to mark,
stringInternMap not scanned) is that **no component of the STW window
has a cost that grows with the live heap**.  This section breaks down
exactly what STW does — and what it costs — so the runtime's latency
behaviour can be reasoned about quantitatively.

### Per-component cost breakdown

| Component | Typical cost | Worst-case driver | Bound |
|---|---|---|---|
| Thread quorum wait (slowest mutator to reach a safepoint) | 10–100 μs | safepoint distance in the embedded interpreter | mitigable by instrumenting the interpreter loop |
| Per-thread context-chain scan (automatic locals + closure locals + one young-chain head per context) | 10–50 μs/thread | call depth × locals per context | bounded by stack depth and typical local count |
| Global roots (~30 prototypes + literalData symbols) | < 1 μs | constant | O(1) |
| **Mutable-shard snapshot** | **20–35 μs (measured difference with 256 shards)** | constant | **O(16,384) atomic loads, 2,048 cache lines** |
| Embedder root sets | < 50 μs typical | number of pinned objects | O(num\_pins) |
| **Tuple interner** | **< 1 μs** | constant | **O(64) published-count reads; entries walked in mark, not STW** |
| **Module roots** | **< 1 μs** | constant | **O(8) published-count reads; entries walked in mark, not STW** |
| **`SymbolTable`** (canonical interned strings) | **0** | n/a | **perennial — never scanned** |
| **`stringInternMap`** (legacy, dead) | **0** | n/a | **not iterated; field retained for ABI** |
| `dirtySegments.exchange()` | < 1 μs | constant | O(1) atomic |

**Estimated total for a typical workload** (e.g. protoPython running
pyperformance, protoST with a moderate actor count, protoJS
interactive): **30–250 μs**, from the per-component estimates above.
Measured on 2026-10-03 (instrumented build, 41 runs of protoJS,
protoScala, protoClojure and protoCore workloads, up to 12 allocating
threads): the stop-the-world window was at most **0.23 ms per cycle** and
at most 0.025 % of the collector's busy time; the quorum wait before it
was at most 21 ms per protoJS run with a fixed limit and up to 270 ms per
run under the adaptive controller.  See "Measured behaviour" above and
[reports/2026-10-03-gc-phase-breakdown.md](reports/2026-10-03-gc-phase-breakdown.md).
A full pause distribution (percentiles) is still not recorded; see
"Real-time positioning" below.

One point measurement (September 2026, instrumented build,
`PROTOCORE_GC_PROFILE=1`): a thread one context below the root context,
holding 20,000 or 20,000,000 young cells, paused 10–98 μs per cycle
(P1 + P2) in both cases.  While Phase 2 still walked the young chains,
the same probe paused 244–508 μs and 299–373 ms.

The single architectural property that delivers this: **every term in
the table is either constant or scales with thread/stack quantities
that the application controls**, not with the size of the live heap or
the rate of mutation.  This is what "pause time decoupled from heap
size" means concretely.

**That sentence BECAME true in protoCore 2.2.0, and was not true before
it.** Until then GC Phase 2 also ran a `for (mod : space->moduleRoots)
addRootObj(mod)` loop inside the pause, holding `moduleRootsMutex`,
O(modules) — a term that scaled with the program and was absent from the
table above.  protoPython in particular used that vector as a
general-purpose embedder root set for some 150 objects, most of them not
modules, so the loop was doing real work on every pause.  2.2.0 moved
protoPython's pins to a `ProtoRootSet`, replaced the loop with
`ModuleRootTable::captureForGC` (8 counter reads) and moved the per-entry
walk into Phase 4.  Measured on the same test with 2000 module roots
(instrumented build, `PROTOCORE_GC_PROFILE=1`), cumulative Phase 2 over
three cycles: **329 μs with the old loop, 138 μs with the capture**, with
identical `marked=` and `swept_segs=` in both arms.  The property is
*gated* by two deterministic counter tests rather than by that timing —
`ModuleRootGC.CaptureUnderStopTheWorldIsConstant` and
`ModuleRootGC.TheWalkNeverRunsInsideThePause`.

### Comparison with other production GCs

The four columns map the **whole trade-off**, not just the pause.
Every system in the table pays a non-trivial cost somewhere — at the
pause, at every memory access, or in what the runtime is allowed to
look like.  Reading the rows left-to-right gives the visible win
(typical pause); reading them right-to-left gives what the system
gave up to get it.

| GC | Typical pause | Decoupling mechanism | Per-access cost | Architectural constraint |
|---|---|---|---|---|
| **protoCore (post-snapshot)** | **30–250 μs (estimate)** | **snapshot of the shard roots; immutable Cells** | **no barrier; a write allocates (see "What a write costs")** | **all mutability routed through the shards of one table (no per-Cell mutable slots; Cells are `const`-only after construction)** |
| ZGC (Java) | 100 μs – 1 ms | concurrent mark + relocation + load barriers + multi-mapping (colored pointers) | load barrier on every reference read | 64-bit multi-mapped virtual address space; JVM-specific; difficult to embed |
| Shenandoah (Java) | 100 μs – 1 ms | concurrent mark + Brooks pointers + concurrent compaction | indirection + write barrier on every reference | +1 forwarding word per object (Brooks pointer); every dereference pays one indirection |
| Go | 100 μs – 1 ms | tricolor concurrent mark + hybrid (Yuasa + Dijkstra) write barrier | hybrid write barrier on every pointer store | compiler-emitted barriers; runtime not separable from Go semantics; not embeddable as a library |
| G1 (Java) | 10–100 ms | regional, evacuation-pause | SATB write barrier on every pointer store | regional layout; objects > ½ region bypass the collector ("humongous"), creating permanent old-gen pressure |
| CMS (Java, deprecated) | 10s of ms | concurrent mark + remark STW | SATB write barrier on every pointer store | heap fragmentation (no compaction); deprecated upstream |
| V8 / SpiderMonkey | 1–10 ms | generational + incremental + concurrent | write barrier on every pointer store | tightly coupled to JS object model + tiered compiler; not a general-purpose GC |

Reading the table:

- **Rows 5-7 (G1, CMS, V8)** — classic SATB + write barrier. Mature,
  well-understood, widely deployed.  Pause does not scale below the
  ~ms range because mark runs partly under STW (G1, CMS) or because
  fragmentation forces evacuation passes.
- **Rows 2-4 (ZGC, Shenandoah, Go)** — the modern low-pause band.
  All three buy sub-ms pause by paying **at every memory access**
  (load barriers, forwarding indirection, hybrid barriers).  The
  cost shifts from "occasional ms-scale pause" to "small constant
  added to every read or write".  All three also impose runtime-
  level constraints (Brooks header, multi-mapping, compiler
  integration) that make them difficult or impossible to embed.
- **Row 1 (protoCore)** — same pause band as ZGC/Shenandoah/Go, but
  with the per-access cost held at zero.  The cost is paid **once,
  at language-design time**: the runtime cannot have mutable slots
  per object; all mutability lives in `MUTABLE_ROOT_SHARDS` shards.
  Once that constraint is accepted, the snapshot mechanism makes
  every other GC mechanism (write barriers, load barriers,
  forwarding pointers, colored pointers) unnecessary.

The table is not "protoCore is better than X".  It is "protoCore makes
a different trade".  The pause-time win is real and measurable; the
constraint it costs is also real.  Runtimes that need per-object
mutable slots (a typical Java/C# semantics) cannot accept protoCore's
constraint and would not implement this design.  Runtimes that can
route mutability through a small shard table (protoCore, the proto*
language runtimes built on it, any embedder willing to adopt the
discipline) get the simpler mechanism.

See § "Concurrent Mark Without Barriers" above and
[`STW_ELIMINATION_RESEARCH.md`](./STW_ELIMINATION_RESEARCH.md) § 13
for the architectural argument in full.

### Real-time positioning

The pause profile above places protoCore in the **soft real-time**
category as the term is commonly used in the literature.  Concretely:

**Well-suited for:**
- Interactive UI and 60 fps games (a frame budget of about 16 ms)
- Web servers with p99 SLA in the millisecond range
- General server workloads (REST, microservices, message handlers)
- `protoST` as a digital-twin demonstrator at realistic actor counts
- `protoPython` GIL-free parallel workloads
- `protoJS` interactive scripting and serverless function dispatch

**Conditionally suitable** (achievable with documented mitigations):
- Professional audio at typical buffer sizes (≥ 256 frames / ~5 ms at
  48 kHz).  Requires safepoint instrumentation in the embedded
  interpreter loop to bound the safepoint-wait component.
- Low-latency web with p99 < 1 ms.  Achievable at moderate scale;
  requires controlling thread count and pin count.

**Not suitable** (no GC system in this latency class is):
- Hard real-time (deadline misses = system failure).  Use a real-time
  GC or stack-only allocation; protoCore is not a hard-RT GC.
- Audio at sub-millisecond buffers (e.g. 64-frame buffers, ~1.3 ms).
- HFT control loops (which typically forbid GC entirely).
- Sub-millisecond robotics control loops.

**The honest framing** — consistent with the project's no-overstatement
discipline (see `STW_ELIMINATION_RESEARCH.md` honesty disclaimer):
sub-ms pauses are *typical* on realistic workloads, not *guaranteed*
in a hard-bound sense.  Two pieces of follow-up work, both well-
understood, would convert the typical case into a verifiable p99
guarantee:

1. **Safepoint instrumentation** in the embedded interpreter loops
   (protoJS, protoPython, protoST) — a safepoint check every N opcodes
   bounds the worst-case thread-park latency.
2. **Latency benchmark harness** — measure the actual STW window
   distribution under representative workloads with
   `PROTOCORE_GC_PROFILE=1` (the per-cycle instrumentation already
   exists in `core/space/SpaceCollector.cpp`).  Convert the table above's
   estimates into measured p50/p99/p999 figures.

Neither is required for correctness; both would let the project make
a numerical p99 claim with the same rigour the rest of the codebase
operates under.

## Known issues

- **`ProtoSpace::newThread`'s scratch context is never destroyed.**  The two
  cells of a `ProtoThread` (`ProtoThreadImplementation` and
  `ProtoThreadExtension`) are allocated on a `ProtoContext` that `newThread`
  creates with `new` and nobody deletes, so that context's young chain is
  never submitted: those cells are never sweep candidates, `finalize` is never
  reached on them, and the context object plus its `automaticLocals` array
  leak.  The cost is a handful of cells and one small allocation per thread —
  not a batch (see below) — but it is the reason a thread's release cannot be
  driven from a finalizer.

  Fixed in 2.4.0, and recorded here because the shape of the fix follows from
  the constraint above:

- ~~**An exiting thread's unused cell batch is not returned.**~~  Fixed in
  2.4.0.  A `ProtoThread` allocates from a private freelist
  (`ProtoThreadExtension::freeCells`) that `getFreeCells` refills in batches of
  up to 65,536 cells when several threads run.  Until 2.4.0 the unused part of
  that batch was returned to no freelist and belonged to no young generation on
  thread exit, so no cycle could reclaim it: 4,096 cells per empty-bodied
  thread and 8,192 per allocating one, measured in a bare `ProtoSpace` with
  `heapSize` and `liveCellsLastCycle` both flat.  The thread's root
  `ProtoContext` (and with it its whole un-submitted young generation), the two
  per-thread caches and the `std::thread` object went the same way.

  The release now happens in `thread_main`'s tail on the exiting thread itself
  (`releaseExitingThread`, `core/space/Thread.cpp`), in this order: destroy the root
  `ProtoContext` — which is what submits the young generation — then free the
  two caches, then hand the unused batch back with `returnUnusedCellBatch`.
  The `std::thread` object is released by `ProtoThread::join`, the only place
  that can: a completed join is protoCore's only proof that the OS thread has
  stopped, and a thread cannot join itself.  A thread that is never joined
  still leaks its `std::thread`; that is the embedder's side of the contract.
  Regression cover: `test/ThreadExitReleaseTests.cpp`.

- ~~**An exiting thread left the stop-the-world quorum before the threads
  list.**~~  Fixed in 2.14.1 (GitHub issue #3).  `thread_main` decremented
  `runningThreads` as soon as the thread's body returned, then rebuilt
  `space->threads` without the thread, allocating cells in its root context.
  For that window the thread was in the list but not in the quorum, so a cycle
  could reach `parkedThreads >= runningThreads` without it, scan its context in
  Phase 2 and capture its young-chain head while it ran; the concurrent Phase 4
  young walk then read cells the rebuild was still constructing (vtable pointer
  and fields of a `ProtoSparseListSmallImplementation`).  ThreadSanitizer saw it
  in about 3 of 40 runs of
  `GCRootScope.CandidateReachableOnlyFromAYoungCellSurvivesACycleForcedAtOnce`,
  on 2.11.0 as on 2.14.0.  A second consequence of the same window: an
  allocation there could still park the thread (`parkIn` counts it into
  `parkedThreads`), so an uncounted thread could stand in for a counted one that
  was still running.  The decrement now happens in the critical section that
  publishes the list without the thread.  Regression cover:
  `test/ThreadExitQuorumTests.cpp`, which uses the test-only `threadExitHook`
  (`core/space/SpaceInternal.h`) to watch a requested stop-the-world from inside the
  window and failed on every run before the fix.

- ~~**A starting thread joined the stop-the-world quorum without
  `globalMutex`.**~~  Fixed in 3.4.0 (PR #8).  `thread_main` incremented
  `runningThreads` without the lock and polled for a stop-the-world with a
  relaxed load, while the collector raises `stwFlag`, evaluates its quorum and
  runs the Phase 2 scan under `globalMutex`.  A thread already in
  `space->threads` could then miss a stop-the-world whose scan read its
  context field while the thread was publishing it (reported once by
  ThreadSanitizer in CI).  The join now happens under `globalMutex`; a context
  without a thread that leaves the running set to wait for heap headroom
  rejoins it under the same lock (PR #13).  Regression cover:
  `test/ThreadStartQuorumTests.cpp`.

## Future Research: Further bounding the STW pause

The current STW pause is already O(threads × stack depth + root-set pins
+ 256), independent of heap size.  The remaining cost is the per-thread
root scan.  A separate
research note —
[STW_ELIMINATION_RESEARCH.md](./STW_ELIMINATION_RESEARCH.md) — explores
whether the residual root-scan pause can also be bounded by parallelizing
across worker threads or by deferring root collection to safepoint-
triggered checkpoints.  See § 13 of that note for the relationship
between snapshot-at-STW (implemented here) and the broader research
direction.

That note is marked **research only, not approved for implementation**.
The snapshot-at-STW step described here is implemented and tested; the
broader directions remain research.

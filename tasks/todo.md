# protoCore 4, phase 1: family headers and core/ directories (3.7.0) -- branch refactor/phase1-family-headers

Spec: "protoCore 4: reestructuracion interna y abstracciones nuevas" (Claude Doc,
section 6; phases table in section 9).  Phase 1 is mechanical: files move and
proto_internal.h is cut into one header per family, without changing a line of
logic.  Phases 1-3 ship as 3.7.x (no ABI change: proto_internal.h is not
installed and protoCore.h only forward-declares Cell/BigCell).

Decisions taken here (not spelled out in the spec):
- A `core/base/` family holds what every family needs today: platform shims,
  the tagged-pointer union and tag constants, ExpectedTag/toImpl, CellType and
  Cell.  It is the seed of view 2 (protoCoreSPI.h) in phase 2.
- RangeIterator goes to numeric; ReturnReference, the per-thread caches and
  ProtoSpaceImplementation to space; AttributeCacheEntry and
  MutableValueCacheEntry to object; computeContentHash to string.
- The static_assert list at the end of proto_internal.h is split: each family
  header ends with the asserts of its own cell types.  BigCell stays in
  core/gc/ and includes every family (phase 3 removes it).
- Family headers include each other where a complete type is needed; the
  rule "a family includes no other family" belongs to phases 2-3 (through
  view 2) and is not enforced yet.
- Inline helpers that are local to ProtoObject.cpp / ProtoSpace.cpp and used on
  hot paths (resolveMutableState, getShapeCache, ...) move to the family header
  when the .cpp is split, never to another .cpp (no LTO in the build).

Plan:
- [x] 0. Baseline: Release build of 608b8f81 in worktrees/protocore-phase1-base,
      full ctest (901/901, 32 s).  Benchmark numbers are taken in step 7,
      interleaved with the branch build.
- [x] 1. Cut proto_internal.h into core/<family>/<Family>Internal.h (base, gc,
      space, object, numeric, list, keyed, string, external, concurrent,
      module); proto_internal.h becomes an umbrella that includes them all.
      Build + ctest.
- [x] 2. Move the .cpp/.h files of core/ into their family directories and
      update CMakeLists.txt.  Build + ctest.
- [x] 3. Each core .cpp includes only the family headers it needs instead of
      the umbrella.  Build + ctest.
- [x] 4. Tests, conformance, performance and examples include family headers
      (or only protoCore.h where they need nothing internal).  Build + ctest.
- [x] 5. Split ProtoSpace.cpp (GC loop, allocation, mutable table,
      prototypes) and ProtoObject.cpp (type dispatch, attributes,
      inheritance) by responsibility; shared hot inline helpers go to the
      family header.  Build + ctest; check with nm/objdump that the hot
      helpers are still inlined.
- [x] 6. Delete proto_internal.h; static rules (protoCore.h includes nothing
      under core/, no file includes proto_internal.h); DESIGN.md rule 4
      rewritten.  The rules went to a new scripts/check_internal_headers.py
      (ctest static.internal_header_layout), not to
      scripts/conformance/check_static.py, which checks embedder code.
- [x] 7. Final checks once: full ctest, ASan + TSan builds of the suite,
      benchmarks A/B against the baseline with an A/A control and a fresh
      library copy per run (perf stat -r 3 cycles).
- [x] 8. Review section below; commits one per step (one per family where
      the step is per family).

## Review (phase 1)

Code generation watch (compare `nm -S` of libprotoCore.so against the
baseline after each step):
- Steps 1-2: not compared (the umbrella keeps every TU's declarations).
- Step 3: .text +832 bytes.  Only two TUs changed code: ProtoObject.cpp
  (applySingleAttributeWrite 4241 -> 4408 bytes; the ProtoAttrLeafCell
  constructor is now inlined there, its .localalias is gone) and
  MutableCycles.cpp (Scan::childrenOf 8362 -> 8958).  No source line of those
  functions changed: fewer declarations in the TU change GCC's inlining
  decisions.  applySingleAttributeWrite is on the attribute write path:
  measure it in step 7 (mutable_access, object_access benchmarks).
- Step 5a (ProtoObject.cpp -> ObjectAttributes / ObjectInheritance /
  ProtoObject): the first cut lost inlining of the object cell constructors,
  ProtoObjectCell::addParent/asObject and isCellPointer/asCellPointer in
  clone, newChild, setParents, getHash and processReferences.  Fixed by
  moving them inline to ObjectInternal.h / BaseInternal.h
  (isCellPointerFast, asCellPointerFast).  Residual: compare/partialCompare
  on wrapper objects call getAttribute (already out of line 56 times
  elsewhere), addParentInternal calls isCell, processOwnAttributes calls
  isCellPointer once per walk.
- Step 5b (ProtoSpace.cpp -> ProtoSpace / SpaceCollector / SpaceAllocation):
  getFreeCells and returnUnusedCellBatch lost the free-chunk helpers; fixed
  by making them inline in core/gc/Sweep.h.  Residual: on the collector
  thread, Marker::reportMutableState is called out of line from
  gcThreadLoop.  Measure in step 7.

Step 7 results (2026-12-11):
- Release ctest 902/902 (901 + static.internal_header_layout).
- ASan (detect_leaks=1) 892/892 and TSan 892/892, CI flags and exclusions
  (clock-dependent cases excluded as in ci.yml; skips are the suite's own).
- Benchmarks, base 608b8f81 (A1, A2) vs phase 1 (B), interleaved, fresh
  library and binary copy per run, perf stat -r 3 cycles, median of rounds.
  Every benchmark's self-reported work is identical across variants.

  | benchmark            | A/A    | B vs A | B instr. |
  |----------------------|--------|--------|----------|
  | object_access        | -1.7 % | -4.0 % | -0.1 %   |
  | mutable_access       | -4.6 % | -0.6 % | +0.1 %   |
  | attribute_lookup     | +1.1 % | +1.4 % | +0.1 %   |
  | list (8 rounds)      | +1.6 % | -1.3 % | --       |
  | sparse_list          | -7.5 % | -2.5 % | -0.0 %   |
  | string_concat        | +1.2 % | -0.4 % | -0.2 %   |
  | concurrent_append    | +3.4 % | -3.7 % | -7.4 %   |
  | sweep_contention     | +3.5 % | -2.3 % | -6.6 %   |
  | walk_pin (8 rounds)  | +0.8 % | +0.2 % | --       |

  Every B-vs-A difference is inside the A/A band of its benchmark: no
  measurable change.  The first list run (+8.4 %) was a 17 ms program
  dominated by startup; 8 rounds put it at -1.3 % with A/A +1.6 %.  The
  instruction drop in concurrent_append and sweep_contention (-7 %) is the
  collector/sweep path (publishFreeChunk now inlined in the sweep); it does
  not show in cycles beyond noise.  Not claimed as a gain.

# Unmanaged-scope wakeup and block-copy toStdString (3.3.1) -- branch perf/unmanaged-scope-tostdstring

From protoClojure's grep investigation (protoClojure branch
investigate/grep-gap, benchmarks/reports/2026-10-25-grep-gap).

- [x] 1. Characterization tests first: StringToStdStringTests (3.3.0 algorithm
      as oracle, checked against 3.3.0), UnmanagedScopeWakeupTests (late entry
      completes the quorum; cycle with a thread in a region; 6+2 thread stress
      under a heap ceiling).
- [x] 2. toUTF8String copies ASCII leaves in one block; other leaves run the old
      per-code-point conversion over their own bytes.
- [x] 3. goOut notifies only while stwFlag is up (seq_cst increment, then flag
      read); single-space fast path without globalMutex.  Removing the notify
      makes the late-entry test hang (checked).
- [x] 4. ctest 770/770; ASan and TSan on the affected suites; CI all platforms.
- [x] 5. Five runtimes rebuilt against the branch, full suites green; A/B with
      A/A control: no regression outside noise; grep 18.7 s -> 13.2 s.
- [x] 6. Release 3.3.1 so the runtimes' CI (pinned to v3.3.0) picks it up.

# ProtoLinkedList (3.3.0) -- branch feature/linked-list

Spec: docs/specs/2026-10-25-linked-list-design.md (approved 2026-10-25).

- [x] 1. Facts gathered: tuple interner is perennial; protoPython avoids
      ProtoTuple since 29158d41 (measured: RSS flat at 4M tuples); tag budget
      (29 next free); marker uses an explicit stack; embedders construct
      ProtoSpace by value (a new public field breaks 3.2 binaries).
- [x] 2. Spec written: representation, canonical form, API, cost, GC, tags,
      tests, versioning, rollout, decisions D1-D8.
- [x] 3. Maintainer review of D1-D8: all recommendations approved (2026-10-25).
- [x] 4. Implementation: node cell + empty list, ProtoLinkedList, cursor,
      context builders, ProtoObject is/as, getPrototype case, prototype
      accessors in ProtoSpaceImplementation.
- [x] 5. Tests of spec section 8: ctest 760/760, ASan 750/750, TSan 750/750 (0 warnings).
- [x] 6. No-regression evidence: ProtoSpace layout pinned; a 3.2.0 protoclj
      runs on 3.3.0 (869/869); instructions identical. Root-scan lines in
      gcThreadLoop cost reduce-list 11-13 % cycles (bisected) -> moved the
      prototype to a root set and the empty list to a perennial cell.
      Residual cycle deltas match a dead-padding layout control.
- [x] 7. Docs: CHANGELOG 3.3.0, DESIGN.md, tutorial + example; version 3.3.0.
- [ ] 8. protoClojure migration (branch feature/linked-list-lists, worktree
      .agent_scratch/linked-list/clj-lists), built against protoCore 3.3.0:
      - [ ] a. SeqTypes: a non-empty list is a ProtoLinkedList (tag 29), `()` the
            process's empty list; list prototype removed; ListCursor helper.
      - [ ] b. Walk sites (~22 `listRest` loops) on the cursor; nth on getAt;
            SeqWalk advances a cell at a time (no allocation, no head retention).
      - [ ] c. Tag audits: MapOps keyIsIdentity / SequenceView, valueTypeName,
            readMember, IO, ExecutionEngine object-tag checks.
      - [ ] d. Tests: ctest Release + ASan; heap-limit list walk test still two-way.
      - [ ] e. A/B against main 9df518a on the same 3.3.0 library (A/A control):
            list-cost cases, bench.sh, start-up, showcase.
      - [ ] f. Docs (DESIGN M46, STATUS, CHANGELOG), protoCore >= 3.3.0 in CMake
            and CI; merge after CI is green.
- [x] 9. Release 3.3.0: CHANGELOG section, tag v3.3.0, Linux .deb (pc-deb-build
      docker), GitHub release.
- [ ] 10. Cleanup: bench worktrees and prefixes of linked-list and string-intern.

# Write path and cross-runtime re-measurement (2.14.7)

- [x] 1. Attribute lookup baseline, per-call cache statistics, real-workload
      hit rates; cache index variants measured (not adopted).
- [x] 2. Value replacement without rebalancing (+ SparseListValueReplace
      tests); young-chain push without a spinlock (TSan clean).
- [x] 3. 2.14.7: version, changelog, README counts; merged to master (local).
- [x] 4. Runtimes built twice at current HEAD: build_cmp2146 / build_pkg_oct18.
- [x] 5. Summary table: protoCore vs C++, JVM mutable, records, Clojure and
      Scala persistent maps (attr-study/, final_table.sh).
- [x] 6. Session (rerun2.sh; rerun.sh superseded: file-instance artefact): write probes, five harnesses x 3 rounds,
      protoJS adaptive-heap evaluation, protoClojure vs JVM Clojure and bb.
- [x] 7. Re-run the summary table (on a clean master build: the first
      re-run measured a library rebuilt from this branch's working copy).
- [x] 8. Report docs/reports/2026-10-18-write-path.md + index (f2d8eb5c,
      7d44da4b).  [x] Runtime READMEs updated (local commits).
- [x] 9. Push protoCore master and tag v2.14.7.
- [ ] 11. Runtime write cost: perf the write probes; histogram of slots per
      ProtoContext (env-gated, isolated copy) per runtime; split the four
      per-context costs (slot memory + PROTO_NONE fill, ReturnReference,
      submitYoungGeneration, thread registration); mutable_population probe.
- [ ] 12. Lightweight context: per-thread slot stack (in ProtoThreadExtension,
      no ABI change; LIFO pop, holes for out-of-order heap contexts, resize in
      place at the top, new[] fallback), then the other per-context costs as
      the measurement ranks them.  Runtime quick fixes in their own repos
      (protoPython dead __mro__ walk, protoJS "length" string compare,
      protoClojure createSymbol per PUSH_VAR).
      Measured (11): slots per context: protoPython 128-255 but external
      (its frames), protoJS 16-31 external, protoST no context per call;
      protoClojure 64-127 and protoScala 4-7 through resizeAutomaticLocals,
      i.e. new[] per call (context lifecycle + malloc ~21 % / ~28 % of fib).
      In the write probes py/js/st create no context per write: their
      2,500-2,900 cycles are not context cost (still to profile).
      [x] Slot stack on perf/context-slot-stack (1441c54d + three-state
      slot source): 680/680 ctest, ASan, TSan.  A/B v1: sc fib30 -24 %,
      clj fib -9.9 %, assoc -6.8 %, tak -4.8 %, py fib +1.7 % (the
      destructor's stack check; v2 removes it).  Not merged.
      [x] v2 (1f50ba00): sc fib30 -23.7 %, clj fib -9.2 %, assoc -8.7 %,
      tak -5.8 %, py/js within 1 %; 680/680 ctest and ASan.
      [x] Runtime fixes on local branches, measured (same 2.14.7 lib):
      protoPython STORE_ATTR write probe -38.9 % (f0162c45), protoJS
      put_field -11.3 % (8b20caf3d), protoClojure PUSH_VAR -4.2 % fib
      (fe46927), protoScala list_ops Long fold (6f3baa5e).  Not pushed.
      [x] Runtime READMEs: protoCore 2.14.7 paragraphs (local commits on
      main/master, not pushed).
      [ ] Decide: merge the slot stack; merge the runtime branches; turn
      on the adaptive heap by default in protoJS.
      [ ] Next per-context costs: protoScala's call path (copy ~9,600
      cycles), ReturnReference per returned cell.
- [x] 10. Design the CAD demonstrator (docs/specs/2026-10-19-cad-versioned-model-demonstrator.md): one editor and several readers
      needing consistent versions; protoCore snapshots against an honest
      Java solution (ReadWriteLock / deep copy per version); measure reader
      latency under writes, memory per version, code needed for correctness.

# Adaptive heap calibration (fix/adaptive-heap-calibration, 2.10.1)

Problem at release (2.10.0): on a fast allocator with a 1 M-cell live set S
reached ~20 x L (1.2 GB against 672 MB under the 640 MB fixed limit).
Acceptance: peak RSS <= today's fixed policy, wall time within +5 %, no OOM
where today succeeds, bounded convergence; otherwise report the frontier.

- [x] 1. PROTOCORE_ADAPTIVE_HEAP=1 diagnostic switch (+ fixed-limit trace
      lines); measured runtime binaries against a dev library via
      LD_LIBRARY_PATH (ldd-checked).
- [x] 2. Workload matrix harness (scratch): protoCore benchmark 0/100k/1M/5M,
      protoST, protoPython, protoClojure, protoScala, protoJS (copy of the
      binary) structures + probe; self-verifying; MemoryMax scopes.
- [x] 3. Candidates measured: rate-aware target (cycle time and mark time),
      cap with a consecutive-pressure override, pure live cap, early wake on
      swept chunks, k_live 2/3/4, S0 32/128/256 MiB, trigger 0.5/0.75/0.9,
      p_high 0.2 with g 1.25.
- [x] 4. Law: k_live 3, k_cap 8 (pure cap), S0 128 MiB, trigger 0.75;
      unit tests rewritten, fast-allocator integration test (RED on 2.10.0:
      S = 30.2 M vs cap 10.4 M), storm test reformulated (settles: calm or
      cap), steady check loosened to half the garbage (measured 13.6 %).
- [x] 5. Final matrix (3 runs), report, spec section 7, docs.
- [x] 6. Local: Release 579/579 (clock-dependent included), ASan 570/570 and
      TSan 570/570 (clock-dependent excluded, as CI; 0 TSan reports).  CI on
      the branch: CI 37102700639 green; Cross-platform 37102703169 green on
      its second attempt (first: see review).
- [ ] 7. Merge to master, tag v2.10.1, GitHub release with the Linux .deb.

## Review
- The 2.10.0 runaway was not an equilibrium: the stall that grew S was the
  collector's sweep throughput (cycle time grows with S), so the trace's
  "settles at L + 2 x rate x Tc" was the program ending.  Lesson: before
  reading a trace's last value as a fixed point, check that the quantity
  driving it (here Tc) does not scale with the controlled variable.
- No setting met both acceptance criteria everywhere; the frontier is in the
  report.  The residual time cost is the single-threaded sweep (protoJS).
- Cross-platform attempt 1 failed on macOS arm64 in
  GCRootScope.AllocationDuringConcurrentMarkIsSafe (gThreadErrors = 1): a
  fixed-limit test whose code path this branch does not change; it passed on
  re-run and in 40 local runs.  A rare GC-correctness failure under
  concurrent mark on arm64, pre-existing as far as can be told: open, to be
  investigated separately.


# Adaptive heap controller (feature/adaptive-heap, 2.10.0)

Spec: docs/specs/2026-10-02-adaptive-heap-controller-design.md (approved
2026-10-02; section 6 = implementation decisions).

- [x] 1. Control law as a pure function + unit tests (AdaptiveHeapLaw.*).
- [x] 2. Limits detection: cgroup v1/v2 from an injectable root, job object,
      sysctl; default H; INT_MAX clamp (AdaptiveHeapLimits.*, AdaptiveHeapCgroup.*).
- [x] 3. Side-structure state, P/T/L measurement, S applied at cycle end,
      process budget across spaces, OOM rule under the controller.
- [x] 4. Cycle at S without a waiter (CycleStartsAtSoftLimit... RED->GREEN).
- [x] 5. Pacing at half the headroom; checkpoint soft wait; completion-based
      waits (found by tracing: S ran away to 20 M cells without them).
- [x] 6. Teardown deadlock with several spaces (MultiSpaceTeardown RED 3/3 -> GREEN).
- [x] 7. Conformance cases restore the controller (self-check RED -> GREEN).
- [x] 8. Local: Release 570/570; ASan and TSan suites; six benchmarks
      (instructions +0.00 %); adaptive_heap_benchmark vs fixed 640 MB.
- [x] 9. Docs, CHANGELOG, version 2.10.0.
- [ ] 10. CI green on the branch, merge, tag, release.

## Review
- The literal trigger of the design (a cycle only when the heap reaches S)
  makes every cycle a full stall and S runs away; pacing fixed it.  Recorded
  in the spec, section 6.
- Fast allocators settle at S = L + 2 x rate x cycle time, not
  k_live x L + S0: the expectation in section 4 was corrected with numbers.

# Global mutable table (feature/global-mutable-table)

Spec: docs/GLOBAL_MUTABLE_TABLE.md. Decision by the author 2026-09-29: global
table, every space marks it, serialized cycles, implement completely now.

- [x] 1. A thread shared by several spaces answers every member space's
      stop-the-world and leaves every quorum when it blocks
      (core/MultiSpace.cpp; MultiSpaceThreadTests RED->GREEN; ctest 501/501).
- [x] 2. Serialized collection cycles (process-wide cycle token; CollectionCyclesOfDifferentSpacesNeverOverlap RED (2 at once) -> GREEN; ctest 502/502).
- [x] 3. Global table + refs carrying the space id; every space marks it (3 GlobalMutableTable tests RED->GREEN; 2 internal tests now read globalMutableShards; ctest 506/506 excluding the step-4/6 tests).
- [x] 4. Deferred reclamation behind a grace period when several spaces are live (AValueHeldByAnotherSpacesThreadSurvivesUntilItsSafepoint RED: 302,398 corrupt reads -> GREEN; ctest 508/508).
- [x] 5. Process-wide cache epoch (multispace::gcEpoch), cleared at quiescent points (folded into 4).
- [x] 6. Purge of a destroyed space's entries (EntriesOfADestroyedSpaceArePurged RED 100 -> GREEN 0; ctest 509/509).
- [x] 7. ASan: multi-space tests clean; ThreadCacheSlotFlipsDuringMark misses its 100-cycles-in-4-s bar under ASan on master too (43-58). TSan: 0 reports in the multi-space tests after fixing 4 pre-existing races. Single-space benchmarks (6, perf stat -r 3, interleaved vs master): no regression.
- [x] 8. Docs (GLOBAL_MUTABLE_TABLE, GarbageCollector, MemoryModel, MODULE_DISCOVERY, DESIGN), CHANGELOG.
- [x] 9. protoST 1041/1041 and protoScala 2313/2313 against it (ldd-verified); protoScala interop 8/8 incl. the K4 read-through-caller test, which fails on installed 2.5.0.

## Rulings
- The cross-space cooperative stop-the-world of the first draft is replaced by
  epoch-based reclamation: each space adopts the constructing thread as its
  main thread, so a joint stop-the-world cannot complete while that thread is
  parked in another space. Cost if wrong: longer grace waits, no correctness loss.
- Grace period is quiescent-state based (safepoints outside critical sections,
  parks, unmanaged regions), not per-operation epochs: a safepoint is where the
  stop-the-world already assumes no cell is held only in C++ locals, so no table
  operation needs an announcement and nothing is added to the lookup paths.
  Cost if wrong: a thread that never reaches a safepoint delays another space's
  reclamation -- the same thread already delays its own space's stop-the-world.
- Caches are cleared at the first quiescent point after a new process epoch,
  not checked at lookup: the grace period guarantees every thread passes one
  before any freed cell is reused. Zero cost on the lookup path.

## String handle points at its rope root (3.2.0, branch feature/string-intern)

Goal: drop the `ProtoStringImplementation` header cell. A heap string handle
(tag 6, symbol tag 22: unchanged, `isStringTagFast` is inlined in embedders)
points directly at its rope root, a `StringLeafNode` or `StringInternalNode`.
A string of one leaf is ONE cell; every heap string saves one cell.

- [x] Both node types carry `node_kind` as their first data member (offset 16,
      right after `Cell`); the handle reader re-tags the root 23/24 from it.
      A test checks the offset on real objects; debug builds assert it
      against `getType()`.
- [x] Leaf layout: node_kind, byte_count, char_count, payload, content_hash.
      Payload array 36 bytes; MAX_PAYLOAD stays 32 in step 1 (no shape change).
- [x] Replace `ProtoStringImplementation` by root functions
      (`heapStringRoot`, `heapStringFromRoot`, `buildRopeFromUTF8`);
      remove dead `internString` / `StringInternSet`.
- [x] SymbolTable, ProtoObject::asList, tests (StringBuild, GlobalInterning,
      test_string) on the root API.
- [x] Cell-count test: 7..32-byte string = 1 cell; 33..64 = 3 cells.
- [x] ctest green; commit.
- [x] Step 2: MAX_PAYLOAD 32 -> 36, goldens' rope shapes updated; ctest; commit.
- [x] Docs: DESIGN.md string tiers, CHANGELOG.

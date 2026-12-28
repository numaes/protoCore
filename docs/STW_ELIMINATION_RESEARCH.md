# Research Note — Bounding the Stop-The-World GC Pause

> **Status: PARTIALLY IMPLEMENTED.**
>
> One specific step described in this note — moving the mark phase
> OUT of the Stop-The-World window via a per-cycle snapshot of the
> mutable-shard table — **is now implemented and tested** as of
> 2026-05-30.  See § 13 below and
> [`GarbageCollector.md`](./GarbageCollector.md) § "Concurrent Mark
> Without Barriers" for the as-built design.  The implementation
> closed the no-barrier path that §§ 5-6 of this note had concluded
> required Dijkstra or SATB write barriers; § 13 explains why that
> conclusion was conditioned on an assumption (dispersed mutability)
> that does not hold in protoCore.
>
> The broader directions in this note — fully eliminating residual
> pauses, parallel root scan, ZGC-style colored references — remain
> **research only, not approved for implementation**.  Read this
> before considering further concurrent-mark work.  The traps
> described here are subtle and the consequences of getting them
> wrong are silent use-after-free in production.
>
> **Honesty disclaimer.** An earlier draft of this note used phrases
> like "zero STW" and "fully concurrent with zero coordination". That was
> overstated. No production GC achieves true zero pause — ZGC,
> Shenandoah, and Go all retain short residual pauses for root snapshot
> initiation, mark fixpoint detection, and thread handshakes. Their real
> achievement is decoupling pause time from heap size and root-set size,
> not eliminating it. The recipe sketched here would land in the same
> category: shorter, bounded pauses — not zero. Section 12 lists what we
> explicitly **do not know** about the design.

---

## 1. Why This Note Exists

The current GC uses concurrent marking followed by a short cooperative
Stop-The-World (STW) phase to (a) snapshot roots consistently and
(b) finalize the mark before sweep. With the `UnmanagedScope` API now in
place across protoCore, protoST, protoPython, and protoJS, threads blocked
in syscalls no longer pin the STW quorum, so pauses are bounded by the
slowest *running* thread reaching its next allocation safepoint.

In practice this gives < 1 ms pauses on typical workloads — a very good
result for a general-purpose runtime. The question this note explores:
**can we restructure the GC so that the residual pause time is bounded
independently of heap size, root-set size, and thread count — landing in
the same category as ZGC / Shenandoah / Go?**

Note the framing. Not "zero STW" — no production GC achieves that. The
realistic target is:

- Pause time **O(1)** in heap size, root-set size, and thread count
  (today our cooperative quorum is O(running threads × time to reach
  next safepoint), which is small in absolute terms but not bounded by
  design).
- Most mutator work runs concurrently with collection, including
  the bulk of marking, sweeping, and freelist refill.
- Residual pauses remain — for initial root scan, mark termination
  detection, thread-list synchronization, and finalization — but each
  one is a fixed-cost operation, not a scan over user data.

The cost, as this note documents, is non-trivial and the failure mode is
catastrophic. Hence: research, not implementation.

---

## 2. Why Immutability Seems to Eliminate the Problem

protoCore's central design property is **structural immutability**: every
`ProtoList`, `ProtoTuple`, `ProtoString`, `ProtoSparseList`, etc. is
immutable. Any "modification" returns a new structurally-shared version.
Combined with per-thread allocation arenas, this creates the appearance
that concurrent GC should be cheap:

- No write barriers in the classical sense — fields of immutable Cells
  never change after construction.
- The snapshot-at-the-beginning is gratis: old Cells *are* the snapshot.
- Per-thread arenas localize 90-95% of all allocations away from any
  shared region that would need coordinated collection.

This intuition is partially correct but **incomplete**.

---

## 3. The One Mutable Slot

protoCore is not pure-immutable. Every mutable Object instance carries
**exactly one mutable field**: a pointer to its current internal
`SparseList` of attributes. When client code calls
`obj->setAttribute(ctx, k, v)`, the runtime:

1. Allocates a new `SparseList` `S'` that contains `k → v` plus all
   previous bindings (structurally shared with the old one).
2. Atomically swaps `obj->internal_ptr` from `S_old` to `S'`.

That single atomic swap is the *only* point in the system where a
reachable graph mutates. Everything else allocates and discards.

That single point is sufficient to break concurrent mark.

---

## 4. The Race That Breaks Naïve Concurrent Mark

Setup (no thread creation, no cross-thread send required):

- GC initiates concurrent mark. Thread set = {T1, T2}.
- A shared mutable Object `S` is reachable from a global root.
  `S.internal = S_old`. `S_old` contains no reference to a fresh Cell `X`.
- T1 has, inside its current `ProtoContext` `C1`, a local `L1 = X`.
  No one else holds `X`.

The catastrophic interleaving:

```
1. GC visits the global root → reaches S → marks S black.
   Reads S.internal = S_old → marks S_old (which has no reference to X).
2. GC has not yet reached T1's roots.
3. T1 executes:   S.setAttribute("f", X)
                    → allocates SparseList S' (contains f→X)
                    → atomic swap:  S.internal_ptr : S_old → S'
4. T1 returns from the current method.  C1 is closed/popped.
   The local L1 is gone.
5. GC visits T1's roots.  C1 no longer exists.  X is not anywhere.
6. GC completes mark.  X is white.
7. GC frees X.
8. Future access to S.f → use-after-free.
```

X is reachable in the final graph (`root → S → S' → X`) but was never
visited by the GC because:

- `S` was scanned *before* the swap (saw `S_old`, not `S'`).
- `S'` was allocated *after* `S` was scanned and was never visited.
- `T1` no longer held `X` in `C1` when the GC reached it.

This is a textbook **incremental update violation** of the tricolor
invariant: a black object (`S`) was allowed to acquire a pointer to a
white object (`X`, via the new `S'`) without the GC being informed.

It requires no thread creation, no cross-thread message, no exotic
condition. It requires only that the graph mutate during mark. Which,
on any nontrivial workload, happens constantly.

**This is why handshake-on-thread-lifecycle alone is insufficient.**

---

## 5. The Minimum Viable Recipe for STW-Free Mark

To preserve the tricolor invariant without a global STW, three
mechanisms must work together. Any one of them missing reintroduces the
race above (or a variant).

### 5.1 Thread Lifecycle Handshake

Threads created during an active mark must register themselves with the
GC before allocating, so their roots are scanned before mark closes.
The thread list itself must be a versioned immutable structure with
CAS-append.

- Fast path (no GC active): plain CAS-append, no cost.
- Slow path (GC active): thread enters `pending_scan@epoch_N` state and
  blocks briefly while the GC drains its initial root set.

This is what HotSpot does with `Threads_lock` during VM operations and
what ZGC does with its thread handshake protocol — implemented
lock-free here using a CAS-published thread list and an epoch counter.

### 5.2 Write Barrier on the One Mutable Slot

The atomic swap inside `Object::setAttribute` (the only graph-mutating
operation in the entire runtime) must inform the GC when it occurs
during mark.

```cpp
void Object::swapInternal(SparseList* newSL) {
    SparseList* old = internal_.exchange(newSL,
                                          std::memory_order_acq_rel);
    // Slow path: only during concurrent mark
    if (__builtin_expect(gc->markActive(), 0)) {
        gc->markGray(newSL);   // ensure newSL gets traversed
    }
}
```

This is a Dijkstra-style incremental-update barrier. Cost estimates
(**not measured on protoCore — extrapolated from similar systems and
microarchitectural reasoning; could be wrong by a factor of 2-5 either
direction**):

- GC inactive (~95% of wall time): one relaxed load + well-predicted
  branch. Roughly ~1-2 ns on a modern x86. Could be worse under cache
  pressure or branch-prediction failure in real workloads. We have not
  measured this.
- GC active: one atomic push to a thread-local mark queue.
  Roughly ~10-20 ns. Subject to queue contention if mutators outpace
  the collector; the practical upper bound depends on queue design and
  mutator-vs-collector ratio, neither of which we have characterized.

**The architectural payoff of immutability is not the elimination of
write barriers — it is their compression to a single audit-able choke
point.** CLR and JVM must instrument every `obj.field = x` site in the
generated code. protoCore needs to instrument exactly one C++ function.
This is ~100× less instrumented surface, and the entire correctness
argument fits on one page.

### 5.3 Allocation Barrier

Cells allocated during mark are marked black at construction time. The
*assumption* is: a Cell cannot be reachable from anything outside the
allocating thread until it is explicitly published (via field
installation, message send, return value, etc.), so it is safe to
treat it as live for the duration of the current GC cycle.

This assumption needs to be verified against every code path that
constructs a Cell:

- Normal `new(ctx) Cell` from interpreter/native: clearly safe.
- FFI/HPy paths in protoPython: a native extension could in principle
  expose a freshly-allocated Cell via a non-Proto mechanism before
  publication. Needs audit.
- QuickJS bridge in protoJS: GCBridge already mediates this, but the
  exact invariants need to be re-checked under concurrent mark.
- ProtoExternalPointer construction and adoption: needs audit.
- Any path that hands a Cell to a `std::thread` or thread pool worker
  outside the protoCore-managed set: needs explicit handling.

If any of these paths can publish a Cell without going through a
barrier that the GC observes, the allocation barrier is unsound. We
have not done this audit.

Mechanically, this is a one-store change to `new(ctx) Cell` — set the
mark bit in the header inline. Already on the allocation hot path,
already touching the header. The cost is trivial. The correctness
argument is not.

### Combined Invariant — and Its Limits

With (5.1) + (5.2) + (5.3) all in place, the tricolor invariant holds
*for the cells in the heap*:

- No black-to-white edge can exist: either the write barrier promotes
  the target to gray (5.2), or the target was born black (5.3), or the
  target's owning thread will be scanned (5.1).
- The mark queue is non-empty as long as graph mutation introduces new
  references, and empty when the graph reaches a fixed point.

What is **not** eliminated:

- **Initial root snapshot.** Before mark can start, the GC must
  publish "mark active = true, epoch = N" and ensure every thread
  observes that publication before it touches the write barrier path.
  This requires a memory-fence handshake with every active thread —
  a short, fixed-cost synchronization that is not strictly zero. ZGC
  pays this as a sub-microsecond fence; we would pay similar.

- **Termination detection.** Determining that the mark queue is
  globally empty across N thread-local queues is a distributed
  termination problem. The naïve solution (one global atomic counter
  of "queued items") is a contention hotspot. The sophisticated
  solutions (Dijkstra-Scholten, Mattern's four-counter, wave
  propagation) have non-trivial constant factors. The pragmatic
  shortcut is to admit a *short* final-mark STW to confirm fixpoint —
  bounded by the mark queue size, not by heap size. This is what most
  real concurrent collectors actually do, including ZGC. It is not
  zero pause.

- **Sweep coordination.** Sweep is in principle concurrent because
  inmutable Cells can be safely freed when no live mark reaches them.
  But the freelist refill path (per-thread arena getting fresh
  blocks) coordinates with the global free pool — another point
  where contention can spike.

Calling the result "STW-free" would be inaccurate. Calling it
"pause time bounded by O(thread count) rather than O(heap size)"
is accurate.

---

## 6. What This Buys You

If implemented correctly:

- **Pause time decoupled from heap size and root-set size.** Today's
  cooperative-quorum STW is bounded by the slowest running thread
  reaching its next allocation safepoint, which is small in absolute
  terms (sub-ms typical) but is not architecturally bounded — a
  pathological loop without allocations could in principle extend it.
  Under the proposed design, residual pauses are fixed-cost
  operations (root snapshot fence, termination fixpoint) that do not
  scan user data. This is the same category of guarantee that ZGC and
  Shenandoah provide.

- **Better scaling at high thread counts.** Currently a 64-thread
  system has 64 cooperative safepoints to coordinate on every
  collection; the cost grows roughly linearly. Under the proposed
  design that coordination is amortized — mutators run mostly
  uninhibited, and the GC drains its mark queues in parallel.

- **Realtime-friendlier — but not realtime.** A thread with strict
  latency requirements (audio frame, game tick) could run with
  better-bounded tail latency inside a protoCore process that is also
  doing heavy batch work. It still pays the residual pauses; "hard
  realtime" remains the domain of non-GC'd runtimes.

Compared to ZGC / Shenandoah / Go, the *qualitative* result is
similar — bounded pauses decoupled from heap size. The protoCore
advantage is **implementation surface**: the write barrier lives in
one C++ function (`Object::swapInternal`) rather than being injected
by the compiler into every field write site. This is a real
maintainability win, but it is not a different category of
performance guarantee.

---

## 7. What This Costs You

Six categories of cost, in roughly increasing severity:

1. **Per-Cell header**: one bit for mark color (already present),
   possibly one extra for "born during mark epoch N".

2. **One atomic operation per `setAttribute`** when GC is inactive
   (a relaxed load + predicted branch). When GC is active, one atomic
   push to a thread-local mark queue per `setAttribute`. Mark windows
   are typically a small fraction of wall time.

3. **Thread spawn slow path** during active GC: low-microsecond
   coordination cost on a rare event.

4. **GC implementation complexity**: roughly 2-3× the code size of the
   current STW GC. The correctness argument involves the tricolor
   invariant across mutator/collector interleaving — every subtle bug
   here surfaces as silent use-after-free in production, typically
   minutes-to-hours after the actual race.

5. **Debugging**: concurrent GC bugs are among the hardest in systems
   programming. They are non-reproducible, timing-dependent, and
   typically manifest as corruption far from the cause.

6. **Backpressure on the mark queue**: if mutators outpace the GC's
   ability to drain the queue, memory grows unboundedly. The mitigation
   ("slow mutators when queue is full") reintroduces a form of pausing
   that is harder to bound than the STW we eliminated.

---

## 8. Risk Assessment

| Risk | Severity | Mitigation |
|------|----------|------------|
| Tricolor invariant violation → UAF | **Catastrophic, silent** | Exhaustive concurrent-mark test harness with deterministic interleaving (e.g., Lincheck-style or model-checked). Not optional. |
| Mark queue starvation under mutator pressure | High | Adaptive mutator throttling. Reintroduces partial pause. |
| Bugs surfacing only at high core counts | High | Test on 64+ core hardware regularly. CI on AWS metal instances. |
| Implementation complexity overwhelms maintenance | Medium | Single owner, single-purpose module, exhaustive comments. |
| Performance regression on small workloads | Low | Conditional via `ProtoSpace::setConcurrentMark(true)`; default off until proven. |

The **catastrophic-silent** failure mode is the dominant concern. STW
GC is wrong-or-right — a bug in STW marking produces immediate, loud,
reproducible crashes. Concurrent GC can be subtly wrong for months
before a customer's production traffic finally hits the racy
interleaving.

---

## 8a. What We Don't Know

This is the section that matters most. The design above is a sketch
informed by knowledge of how ZGC, Shenandoah, Go, and the multi-core
OCaml GC work. It is **not** based on measurements of protoCore or
on a prototype. Before any of this is implemented, the following
unknowns must be characterized:

1. **The actual cost of the write barrier on `setAttribute`.**
   The "~1-2 ns when inactive" estimate is from microarchitectural
   reasoning. Real workloads have cache pressure, branch-prediction
   misses, and surrounding-code interactions that could change this
   by a factor of 2-5. **We have not measured.** A prototype must be
   built and benchmarked on representative workloads (protoPython
   geomean benchmarks, protoJS test262, protoST mt100k) before any
   commitment.

2. **Mark queue contention under realistic mutator load.** A single
   shared queue is a contention nightmare. Per-thread queues are
   simpler but introduce termination-detection complexity. The right
   choice depends on `setAttribute`-rate × `mark window` density,
   which we have not measured.

3. **Termination-detection cost in practice.** The literature offers
   several algorithms (Dijkstra-Scholten, four-counter, wave); each
   has constant factors. The cost of the pragmatic shortcut
   ("short final-mark STW") depends on mark queue depth at fixpoint,
   which depends on mutator behavior — also unmeasured.

4. **Whether the "born during mark = black" assumption holds across
   every code path.** Section 5.3 lists the audit surface. Until
   that audit is done, the assumption is unverified.

5. **The interaction with `UnmanagedScope`.** A thread that enters
   `UnmanagedScope`, performs a syscall, returns, and only *then*
   touches a stale `ProtoObject*` it held before the scope — that is
   already forbidden by the contract, but under concurrent mark a
   *correct* unmanaged scope still raises subtler questions: does the
   write barrier need to fire when the thread returns to managed and
   resumes graph mutation? Probably not (any newly created references
   would go through the barrier), but the argument has not been
   formalized.

6. **The interaction with thread-local arena freelists.** The current
   per-thread arena allocator interacts with the global free pool via
   `getFreeCells`. Under concurrent sweep, the global free pool is
   being mutated by the GC while threads are pulling from it. The
   lock-free coordination here is non-trivial and has not been
   designed.

7. **Worst-case behavior at high thread counts (64+, 256+ cores).**
   We have not stress-tested even the current STW design at these
   counts beyond what fits in CI. The proposed design has more
   coordination points; whether they degrade gracefully or
   pathologically is unknown.

8. **Memory overhead.** Cells born black during mark stay black until
   the next cycle, even if they become garbage immediately. This
   wastes memory proportional to allocation rate × mark window
   duration. The actual cost depends on workload — unmeasured.

9. **The cost of getting it wrong.** A bug in concurrent mark
   manifests as use-after-free, typically far in space and time from
   the actual race. We have no estimate of mean-time-to-detection in
   our test infrastructure. ZGC took multiple years and many JDK
   releases to stabilize; we have far fewer engineering resources.

10. **Whether the structural-sharing patterns in real protoCore
    workloads create hot Cells** that become contention points on
    the mark queue. A widely-shared prototype object mutated
    frequently under concurrent mark is a worst case. Unmeasured.

**The proper response to this list is not "we'll figure it out
during implementation". It is "build the deterministic test
harness and measure the inactive-path cost on a prototype first;
if the numbers do not survive contact with reality, the entire
plan is wrong and we save 6-12 months."**

---

## 8b. The Ecosystem Maintenance Problem

Section 8a covered what we do not know about the *runtime*. This
section covers a different — and arguably more dangerous — class of
unknown: **how the correctness of a concurrent GC is maintained over
time, across an ecosystem of code that the core team does not
control**.

This is not a benchmarkable property. It is an organizational and
social property. It is what ultimately kills concurrent-GC designs
that pass every technical review.

### How Java/ZGC actually survives this

ZGC has been running in production at Oracle, Cassandra, Netflix, and
hundreds of other shops for years now. The barrier-correctness story
is not "Oracle reviews every JNI driver in the world". It is a
four-layer defence:

1. **API contract**. Native code accesses Java objects through JNI
   accessor functions (`GetIntField`, `GetObjectField`, …) which
   themselves contain the barriers. Raw pointer access is gated
   behind `sun.misc.Unsafe` / `jdk.internal.misc.Unsafe` — explicitly
   named to discourage use. The contract is "stay inside the API; if
   you escape, you are on your own."

2. **Pointer coloring** — this is the secret weapon. ZGC uses
   multi-mapping of virtual addresses with metadata bits encoded in
   pointer tags (`marked0`, `marked1`, `remapped`). A stale pointer
   stashed by native code, used after a GC cycle, points to a
   virtual address that *does not map to the right physical page*.
   The CPU faults immediately. The fault handler can either repair
   the pointer transparently or, for genuine violations, surface a
   loud crash.

   **This converts the failure mode from silent UAF to immediate
   SIGSEGV.** That is the single most important property ZGC
   provides on the ecosystem-safety axis. Without it, ZGC would be
   unmaintainable at scale.

3. **In-tree testing**. Oracle / OpenJDK exhaustively tests its own
   native code (AWT, NIO, JFR, crypto providers, the GC itself —
   roughly 500K lines of C/C++) with ZGC active. That is the part
   the core team owns.

4. **Reactive ecosystem triage**. When Netty 4.1.x exhibits crashes
   under ZGC, Oracle does not debug Netty. The Netty team debugs it,
   with Oracle's assistance on runtime questions. The ecosystem
   absorbs the bug-finding cost — because it can, because workarounds
   exist (revert to G1), and because the institutional weight of
   "JVM + Oracle + 25 years" makes the investment worthwhile for
   library maintainers.

The result: a vast distributed maintenance effort, mediated by API
contracts and hardware tricks, where the runtime team handles only
their own code and the ecosystem absorbs the rest. It works, but
only because every one of those four layers exists.

### Where protoCore stands on each layer

| Layer | Java/ZGC | protoCore today |
|---|---|---|
| API contract for extensions | JNI, ~25 years of documentation and habits | None formalized for raw C++ extensions; HPy mediates protoPython, GCBridge mediates protoJS, nothing mediates direct C++ embedders |
| Hardware trick that converts violations to loud crashes | Pointer coloring (multi-mapping) | **None.** ProtoObject* is a plain pointer to an aligned Cell. A stale pointer after concurrent sweep reads stale data silently. |
| In-tree test coverage | 500K LOC under continuous testing | Tests cover protoCore + protoJS + protoPython + protoST, but the concurrent-mark interleaving space is not exercised at all |
| Reactive ecosystem triage | Hundreds of paid maintainers across major libraries | Effectively the project lead. The ecosystem to absorb bugs does not yet exist. |

**The pointer-coloring row is the dangerous one.** Even if every
other layer were equivalent, the absence of a hardware-level
violation detector means concurrent-mark bugs in protoCore would
manifest as silent corruption rather than loud crashes. The Java
ecosystem survives 25 years of native-code drift partly because
the runtime literally cannot be silently violated — the CPU enforces
correctness. protoCore would have to enforce correctness through
code review alone, against an ecosystem that does not yet exist and
which would grow with no institutional protection.

### Specific failure modes we would inherit

When a third-party C++ extension to protoCore eventually exists,
the following patterns become silent bugs under concurrent mark:

- Stashing a `ProtoObject*` in a C++ static or heap-allocated
  registry not tracked by `ProtoRootSet`. Today this is documented
  as wrong but works most of the time; under concurrent mark it
  becomes a UAF whenever the GC cycle completes between stash and
  use.
- Spawning a `std::thread` and passing it a `ProtoObject*` without
  registering the thread with protoCore. Today protoCore does not
  see this thread (so STW does not wait for it, which is fine);
  under concurrent mark, the GC may sweep the referenced Cell while
  the thread holds the pointer.
- Caching a pointer inside an `UnmanagedScope` and dereferencing it
  after returning to managed. This is *already* forbidden by the
  contract, but today it is a "probably works" violation; under
  concurrent mark it becomes a guaranteed UAF if the GC cycles
  through that Cell during the scope.
- Using `ProtoExternalPointer` finalizers that access other
  `ProtoObject*` instances. Finalizers run in unspecified contexts;
  under concurrent mark, the references they hold may be
  mid-collection.

Each of these is fixable in code review *if* the reviewer knows to
look for it *and* if the violation is in the core team's own code.
Neither condition holds at scale.

### Possible mitigations — none free

1. **Mandate `ProtoObject*` access only through accessor functions**
   (analogous to JNI). Forbid raw field access. Cost: massive API
   surface change, breaks every existing protoCore extension,
   probably ~15-30% performance regression on hot paths because
   accessor functions cannot be inlined across the C++ boundary as
   freely as raw pointers can. This is a different language, in
   effect.

2. **Add a software equivalent of pointer coloring.** Embed a
   "color" in the low bits of `ProtoObject*` (since Cells are 64-byte
   aligned, low 6 bits are free). On every barrier-going access,
   check the color matches the current GC epoch; mismatched means
   stale, fault loudly. Cost: every accessor function (or every
   user-side access) pays the color check. Loses some of the
   "one-function barrier" elegance the design relies on. Closer to
   ZGC's read-barrier model but in software.

3. **Forbid concurrent mark entirely while the ecosystem is small.**
   The current STW design is in fact the best fit for protoCore's
   maturity level. Once there is a real ecosystem and real users
   pushing the boundary, the ecosystem itself becomes the triage
   capacity needed to support a riskier GC design. Until then,
   keep the simpler model.

The third option is, today, the only honest answer.

### What this section adds to the decision framework

Beyond what Section 10 already requires (workload demonstration,
prototype measurement, deterministic test harness, code-path audit),
implementing concurrent mark would also require:

- A formalized API contract for C++ extensions, with clear rules
  about pointer lifetimes and barrier obligations.
- A hardware-or-software mechanism to convert violations of that
  contract into loud failures rather than silent corruption.
- A triage capacity — paid maintainers, an active user base,
  reproducible bug-report infrastructure — sufficient to handle the
  ecosystem-discovered bugs that will inevitably surface.

The first two are engineering work. The third is something the
project either has or does not. Today protoCore does not, and
**that alone is sufficient reason to keep the current STW design.**

The technical attractiveness of concurrent mark is real. The
organizational prerequisites to ship it safely are not yet in place.
This is not a flaw of protoCore — it is the default state of any
small project. ZGC required Oracle. Shenandoah required Red Hat.
Concurrent GC has a institutional-scale floor below which it is not
safely deployable.

---

## 9. Open Questions for Future Investigation

1. **Mark queue design**: per-thread MPSC queues drained by the GC
   thread? Per-thread SPSC into a single MPMC? Lock-free Treiber stack?
   The choice has measurable impact on the slow-path cost.

2. **Termination detection**: distributed termination of mark across N
   thread queues is its own subfield. Dijkstra-Scholten? Mattern's
   four-counter? Or simpler: quiesce all threads briefly at the end
   (admitting a short final-mark STW to confirm fixpoint) — this is
   what ZGC and Shenandoah actually do in practice, and it is the most
   honest baseline assumption. The "purely concurrent termination"
   variants are theoretically elegant but their constant factors at
   real thread counts and queue depths are not well-characterized in
   the literature, let alone in protoCore-shaped workloads.

3. **Allocation pressure during mark**: cells born black during mark
   stay black until the next cycle, even if they become garbage
   quickly. Wastes some memory. Quantify on realistic workloads.

4. **Interaction with `UnmanagedScope`**: a thread inside `UnmanagedScope`
   is invisible to the STW quorum *and* to the concurrent mark. When
   it returns, its newly-mutated state (if any) needs to be reconciled
   with the in-progress mark. Probably fine — `UnmanagedScope` forbids
   ProtoObject access — but needs explicit specification.

5. **Compaction**: this entire design assumes non-moving GC. If we
   ever want compaction, add load barriers on every read (ZGC-style),
   which is a 5-10% read-path tax. Probably not worth it for protoCore.

6. **Generational extension**: cells born black during mark are a
   degenerate form of a young generation. A real generational design
   could amortize mark cost further. Worth quantifying.

---

## 10. Decision Framework

Before anyone starts implementing this:

1. **Identify a real user workload** where the current sub-millisecond
   STW is the bottleneck. Hard-realtime audio? HFT? A game engine with
   strict frame budgets? If no such workload exists, stop here.

2. **Quantify the current STW**: measure p50/p99/p999 pause times on
   that workload. If p999 < frame budget, stop here. Remember: the
   proposed design does not promise zero pause, only better-bounded
   pause. If the current p999 is already within budget, the proposed
   design buys nothing.

3. **Prototype 5.2 only** — write barrier on the single mutable slot,
   in inactive mode. Measure the inactive-path cost on
   `setAttribute`-heavy workloads (protoPython class instantiation,
   protoJS object construction, protoST message dispatch). If it
   exceeds ~2% geomean, the entire plan is too expensive and the
   priorities are wrong elsewhere.

4. **Complete the code-path audit from Section 5.3.** Every Cell
   construction site must be verified to either go through the
   allocation barrier or be provably unreachable from outside the
   allocating thread until explicit publication. Until this audit is
   done, the design is not even sound on paper.

5. **Build the deterministic concurrent-mark test harness first.**
   Not the implementation. The harness. If you cannot demonstrate that
   you can reproducibly trigger the race in section 4 with the *current*
   GC under instrumentation, you are not yet ready to write the fix.
   ZGC has model-checking infrastructure for exactly this reason — we
   would need analogous tooling.

6. **Only then proceed with the full design.**

---

## 10a. The Road Not Taken: BEAM-Style Heap Isolation

A reader familiar with Erlang or Elixir will notice that BEAM
(Erlang's runtime) solves the entire concurrent-GC problem in a way
that this note does not even consider as an option. It is worth
explaining why.

BEAM gives each process (its lightweight thread) **its own private
heap**, and **copies** every value sent between processes through a
message. Because no two processes ever share a pointer to the same
heap object, each process can collect its own heap independently,
with zero global coordination, no STW across processes, and no need
for write barriers. The GC is per-process, not per-runtime. The
worst-case pause time is bounded by *a single process's* heap size,
which is typically kilobytes.

This is genuinely elegant — and it is a different language.

The trade BEAM makes is that **every cross-process value is
duplicated**. Sending a 10 MB binary to another process either
copies 10 MB, or (in the modern optimization) heap-allocates a
reference-counted handle that is *not* GC-managed at all. There is
no structural sharing across processes. There cannot be — that is
precisely what makes the per-process GC sound.

protoCore made the opposite choice as a foundational property.
Structural sharing across threads is not an optimization, it is the
semantic model: a `ProtoList` constructed on thread T1 and referenced
from thread T17 is one list, not two; modifications return a new
version that shares almost all of its structure with the original
regardless of which thread does the modifying. This is what makes
`runInThread` cheap, what makes the protoST actor model not pay
serialization cost, and what makes protoPython's GIL-free design
viable at all.

**Reverting to BEAM-style isolation would not change the GC. It would
change the language semantics.** Every cross-thread send would copy.
Every shared prototype would have to be duplicated or special-cased.
Every immutable Cell — currently a freely-shared resource — would
become a per-thread artifact that other threads cannot see. The
performance characteristics, memory footprint, and programming model
all change.

That cost is paid in the application layer, not at the GC. It is
much harder to measure but much harder to undo. BEAM exists because
its designers chose to pay that cost upfront, in the name of fault
isolation and concurrent GC simplicity. protoCore exists because its
designer chose the opposite. Neither is wrong; they are different
projects.

The point of mentioning this here is not to argue against BEAM, but
to preempt a recurring proposal. Anyone reading this note in the
future who thinks "could we just do what Erlang does?" should
understand that the answer is *yes, but you would be building a
different runtime*. The STW-vs-concurrent discussion in this
document assumes that structural sharing across threads is preserved,
because that property is the project's starting axiom.

---

## 11. The Deepest Argument for Keeping STW: A Static Root Discipline

Sections 8a and 8b enumerated runtime unknowns and ecosystem
fragility. But the strongest argument against concurrent mark in
protoCore is none of those. It is structural, and it follows from the
immutability of Cells.

### The danger is not mutation. The danger is root visibility.

protoCore Cells are immutable. The single mutable slot
(`Object::internal_ptr`) discussed earlier is real but secondary —
it is not where most concurrent-GC bugs originate.

The actual hazard, in any tracing GC, is this: **a transient
reference held only in a non-root location while the collector
decides what is reachable**. If a `ProtoObject*` lives only in a
C++ local variable, a CPU register, or a function argument that
has not yet been stored into a root-visible slot, the GC does not
see it. If the GC sweeps while that transient is in flight, the
referenced Cell is freed. The next dereference is use-after-free.

This is not a protoCore-specific problem. It is the founding
hazard of every tracing GC ever built. The discipline that
neutralizes it — *root your transients before crossing into code
that may collect* — is the discipline behind JNI's local
references, CPython's `Py_INCREF`/`Py_DECREF`, Lua's stack-based
API, OCaml's `CAMLparam`/`CAMLlocal` macros, V8's `HandleScope`,
and HPy's `Tracker`.

### What STW gives the extension author: a static contract

In the current STW design, the discipline is reduced to a single
auditable rule:

> **Before any call into protoCore code that may allocate, ensure
> every transient `ProtoObject*` you hold is reachable from a
> root the GC sees** — typically a `ProtoContext` automatic local
> or an attribute of an already-rooted object.

That's it. That is the entire contract.

It works because **GC can only run at safepoints**, and safepoints
are at locations the author already knows: anywhere allocation may
happen. The author plans for those points by storing transients in
the `ProtoContext`'s automatic-locals area, which the GC's root scan
traverses. Between safepoints, transient `ProtoObject*` values may
live freely in C++ registers, locals, function arguments — the GC
will not look there, and the GC cannot fire there.

Two consequences follow:

1. **Code that does not touch protoCore needs zero discipline.**
   A C function calling `memcpy`, `sin`, `gettimeofday`, or any
   external library that does not interact with the protoCore
   runtime cannot trigger GC. No transients to root. Nothing to
   audit. This is *most* of the C code in any nontrivial extension.

2. **Code that does touch protoCore has a small, statically
   auditable rule.** The reviewer asks: "is every protoCore call in
   this function preceded by storing transients into ProtoContext
   locals?" That is a yes/no question answerable by reading the
   function in isolation. No need to reason about timing, thread
   counts, or GC-cycle interleaving.

### What concurrent mark destroys: the static contract itself

If the GC can run at any instruction — concurrently with mutator
execution — then the rule "root before calls that may allocate"
becomes meaningless, because *every* instruction is potentially a
GC-active window. A transient living in a C++ register between two
operations could be freed in the gap between those operations, even
though no protoCore code is being called between them.

The only way to recover correctness is to mediate every access:

- Read barriers on every dereference (ZGC's load barrier model)
- Or accessor functions that own the rooting (JNI's
  `GetObjectField` model)
- Or per-access handle scopes (V8's `HandleScope` model)

Each one of these is a *different language* for extension authors.
The simple "root before protoCore calls" rule is gone. In its
place: every operation on a `ProtoObject*` is now a call into a
gated, instrumented function. Performance suffers, ergonomics
suffer, and the audit surface explodes from "calls into protoCore"
to "every line of code that touches a ProtoObject*".

Write barriers (Section 5.2) are part of the cost. But they are
the *symptom*, not the disease. The disease is the loss of the
static contract.

### The architectural symmetry

protoCore's design choices form a coherent whole:

- **Immutable Cells** eliminate write barriers — except at the
  one mutable slot.
- **Per-thread arenas** localize allocation contention.
- **Cooperative STW with quorum** turns "concurrent execution +
  GC" into a series of mutator-safe intervals separated by short,
  bounded synchronizations.
- **`UnmanagedScope`** lets a thread cleanly opt out of the quorum
  during syscalls, with the contract that no `ProtoObject*` is
  touched while opted out.

Together, these give extension authors the simplest GC contract
in any general-purpose runtime: "root before protoCore calls;
don't touch ProtoObject* while in `UnmanagedScope`". Two rules.
Both auditable in isolation. Both enforceable by code review.

Concurrent mark would preserve immutability, preserve per-thread
arenas, even preserve the `UnmanagedScope` API. But it would
**destroy the static root-discipline contract**, which is the
foundation that makes the rest usable.

### The reframing of the entire research note

Sections 5 through 10 of this document analyzed concurrent mark
as if the question were "can we build it correctly?" The answer
is: yes, with effort, with humility, with verification
infrastructure protoCore does not yet have.

This section asks a different question: "even if we built it
correctly, what would we lose?" The answer is: **the simplest
GC contract any tracing runtime has ever offered to its
extension authors**. That contract is not an accident. It is a
direct consequence of the immutable-Cell + STW combination. Break
either side, and the contract goes with it.

The first question is about engineering effort. The second
question is about API consequences that the engineering does
not show on a benchmark. The second question is the one this
project should weigh.

---

## 12. Conclusion

A GC with pause time decoupled from heap size — in the same category
as ZGC, Shenandoah, and Go — is plausibly achievable in protoCore.
The single-mutable-slot architecture gives the write barrier a
genuinely simpler correctness story than any mainstream runtime can
offer: one C++ function instead of a compiler pass.

But "plausibly achievable" is doing a lot of work in that sentence,
and Section 8a lists what we don't know. The recipe is *sketched*,
not verified. The cost numbers are *estimated*, not measured. The
correctness argument covers the heap cells but residual pauses
remain (root snapshot fence, termination fixpoint, freelist refill
coordination) — and those are inherent, not engineering laziness.

What we should *not* claim, in either documentation or marketing,
is "zero STW" or "pause-free GC". No production runtime achieves
that. The honest claim, if this is ever implemented and validated,
is "pause time bounded by O(thread count), independent of heap
size or root-set size, with single-function write-barrier surface."

The reason this is research and not a plan is the **silent-failure
mode**. The current STW design is correct by construction. Replacing
it with a concurrent design that is "almost correct" is strictly
worse than the current state. Until there is (a) a demonstrated
workload need, (b) a verifiable correctness story with deterministic
tests, (c) measured cost numbers from a prototype, and
(d) the code-path audits from Section 5.3 completed — the right
answer is to keep the current GC.

Save this analysis. Revisit when a workload demands it. Approach
with humility: the engineering history of concurrent garbage
collection is littered with the silent crashes of designs that
"looked correct".

---

## 13. Update 2026-05-30 — Snapshot-at-STW Closes the No-Barrier Path

The conclusion in §§ 5-6 — that concurrent mark requires a Dijkstra
incremental-update or SATB-by-mutation write barrier — was implicitly
conditioned on a single assumption: **mutability dispersed across the
heap**.  In a runtime where every object slot can be CAS'd at any
time, the marker has no choice but to coordinate with every mutator
on every write.

**protoCore's architecture violates that assumption deliberately.**
All mutability is concentrated in `MUTABLE_ROOT_SHARDS = 256` shards.
Every mutating write goes through
`space->mutableRoot[mutable_ref % 256].compare_exchange_weak(...)`.
Cells themselves are immutable; the only state that can change is the
shard root pointer.

**A snapshot of those 256 shard roots is a complete snapshot of all
mutability in the system.**  It is takeable in 256 atomic reads under
STW, ~2 KB of storage, independent of heap size or live-object count.
With that snapshot:

  - The marker only ever consults `gcMutableSnapshot[]`, never the
    live `mutableRoot[]`.
  - The graph reachable through the snapshot is fully immutable
    (every Cell field is `const`-qualified after construction).
  - Workers may CAS-swap shards freely; the marker is oblivious.
  - No per-mutation overhead anywhere in the runtime — the snapshot
    replaces the barrier.

This is **SATB-by-snapshot** instead of SATB-by-barrier.  The classical
collectors (G1, Shenandoah, ZGC) materialize the snapshot incrementally
via per-write barrier traffic; protoCore materializes it once upfront
in a tiny table.  Same logical correctness; dramatically simpler
mechanism; the trade-off is *floating garbage bounded by one cycle*
(objects that died post-STW survive this cycle, reclaimed next).

### What this changes about the analysis in §§ 4–6

**§ 4 "The Race That Breaks Naïve Concurrent Mark"** — the race
construction is still correct.  What changes is the solution space:
the snapshot table closes the race at the source (the marker never
reads the live shard), so the Dijkstra write barrier on shard CAS
sketched in § 5.2 is **not** the only viable mechanism.

**§ 5.1 "Thread Lifecycle Handshake"** — still required for root
collection.  The STW handshake at the start of every cycle continues
to capture per-thread roots atomically.

**§ 5.2 "Write Barrier on the One Mutable Slot"** — **NOT required**.
The snapshot replaces it.  Per-CAS cost is zero.

**§ 5.3 "Allocation Barrier"** — **not required for the snapshot
discipline**.  Post-STW allocations land in per-thread arenas / young
chains, which are outside this cycle's `segmentsToProcess` and
therefore not candidates for sweep.  The existing young-chain
discipline (§ 11) carries the entire weight here.

**§ 6 "What This Buys You"** — the win is now realized in part: mark
runs outside STW, sweep already did.  Residual STW pause is
O(threads + 256), independent of heap size or live-object count.

**§ 11 "The Deepest Argument for Keeping STW: A Static Root
Discipline"** — **fully preserved**.  The snapshot mechanism does not
change the contract for extension authors.  The two rules from § 11
(pin transients in `ProtoContext` locals before any safepoint;
never mutate Cell fields outside the shard table) are exactly the
rules the snapshot mechanism relies on for soundness.  Embedders see
the same simple, auditable invariant.

### Cost
- 2 KB snapshot per cycle, captured under STW in microseconds (128 KB and
  tens of microseconds since 3.7.2, which has 16,384 shards).
- Floating garbage bounded by one cycle.
- STW pause is O(threads + 256), independent of heap size.
- No per-mutation overhead added by the collector. The write itself allocates
  a new version and a path copy: see "What a write costs" in
  GarbageCollector.md.

### What this DOES NOT close

The broader concerns this note raised remain research:

- **Fully eliminating residual STW pauses.**  The handshake +
  per-thread root scan + snapshot capture is still a STW window,
  even if its duration is bounded.  Eliminating it entirely
  requires parallel root scan or safepoint-driven incremental
  root collection — both substantial changes not addressed by
  the snapshot.
- **ZGC-style colored references.**  Not pursued.  protoCore's
  immutability + snapshot discipline closes the same correctness
  problem without the hardware-coloring complexity.
- **The ecosystem maintenance problem (§ 8b).**  Still relevant for
  any future barrier-based design.  Not relevant for the
  snapshot-only mark implemented here, because there is no barrier
  for an extension author to forget.
- **Multi-thread parallel mark.**  Not addressed.  The marker is
  still single-threaded, just concurrent with mutators.

### As-built
- Implemented in `core/ProtoSpace.cpp` (snapshot capture in Phase 2;
  Phase 3 resume moved before Phase 4 mark; snapshot cleared in
  new Phase 7) and `headers/protoCore.h` (new
  `gcMutableSnapshot[MUTABLE_ROOT_SHARDS]` field on `ProtoSpace`).
- Tested in `test/ConcurrentMarkSafetyTests.cpp`
  (`ConcurrentMarkSafety.MutationDuringMarkPreservesValues` and
  `ConcurrentMarkSafety.NoLostMutableReferences`).
- Cross-referenced in
  [`GarbageCollector.md`](./GarbageCollector.md) §
  "Concurrent Mark Without Barriers".

---

*Document originated from design discussion 2026-05-25.*
*Author of the race construction: project lead.*
*Author of the document: collaborator notes.*
*Status when written: STW + cooperative quorum + UnmanagedScope across
all three runtimes (protoST, protoPython, protoJS) is in place and
producing sub-millisecond pauses.*
*Revision 2026-05-25 (same day): corrected the "zero STW" claim
throughout — no production GC achieves zero pause; the realistic
target is bounded, decoupled pause time. Added Section 8a making
explicit what is unmeasured and unverified.*
*Revision 2026-05-30: added § 13 documenting the snapshot-at-STW
implementation that closes the no-barrier path for concurrent mark.
The conclusion in §§ 5-6 that "barriers are inevitable" was
conditioned on dispersed mutability — protoCore's concentrated
mutability in N shards allows snapshot-replaces-barrier instead.
Status banner updated from "RESEARCH ONLY" to "PARTIALLY
IMPLEMENTED": the mark-out-of-STW step is built and tested; the
broader STW elimination remains research.*

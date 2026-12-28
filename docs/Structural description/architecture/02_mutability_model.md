# Architecture Overview: The Mutability Model

This overview summarizes how protoCore supports mutable objects on top of immutable cells. [DESIGN.md](../../../DESIGN.md) §§ 3–4 and the dated design document [MUTABLE_SHARDING_AND_CACHE_REFACTOR.md](../../MUTABLE_SHARDING_AND_CACHE_REFACTOR.md) give the details.

## Identity and State

Every heap cell in protoCore is immutable after construction. An immutable object keeps its attributes in its own cell, and "changing" it returns a new object. A mutable object, created with `newObject(true)` or `newChild(context, true)`, is instead an identity: its cell carries a `mutable_ref` number, taken from a counter in `ProtoSpace`, and the cell itself never changes.

The current state of a mutable object, an immutable object holding its attributes, is stored outside the cell, in the space's `mutableRoot` table. Updating a mutable object publishes a new state for its `mutable_ref`; the object's cell is not written.

## The Sharded Table

The process-wide table `globalMutableShards` has `kMutableShards` = 16,384 shards, and a mutable object belongs to shard `mutableShardOf(mutable_ref)`. Each slot is a `std::atomic<ProtoSparseList*>`. The table is dense, because every collection copies it with the threads stopped, and the index places consecutive refs on different cache lines. The sparse list maps each `mutable_ref` in the shard to its current state.

## Compare-and-Swap Updates

An update such as `setAttribute` on a mutable object:

1. loads the current root of the object's shard;
2. builds a new sparse list containing the new state, sharing the unchanged parts of the old one;
3. publishes the new root with `compare_exchange_weak`;
4. starts again from step 1 if another thread published a change to the same shard in the meantime.

Threads that update objects in different shards do not conflict. For an attribute-level compare-and-set, read the current value with `getOwnAttributeDirect` and write with `setAttributeIfEqual` in a retry loop.

### Writing several attributes at once

`setAttributes(context, count, names, values)` (since 2.11.0) applies a group of writes to one object as a single update: step 2 derives the new state from the current one with every write of the group applied, and step 3 publishes it once. It is the immutable-style form of a run of mutable writes, `tmp = current(o); tmp = tmp with f1 := a; tmp = tmp with f2 := b; publish(o, tmp)`, and it changes nothing in the model: the object is still a mutable identity whose states are immutable values.

- The result equals the chained `setAttribute` calls in array order: a later entry for a name wins, a `nullptr` value removes the name.
- A retry after a lost compare-and-swap reapplies the whole group onto the newer state. Every entry sets a value rather than deriving one from the old value, so the retry is correct and keeps what the other writer published.
- The group is atomic: a thread that reads the object sees every write of the group or none of them.
- The new attribute tree is built in one pass, copying each changed path once. A run of `n` writes therefore costs one state object and one shard-path copy, not `n` of each.

This lock-free path covers updates of mutable objects. Other runtime structures, such as the thread list and the collector's bookkeeping, are protected by `ProtoSpace::globalMutex`.

## Reading Mutable State

Each thread keeps a 1024-entry mutable value cache (`MUTABLE_VALUE_CACHE_DEPTH`). An entry records a `mutable_ref`, the shard root seen when the entry was filled, and the resolved state. A lookup loads the shard root again; if it is still the same pointer, the cached state is returned without searching the sparse list. A successful update to the shard installs a new root pointer, which invalidates every cached entry for that shard on its next lookup, so threads need no invalidation messages.

The caches are not garbage collector roots: the collector never reads them. Instead, each thread empties its own caches when it resumes after the collector has stopped the world, before it can look anything up again. So every entry a lookup sees was written after the last stop-the-world, and a cell it names cannot be freed or have its address reused before the next stop-the-world empties the entry. Because the caches keep nothing alive, the states of mutable objects that are no longer reachable are freed even if a thread's cache still names them.

## Interaction with the Garbage Collector

Every change to mutable state goes through a shard root, so the shard roots describe all mutable state in the system. During the stop-the-world phase the collector copies them into a per-cycle snapshot, then marks from that snapshot while application threads continue to update the live table. No write barrier is needed. See [the garbage collector overview](01_garbage_collector.md) and [GarbageCollector.md](../../GarbageCollector.md).

## What a Mutable Object Costs, and When It Is Released

This section is for embedders choosing between `newObject(true)` / `newChild(context, true)` and immutable objects.

**Cost.** Compared with an immutable object, a mutable object pays for its identity on every use:

- Every update builds a new state object and a new path in its shard's sparse list, and publishes it with a compare-and-swap on a shard that other mutables share. Concurrent updates in the same shard retry.
- Every read resolves the identity to its state, through the thread's mutable value cache or a search of the shard.
- While its entry exists, the state and everything it references stay reachable from `mutableRoot`, and every collection cycle marks them.

**Release.** A mutable object's entry is removed by the collector after the object becomes unreachable, without any call from the embedder:

1. In the cycle that collects the object's handle, the handle's finalizer records its `mutable_ref`, and after sweep the collector removes the entry from its shard.
2. In the next cycle, the last state and the objects referenced only by it are freed.

A thread's mutable value cache may keep an older shard root, and the released states in it, until the thread reuses that cache slot (at most 1024 entries per thread). Threads replace entries as they read and write other mutables. [GarbageCollector.md](../../GarbageCollector.md) § "Phase 5b" describes the release in detail.

**Limitation without survivor re-inclusion.** With `PROTOCORE_GC_REINCLUDE_SURVIVORS=OFF` (the default is ON), a cell that survives one collection cycle is never examined again. A mutable object that survives a cycle is therefore never collected, and its entry is never released. Only mutable objects that become unreachable before their first cycle lose their entry, and even then their last state, which survives that cycle, is not freed. This is expected behaviour of that configuration and applies to every cell, not only to mutable objects.

**Guidance.** Use a mutable object only for a value that is really updated in place after construction and whose identity is shared: a counter or accumulator, a namespace that code redefines at run time, an object other code holds and expects to observe changing. For values that are built once and then only read — records, literal wrappers, function wrappers, markers, configuration snapshots — use an immutable object: `setAttribute` on an immutable object returns a new object, costs no compare-and-swap and creates no `mutableRoot` entry.

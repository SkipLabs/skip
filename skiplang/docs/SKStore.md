# SKStore: Reactive Store & Incremental Efficiency Guide

Authoritative guide for writing correct, **incrementally efficient** reactive code with `SKStore` (`skiplang/prelude/src/skstore/`). Every API signature and invariant below is verified against `Context.sk`, `Handle.sk`, `EagerDir.sk`, `LazyDir.sk`, `FixedDir.sk`, `FixpointDir.sk`, `EagerFilter.sk`, and `ParallelMap.sk`.

Companion docs:
- [language.md](language.md) — core language grammar, types, mutability, purity (`~>` vs `->`)
- [stdlib.md](stdlib.md) — `std` collections, traits, I/O
- [tooling-and-ffi.md](tooling-and-ffi.md) — `skargo`, `sktest`, `skc`, FFI/Wasm

---

## 1. Golden Rules for Incremental Efficiency

Read these before writing any SKStore pipeline:

1. **Never call `dir.items(context)` inside a mapper or lazy function.** `items` records a dependency on `Path::filesTag(dir)`, which invalidates on **every write to any key in `dir`** — turning $N$ mapper rows into $O(N^2)$ cascading recomputations. Use point lookups (`getArray`/`maybeGet`) or an inverted `.map(...)` index instead.
2. **Never aggregate into a single key (`IID(0)`/`UnitID`) with plain `.map()`.** Use **`mapReduce`** with an incremental `EReducer` (`update` returns `Some(...)` in $O(1)$ delta time) instead of re-scanning all $N$ contributors on every write.
3. **Narrow hot composite `File`s with `getArrayFilter` or split directories.** If many mappers read a large `File` but only care about one field, use `handle.getArrayFilter(ctx, key, f ~> HeaderFile(f.header))` (or split header vs. body dirs) so unrelated field edits cut off invalidation.
4. **Keep mapper closures stable (`native_eq`-identical).** Never capture changing data or large tables in a `.map` closure: `reuseDir` compares closures with `native_eq`, so a changing capture tears down and rebuilds the entire derived directory from scratch AND pins the captured object in the persistent heap. Pass lightweight `EHandle`s and read dynamic config via `configHdl.get(ctx, UnitID::singleton)`.
5. **Never use `unsafeGetArray` / `getArrayRaw` / `unsafeGetFileIter` inside reactive callbacks.** They record **zero** dependencies and silently produce stale incremental results.
6. **Never write `writer.append(k, v)` in a loop.** Each `append` copies the whole array ($O(M^2)$). Accumulate into a `mutable Vector` and call `writer.setArray(k, vec.toArray())` once.
7. **Key rows by stable semantic IDs (`SID`, entity `IID`), never dense array indices `0..N-1`.** Inserting or deleting at index 0 renumbers and invalidates every downstream key.
8. **Choose the right cutoff primitive.** Use `MHandle` (memoizing lazy) or a normalizing `.map` (emitting a constant sentinel `IntFile(1)`) when noisy upstream churn rarely changes the downstream answer.
9. **Keep `Key` small/flat and `File` pure/comparable.** Single-value, identity-keyed mappers with no side reads automatically unlock SKStore's compact `SingletonFixedDir` and `IdentityFSMImpl` layouts (~30% lower memory).
10. **Never create `EagerDir` or input dirs (`mkdir`) inside `LHandle` or `MHandle`**, and avoid `mkdir` inside mappers (deleting the creating key wipes all external data in that input dir).

---

## 2. Data Model & Typed Handles

### `DirName`, `Key`, `File`, Multi-Value & Tombstone Semantics

- **`DirId`, `DirName` & `DirMeta`** (`Path.sk`, `Context.sk`):
  - **`DirId`** (`value class DirId(hi: UInt64, lo: UInt64)`): deterministic 128-bit `XXH3` directory identifier (125 bits of hash entropy + low 3 bits of `lo` encoding terminal dependency sub-roles `Data`, `Tag`, `Size`, `Files`, `Filters`) used internally across `Path` (`path.dirId()`, replacing `Path.dirName`; resolve via `path.resolveDirName(ctx)` or `ctx.resolveDirName(id)`), `Dirs` (`DMap<DirId, Dir>`), `Deps` (two-level `SortedMap<DirId, SortedMap<Path, DependencyReaders>>` and two-level `SortedMap<DirId, SortedMap<Key, SortedMap<Int, Array<ReadFilter>>>>`), `FixedDir`, `FilteredReadKey`, and `oneShot` read sets. Terminal role transitions (`.tag()` / `.size()` / `.files()` / `.filters()`, requiring `kRoleData`) and `.base()` normalization are bitwise ops with zero allocation. `.aggr()` and `.next()` are ordinary `kRoleData` subdirectories (`.sub_no_validate("aggr" | "next")`), not role bits.
  - **`DirName`**: created with `SKStore.DirName::create("/my/dir/")` (must start and end with `/`, segments matching `[0-9-]+` or `[a-zA-Z_-][a-zA-Z0-9_-]*`, lowercased; extend via `dirName.sub("child")`), or without inventing a path via `DirName::derived(parent, opTag, salt?)`, `DirName::derivedKey(parent, opTag, key)`, `DirName::fresh()` (process-local on Wasm32; prefer `ctx.freshDirId()` for persisted Wasm32 contexts), or `DirName::fromId(id)`. Backed by `DirId`; `compare` orders by 128-bit `DirId` (not lexicographically). Named paths fold normalized segments from a root via `DirId.sub`, so `DirName::create("/a/").sub("b")`, `DirName::create("/a/b/")`, and `DirName::fromId(a.id).sub("b")` are substitutive (`==`). Canonical paths are tracked strictly separately from display labels (`DirMeta`), so `.sub()` on any nameless directory always derives from `this.id`.
  - **`DirMeta(label: ?String, description: ?String)`**: out-of-band human labels/descriptions stored on `Context` (`setDirMeta`, `getDirMeta`, `describeDir`, `describeDirId`, cleaned up on `removeDir` and `dropDir`), never touched on read/invalidation hot paths.
  - **Nameless directory helpers**: `ctx.createInput(..., label?, description?)`, `ctx.createNamedInput(..., path, ..., description?)`, `handle.mapUnnamed(..., opKey?, label?, description?)`, `handle.mapReduceUnnamed(..., opKey?, label?, description?)`, `handle.filterUnnamed(..., opKey?, label?, description?)`, and `LHandle::createUnnamed(..., opKey?, label?, description?)`. Omitting `opKey` allocates a unique `ctx.freshDirId()` (suitable for top-level / one-time pipeline construction; do not omit `opKey` inside a reactive mapper if you expect directory reuse across re-executions). Supplying `opKey => Some("...")` derives a deterministic build-stable `DirId::derivedKey` (scoped by the parent handle on `EHandle.*Unnamed`, and in the global `/lazy/` namespace on `LHandle::createUnnamed` — callers must choose globally unique `opKey`s for `LHandle::createUnnamed`).
- **`Key`** (`base class SKStore.Key uses Orderable, Show`):
  - Every concrete subclass inherits `MyKey::keyType` (used when constructing typed handles).
  - Built-ins: `SKStore.IID(value: Int)`, `SKStore.SID(value: String)` (`SID::create`), `SKStore.UnitID::singleton`, `SKStore.DirName`.
  - **`KeyRange<+K: Show & Orderable>`**: closed interval `[start, end]`, constructed with `SKStore.KeyRange::create(start, end)` (`start <= end`).
  - **Custom `Key.compare` invariant**: derived `Orderable` safely handles heterogeneous keys by comparing class names first. Never write a custom `compare` that throws on unknown `Key` subclasses if the key can share a directory or `Path` map.
- **`File`** (`base class SKStore.File`):
  - Every concrete subclass inherits `MyFile::type`.
  - Built-ins: `VoidFile()`, `IntFile(value: Int)`, `BoolFile(value: Bool)`, `StringFile(value: String)`, `ErrorFile(value: .Exception)`, `ArrayStringFile(Array<String>)`, `TickFile(Tick)`, `EagerDirFile(EagerDir)`.
  - **Multi-value per key**: every key maps to `Array<V>`, tracked internally by `(outputKey, source: Path) -> Array<V>`. Multiple parent keys (or multiple parents in `multiMap`) writing the same output key merge their arrays in `source` order; one source calling `writer.set(k, v)` replaces only *that source's* contribution.
  - **Tombstone = `Array[]`**: writing `Array[]` (or `writer.remove(k)`) deletes that source's entry. Missing keys and empty arrays are indistinguishable on read (`getArray` returns `Array[]`). Keys previously emitted by a source that are omitted on its next run are **automatically tombstoned**.
  - **Automatic write cutoff**: `EagerDir.writeEntry` compares new vs. old values with `equalFileArrays` (element-wise structural `native_eq`). Identical writes short-circuit before marking dirty or notifying readers — no `Equality` trait implementation required on `File`.

### Typed Handles (`Handle.sk`)

Always use typed `Handle` subclasses rather than untyped `Dir`:

| Handle | Construction | Purpose |
| --- | --- | --- |
| `EHandle<K, V>` | `ctx.mkdir(...)`, `ctx.mkdirMulti(...)`, `.map(...)`, `.mapReduce(...)`, `.parallelMap(...)`, `.filter(...)`, `EHandle::multiMap(...)` | Materialized eager directory. Supports push pipelines, `getArrayFilter`, and `FeedHandle` observation. |
| `FeedHandle<K, V>` | `FeedHandle::create(ctx, feedName, target)` | Versioned observation port & bounded delta journal over an `EagerDir` (`changesAfter` -> `FeedDelta` / `FeedReset`, durable named cursors `cursor`/`pending`/`ack`/`removeCursor`, `rebind`, `watermarks`, `FeedDispatcher`). |
| `MountHandle<K, V>` | `MountHandle::mount(targetCtx, mountName, sourceCtx, sourceFeed)` | Zero-copy read-only mount of another `Context`'s `FeedDir`: supports direct reads AND pushed reactive pipelines (`map`, `mapReduce`, `filter`) updated in `O(\|delta\|)` via `sync(...)`. |
| `LazyMountHandle<K, V>` | `LazyMountHandle::mount(targetCtx, mountName, sourceCtx, sourceDir, ...)` | Zero-copy cross-`Context` mount of a producer `TLazyDir` (`LHandle`) with optional local `TLazyDir` overlay on miss (`sync`, `rebindSource`, `detach`, `unmount`, `unsafePeek`, `mergePureOverlay`). |
| `ContextDir<K>` | `ContextDir::create(parentCtx, dirName, keyType)` | First-class directory of isolated child `Context`s with key-level native parallelism (`updateKeysParallel`), zero-copy `mountFeed`/`mountLazy`, `O(\|changedChildren\|)` `mapFeeds`, and `O(1)` teardown (`remove`). |
| `LHandle<K, +V>` | `SKStore.LHandle::create(K::keyType, V::type, ctx, dirName, (ctx, self, key) ~> Array<V>, collect = true)` | Pull-based demand cache with automatic invalidation. Supports recursion via `self`. Auto-evicts keys unread for >10 ticks (`lazyCapacity = 10`) unless `collect => false`. |
| `MHandle<K, +V>` | `SKStore.MHandle::create(K::keyType, V::type, ctx, dirName, (ctx, self, key) ~> Array<V>, collect = true)` | Memoizing lazy cache (`compareOnUpdate => true`). Lazy on first read; on dependency change, **eagerly recomputes** live cached entries during `update()` and cuts off downstream invalidation when `equalFileArrays(old, new)`. |

Common read methods on `Handle<K, +V>`:
- `getArray(ctx, k): Array<V>` — tracked read (empty array if absent).
- `maybeGet(ctx, k): ?V` — tracked read, returns `Some(arr[0])` or `None()`.
- `get(ctx, k): V` — tracked read, crashes if `arr.size() != 1`.
- `unsafeGetArray(roCtx, k)` / `unsafeMaybeGet` / `unsafeGet` — **untracked** reads (safe ONLY outside reactive callbacks, e.g., top-level after `update()`).

### `NonEmptyIterator<+V>` & `TWriter<K, V>`

- A mapper's 4th argument (`values: mutable SKStore.NonEmptyIterator<V>`) is **single-use**: calling `.values()`, `.toArray()`, `.getUnique()`, `.assertUnique()`, `.nonEmptyMap()`, or `.nonEmptyReduce()` twice traps.
- `writer.set(k, v)` sets `Array[v]`; `writer.setArray(k, arr)` sets `arr`; `writer.remove(k)` writes `Array[]`. Avoid `writer.append(k, v)` in loops (O(k) copy per call).

---

## 3. Dependency Granularity & Invalidation Mechanics

Every mapper or lazy callback executes inside `context.enter(arrow)` / `context.leave(arrow)`. On exit, `context.replaceDeps` diffs the sorted old reads against new reads and updates the dependency graph only for changed edges.

While an `EagerDir` is initialized, the reads of its rows are not added to the reverse index one by one: `context.deferNewDeps` queues them, and `context.flushDeps` adds them in one pass (`Deps.addRowReads`: one sort of the queued edges, then one index update per distinct path and per child directory). The flush happens at the end of the initialization and before any operation that reads or changes the dependency graph (invalidation, `replaceDeps`, `removeDeps`, directory removal), so queued reads invalidate rows exactly like recorded ones. Read-only accessors (`maybeGetReads`, `dependencyRetentionCounts`) include queued reads.

| Read / Subscription | Recorded Dependency `Path` | Invalidated When... |
| --- | --- | --- |
| `handle.getArray(ctx, k)` / `get` / `maybeGet` / `containsKey` | `Path::dirTag(dir)` + `Path::create(dir, k)` | Dir replaced/deleted **or** key `k` written (including absent -> present). |
| `handle.getIter(ctx, k)` (`EHandle`) | **Only** `Path::create(dir, k)` (skips `dirTag`!) | Key `k` written; prefer `getArray` if `dir` can be replaced. |
| `handle.getArrayFilter(ctx, k, project)` (`EHandle`) | `Path::dirTag(dir)` + `FilteredReadKey(dir, k, hash(project))` | Dir replaced/deleted **or** key `k` written **and** `!equalFileArrays(new.map(project), oldProjected)`. |
| `handle.size(ctx)` | `dirTag` + `Path::sizeTag(dir)` | Any key transitions between empty and non-empty. |
| `handle.isEmpty(ctx)` | `dirTag` + `Path::isEmptyTag(dir)` | Dir transitions between `size == 0` and `size > 0` (much cheaper than `size`). |
| `handle.items(ctx)` | `Path::filesTag(dir)` | **Every write to any key in `dir`!** Never call inside per-key mappers. |
| `.map(..., rangeOpt => Some(ranges))` | `parent.slices` (`RangeMapList`) | Only when a changed key falls inside `[r.start, r.end]` ($O(\log R)$). |
| `unsafeGet*` / `getArrayRaw` / `getGlobal` / `getPersistent` | **None** | **Never invalidated.** |

Key subtleties:
- **Absence reads are tracked**: calling `maybeGet(ctx, missingKey)` returns `None()` AND records a dependency on `Path::create(dir, missingKey)`. Do not "optimize" by checking an untracked set before `maybeGet`, or later insertions will not trigger recomputation.
- **Per-invocation read memoization**: if one mapper invocation looks up the same key repeatedly, cache it in a **local `mutable UnorderedMap`** scoped strictly to that invocation so the first read registers the SKStore dependency and subsequent reads avoid repeated tree lookups.
- **Glitch-free scheduling**: `context.update()` drains `toUpdate` in topological creation order (`TimeStack`), running `LazyDir` invalidations (`-TimeStack`) **before** downstream `EagerDir` mappers so no eager mapper observes stale lazy entries.

---

## 4. Choosing the Right Combinator

| Need | Best Primitive | Incremental Cost |
| --- | --- | --- |
| Per-key transform, join via point lookup, inverted index | `EHandle.map` / `EHandle::multiMap` | $O(1)$ per dirty key + write-equality cutoff |
| Single-pass fan-out into 2+ typed output dirs with independent invalidation | `EHandle.mapToDirs` / `mapToDirs2` / `mapToDirs3` | $O(1)$ per dirty key; shared `reads`/`newDirs` on primary + per-output write-equality cutoff |
| Aggregation across many sources onto one output key (count, sum, min, max, grouping) | `EHandle.mapReduce` / `EHandle::multiMapReduce` | $O(\|\text{old}\| + \|\text{new}\|)$ delta via `EReducer.update` |
| Interval query over ordered keys (`lo <= k <= hi`) | `EHandle.map(..., rangeOpt => Some(Array[KeyRange::create(lo, hi)]))` | Writes outside range don't schedule the child arrow |
| Reactive top-K / `LIMIT N` over ordered keys | `EHandle.filter(..., capacity, ...)` | $O(1)$ no-op if changed key > current K-th key; $O(K)$ otherwise (do NOT use without a real capacity limit) |
| CPU-heavy per-key native work (e.g. compiling/optimizing) | `EHandle.parallelMap` | Parallel 256-key batches on a lazy bounded global thread pool with 1-item dynamic work stealing, optional `weight` LPT heaviest-first ordering (preserving replay order), and nested parallelism up to depth 8 (serial on Wasm); pass `recover` if worker hits uncached lazy reads |
| Sparse / on-demand or recursive computation | `LHandle::create` | Computed only on read; auto-evicted after 10 unused ticks |
| Cheap gatekeeping computation in front of expensive downstream work | `MHandle::create` | Eagerly recomputes live entries on dep change and cuts off downstream if equal |
| Incremental graph reachability, bipartite joins, or monotone boolean fixpoints | `FixpointDir::create` / `FixpointDir::createWithJoinPayload` / `FixpointDir::createBool` | DRed (Delete-and-Rederive) / level-stratified incremental fixpoint: recomputes only affected subgraph on edits |

### `mapToDirs` / `mapToDirs2` / `mapToDirs3` (Multi-Output Fan-Out)

Use `EHandle.mapToDirs2`, `mapToDirs3`, or the general `mapToDirs` when a single per-key computation naturally produces multiple distinct outputs (for example, splitting parsed metadata and body into separate directories) and downstream consumers should only invalidate when their own output changes:

- **Primary vs. co-dirs**: output index `0` is the **primary** directory; outputs `1..N-1` are **co-dirs** (`parents` empty, `coDirOwner = Some(primaryName)`). The primary owns the single parent arrow and records dynamic `reads` and `newDirs` once per source key, while each output maintains its own `old[path]` key set, write-equality cutoff, and tombstones independently.
- **Lifecycle & reuse**: `dirNames` must contain at least 2 distinct names none of which collides with `parentName` or its `mapToDirs` group; `rangeOpt` ranges are normalized (sorted and merged when overlapping). Deleting the primary (`removeDir`) cascades to all its co-dirs, and deleting or overwriting a co-dir cascades through its `coDirOwner` so no primary ever holds a dangling co-dir reference. Under `CRIfMatch` and `CRAlways`, the group is reused only when the full `coDirs` list matches in order and no member is excluded by `CRAlways(except)`.

### `mapReduce` & `EReducer`

Built-in reducers (`Handle.sk`): `SKStore.countReducer()`, `SKStore.sumReducer()`, `SKStore.minReducer()`, `SKStore.maxReducer()` (and generic `*_` variants).

- **Gotcha with `countReducer` / `sumReducer`**: when the last contributor to a key is removed, they emit `Array[IntFile(0)]` rather than deleting the key (`Array[]`). Write a custom `EReducer` returning `Some(Array[])` when `count == 0` if empty groups must disappear.
- Return `Some(newState)` from `update(state, old, new)` for $O(1)$ incremental updates; return `None()` only when a full re-reduction via `init(iter)` is unavoidable (e.g., removing the current minimum). Note: on the very first insert to a key (`state.isEmpty()`), SKStore calls `init`, not `update`.

```skip
fun buildPipeline(context: mutable SKStore.Context): (
  SKStore.EHandle<SKStore.IID, SKStore.IntFile>,
  SKStore.EHandle<SKStore.SID, SKStore.IntFile>,
  SKStore.MHandle<SKStore.SID, SKStore.BoolFile>,
) {
  // 1. Input directory (created at top level, never inside a mapper)
  scores = context.mkdir(
    SKStore.IID::keyType,
    SKStore.IntFile::type,
    SKStore.DirName::create("/scores/"),
  );

  // 2. Incremental aggregation with mapReduce (O(1) per score update)
  totals = scores.mapReduce(
    SKStore.SID::keyType,
    SKStore.IntFile::type,
    context,
    SKStore.DirName::create("/totals/"),
    (_ctx, writer, _id, values) ~> {
      writer.set(SKStore.SID::create("all"), values.assertUnique());
    },
    SKStore.sumReducer(),
  );

  // 3. Memoizing cutoff: downstream only invalidates when crossing 100
  overThreshold = SKStore.MHandle::create(
    SKStore.SID::keyType,
    SKStore.BoolFile::type,
    context,
    SKStore.DirName::create("/over_threshold/"),
    (ctx, _self, key) ~> {
      sum = totals.maybeGet(ctx, key).map(f -> f.value).default(0);
      Array[SKStore.BoolFile(sum >= 100)]
    },
  );

  (scores, totals, overThreshold)
}
```

### Pure Value-Only Mappers (`PureMapper` & `ReadContext`), `GraphBuilder`, `buildGraph`/`mapGraph`, and `ContextGraph`

- **`PureMapper` & `ReadContext`** (`PureMapper.sk`, `Handle.sk`): `EHandle.mapPure*` / `multiMapPure*` restrict mappers to tracked reads via `ReadContext` and enable the `EagerDir` `pure` fast path (skipping per-row `subDirs` bookkeeping, `O(1)` teardown, and `Profile`-aware `defaultDerivedStorage`).
- **`GraphBuilder` / `GraphContext` / `GraphScope`** (`GraphBuilder.sk`): declarative graph topology and scoped reconciliation (`O(1)` builder-equality cut-off, input preservation, `Mapper`/`LazyCompute` reuse, reverse-topological teardown, atomic rollback). Includes pure-by-default combinators: `input*`, `setInput`, `seq`, `monoidSeq`, `map*`, `multiMap*`, typed **`g.mapToDirs`** (2..N outputs via `OutputSlot<K, V>` with zero numeric suffixes), **`g.parallelMap`**, **`g.mountFeed`**, **`g.mountLazy`**, `lazy`, `memo`, `filter`, `setProject`, `dynamicSlice`, `prefixScan*`, `spatial`, `fixpoint*`, `feed`, `nestedScope`, plus reactive dynamic sub-graphs **`g.buildGraph`** and **`g.mapGraph`** (`DynamicGraph.sk`, `InlineScope()` or `ChildContext{profile}`).
- **`Store<Handles>` & `Durability`** (`Store.sk`): separates durability (`Ephemeral()`, `InMemory()`, `Persistent(path, create, capacity)` wired to `Runtime.openPersistentHeap`), atomic transactions (`TxContext`), lock-free `read`, event loops (`run`/`runLoop`), and hot-reload (`reconcile`). `ensureForkFromMain` is `untracked`; `Store::open` crosses explicitly when creating a persistent fork. The named-context registry APIs `gContextEnsureInit`, `ensureNamedContext`, `registerNamedContext`, `removeNamedContext`, and `runNamedContextWithView` are also `untracked`; tracked lifecycle callers cross explicitly where needed, and callback parameters remain tracked. The single-slot helpers `withNamedContext`, `runNamedContext`, and `runNamedContextWithCommitted` are also `untracked`; tracked callers cross explicitly, and their callback parameters remain tracked.
- **`ContextGraph`** (`ContextGraph.sk`): heterogeneous parallel reactive DAG of isolated `Context` stages sharing one persistent `state.db` via `Contexts.named` (or isolated in-memory). Stages declare zero-copy `StageFeedMount` / `StageLazyMount` edges and optional `ClonePolicy{sourceStage, rebaseAfterCommonEdits}` (`O(1)` `mclone()` + `rebindSource` + automatic/forced anti-divergence rebase). Ready topological waves execute concurrently on the global bounded thread pool (`parallelMapRun`, supporting nested `parallelMap` inside stages), unchanged stages skip in `O(1)`, lock-free multi-stage reads (`ContextGraph.readMany` / `ContextGraphFork.readMany`) pin a single consistent `Contexts` root, and all dirty stages commit atomically in one `registerNamedContextsWithSystemMerge` transaction (rebasing shared system metadata on disjoint-stage concurrent commits without spurious CAS retries, with full rollback on any stage exception). `registerNamedContexts`, `registerNamedContextsChecked`, and `registerNamedContextsWithSystemMerge` are `untracked`; ContextGraph crosses explicitly at these atomic commit boundaries, and the system-merge callback parameter remains tracked. `removeSystemContext` is also `untracked`. `withSystemContext` is `untracked` too; persistent readers cross explicitly at this pinned-snapshot boundary.

### Field-Level Cutoff with `getArrayFilter` & Multiplicity Normalization

```skip
class UserFile(name: String, lastSeen: Int) extends SKStore.File

fun activeUserNames(
  context: mutable SKStore.Context,
  users: SKStore.EHandle<SKStore.IID, UserFile>,
  watched: SKStore.EHandle<SKStore.IID, SKStore.VoidFile>,
): SKStore.EHandle<SKStore.IID, SKStore.StringFile> {
  // Only reads `name` via getArrayFilter: updating `lastSeen` does NOT
  // invalidate or re-run downstream rows for that user!
  watched.map(
    SKStore.IID::keyType,
    SKStore.StringFile::type,
    context,
    SKStore.DirName::create("/watched_names/"),
    (ctx, writer, uid, _vals) ~> {
      names = users.getArrayFilter(ctx, uid, u ~> SKStore.StringFile(u.name));
      writer.setArray(uid, names);
    },
  )
}
```

When many upstream rows map to the same key (e.g., multiple sessions referencing the same resource) and downstream only cares about *presence*, insert a 1-line normalizing `.map` that writes a constant `SKStore.IntFile(1)`: because `writeEntry` short-circuits equal arrays, adding/removing a 2nd session never rebuilds downstream resources — only `0 <-> >=1` transitions propagate.

### Incremental Fixpoints (`FixpointDir.sk`)

For cyclic/recursive graph reachability and monotone boolean fixpoints where naive `LHandle` recursion would cycle or recompute globally on every edit:

- **`FixpointDir::create(keyType, valType, context, roots, outName, extractRoots, step, join = None(), ...)`** -> `EHandle<K, V>`: expands reachable keys starting from `extractRoots(rk, rvals)` using `step(ctx, k) -> FixpointStep(values, edges, joins)`. Supports bipartite left/right joins `(group, isLeft)` via `join(ctx, group, left, right) -> Array<K>` (and optional `joinBatch`). Uses Delete-and-Rederive (DRed) on removals and tracks per-node/per-join SKStore reads so upstream edits invalidate only affected nodes.
- **`FixpointDir::createWithJoinPayload(...)`** -> `(EHandle<K, V>, EHandle<FixpointJoinKey, J>)`: same, with `join` returning `FixpointJoinResult(edges, payload)` to publish join outputs directly at `outName.sub("fp-joins")`.
- **`FixpointDir::revisionHandle(outName)`** -> `EHandle<IID, IntFile>`: monotonic revision counter bumped whenever the fixpoint's output changes, useful to trigger whole-graph downstream passes only when reachability actually changed.
- **`FixpointDir::createBool(keyType, context, domain, outName, eval, defaultMissing = false, collectThresholdBytes = 256 MB)`** -> `EHandle<K, IntFile>`: maintains the least monotone boolean fixpoint over `domain`; `eval(ctx, key, isTrue)` must be monotone in `isTrue`. Publishes `IntFile(1)` for `true` keys (`false` keys are absent). The cold build evaluates keys in regions of about `collectThresholdBytes` of allocation that only return the evaluation results (`0` disables them).
- **Cold-build memory**: the cold builds of `create*` and `createBool` evaluate batches of keys (and join pairs) in regions of about `collectThresholdBytes` that only return their results; `create*` keeps its tables in a region collected on a geometric schedule (once it allocated as much as the tables held), so each result is copied O(1) times on average. A fixed collection budget would copy every result at each collection, quadratic in the number of nodes.

**Incremental performance invariants for `FixpointDir` & SKStore updates:**
- **Work must scale with `O(|dirty|)`, never `O(|V| + |E|)`**: on incremental edits (including multi-node non-root edits), never scan the entire live graph or iterate Cartesian join products (`|joinLeft[g]| * |joinRight[g]|`) on the common path. Use strictly-decreasing `levels` upward checks (memoized over dirty ancestors) and `SortedMap.itemsAfter` range seeks on `joinEdges` (`O(log|J| + matches)`), reserving full-graph BFS strictly as a fallback for dirty cycles / equal-level detours.
- **No spurious invalidation**: keep `revision` unchanged when the active node/output/join set did not change, and keep structural keys deterministic (no discovery-order counters).
- **Differential & perf verification**: every change to `FixpointDir.sk` must keep incremental outputs identical to a fresh cold build on equal inputs (`testFixpointIntensiveIncrementalMatchesCold`, `testBoolFixpointIntensiveIncrementalMatchesCold`) and preserve `O(|dirty|)` evaluation counts (`testFixpointMultiNodeDirtyWavePerformance`).

### Higher-Level Incremental Primitives

Built on top of `EHandle`, `RangeMap`, and persistent AVL trees for sparse sets, moving windows, prefix scans, order-independent sequences, and 2D spatial indexing:

- **`SetDir<K>` (`SetDir.sk`)**: sparse membership set backed by `EHandle<K, VoidFile>`. `contains(ctx, k)` registers a single-key dependency (`O(1)` isolation); `SetDir::project` reference-counts overlapping sources so downstream readers wake only on `0 <-> >=1` transitions. `replace(ctx, added, removed)` filters overlaps; `setAll` scans `O(|current| + |keys|)`.
- **`EHandle.filterByDemand` / `EHandle::demandUnion` (`Handle.sk`) & `DemandGraph` (`DemandGraph.sk`)**: purely reactive key-demand filtering (`source.filterByDemand(ctx, demand, childName)`). Restricts downstream push pipelines to the exact set of keys currently present in `demand` in $O(|\Delta \text{demand}| + |\Delta \text{source}_{\text{demanded}}|)$: writes to non-demanded keys in `source` trigger zero work, and removing a key from `demand` automatically evicts it and drops its dependency (no manual leases or refcounting). `EHandle::demandUnion(keyType, ctx, demands, childName)` unions multiple demand directories into one deduplicated `EHandle<K, VoidFile>`. `DemandGraph::build(g, root, specs, demands)` composes `demandUnion` + reactive transitive `DemandKey.upstreams` closure + `filterByDemand` + depth-ordered `GraphContext.mapGraph` for shared demand-driven subgraphs with automatic `GraphScope::teardown`.
- **`DynamicSlice<K, V>` (`DynamicSlice.sk`, `source.dynamicSlice(ctx, window, targetName)`)**: reactive moving window driven by `EHandle<UnitID, SliceWindowFile<K>>`. Sliding `[oldLo, oldHi] -> [newLo, newHi]` writes only leaving/entering fringe keys (`O(log N + |delta|)`) and updates `source.slices` incrementally in `O(log S)` so out-of-window source writes do not wake the slice.
- **`MonoidTree<K, V, M>` & `PrefixScanDir<K, V, M>` (`MonoidTree.sk`, `PrefixScanDir.sk`)**: persistent weight- and monoid-augmented AVL tree (`O(log N)` `prefixBefore`, `prefixThrough`, `rangeAggregate`, and monotonic `lowerBound`). `PrefixScanDir` short-circuits unchanged measures (`newM == oldM`), tracks query intervals in an `IntervalTree` (with stale-entry pruning), and forbids tracked range reads inside `parallelMap` workers.
- **`SeqDir<V>` & `MonoidSeqDir<V, M>` (`SeqDir.sk`)**: order-independent sequences keyed by signed+fractional `OrderKey`s (O(1) appends/prepends with transparent renumbering on deep cursor bursts) paired with an identity mirror `byId: EHandle<IID, V>`. `getById` / `mapById` are immune to `moveById` / sibling inserts; `MonoidSeqDir` adds `O(log N)` positional prefix sums and `lowerBound` (registering both prefix and `byId` value dependencies). Tracked positional/rank/prefix reads are not supported inside `parallelMap` workers.
- **`SpatialDir<K, V>` (`SpatialDir.sk`)**: 2D half-open `Rect` tile-grid index (`atPoint` is `O(1)` single-tile tracked; `inRect` reads only intersecting tiles and deduplicates multi-valued keys by `(key, entryIdx)`). Non-finite `Rect`s are treated as empty and oversized rects/queries fall back to a dedicated bucket / populated-tile scan instead of dense tile fan-out.

---

## 5. Subdirectories Inside Mappers

Creating derived dirs (`.map`, `LHandle::create`, `MHandle::create`) inside an `EagerDir` mapper is supported:
- SKStore records created `DirName`s per source arrow and **automatically cleans them up** (recursively removing child dirs and dependency edges) when the creating key is removed or stops creating them.
- **Rules**:
  1. Never create an `EagerDir` or input dir (`mkdir`) inside an `LHandle` / `MHandle` callback (throws).
  2. Avoid `mkdir` (input dirs) inside mappers — removing the creating key deletes the input dir and all externally written data in it.
  3. Two mapper rows must not create the same `DirName` (doing so throws `Duplicate subdirectory`); hoist shared subgraphs outside the mapper (or use `DemandGraph`) and give per-row dynamic subdirs unique `DirName`s.
  4. Never read a directory inside the same mapper invocation that creates it.
  5. Keep nested mapper closures stable (capture only handles/small constants) so `isReusable` hits O(1) `reuseDir` instead of rebuilding the whole subtree.

---

## 6. Lifecycle, Transactions, Diffs & Memory Discipline

### Running & Updating a `Context`

- **Tests / in-memory**: `SKStore.run(ctx -> { ... })` (creates `Context::mcreate{}` and runs callback).
- **Production transactional loop**: `Store.runLoop` / `SKStore.runPipeline` — executes multi-step updates with per-step commits to the persistent refcounted heap, subscriber notifications (`notifyAll`), and scratch-heap reclamation.
- **Single-shot exclusive transaction**: `SKStore.runLocked` or `SKStore.runWithResult<T>` (commits on `Success`, rolls back on `Failure`).
- **Multi-phase bounded-memory pipelines**: `SKStore.runPipeline` + `context.updateUntilBoundary(...)` checkpoints and frees temporary obstack allocations between phases.
- **Read-only snapshot**: `SKStore.withContext(ctx -> ...)`; throwaway speculative clone: `SKStore.withForkedContext(ctx, forked ~> ...)`.
- **Updating**:
  - Writes (`writeArray`, `write`, `remove`) on input dirs are forbidden during `update()` (`InputDirCannotBeWrittenDuringUpdate`).
  - Call `context.update()` after batching input writes to propagate all dirty arrows to a consistent fixpoint.

### Diffing (`FeedHandle` / `changesAfter`) & Purging

- Attach a `FeedHandle<K, V>` (`FeedHandle::create(ctx, feedName, handle)`), capture **`startTick = context.getTick()` *before* writing inputs**, write inputs, call `context.update()`, then call `feed.changesAfter(context, startTick)` -> `FeedDelta(keys, tick)` | `FeedReset(tick)`.
- For durable consumers across `state.db` reloads (e.g. disk sinks), use named cursors directly on `FeedHandle`: `feed.pending(ctx, "disk")` returns `FeedReset(tick)` (first sync or after journal eviction) or `FeedDelta(keys, tick)`, and `feed.ack(ctx, "disk", tick)` persists the watermark while `maxJournalKeys` still bounds journal growth even if a cursor is abandoned (`feed.removeCursor(ctx, "disk")` deletes it).
  - **Gotcha**: `changesAfter` matches ticks `>= startTick`, and `update()` increments `tick` at the end. Capturing `tick` *after* `update()` misses the changes from that update!
  - If `startTick <= dir.tombLimit` (old tombstones were purged), `isReset` is `true` and `changedKeys` contains all live keys.
- Purging runs automatically when delta entries exceed `fixedData.size()`, flattening delta `DMap`s into compact `FixedDataMap`s and dropping tombstones older than `purgeFrom` (default `tick - 1000`).
- **Imperative snapshot boundaries**: `acquireContextSnapshot`, `releaseContextSnapshot`, `withContextSnapshot`, `getMinActiveTick`, and `FeedDispatcher.flushFromContexts` are `untracked`; use them from imperative setup/notification code, not tracked reactive mappers.

### Memory Strategies, `DirStorage`, Byte Budgets & Compaction

- **`MemoryStrategy`** (`Context.sk`): configured via `Context::create{memoryStrategy}` / `Context::mcreate{memoryStrategy}` or `context.setMemoryStrategy(strategy)`:
  - `MSEphemeral()` — sets `lazyCapacity => 1`, `lazyByteBudget => Some(0)` (evicts lazy caches immediately at end of tick).
  - `MSInMemory{lazyCapacity: Int = 10, lazyByteBudget: ?Int = None()}` — in-memory reactive store without automatic persistent compaction.
  - `MSPersistent{lazyCapacity: Int = 10, lazyByteBudget: ?Int = None(), compactThreshold: Float = 0.5}` (default) — enables automatic persistent heap compaction on `runPipeline` / `Store` completion commits when reclaimable partial-segment fragmentation exceeds `1.0 - compactThreshold`.
- **`LazyDir` byte budgets & explicit eviction**: `context.getLazyByteBudget()`, `context.setLazyByteBudget(bytes: ?Int)`, and `context.getLazyCachedBytes()` enforce a soft byte cap across `collect = true` `LazyDir` entries on top of `lazyCapacity` (estimating each cached array with `SKIP_estimate_bytes` and evicting oldest batches first). When `lazyCapacity <= 0` or `lazyByteBudget` is `Some(limit)` with `limit <= 0`, lazy entries read during `update()` are evicted at end of tick. `TLazyDir.evictKeys(context, keys)` safely reclaims a batch of keys while preserving reactive coherence: keys with no active downstream readers (outside reactive callbacks) are removed completely along with their `LRemoved` entries, transient digests, and reverse dependency edges; keys with active readers (or evicted inside a reactive callback) downgrade `LDefined` to `LRemoved(reads)`, reclaiming cached values and byte-budget accounting (`totalEntryBytes()` / `context.getLazyCachedBytes()`) while keeping reverse deps and digests intact for downstream invalidation. `LCycle()` entries are skipped.
- **`DirStorage`** (`Dir.sk`): per-directory value retention passed to `EHandle.map(..., storage)` (single-parent, no reducer, non-`ParallelMapper`) and `LHandle::create` / `MHandle::create`:
  - `DSPersisted()` (default) — keeps materialized values in memory/persistent heap.
  - `DSTransient()` — purges values at end of `update()` while keeping dependency edges, `purgedKeys`, and sparse `purgedSources` for $O(1)$ / $O(\log N)$ on-demand recomputation.
  - `DSTransientHashed()` — same as `DSTransient()`, plus stores a canonical 256-bit BLAKE3 digest per key (`SKIP_canonical_blake3`) to preserve early-cutoff on unchanged recomputations without retaining the full values.
  - **Overlay policy**: `OverlayContext` (`Context::createOverlay`) requires `DSPersisted()` `EagerDir`s (matching `MountDir`). Layering an overlay over a `DSTransient()` or `DSTransientHashed()` `EagerDir` fails fast in `asOverlayShell`, and derived `EagerDir`s created inside an overlay normalize transient storage to `DSPersisted()`. (Overlay `TLazyDir`s continue to support `DSTransientHashed()` digest early-cutoff via `maybeGetOverlayBaseDigest`.)
- **Directory removal, one-shot `Context` & persistent diagnostics/compaction**:
  - `Context::create{memoryStrategy => MSEphemeral(), oneShot => true}` / `Context::mcreate{..., oneShot => true}` — disposable one-shot mode for single-pass pipelines (`context.isOneShot()`): skips fine-grained reverse-dependency recording (`@deps`) with an explicit write-after-untracked-read guardrail (covering direct reads, `ParallelMapper` worker context reads, and explicit `updateNewDeps`/`deferNewDeps`), normalizes `DSTransient`/`DSTransientHashed` to `DSPersisted`, skips incremental `FixpointDir`/`BoolFixpointDir` DRed tables in `coldBuild`, deletes dropped dirs without `DeletedDir` tombstones while failing fast on subsequent reads of released dirs, and runs `SKStore.runPipeline` entirely in Layer 1 (directly on `--gc`, or via `withRegionPipeline` in obstack mode) with zero `palloc`/`state.db`.
  - `context.releaseAfter(targetDir, afterDirs)` — in `oneShot` mode (no-op otherwise), automatically drops `targetDir` inside `update()` once every dir in `afterDirs` and all their transitive upstream producers (and `targetDir`'s own queued arrows) have drained, triggering `localGC()` when heap growth exceeds 256 MiB under `--gc` (`context.collectOneShotGC()` refreshes that high-water mark after manual collections).
  - `context.dropDir(dirName)` — removes an `EagerDir` or `LazyDir`, clears its lazy retention/transient bookkeeping, and invalidates `dirTag` readers.
  - `context.persistentStats(): (Int, Int, Int)` — returns `(liveBytes, mappedBytes, punchedBytes)` across the main and `.blobs` persistent pools.
  - `Context::compactPersistentHeap(threshold: Float = 0.5){sync: Bool = true}: Bool` and `context.compactPersistentIfNeeded(thresholdOpt: ?Float = None()){sync: Bool = true}: Bool` — clones `ginfo->contexts` into fresh dense 64 KiB segments (deduplicating immutable `noscan` leaves up to 4 KiB while pinning `ExternalPointer`, `Mutex`, and `Condition` objects in place) and reclaims emptied segments via `FALLOC_FL_PUNCH_HOLE` / `MADV_DONTNEED` when reclaimable fragmentation justifies compaction (or unconditionally for `threshold >= 1.0`). Interned strings live in a dedicated `binfo->str_partial` segment pool isolated from ephemeral `noscan` blobs (never inflating `binfo->pool` reclaimable counts), small partial segments are bucketed by fill ratio (`O(1)`, preferring fuller segments so sparse segments naturally drain to `FALLOC_FL_PUNCH_HOLE`), and the unreclaimable partial-segment baseline is persisted in `ginfo->pool` / `binfo->pool` headers (`compact_unreclaimable_segs`) so pinned objects never trigger repeated fruitless compactions across fresh CLI processes. `runPipeline` commits compaction with `sync => false` to avoid synchronous `MS_SYNC` stalls.
  - `context.dumpPersistentBreakdown()` — walks the live persistent graph and prints per-directory scan/noscan/string/array breakdown lines (`##BREAKDOWN_DIR##`), enabled in `skc` via `SKC_STATE_BREAKDOWN=1`.

### Obstack Regions, Compact Storage & Large-Graph Tuning

- **Inner GC / region scopes**: the hybrid generational GC is always enabled, so fine-grained row loops rely on the generational copying nursery directly (no manual `withRegionFold` or `withRegionValue` wrappers — those legacy compatibility shims live in `DeprecatedRegions.sk` marked `@deprecated` with migration notes for external callers). If a *single* pure helper performs heavy multi-megabyte transient scratch work, annotate it with `@gc` (or wrap void/pipeline work in `SKStore.withRegionVoid(() ~> ...)` / `SKStore.withRegionPipeline(init, step)`). For multi-step loops that mutate a `Context` across iterations, `SKStore.withCollectedRegion(context, initial, (ctx, state) ~> (nextState, ?result))` reclaims dead scratch after each step without committing mutations until completion. Never let values allocated inside `withRegionLoop(() -> ?T)` escape into outer `mutable` containers (they dangle after region teardown).
- **Compact fixed storage** (`FixedDir.sk`): at init and `purge()`, SKStore automatically selects `SingletonFixedDir` (flat `Array<(Key, File)>`) and `IdentityFSMImpl` (`Array<Key>`) when every row emits 1 value, forwards the input key unchanged, and has no side reads/subdirs.
- **High-fanout tuning flags** (set at `Context::create` time or via env vars — not retroactive on existing persisted DBs):
  - `SKSTORE_COMPACT_READERS=1` — flat array for `<= 8` readers per path.
  - `SKSTORE_BLOCK_READERS=1` — 64-entry sorted blocks for `> 8` readers.
  - `SKSTORE_CANONICAL_READ_PATHS=1` — deduplicates retained `Path` keys in `deps`.
  - `SKSTORE_DELTA_LAZY_RETENTION=1` — avoids full-map merge during lazy retention updates on large lazy dirs.
  - `SKSTORE_WORKERS=<N>` — hard cap (`1..64`) on the lazy global `parallelMap` / `ContextDir.updateKeysParallel` worker thread pool (default `min(nproc, 8)` when `workers == 0`; initialized lazily on first parallel call so `Runtime.openPersistentHeap` sees a single-threaded process).

---

## 7. Guarantees

- **Transactional**: every `Store.transaction` / `runLocked` / `runWithResult` / `runForked` update commits atomically or rolls back cleanly.
- **Concurrent**: multiple snapshot readers (`withContext`) and writers coordinate without blocking readers (locking only at commit).
- **Update-proportional GC**: obstack + persistent refcounting keep GC cost proportional to the **size of the update**, not total heap size.
- **In-memory or persistent**: supports file-backed persistence (`--init` / `--data`), fast historical diffs (`getChangesAfter`), and live subscriptions (`context.subscribe`).

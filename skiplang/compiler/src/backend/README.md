# Reactive incremental backend

Backend of `skc` (used for both persistent `--init`/`--data` builds and
disposable `--one-shot` builds). Design notes:
[SPECIALIZATION.md](SPECIALIZATION.md), [LOWERING.md](LOWERING.md),
[CODEGEN.md](CODEGEN.md), [DWARF.md](DWARF.md). Historical comparison with the
removed sequential backend: [DIFFERENCES.md](DIFFERENCES.md).

## Layout

One file per phase, one module per file:

| File | Module | Role |
|---|---|---|
| `Model.sk` | `ReactiveModel` | Keys and files shared between phases. No computation |
| `IR.sk` | `ReactiveIR` | Specialized IR with structural identities (`FunId`, `ClassId`, `Ty`) |
| `Generic.sk`, `Convert.sk` | `ReactiveGIR` | Generic IR and its conversion from OuterIst: copies of `src/GIR.sk` and `src/OuterIstToIR.sk` owned by this pipeline (LOWERING.md) |
| `Coroutines.sk` | `ReactiveCoroutines` | Generators split into a ramp, a `next` method and the fields of the generator class (LOWERING.md, section 6) |
| `Types.sk` | `ReactiveTypes` | Canonical class types, subtyping with variance, method lookup |
| `Shapes.sk` | `ReactiveShapes` | Scalar shape of a value (scalarization of value classes) |
| `Frontend.sk` | `ReactiveFrontend` | Reuses the existing front end and OuterIst program |
| `Roots.sk` | `ReactiveRoots` | Entry points of the program (main, exports, runtime functions) |
| `Templates.sk` | `ReactiveTemplates` | Request template per generic callable (lazy) |
| `Specialize.sk` | `ReactiveSpecialize` | Global traversal from the roots: reachable instances and known classes |
| `Layout.sk` | `ReactiveLayout` | Memory layout per class: field offsets, array element slot, GC mask, ancestors |
| `Bodies.sk` | `ReactiveBodies` | One specialized `ReactiveIR.Function` per reachable instance |
| `Effects.sk` | `ReactiveEffects` | Whether each function may return and may throw; calls that do not return end their block, invokes of functions that do not throw become calls |
| `Inline.sk` | `ReactiveInline` | Small direct callees inlined into their callers, at -O1 and above |
| `CSE.sk` | `ReactiveCSE` | Calls of tracked, non-@debug functions on deeply frozen values, and constant reads, reused when an identical one dominates them, at -O1 and above |
| `Escape.sk` | `ReactiveEscape` | Objects that never leave their function (only read and written through their fields) allocated in its frame, at -O1 and above |
| `Alloc.sk` | `ReactiveAlloc` | How much obstack memory each function may allocate (nothing, bounded, unbounded) |
| `GC.sk` | `ReactiveGC` | Obstack note and collection points of each function, GC roots in stack slots |
| `Verify.sk` | `ReactiveVerify` | Structural checks of the IR |
| `Text.sk` | `ReactiveText` | Emitted chunks: LLVM text with symbolic metadata references |
| `Emit.sk` | `ReactiveEmit` | Signatures, one chunk per function and per concrete class, DWARF |
| `Link.sk` | `ReactiveLink` | Joins the chunks into one module per unit (source file, class tables, support), compiles the changed ones, `clang++` link |
| `Pipeline.sk` | `ReactivePipeline` | Wires the phases together and runs them |

## Conventions

- Each **operation** of a phase (an eager `map` callback or a lazy compute
  function) is a named top-level function: `computeX(context, ...)`.
- Each phase exposes one **`graph`** function that registers its directories:
  - parameters: the directories (handles) it reads, plus the few plain values
    it needs (converter);
  - result: a tuple of the directories the following phases use.
- `graph` contains no logic beyond registration; logic lives in the named
  operations so it can be read and tested on its own.
- Directory names start with `/reactive/<phase>/`.
- Identities are structural: an instance is `(generic callable, type
  arguments)`, a class is `(generic class, type arguments)` in canonical form
  (`ReactiveTypes.canonical`). No counter, no discovery order.
- No silent approximation: a case the code does not handle is an
  `invariant_violation`, not a skipped request.
- Nothing from the existing backend is reused beyond its inputs (front end,
  OuterIst); the generic IR and its converter are copies owned here. In particular `src/IR.sk`,
  `SFunctionID`, `SClassID` and `FunSpecializer` are not used: the new IR
  has its own structural identities.

## Performance invariants (do not regress)

Changes to `src/backend/` and `SKStore.FixpointDir` must preserve incremental latency, memory bounds, and unit-level reuse:
1. **Per-edit work stays `O(|dirty|)`**: never replace incremental lookups with whole-program scans (`O(|V|+|E|)`) or Cartesian join scans on common single- or multi-node edits. Whole-program passes (`inline`, `vtableSlots`) must remain gated behind `FixpointDir::revisionHandle` or lazy per-key handles so unchanged subgraphs are untouched.
2. **Structural identities only**: every key and symbol must be derived purely from canonical structure/content (never discovery order or global counters), so editing one file never cascades renumbering into untouched `.ll`/`.o` units (`test_multi_function_edit_only_recompiles_touched_unit`).
3. **Bounded parallelism & peak RSS**: cap subprocess and linker fan-out (default `ReactiveLink.kCompileWorkers = 8`, overridable via `SKC_COMPILE_WORKERS` clamped to `1..64`, forwarded to `parallelMap` `clang++ -c` workers plus `ld.lld`/`wasm-ld` `--threads` and `--thinlto-jobs`) instead of passing `workers = 0` (`std::thread::hardware_concurrency()` reports 36+ host cores inside CI containers with a 14 GiB RSS guard).
4. **Compact layouts & obstack discipline**: keep GC-pointer-first field packing (`Layout.sk`), 4-byte wasm32 object tail alignment, `Int16` generator `resumeState`, and `withCollectedRegion` for multi-step cold loops so wasm32 linear memory and native RSS do not regress.
5. **Committed pipeline steps**: `Pipeline.run` drives the phases through `SKStore.runPipeline`, and its drains stop at the next arrow boundary after `stepSliceBytes()` (512 MB, `SKC_STEP_SLICE_BYTES` in tests), so each step is committed (persisted with `--init`/`--data`) and its scratch heap reclaimed. A later step can fail after earlier ones were committed, so nothing a failed step did may be needed by a later invocation: never commit a slice that recorded errors (`drainSlice`), and keep external side effects in arrows (verification and link run in `/reactive/pipeline/linked/`, replayed through `invalidateReader` when the output is missing), so a failure leaves them pending instead of tracking what was linked outside the graph. Never fold the pipeline back into one `runWithGc` step: the whole update then stays in the step heap and is copied again into the persistent heap at commit (35+ GB to build `skc` in release). Whole-program checks (`verifyAll`) must not allocate per instruction: render diagnostics only for actual problems.
6. **Cold-vs-incremental equivalence**: incremental rebuilds (`--data`) must produce the exact same semantic output and IR/object state as a fresh cold build (`--init`), verified by `TestFixpoint.sk` differential tests and `tools/test_reactive_incremental.py`.
7. **Zero `O(|total_graph|)` work on the incremental hot path**: never trigger synchronous full-graph operations (full `palloc` `state.db` compaction cloning `ginfo->contexts`, whole-directory scans, synchronous `MS_SYNC`) inside default `--data` incremental edits (`kDefaultCompactThreshold = 0.0` in `Pipeline.sk`; `runBatch` also sets `compactThreshold => 0.0`). Callers that explicitly want persistent compaction opt in via `SKC_COMPACT_THRESHOLD` (e.g. `0.5` or `1.0`), which configures `MSPersistent{compactThreshold}` in pipeline `onComplete` (`0.0` on `--init` and non-`--data` runs) so `runWithGc` `CStop` compacts at most once with `sync = false` (never hardcode `MS_SYNC`, never add a second post-`runPipeline` compaction call, and keep `compact_unreclaimable_segs` persisted in `ginfo->pool` / `binfo->pool` headers alongside `binfo->str_partial` string isolation and `O(1)` fill-ratio partial bucketing). Any perf/memory optimization on the reactive backend or persistent heap must include an explicit large-graph A/B benchmark (`skc`, `skargo`, `skdb`, `skipruntime`) measuring cold build, incremental p50/p99 edit latency, peak RSS (`old_live + new_live`), and multi-edit `state.db` growth.
8. **Intermediate-phase `O(|delta|)` & no-op zero-work**: verify not only that untouched `.o` files are skipped, but also that intermediate phases (`Specialize`, `Bodies`, `Effects`, `Inline`, `Escape`, `Emit`) recompute only `O(|dirty|)` keys on a 1-function edit, and that no-op or non-line-shifting comment-only `--data` runs (or comment edits without `-g`) perform zero `.o` recompilation, zero relink, and zero redundant `gContextSync` commits.
9. **Multi-edit trajectory stability**: repeated edit / delete / revert trajectories (20–50+ steps) on `state.db` must not cause unbounded growth in `palloc` segments, `DeletedDir`, tombstones, or `lazyGets`, and must remain semantically identical to a cold build.
10. **GC × persistence cross-process integrity**: binaries compiled with `parallel_map` and persistent `state.db` (`--init` followed by `--data` in a fresh process) must intern every reachable object (including C-runtime-allocated strings on worker threads) with no un-interned GC/obstack pointers persisted in `state.db`.

## Data flow

```
Frontend → Roots → Templates (lazy) → Specialize ─┬─ instances → Bodies → Effects → Inline → CSE → Escape → Alloc, GC ─┐
                                                  ├─ classes → Layout ──────────────────────────────────────────────────┤
                                                  └─ dispatch ──────────────────────────────────────────────────────────┴→ Emit (signatures, chunks) → Link
```

## Status

| Phase | State |
|---|---|
| Frontend, Roots | Reuse the existing code |
| Templates | Calls, method calls, objects, type switches, generators, every type used by the body |
| Specialize | Canonical classes (metaclasses, `Option` styles, chilled mutability), extends and variance subtyping, inherited methods through method sources, `tparamInherit`, frozen variants, polymorphic recursion error |
| Specialize | Also outputs the method table of each live class (selector → instance), and the virtual calls that can reach a single implementation among the live classes, which Bodies makes direct (as the existing optimizer does, from the whole program), and compiles the `call` method of every live closure class (called by the runtime through vtable slot 0) |
| Specialize | Incremental: backed by `SKStore.FixpointDir` (`specialize/closure`, with bipartite join `classes ⋈ virtualCalls` and DRed deletion). Per key from the closure and its join payloads: `instances`, `classes`, `dispatch` (method table of each live class) and `devirtualized` (one row per call); `closure`'s revision handle triggers `inline` (when enabled) and `emit/vtableSlots` |
| Layout | Fields in declaration order, aligned, after the layout of the supertype with most fields; multi-parent hierarchies solved incrementally via `FixpointDir` (`layout/multi-closure`) |
| Bodies | GIR translated to `ReactiveIR`: scalarized values, direct and virtual calls, devirtualized final methods, `Option` objects, fields and `isSome`, value class `with`/type switches, invoke/landing pads, generators, unreachable code. Each instruction keeps its source position. Verified structurally (`Verify.sk`) |
| Inline | Direct calls of small callees (src/inline.sk's heuristic, limit 15), decided on the body before its own inlining; each function a lazy entry reading the inlined bodies of its inlinable callees only, so an edit recomputes the functions that inlined the edited one. No inlining inside a recursive component. Then virtual calls on receivers built in the function become direct, and inlined when inlinable (two rounds) |
| Emit | Calls, intrinsics expanded inline, objects, arrays, fields, `with`, constants (lazy init + intern), exceptions, int/string/type switches, multiple results, vtables with sorted method tables and ancestors. DWARF 5: signatures, line table, parameters and locals (DWARF.md, LOWERING.md section 4), lexical blocks, generator variables as fields of the generator object |
| Link | One object per source file (CODEGEN.md, section 5), compiled again only when its module changed; `clang++` with `lld` (ThinLTO from `-O2`) on native, `wasm-ld` on `wasm32-unknown-unknown`, `llvm-link -S` for `--emit=llvm-ir` |

### Not supported yet

See [DIFFERENCES.md](DIFFERENCES.md): every difference with the sequential
backend, supported or not.

### Validation

`tests/reactive/codegen/run.sh` compiles each program with the default reactive backend,
compares its output with the existing backend's, and verifies the DWARF:

| Program | Covers | Result |
|---|---|---|
| `min` | String literal, runtime entry | same output |
| `arith` | Recursion, `Int` intrinsics, `toString` | same output |
| `features` | Base class with children, virtual calls, type switch, value class, const array, closures (`map`), tuples, `Vector.sort`, `Map`, `try`/`catch`, `Option`, string switch | same output |
| `debug_params` | Value class, `String`, `Array`, object parameters | same output; gdb and lldb show every parameter |
| `debug_locals` | Locals bound once, reassigned, captured, value classes, arrays | same output; gdb shows every local at `-O0` |
| `debug_scopes` | Two variables of one name in two blocks | same output; each one shown in its block |
| `generators` | `yield`, `yield break`, generic generators, generators in methods and lambdas, exception in a generator, `String.split` | same output |
| `debug_generator` | Variables of a generator across yields, resume state | same output; gdb shows them at `-O0` and `-O2` |
| `gc` | `localGC()` with one and several roots, `@gc`, `@no_gc`, automatic collection, exception, generator, closure | same output |

`llvm-dwarfdump --verify`: no errors. `make gdb` / `make lldb` in
`tests/reactive/codegen` run the debugger scripts at `-O0` and `-O2` and
compare with the recorded expectations (`*.must`: values required).

## Comparison with the existing specializer

On `tests/reactive/specialization/ok.sk.in` (which pulls a part of the
standard library through `print_string` and the runtime roots):

| | Existing specializer (`FUNCTION_IR`) | New traversal |
|---|---|---|
| Instances | 1133 | 1146 |
| Common | 1133 | 1133 |
| Only in one | 0 | 13 |

Every instance the existing specializer produces is found. The 13 extra ones
come from calls on final classes whose covariant subclasses exist, such as
`Vector<Doc>::slice` with `Vector<Doc.Concat>` known. Reading
`Specializer::noteCalledMethod` and `inherit`, the existing specializer is
order dependent here:

- a call on a final receiver only records the method on the receiver
  (`addMethod`), it does not visit the receiver's existing subtypes;
- `inherit(super, sub)` forwards every method recorded on `super` to a
  concrete `sub`, but only when that subtype relation is created.

So the method reaches `Vector<Doc.Concat>` if that class is related to
`Vector<Doc>` after the call, and not if it was related before. The new
traversal computes the same closure in both orders. Which result is required
depends on whether a value cast to `Vector<Doc>` can reach code that does not
devirtualize; this is recorded as an open question in SPECIALIZATION.md.

Reproduce: `measure/compare_instances.py` in
`tests/reactive/specialization/`.

## Development

- `skargo check` from `skiplang/compiler` validates the code.
- `skargo build -r --bin skc` builds `target/host/release/skc`; run it with
  `--sysroot target/host/release/deps --export-function-as
  main=skip_main -o prog prog.sk`. The LLVM modules and objects are kept in
  `prog.objs/`.
  `-O0` keeps the parameters visible in the debugger. Set
  `SKC_NEW_BACKEND_DUMP=<file>` to write the instances, classes and parents,
  `<file>.requests` with the requests of each instance and `<file>.ir` with
  every specialized function.
- With `--init state.db` then `--data state.db`, the state is persisted and
  the next invocation only recomputes what changed: the modules and objects
  of the edited units, and the link when an object changed or the
  executable is missing.
- `SKC_FULLY_TRACE=1` prints the counts of each phase, the structural
  checks of every function (ReactiveVerify), the time and obstack size after
  each step of the pipeline (`[fully]`), and the time, count and obstack
  bytes of each kind of request of the traversal (`[reachable]`).
  `SKSTORE_PROFILE=1` adds one `##SPAN##` line per SKStore arrow.

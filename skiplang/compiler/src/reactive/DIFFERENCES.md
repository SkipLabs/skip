# Differences with the sequential backend

What `skc` (reactive backend, default via `--incremental-backend`) does differently from the sequential backend (`--no-incremental-backend`: `src/specialize.sk`, `src/optimize.sk`, `src/lower.sk`, `src/gc.sk`, `src/AsmOutput.sk`), on purpose or not yet. Programs must print the same output with both: `tests/reactive/codegen/run.sh` checks it.

Keep this file up to date with every change that adds or removes a
difference.

## 1. Obstack collection (`Alloc.sk`, `GC.sk`)

Same rules as `src/gc.sk` (LowerLocalGC) and `funAllocAmount`: a note at
entry, collections at `localGC()`, before returns and throws of `@gc`
functions, and before returns and throws of functions that may allocate an
unbounded amount with `--autogc`; nothing in `@no_gc` functions. Same
runtime functions. Today they do nothing (`prelude/preamble/preamble64.ll`,
`runtime.c`), so the differences below have no effect at runtime yet.

| Topic | Existing backend | New backend |
|---|---|---|
| When the analysis runs | After the optimizer (inlining, dead code) | After `Inline`, `CSE`, and `Escape` (`Pipeline.sk`), without full Skip-level dead-code elimination |
| Redundant `localGC()` | Some removed by the optimizer (e.g. `oneRoot` in the `gc` test) | Kept: only consecutive manual collections are merged |
| One root, manual collection | `SKIP_Obstack_collect1` | `SKIP_Obstack_collect` with a one-entry buffer |
| No root, manual collection | `SKIP_Obstack_collect0` | `SKIP_Obstack_collect` with an empty buffer |
| Roots | SSA values, relocated through the call results | Stack slots (`Spill`/`Reload`), moved in place; LLVM promotes them to registers when optimizing |
| Fields of live stack objects (local variable boxes) | Not a concept (boxes are optimized away) | Every GC pointer field is a root, moved in place |
| Escape routes | Parameters whose class allows a pointer escape (escape analysis) | Every GC pointer parameter that is not frozen (no escape analysis): more roots, never fewer |
| Allocating intrinsics | Instruction kinds (`StringConcat`, `ArrayAlloc`...) | A fixed list (`ReactiveAlloc.kAllocatingIntrinsics`) |
| Stack objects | Not counted as allocations after the optimizer | Not counted (`NewObject` with `onStack`). Their GC pointer fields are roots while any live value may reach them, through casts or the fields of other stack objects; their slot is zeroed at entry, so a collection on a path where one is not built yet reads null pointers |
| `Debug.getMemoryFrameUsage` | `SKIP_Obstack_usage` (not in the runtime either) | Aborts at runtime |

Possible later work (only if needed): run the analysis after an inlining
pass, an escape analysis for the escape routes, `collect1` for one manual
root.

## 2. Optimization

| Topic | Existing backend | New backend |
|---|---|---|
| Skip-level optimizer (inlining, CSE, dead code, devirtualization) | Yes | Inlining, and devirtualization of the calls on receivers built in the function (`Inline.sk`), and of the non-closure virtual calls with a single implementation among the live classes (`Specialize.sk`, `devirtualized`; `call` on closure types uses vtable slot 0 and is not indexed, to avoid pairing every closure class with every closure type); CSE of calls and constant reads (`CSE.sk`); the rest is left to LLVM (`-O` passed to `clang++`) |
| Inlining decision | On the body after its own inlining, cycles broken by popularity and processing order | On the body after its own inlining too, computed from per-function cost summaries by one node (`ReactiveInline.inlinables`) without building the inlined bodies; never inside a recursive component of the direct call graph |
| Inlined code in the debugger | Positions of the callee (`InlinedPos`) | Position of the call; the callee's variables are not described |
| `@debug` (no CSE of calls) | Respected by the optimizer | Respected (`CSE.sk`) |
| CSE of calls | Same rule (`peephole.sk`, canCSECall), also on virtual calls whose implementations all allow it | Direct calls only, not on invokes; not on intrinsics, which LLVM merges once expanded |
| `@cpp_virtual` (no devirtualization) | Respected | Respected for final base-class method devirtualization (`Convert.sk`); calls on final receivers, receivers built in the function after inlining, and single-live-subtype virtual calls are still devirtualized |
| `@no_return`, `@no_throw`, `@may_alloc` on natives | Used by the optimizer and the GC analysis | Same (`Effects.sk`, `Alloc.sk`) |
| Whether a function returns, throws | Computed per body after optimization (`returns`, `canThrow`); calls that do not return end their block (`ipa.sk`); `noreturn`/`nounwind` on definitions, `noreturn` on calls | Computed per body before inlining, by strongly connected components (`Effects.sk`); same uses, and invokes of functions that do not throw become calls. Virtual calls: the union of the method tables' targets (the existing backend assumes they return and throw) |
| Inlining cost of the paths that never return (`throw`, `invariant_violation`) | Counted | Free (`ReactiveInline.coldBlocks`): `Int::chr` is inlined |
| Instances | Discovery order dependent in a few cases (README.md, comparison) | Same closure in any order; a few more instances |

## 3. Code generation

| Topic | Existing backend | New backend |
|---|---|---|
| Classes and vtables | Global vtable slots | Direct vtable slots (`Emit.sk`, `computeVTableSlots`), greedily colored per connected component of `(classes, selectors != "call")` with one SKStore row per selector (`emit/vtableSlots`); `call` (closures) fixed at slot 0, method slots from byte offset 32 (CODEGEN.md) |
| Type switches (`match` on classes) | 1-byte tag in vtable + jump table | Concrete (final) cases load `classHash` (`vtable[3]`, FNV-1a of the generic class name) and emit an LLVM `switch i64`; non-final base/trait cases scan `ancestors` via `sk_backend_has_ancestor` (`Emit.sk`). Under `--release`, `IR.Unreachable` emits bare `unreachable` (matching `AsmOutput.sk`) so LLVM folds exhaustive switches |
| Global constants (`const`) | Free `..computeConst` inlined at `GetConst`; others guard init with a single `..all_initialized` flag | Pure literal `..computeConst` folded directly at `GetConst` (`Emit.sk`, `emit/constValues`); remaining `GetConst` reads guard `sk.constinit` with a shared `@"sk.consts.initialized"` flag set by `SKIP_initializeSkip` |
| Fields inherited from several unrelated supertypes | Supported (greedy coloring per connected component) | Supported (`Layout.sk`, greedy coloring per multi-parent connected component; single-parent hierarchies stay purely local) |
| Frozen bit in vtables | Set | Not set (no runtime check reads it) |
| LLVM modules | One for the whole program (`--no-incremental-backend`): LLVM inlines across the program | One per unit; from -O2 on non-Apple targets, ThinLTO across units at the link (`Link.sk`), with a cache. The link optimizes at -O3 even at -O2 (`kThinLTOLinkLevel`). Disabled on Apple Mach-O targets where `ld64.lld -flto=thin` drops unwind FDEs |
| Unused functions and class tables | Removed by the optimizer's dead code elimination | Removed when linking: only the chunks reachable from exported functions and non-trivial global constant initializers (calls, vtables, const initializers) are assembled (the `link/kept-closure` fixpoint) |
| Functions and tables with the same contents for several types | One per type, identical definitions merged by skc (`mergeIdenticalAsmDefs`, recursive equivalence) | One per type, identical ones folded by lld at -O1 and above (`--icf=all --ignore-data-address-equality`); lld does not see two copies equal when each refers to the other |
| Runtime class identity (`native_eq`, `SKIP_hash`) | Generic class; closures per specialization | Same (`ClassLayout.typeIdentity`) |
| Objects without fields (meta objects of `class(x)`, `Nil`...) and empty arrays | Static images (`.image.*`) | Static images (`sk.image.*`) for all stateless objects (including `mutable` empty objects and zero-capture closures) and empty arrays; `.getClass` calls of final classes replaced by the image |
| Obstack allocation coalescing | Batches fixed-size `ObstackAlloc` in each basic block up to 2048 B (`src/alloc.sk`) | Same at `-O1` and above, also across straight-line `Jump` chains (`Emit.sk`, `planAllocCoalescing`) |
| Local variable boxes no closure captures | Optimized away | `alloca` in the frame (`GObject.onStack`) |
| Other objects that never leave their function (closures whose call was inlined and the boxes they capture, `Range` iterators) | Optimized away (specialization, inlining, local optimizations) | `alloca` in the frame after inlining and CSE (`Escape.sk`); not when built in a loop and stored into another object |
| Generators | `coroutine.sk`, after optimization | `Coroutines.sk`, before specialization (LOWERING.md, section 6) |
| Async functions | Compile error (no `Awaitable` in `std`) | Compile error (no `Awaitable` in `std`; dead async lowering removed) |
| DWARF | Line tables (always emitted in LLVM) | Parameters, locals, lexical blocks, generator variables (DWARF.md); off by default and enabled with `-g` / `--debug-info` (`Emit.emitDebugInfo`, `Link.linkConfig`) |

## 4. Pipeline and outputs

| Topic | Existing backend | New backend |
|---|---|---|
| `--emit` | `link`, `llvm-ir`, `sklib`, `cdylib`; `--no-link` | All supported (`link`, `llvm-ir`, `sklib`, `cdylib`, `--no-link`); unit `.ll`/`.o` kept in `<output>.objs/` |
| Objects | One module (`--no-incremental-backend`) | One object per source file, the class tables, the support code; assembled and compiled in the SKStore graph, again only when its text changed or its object/stamp is missing or mismatched (CODEGEN.md, section 5); linked with `lld` at every optimization level (overridable via `--link-args`) |
| WebAssembly | Supported (`llvm-link` -> `opt` -> `llc` -> `wasm-ld`) | Supported (`wasm32-unknown-unknown`): 4-byte layouts and headers, per-unit `clang++ --target=wasm32-unknown-unknown` (with `-flto=thin` from `-O2`) and `wasm-ld` with `--thinlto-cache-dir` |
| Persistence between runs (`state.db`) | With `--init`/`--data` | Same; the graph is registered once (`getOrCreateGraph`), and the executable is not linked again when no object changed and it exists |
| `--batch` | Supported | Supported (`ReactivePipeline.runBatch`, shares stdlib typing via `withForkedContext`) |
| `--asan`, `--sample-rate` | Supported | Not supported |

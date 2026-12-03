# Lowering bodies in the new backend

Design of the conversion from OuterIst to `ReactiveIR` owned by the new
pipeline. Status: steps 1 to 5 done (section 9).

## 1. Why

Today `Bodies.sk` reads the generic IR (GIR) produced by
`OuterIstToIR.Converter`, the converter of the existing pipeline. Two
problems:

| Problem | Consequence |
|---|---|
| The GIR is shared with the existing specializer | Any change needed by the new backend (debug variables, generators) would touch the existing pipeline. The two pipelines must have no link |
| The GIR has no local variables | A local bound once (`x = f()`) is the value of `f()` itself; its name survives nowhere. The debugger can only show parameters |

Decision: the new pipeline converts OuterIst itself. It keeps using the front
end and the OuterIst program as inputs, and nothing after them.

## 2. Inputs and what is duplicated

| Existing code | Lines | New pipeline |
|---|---|---|
| Front end, `SkipMakeOuterIst.program` (OuterIst skeleton) | – | Reused as input |
| OuterIst body lowering (`SkipLowerOuterIst`: typed AST to OuterIst statements, match compilation, `SkipOptimizeLocals`) | – | See section 3: our own lowering pipeline, without `SkipOptimizeLocals` |
| `GIR.sk` (`GTapply`, `GClass`, `LazyGClass`, `GField`, `GMethodDef`...) | ~600 | Duplicated as `ReactiveGIR` (`Generic.sk`): generic types and classes of the reactive pipeline |
| `OuterIstToIR.sk`, classes (`getGClass`, metaclasses, closure and tuple classes, `Option`) | ~1 500 | Duplicated in `Classes.sk` |
| `OuterIstToIR.sk`, callables (`LazyGFun`: functions, methods, closures, `inspect`, `getClass`, constants, factories) | ~1 000 | Duplicated in `Callables.sk` |
| `OuterIstToIR.sk`, body emission (`OuterIstEmitter`) | ~2 000 | Rewritten in `Lower.sk`: emits generic `ReactiveIR` directly, with debug variables |

Rewritten rather than copied where the existing code mixes concerns (GIR
instruction ids, `LocalVariable` boxes, superposition). The duplicated parts
keep the same behaviour so that programs give the same output; this is
checked by `tests/reactive/codegen/run.sh` at every step.

## 3. OuterIst lowering and local variables

The OuterIst bodies are lowered on demand (`CallableDef.lower`) by
`SkipLowerOuterIst.loweringPasses`:

1. `EnsureOuterIstVisitor`: typed AST to OuterIst statements;
2. `SkipLowerMatches.MatchCompiler`: pattern matching to switches;
3. `SkipOptimizeLocals.LocalsOptimizer`: removes aliases, dead writes and
   unobserved expressions.

Pass 3 removes source variables (`y = x` disappears, `y` becomes `x`), so a
debugger can no longer show them. The new pipeline runs **its own lowering
pipeline**: passes 1 and 2 (front end transformations, they do not lose
information), not pass 3. The optimizations of pass 3 are done later on the
IR, where a removed variable keeps a debug location (section 4).

Open question: `SkipMakeOuterIst` also introduces compiler temporaries (names
with `!`, such as `break!12`); they are marked artificial and not shown.

## 4. Debug variables in the IR

New IR data, as required by DWARF.md section 7:

```
class DebugVar(name: String, ty: Ty (source type), scope: ScopeId, pos: FileRange,
               kind: Param | Local, artificial: Bool)
class Scope(id: ScopeId, parent: ?ScopeId, pos: FileRange)   // lexical blocks
Instr: DebugValue(var: DebugVarId, values: Array<ValueId>, fragments)
```

| OuterIst | IR |
|---|---|
| `Bind(binding, Some(expr))` | value of `expr`, then `DebugValue(var, value)` |
| `Assign(localVar, expr)` (reassigned local) | new SSA value (no `LocalVariable` box when not captured), then `DebugValue` |
| Local captured by reference by a closure | the box is kept; `DebugValue` with a location through the box (`DW_OP_deref`) |
| Value class local | one `DebugValue` per scalar leaf, with its fragment |
| `Seq`, branches, loop bodies | a `Scope` per block that binds variables |

Rules (checked by `Verify.sk`):

- a `DebugValue` never keeps a value alive;
- when a value is removed, the `DebugValue` becomes undefined (`poison`), it
  is not dropped;
- specialization copies `DebugVar`s with substituted types (`Foo<T>` becomes
  `Foo<Int>` in the debugger).

Emission: `DILocalVariable` and `#dbg_value`, `DILexicalBlock` per scope.
Locals reassigned without a box become SSA values: this removes the
`LocalVariable` allocations the GIR emits today.

## 5. Async and await

Not supported by the new backend: converting an `async` function, an `async`
block or an `await` expression is a **compile error** at its position
(`ReactiveGIR.unsupportedAsync`). Bodies are converted only when the
traversal reaches them, so an unused `async` function does not fail.

Note: async does not work with the existing backend either. The standard
library no longer defines the class `Awaitable` that `^T` stands for, so the
front end stops on `Class definition not found: Awaitable` before any
backend runs, and the language tests using async are disabled
(`tests/**/*.disabled_async`). The new backend's error is only reached once
`Awaitable` exists again.

## 6. Generators

The existing implementation (`coroutine.sk`) is not reused. `Coroutines.sk`
(module `ReactiveCoroutines`) splits a generator body on the generic IR,
before specialization:

1. the converter keeps the body as written: `GYield` in the middle of a
   block, `GYieldBreak` as a terminator, with its `GDebugBind`s. The body's
   return type is `GeneratorLazyGClass(body)`, applied to the yielded type
   and the body's type parameters;
2. `plan` runs a backward liveness on the body and assigns a field to every
   value live across a `yield`. The parameters are always fields (the ramp
   stores them). A `LocalVariable` box on the stack that is live across a
   yield and only read, written and described becomes the field itself (the
   variable is the field); any other such box moves to the obstack and its
   pointer is a field;
3. the generator class (`Converter.createGeneratorGClass`, a lazy class
   computed from the body) extends `Iterator<T>` from the template
   `Iterator.Generator`, with the fields `resumeState`, then the plan's;
4. the ramp (`ramp`, what the callable compiles to) allocates the generator
   with state 0 and the parameters, and returns it;
5. `next` (`next`) starts with a dispatch block: load `resumeState`, store
   "done" (1), switch to the entry (0) or to the block after a yield (2 and
   up). A `yield x` stores its resume state and returns `Some(x)`; a
   `yield break`, the end of the body or an exception leave the state
   "done", where `next` returns `None()`. A kept value is stored right after
   its definition (or at the start of the successor, for an invoke result)
   and loaded before each use;
6. debug: the `GDebugBind` of a kept variable is rewritten to the generator
   object, `byRef` with the field name (`GDebugBind.field`, carried as
   `DebugValue.paths[0]`). Emission describes it as `DW_OP_deref,
   DW_OP_plus_uconst offset` from a slot holding the generator pointer,
   written in the prologue (`-O0`), or a `#dbg_value` of the parameter in the
   entry block (optimized). `__resume_state` is the state the current call
   resumed from.

The three parts recompute the same plan from the body: no phase reads
another one's output, and only an edit of the body invalidates them.

Room for SkipLabs/skip#1468: `yield from` is a resume state looping on the
inner iterator before resuming; a `return` in a generator body already
jumps to the done state. Neither changes the structure.

## 7. Data flow after the change

```
Frontend → Roots → Lower (lazy, per generic callable) ─┬→ Templates (requests)
                                                       └→ Coroutines (generators)
Reachability → Bodies (specialize generic ReactiveIR) → Emit → Link
```

- `Lower` replaces the GIR as the source of generic bodies. Lazy, like the
  templates today, since only reachable callables are needed.
- `Templates` reads the generic `ReactiveIR` instead of the GIR.
- `Bodies` substitutes type arguments in the generic `ReactiveIR`, instead of
  translating GIR.
- `O.Converter` and every `O.*` type disappear from `src/reactive`.

## 8. Steps

Each step ends with `skargo check`, `tests/reactive/codegen/run.sh` (same
output as the existing backend), and `make gdb` / `make lldb` in
`tests/reactive/codegen`.

| Step | Content | Visible result |
|---|---|---|
| 1 | `Generic.sk`, `Classes.sk`, `Callables.sk`: generic types, classes and callables of the new pipeline. `Types`, `Shapes`, `Reachability` switch to them | Same outputs, no `O.*` types left outside `Lower` |
| 2 | `Lower.sk`: OuterIst to generic `ReactiveIR`, own lowering pipeline (section 3). `Templates` and `Bodies` switch to it; the GIR is no longer read | Same outputs, GIR unused |
| 3 | Debug variables (section 4) and their DWARF | gdb and lldb show locals, reassigned locals, captured locals, value class locals, at `-O0` and `-O2` |
| 4 | Async and await: compile error | Clear error message |
| 5 | Generators (section 6) | `String.split` and `features` with `split` work; locals of a generator visible in the debugger |

Tests added along the way, in `tests/reactive/codegen`: `debug_locals`
(locals, scopes, reassignment, captures, value classes), `generators`
(yield, yield break, exception in a generator), `async_error` (expected
compile error).

## 9. Progress

| Step | State |
|---|---|
| 1 | Done: `Generic.sk` and `Convert.sk` (module `ReactiveGIR`) are copies of `src/GIR.sk` and `src/OuterIstToIR.sk` owned by the new pipeline. `src/reactive` no longer refers to `OuterIstToIR`, `AsmOutput`, `LowerConst` or `types.sk` |
| 2 | Done by evolving the copy (decision: no rewrite): reassigned locals no closure captures live in the stack frame instead of the heap; lexical blocks. The GIR stays the generic IR |
| 3 | Done on the copy: own OuterIst lowering without `SkipOptimizeLocals`, `GDebugBind` in the generic IR, `DebugValue` in `ReactiveIR`, DWARF for locals (below) |
| 4 | Done: compile error (section 5) |
| 5 | Done: `Coroutines.sk` (section 6). Tests `generators` (yield, yield break, generic generators, methods, lambdas, exceptions, `String.split`) and `debug_generator` (variables of a generator in the debugger) |

Debug variables as implemented:

| Variable | Encoding |
|---|---|
| Parameter | At `-O0`, a stack slot written in the prologue (stores without location, so `prologue_end` comes after them) and `#dbg_declare`. When optimizing, `#dbg_value` |
| Bound once | At `-O0`, a stack slot written at each binding, followed by a `#dbg_value` of the slot address with `DW_OP_deref`: the location starts at the binding, so the debugger never shows the slot before it is written (a `#dbg_declare` would cover the whole function). LLVM drops `#dbg_value` of a register value with no later use even at `-O0`, hence the slot. When optimizing, `#dbg_value` of the value |
| Reassigned, not captured | The `LocalVariable` box is an `alloca` of the frame (`GObject.onStack`), declared with `DW_OP_plus_uconst 8`: at `-O2` mem2reg moves it to registers and the variable stays visible |
| Captured by reference | The box stays on the obstack (the closure may outlive the frame): at `-O0` a stack slot holding the box pointer, declared with `DW_OP_deref` |
| Value class | One fragment per scalar leaf; a single leaf is described directly (LLVM forbids a fragment covering the whole variable) |
| `Array<T>` | As for parameters: pointer to `T[]`, length computed from the pointer |
| Compiler temporaries | Not described: `x!<n>` is the source variable `x`; `!tmp<n>`, `_tmp<n>`, `var!<n>`, `jumpLab!<n>`, `tmp:exc:x` and `returnvalue!!` are internal |

Lexical blocks: `then` / `else` branches and the statements of a
`JumpBlock` (loop bodies, match cases) open a `GScope`; each GIR instruction
records its block (`GFunction.instrScopes`), carried to `ReactiveIR.Block`.
Emission gives each block a `DILexicalBlock`, the instructions of the block
locations in it (so the block gets its address ranges), and the variables
of the block a `#dbg_declare` located in it. Two variables of one name in
two blocks are two variables.

Checked by `tests/reactive/codegen/debug_locals` and `debug_scopes`
(`run.sh`, `make lldb`, `make gdb`, with `.must` files of required values).
Known gap: a value class captured by reference is not described (reported
in the emission notes).

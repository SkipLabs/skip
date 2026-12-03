# Specialization in the rewritten Skip backend

Design notes for monomorphization in the rewritten `skc` backend.
Status: **design, backed by measurements on the current compiler**. Nothing
described here as "target" is implemented yet.

## 1. Goal

Specialization turns generic functions and classes into concrete
instantiations (`depth<Int>`, `Foo<String>`) before optimization. The rewrite
aims to:

- make it **incremental by construction**: an edit re-runs only the work whose
  inputs changed;
- read each generic body **once**, not once per instantiation;
- **terminate** on every program the type checker accepts, reporting an error
  instead of looping;
- produce stable identities, so downstream caches (optimizer, emission, DWARF)
  are not invalidated by renumbering.

## 2. Current design

The current specializer was shaped to feed the phases after it, which expected
one global mutable environment.

Pipeline (`../compile.sk`, around line 1300):

`specialization/round × N → latch → scalarize → layout → function-ir/*`

- **Discovery** runs in SKStore rounds (`/specializer/merge1/<n>/`) until no
  work is left. State is global and mutable: the `SClass` table, the subtype
  relation, the methods known per class.
- For each discovered instantiation, `specializePendingFunCPS`
  (`../specialize.sk`, around line 1960) **re-reads the whole generic body**
  (every `GInstr`) only to find what it requests.
- Adding a subtype pushes already-called methods to it (`noteCalledMethod`,
  `inherit`, `../specialize.sk` around lines 3483 and 2380). This is why
  discovery is a fixed point.
- Later, `function-ir/generic` caches one `GFunction` per generic callable
  (`generateGenericFunctionIR`, `../specialize.sk:4008`), and
  `function-ir/instantiate` (`generateFunctionIR`) **reads the body again** to
  produce the specialized IR.

Each instantiation therefore reads its generic body twice.

## 3. Measurements

Taken on `skargo` (25 files, about 1,500 emitted functions), compiled directly
with `stage1/bin/skc` on aarch64. Scripts and inputs are in
[`../../tests/reactive/specialization/`](../../tests/reactive/specialization/README.md).

### Phase timings (release, `--one-shot`, cold)

| Phase | Time |
|---|---|
| `release/frontend` | 2,373 ms |
| `release/outer` | 508 ms |
| `release/specialize` | 298 ms |
| `release/assemble` | 153 ms |
| `release/optimize` | 624 ms |
| lowering, asm graph, write | ~310 ms |

Specialization is about 7% of a cold build. The value of the redesign is
mainly incremental, not cold-build speed.

### Instantiations per generic callable

From the `FUNCTION_IR` / `GENERIC_IR` traces of the incremental compiler
(`--debug-skstore`):

| Metric | Value |
|---|---|
| Instantiations (specialized bodies) | 4,803 |
| Distinct generic callables | 1,821 |
| Ratio | 2.64 |
| Body reads saved by reading each generic body once | 2,982 (62%) |
| Callables instantiated once | 1,602 (88% of callables) |
| Callables instantiated more than once | 219, producing 3,201 instantiations (67%) |

Most instantiated: `Array::size` (125), `Unsafe.array_get` (112),
`FastOption.SentinelOption::isSome` (93), `Array.ValuesIterator::next` (78),
`Array::each` (52).

### Type arguments (proxy for type-dependent requests)

Of the 3,201 instantiations of callables instantiated more than once:

| Type arguments | Instantiations |
|---|---|
| Reference types only | 2,865 (90%) |
| At least one scalar or value-like type | 336 (10%) |

With reference types only, the body has the same machine shape; only class
identity differs (vtable requests, devirtualization, `TypeSwitch`). This is a
proxy: type-dependent requests were not measured instruction by instruction.

### Identical bodies

| Configuration | Functions in `.ll` | Already merged by `mergeIdenticalAsmDefs` (all defs) | Still identical once callee names are ignored |
|---|---|---|---|
| Default skc optimizations | 1,489 | 530 / 3,957 | 172 (12%) |
| No skc optimization | 2,839 | 1,116 / 5,670 | 502 (18%) |

The existing merge happens at the very end, after optimization. The remaining
12-18% are chains such as `Array<A>::each -> f<A>` vs `Array<B>::each -> f<B>`.
These figures are an upper bound: the script treats all callees as equivalent.

### Limits

One small program. `skc` itself has 29,541 functions and a richer class
hierarchy; its proportions may differ. Measuring it with `--debug-skstore`
would produce hundreds of gigabytes of trace.

## 4. Polymorphic recursion: the current compiler does not terminate

There is no bound today. The only guard is a comment at
`../specialize.sk:2209`: `// TODO: Detect type loops causing infinite
recursion here.`

| Program | Case | Result |
|---|---|---|
| `ok.sk` | `depth<T>` calls itself with the same `T` | 3 s |
| `chain.sk` | Finite chain `d0<T> -> d1<Array<T>> -> d2<Array<Array<T>>>` | specialization 55 ms |
| `poly_fun.sk` | `depth<T>` calls `depth<Array<T>>` | **never ends** (killed after 120 s) |
| `poly_class.sk` | `base class Nest<T>` with child `Deeper(inner: Nest<Array<T>>)` | **never ends** (killed after 120 s) |

The front end accepts both programs (`release/outer` completes); the loop is in
`release/specialize`, and memory grows steadily (168 MB to 211 MB in 20 s).
The user sees a hung compiler and no error.

## 5. Target design

`generic IR + request template (lazy, per callable) → reachability (one global node) → live set → class data (eager) → specialized bodies (eager, parallel)`

### 5.1 Request template (per generic callable)

Computed **once per generic callable**, next to its generic IR, and cached.
It lists what the body requests, expressed with the type variables:

```
depth<T>:
  call   depth [Array<T>]
  class  Array<T>
  method toString on Int
```

Some requests can only be decided with concrete types: a method call on `T` is
virtual or direct depending on whether the class is final; an operation on
`_` (tAny) is unreachable. The template keeps these **symbolic** ("call `m` on
`T`") and the traversal resolves them. That is a small computation on types,
not a re-read of the body.

Templates are the one natural use of laziness: the traversal **reads** them
(`getArray` on a lazy directory) only for the callables it reaches, so unused
standard library functions never get a template. A template changes only when
its body changes.

### 5.2 Reachability (the global traversal)

A single SKStore node. It walks **request templates only**, never IR, starting
from the roots (`main`, exports, runtime functions):

- a direct call makes the callee instantiation reachable;
- an instantiated concrete class becomes **live**;
- a virtual call to `m` on `Base<X>` makes the implementation of `m` reachable
  for every live subclass of `Base<X>`, including ones discovered later;
- each step substitutes type arguments into small type terms.

It visits only **reachable** instantiations, as today. Its output is the set of
reachable instantiations and live classes, as identifiers.

The closure is **recomputed from scratch** from the roots whenever an entry it
read changes. This handles deletions for free (a class no longer instantiated
disappears), and SKStore's early cutoff keeps downstream work cached when the
result does not change.

It is only viable if the closure handles identifiers only: the type work
(substitution, canonical types, method lookups, ancestors) is cached per
instance and per class in lazy directories (`resolved`, `classInfo`,
`Specialize.sk`), so an edit only redoes it for the instances whose template
changed. Measured on `tests/reactive/codegen/features` (1467 instances, 892 live
classes): redoing the type work in the closure cost 170 ms per edit, more than
the existing backend's non-incremental specialization (91 ms); with the cache,
61 ms, of which about 10 ms read the cached entries. A closure on numbers alone
takes 0.7 ms: the rest is the virtual dispatch tests and the closure's own sets.

Variance stays the expensive part: finding the subtypes of `Foo<Base>`
includes `Foo<Derived>`. The existing variance index (`SKC_INDEX_VARIANCE`,
`gclassArguments`) should be reused.

### 5.3 Termination

The traversal decides what gets forced, so it is where polymorphic recursion is
bounded:

- **growth detection**: report an instantiation reached from a strictly smaller
  instance of itself (`depth<T>` reaching `depth<Array<T>>`), with the cycle in
  the error (`depth<Int> -> depth<Array<Int>> -> ...`);
- **type depth limit** as a safety net.

Rejecting polymorphic recursion in the front end was considered and rejected:
it would refuse programs that never run at that depth. Falling back to a
uniform (boxed) representation was rejected too: it needs a second compilation
model, against monomorphization.

### 5.4 Class data

Eager, over the live set only:

| Data | Depends on |
|---|---|
| `classInfo(Foo, [Int])` | definition of `Foo`, structural identity of the arguments |
| Scalarized shape | class fields (no cycle: a value class cannot contain itself) |
| `OptionStyle` | kind and shape of the class |
| Field layout | live classes of its group only (`planFieldLayoutGroups`, `../Layout.sk`), previous layout as a hint |
| Vtables | live classes and reachable methods, previous slots as hints (`SlotHints`) |

### 5.5 Specialized bodies

An **eager map** over the reachable set (a map cannot enumerate a lazy
directory; the traversal provides the keys). Each instantiation reads its
generic body **once**, in parallel, cached per instantiation.

- To speed up instantiation, the generic IR can mark **type-dependent points**,
  so only those are reworked.
- Instantiations producing the same body (same scalarized shape, no
  type-dependent request) can be **merged by hash before optimization**,
  instead of after it as today.

### 5.6 Laziness summary

| Element | Mode | Why |
|---|---|---|
| Request template per generic callable | Lazy, read by the traversal | Computed only when reached; invalidated only when the body changes |
| Resolved requests per instance, facts per class | Lazy, read by the closure | The type work; redone only for what changed |
| Reachability closure | One eager node | Global, on identifiers, recomputed when an entry it read changes |
| Class data | Eager over the live set | All needed |
| Specialized bodies | Eager, one per reachable instantiation | All needed; parallel and cached |

## 6. Expected impact

Not measured on the target design; estimates from section 3.

| Situation | Current | Target |
|---|---|---|
| Cold build | Body read twice per instantiation, plus round overhead | One read per callable for templates, cheap traversal, one read per instantiation in parallel. Comparable or slightly better; specialization is ~7% of a cold build |
| Body edit that keeps the same requests (most common) | Rounds re-read shared state, propagation can go far | Template unchanged, traversal not re-run; only that callable's instantiations are rebuilt. **Clear gain** |
| Edit that changes requests | Same as above | Traversal re-run from scratch (templates cached, cheap). Likely gain, simpler deletions |
| Polymorphic recursion | Never terminates | Clear error |

What could contradict this:

- templates are not always small: value classes, `Option` and `_` change what
  an instruction requests depending on the concrete type;
- variance remains a large problem inside the traversal;
- the split of `release/specialize` time on `skc` between body reads, subtype
  handling and SKStore overhead is unknown.

## 7. Requirements

1. **Structural identities.** Instantiations are identified by
   `(generic callable, type arguments)`, classes by
   `(generic class, type arguments)`. No result may depend on discovery order
   or on a counter (today `SFunctionID` is sequential and
   `const_typed_symbol` uses `genSym`).
2. **A body never reads another body**, only identities and templates.
   Otherwise mutually recursive functions hit `CyclicExn` in lazy directories.
3. **Termination is checked in the traversal**, with an error that shows the
   cycle.
4. **Final classes stay devirtualized locally** (`../specialize.sk:3500`).
5. **Type tests keep their type arguments** if the front end allows
   `x is Foo<Int>`: `TypeSwitch` carries them and the traversal links tests to
   live classes.

## 8. Open questions

| Question | Stake |
|---|---|
| Sharing code between instantiations by scalarized shape | Natural sharing, but two instantiations of the same shape can differ by a `TypeSwitch` or `instanceOf`; they must stay distinct then |
| Proportions on `skc` | Validate section 3 on a large program without a full trace |
| Type-dependent requests | Measure directly, per instruction, with an instrumented copy of the specializer |
| Error wording and limit for polymorphic recursion | Depth value, message format, interaction with `chain.sk`-like finite chains |
| Methods called on final classes with covariant subclasses | The existing specializer forwards them to a subclass only if the subtype relation is created after the call (order dependent). The new traversal always forwards them (13 extra instances on `ok.sk`). Keep the closure, or prove that calls through a final supertype are always devirtualized and drop the forwarding |

## 9. Tests

Reproducers and measurement scripts live in
[`../../tests/reactive/specialization/`](../../tests/reactive/specialization/README.md).
`poly_fun.sk` and `poly_class.sk` must become regression tests whose expected
output is a **compile error**, never a hang.

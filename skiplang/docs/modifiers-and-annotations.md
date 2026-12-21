# Function and method modifiers and annotations

Skip declarations carry two different kinds of decoration, and they behave very
differently:

- **Modifiers** are bare keywords (`private`, `static`, `mutable`, `untracked`,
  `native`, ...). They are part of the grammar and, in most cases, part of the
  type system. The compiler checks them and rejects what it does not understand.
- **Annotations** are `@name` or `@name(arg1, arg2, ...)` with typed literal
  arguments (strings, integers, floats, booleans), validated centrally against
  the compiler's annotation specification table (arity, argument types, valid
  targets, and repeatability). User-defined annotations (enumerated with
  `#forEachFunction`, e.g. sktest's `@test`) are allowed, while an unrecognized
  name close to a compiler-known annotation (e.g. `@debbug` for `@debug`) is
  rejected with a "did you mean" suggestion — see [#1345].

This document lists both, and what each one actually does.

## Modifiers

### Visibility: `private`, `protected`

Everything is public by default. There is no `public` keyword — writing one is a
parse error that tells you so:

```text
Unexpected 'public'. Methods are public by default. Use 'protected' or 'private'
to change the visibility
```

`private` restricts a class member to code written inside the declaring class.
Inheritance does not grant access: a subclass cannot read its parent's private
members, even though it inherits them. Reading a private member from elsewhere
gives `Cannot access <name>` / `It was declared as private`.

`protected` allows access from the declaring class and from any descendant of it.
Because the parent list is transitive, access through a grandparent works.
`protected` is meaningless outside a class body and the parser will not accept it
on a top-level declaration.

Three details worth knowing:

- Privacy gates *reads* and `with`-updates, not construction. A public
  constructor can still set a private field: `class Holder{private secret: Int}`
  allows `Holder{secret => 7}`.
- A `private` member cannot be abstract, since nothing could ever implement it:
  *"Private methods in base classes must be defined for that class since they are
  only visible for that class"*.
- A `macro` method body is checked against the class it expands *into*, not the
  class that declares it, so a trait macro can read the private fields of a class
  that uses it. This is deliberate, and it is how `#forEachField`-based traits
  work.

Visibility on a **constructor** (`class X private ()`) gates construction, and
also gates `f with {x => v}` and `!f.x = v`, since both build a fresh object.
Under inheritance the two rules differ, which is easy to trip on:

- **Constructors** may *widen*: a child constructor must be as visible as, or
  more visible than, the parent's.
- **Methods and class constants** must match *exactly*: overriding a `protected`
  parent method with a public one is an error, just as narrowing would be.

**Module-level `private`** restricts `private fun`, `private class`/`trait`,
`private const`, and `private type` declarations inside a `module M; ... module
end;` block to code inside module `M`. Accessing a private module element from
another module or global scope is a compile error (`Cannot access a private
module element <name> outside of module <M>`). Declaring a `private` item at
global scope (outside any module) or on a `.`-prefixed globally hoisted name is
also rejected. Pass `--allow-module-private-access` to `skc` to bypass
cross-module enforcement when needed (changing this flag across persistent
`--init`/`--data` caches requires a fresh `--init` cache).

### `static`

Declares a method on the class rather than on an instance. A static method
receives an implicit `static` parameter instead of `this`, and is called as
`Class::method(...)`.

`static`, `readonly`, `mutable` and `frozen` are mutually exclusive — any two of
them on the same method is a parse error.

### Receiver mutability: unmodified, `readonly`, `mutable`, `frozen`

These control what the method may do to `this`, and which receivers it may be
called on. `mutable` and `readonly` methods are only legal in a `mutable class`
or a `trait`; `frozen` is legal on any class.

| Modifier | `this` may | Callable on |
| --- | --- | --- |
| *(unmodified)* | read | any immutable receiver — not `mutable`, not `readonly` |
| `readonly` | read | **any** receiver |
| `mutable` | read and write | `mutable` receivers only |
| `frozen` | read (`this` is deeply frozen) | *deeply* frozen receivers only |

The biggest trap in the system is that **the default is not the most permissive
option** — `readonly` is. On a `mutable class`, a plain `fun` cannot be called on
a mutable receiver, so this fails:

```skip
mutable class C() {
  fun parentFunc(): void { void }
  mutable fun childFunc(): void {
    this.parentFunc()  // error: Cannot call this method on a mutable object
  }                    // Try annotating 'parentFunc' method as 'readonly'
}
```

(That message is generated, and says `mutable` or `readonly` depending on the
receiver.)

`frozen` is stricter than the unmodified default, but by a different mechanism.
At the receiver-modality check the two are identical — both demand an immutable
receiver. The extra "deeply frozen" requirement is imposed as a *constraint* on
the class's type parameters, so it fails at a different point:

```skip
class Holder<T>(item: T) {
  frozen fun show(): String { "hi" }
  fun plain(): String { "hi" }
}

h = Holder(mutable Cell(1));  // immutable Holder, but a mutable Cell is
h.plain();                    // reachable through T: OK
h.show();                     // error: Constraint not satisfied
```

Because `readonly` accepts every receiver, it is also the direction in which
overrides may widen: a `readonly` child may override a `mutable` or unmodified
parent, but never the reverse.

`mutable` and `readonly` are also *type* prefixes (`mutable Vector<Int>`,
`readonly Bytes`). As prefixes they are shallow — they change only the outermost
modality, so `mutable Vector<mutable Vector<Int>>` needs the inner `mutable` too
— and they cannot be stacked (`mutable readonly Foo` is rejected). `frozen` is
different: as a type it is only valid as a *constraint* (`<T: frozen>`), and
`x: frozen Foo` does not parse.

### `overridable`

**Methods and class constants that have a body are final by default.** A child
may only override one that is declared `overridable`:

```text
Cannot override a final method. Class Cat attempted to override method speak from parent Animal
To override the method, Animal::speak must have the modifier 'overridable'
```

**Abstract members are the exact opposite.** A member with no body *must* be
overridden, so it needs no `overridable` — and declaring one `overridable` is an
error:

```text
Abstract methods cannot be declared as overridable since they MUST be overridden
```

`overridable` is only meaningful in a base class or trait.

Concrete methods on a `base class` that are non-`overridable` — or declared `overridable` with no overriding subclasses in the program — are devirtualized directly to their declaring host class (avoiding per-subclass specialization and vtable slots). On covariant/contravariant generic base classes (`base class B<+T>`), a devirtualized method binds `T` at the static receiver type (matching final `class`es); use `macro` when a base-class method needs per-subclass `T` specialization without being overridden.

Note that despite the wording of that error there is **no `final` method
modifier** — writing `final fun` is a parse error. Method finality is expressed
by *omitting* `overridable`. The `final` keyword exists, but it applies only to
a **constructor** (`base class B final (x: Int)`), where it stops subclasses from
adding fields to the inherited constructor:

```text
To add fields to an inherited constructor, it cannot be declared as final
```

### `untracked`

Functions are *tracked* by default. `untracked` marks a function, method or
lambda whose behaviour depends on external state or has side effects that must
not be reordered or merged.

Unlike an annotation, tracking is part of the function's **type**, so it is
enforced and it is transitive — the caller must itself be untracked:

```text
Cannot call an untracked function from a tracked context
```

Because it lives in the type, calls through function-typed values, overrides and
pipe (`|>`) applications all follow from ordinary subtyping. A tracked function
is usable where an untracked one is expected, but not the reverse. `untracked`
also appears in type position, where it must be followed by a lambda type:
`untracked () -> T`, `f: untracked T -> void`.

There are two escape hatches:

- `@allow_tracked_call` (below), on the declaration.
- `Unsafe.unsafe_untracked_call(f)`, which runs an `untracked () -> T` from
  tracked code. You take responsibility for correctness and invalidation.

A lambda's tracking context is snapshotted where the lambda is *written*, not
where it is solved, so solve order cannot silently change what is checked.

An explicitly `untracked ... ~>` lambda may capture pure `untracked` function
values, but still rejects mutable state and impure (`->`) closures. This
permission does not cross an enclosing tracked `~>`, `async`, or pattern-guard
boundary; tracked `... ~>` lambdas continue to require fully frozen captures.

### `native`

Declares a function, method or constant with no body, implemented outside Skip.
A `native` function or method must also carry `@cpp_extern`, `@cpp_runtime` or
`@intrinsic`; omitting all three is a compile error during naming (caught by
`skargo check`):

```text
Native functions must be declared with @cpp_extern, @cpp_runtime, or @intrinsic
```

(and the same with "methods" for a method).

Additionally, a `@cpp_extern`/`@cpp_runtime` native must declare its **purity**:
the optimizer CSEs identical calls to tracked natives, and an opaque external
native has no body the compiler can analyse, so purity cannot be derived. Each
such native must carry exactly one of:

- `untracked` — the native is side-effecting (I/O, mutation, reading host
  state); calls are never merged.
- `@debug` — the native is opaque to the optimizer; calls are never merged.
- `@pure` — the native is certified side-effect-free; calls with frozen
  arguments and results may be CSE'd.

Omitting all three is a compile error:

```text
Native functions (@cpp_extern/@cpp_runtime) must declare its purity: mark it untracked (side-effecting), @debug (opaque to the optimizer), or @pure (certified side-effect-free)
```

`@pure` cannot be combined with `untracked` (they are contradictory).

`native` on a *class* means something else: the class gets an opaque constructor
and has no Skip-visible fields. You may not write a parameter list on it —
*"Cannot add parameters to a class marked 'native'"*. It does not make the
methods native either; each must still be marked `native` individually.

### `deferred`

Defers a member's definition to concrete subclasses; it may only be declared in a
base class. A deferred member is stripped from the class that declares it and the
marker is cleared when a *concrete* class inherits it. This is why a `deferred`
member resolves on a concrete class but not when the base class is named
directly.

### `macro`

Marks a body whose macro constructs are expanded at compile time — once per class
that inherits the method, which is why `#thisClassName` and `#ThisClass` resolve
differently per class. A `macro` function or method must have an expression body.

The macros are `#thisClassName`, `#ThisClass`, `#forEachField`,
`#forEachFunction`, `#env` and `#log`. They differ in what they need:

- `#thisClassName` and `#ThisClass` are bound only inside a **`macro` method** —
  they are the enclosing class's name and type.
- `#forEachField` iterates the enclosing class's fields, so it needs a method,
  but not necessarily a `macro` one.
- `#forEachFunction` and `#env` need neither a class nor, in most files, a
  `macro` body.

Since [#1182], `macro` is also allowed on top-level functions.

`#forEachFunction (@annotation, #f)` — or with an optional third argument,
`#forEachFunction (@annotation, #f, #name)` — enumerates **top-level functions**
(not methods) **by annotation**, across the program. This is the mechanism behind
user-defined annotations; see below.

### `async`

> **`async` is not currently usable.** It parses and type-checks, but it does not
> codegen: there is no `Awaitable` class in the standard library, so calling an
> async function is rejected with a compile error at the call site (or at the
> `async` declaration itself) — "async is not supported by the compiler backend
> yet" — instead of an internal error. Declaring an async function that is never
> called is fine (it is dead-code eliminated before codegen). The async compiler
> tests are disabled (`tests/Typechecking/Async*.disabled_async`).
> The rest of this section describes the intended design.

An `async fun` returns an awaitable type, written `^T`, and its result is
consumed with `await`. Using `await` outside an async context gives *"Cannot
await outside an async context"*. Besides the declaration modifier there is also
an `async { ... }` **block** expression, which re-enables `await` inside it.
There is no async lambda.

All parameters of an `async` function must be frozen:

```text
Invalid parameter. All parameters to a 'async' function must be frozen
```

That check is deliberately **skipped** when the function is also `untracked` or
`deferred`.

### Generators (`yield`)

There is no `generator` modifier: a function, method or lambda becomes a
generator purely by containing `yield` or `yield break`. A generator must return
exactly `mutable Iterator<T>` — not a subclass, not `readonly`, not a bare
`Iterator<T>` — because the back end generates an `Iterator` subclass for it.
Unlike `async`, generators work.

### Class extensibility: `open`

**`open`** is a contextual class modifier (valid only on a `base class`: `open
base class ...`, or `mutable open base class ...`) that marks a `base class` as
an open framework extension point that may have zero concrete subclasses in a
given compilation unit or additional subclasses added by downstream code:

- Pattern matches on an `open base class` are never exhausted by listing only
  its currently known concrete children — a wildcard (`_`) or base-class arm
  (`OpenBase _`) is required.
- Matching against an `open base class` (or a closed parent whose children are
  `open`) with zero concrete subclasses compiles cleanly without needing a
  `Dummy*` subclass.
- Because `open` is a contextual modifier (like `base`, `value`, and
  `extension`), ordinary identifiers such as `Posix.open` or `IO.File::open`
  remain unaffected. Using `open` on a final `class`, `value class`, `trait`,
  function, method, constant, or type alias is a compile error.

## Annotations

An annotation is `@name`, optionally with positional literal arguments:
strings, integers, floats (possibly negative) and booleans, such as
`@name("param", 42, -1, 0.5, true)`. Any other argument is a syntax error. The
compiler keeps each annotation as its name and its typed arguments, so no
reader parses strings back.

`#forEachFunction (@name(...), ...)` matches functions whose annotation has the
same name and the same arguments. Query annotations passed to `#forEachFunction`
are checked against `compilerAnnotations` as function annotations, so typos of
compiler annotations (such as `@debbug`) or non-function compiler annotations
are diagnosed rather than silently matching zero functions.

### Open annotation names and checks

The parser accepts `@` followed by any identifier, and there is no strict
whitelist because user-defined annotations are a deliberate feature: the
compiler indexes every top-level function by the annotations it carries, and
`#forEachFunction (@foo, ...)` enumerates them. That is how a library defines
its own annotation without compiler support — sktest's `@test` is not known to
the compiler at all.

The annotations the compiler reads are listed in one table,
`compilerAnnotations` in `annotations.sk`. For each one, it gives the kinds of
its arguments, how many are required, the values a string argument may take,
and whether a definition may carry it several times. When a definition is
converted from the parse tree, each of its annotations is checked against that
table, and errors point at the annotation itself:

```skip
@debbug                    // error: Unknown annotation @debbug. Did you mean @debug?
fun helper(): Int { 42 }

@no_inline("always")       // error: Annotation @no_inline takes no arguments, not 1
fun other(): Int { 42 }
```

- An unrecognized name close to a compiler annotation is a typo (such as
  `@debbug` for `@debug`, which would otherwise silently re-enable CSE).
- A compiler annotation must have the number and kinds of arguments its entry
  gives, for example exactly one of `"none"`, `"bounded"` or `"unbounded"` for
  `@alloc`.
- Only `@synonym` may be repeated on one definition. A repeated occurrence of
  any other compiler annotation is reported and dropped.

Unrecognized names that do not resemble any compiler annotation (like `@test`
or `@totally_bogus_annotation`) are accepted as user-defined annotations, with
any literal arguments. They have no built-in compiler effect unless consumed
via `#forEachFunction`.

### Tracking and optimization

| Annotation | Effect |
| --- | --- |
| `@debug` | Prevents CSE of calls to this function. |
| `@pure` | Certifies a `@cpp_extern`/`@cpp_runtime` native as side-effect-free, making its calls eligible for CSE. Required on tracked extern natives. |
| `@allow_tracked_call` | Lets an `untracked` declaration be called from tracked code. |
| `@no_inline` | Prevents inlining. |
| `@always_inline` | Suppresses the inliner's size heuristic. |
| `@cpp_virtual` | Prevents devirtualization of a method. |

**`@debug`** does exactly one thing: it stops the optimizer from merging two
identical calls to the function. It has no effect on inlining, dead code,
codegen or the type checker. It matters because two calls with frozen arguments
and a frozen return type are otherwise assumed to produce identical results and
may be merged into one — which for a side-effecting function silently drops an
execution. It is what keeps `Random.next()` from folding `next() + next()` into a
single draw, and what keeps the I/O entry points in `Posix`, `FileSystem` and
`System` intact.

Crucially, `@debug` is **non-transitive**. Per the compiler's own comment, *"it
is not legal to eliminate a `@debug` call, but it is legal to CSE two calls to a
function that call a `@debug` function"* — the intent being to support
debug-by-print *"without the heavyweight transitive implications of 'important'
side effects like writing to an external database"*. So a plain wrapper around a
`@debug` call can still be merged. If you need the transitive guarantee, you need
`untracked`, not `@debug`. For a dynamic dispatch, CSE is allowed only when
*every* implementation the call might reach is CSE-able.

Concretely, a native that reads mutable host state reassigned from outside Skip
must be `untracked`, not `@debug`: `@debug` only stops the optimizer from merging
direct calls to that native, while a tracked wrapper around it still looks pure
to CSE and its calls can collapse onto a stale first value. skipruntime's
`getFork()` (host fork state reassigned by the TS-side `setFork()`,
mistralai/skip#360) is the canonical example: it is `untracked native`, and its
tracked callers cross explicitly via `Unsafe.unsafe_untracked_call` at audited
boundaries, so every host-state read is an auditable crossing.

Note the name is misleading: `@debug` is not only for printing. It is the marker
for any function the optimizer must not merge.

**`@pure`** is the counterpart for `@cpp_extern`/`@cpp_runtime` natives: it
certifies that the external function is side-effect-free (same frozen arguments
always produce the same frozen result, no observable state change), so the
optimizer may CSE identical calls. It is required on any such native that is
neither `untracked` nor `@debug` — without one of the three, the declaration is
a compile error. `@pure` has no effect on non-native functions (their purity is
derived from their body) and cannot be combined with `untracked`.

**`@allow_tracked_call`** makes an `untracked` declaration *appear* tracked to
the type checker, so tracked code can call it. It is rejected on a declaration
that is not `untracked`. The back end deliberately ignores it and still treats
the function as untracked, so it still does not CSE.

**`@always_inline`** is not a guarantee — it only suppresses the size/`returns`
heuristic, and is still subject to the normal legality check. On top-level
functions, the naming pass rejects the directly contradictory cases
(`@always_inline` combined with `@no_inline` or `@gc`, or on a bodyless `native`
function); on methods, `@no_inline` or `@gc` still defeat it in the inliner.

### Trait static completeness

**`@base_required`** marks an abstract `static` method or abstract `const`
declared in a `trait` as required on every `base class` (not only concrete
`class`es) that `uses` the trait. Because every `C` implementing the trait is
guaranteed to provide a concrete implementation on `C` itself, callers may
invoke the member on `Class<C>` and `Base<C>` tokens (as well as `static::`
from non-`deferred` trait static methods) without needing a dummy
`static overridable` body.

```skip
trait Factory<+T> {
  @base_required
  static fun make(value: T): inst;
}

fun build<T, C: Factory<T>>(cls: Class<C>, value: T): C {
  cls::make(value)
}

base class Boxed<+T> uses Factory<T> {
  children =
  | Empty()
  | Full(T)

  static fun make(value: T): Boxed<T> {
    Full(value)
  }
}
```

When a trait returns `inst` (directly or nested, e.g. `Vector<inst>`),
`Boxed<T>` satisfies `Factory<T>` (`build(Boxed, 42)`), while subclasses
(`Empty`, `Full`) do **not** automatically inherit `Factory<T>` because
`Boxed::make` returns `Boxed<T>` rather than each child's own type. To make
subclasses inherit `Factory<T>` as well, preserve `this` in the return type
(e.g. `static overridable fun make(value: T): this`) and override per child so
the compiler re-checks every subclass against its own `this` (or explicitly
declare `uses Factory<T>` on the child).

**Constraints and inheritance rules:**

- Only valid on an abstract, non-`deferred`, non-`private` `static fun` or
  `const` declared in a `trait`, and takes no parameters.
- Propagates across inheritance: redeclaring the member abstract in a sub-trait
  or `base class`, or combining multiple traits in any order, preserves the
  requirement until a concrete implementation is provided.
- Plain abstract `static` trait members (without `@base_required`) keep their
  default rules: `base class`es may leave them abstract, and callers must pass
  a `Concrete<C>` token.

### Native declarations

| Annotation | Effect |
| --- | --- |
| `@cpp_extern` / `@cpp_extern("SYM")` | Function is implemented in C++; body (if any) is discarded. |
| `@cpp_runtime` | As `@cpp_extern`, plus registers the function so later compiler phases can find it by name. Registration additionally requires the `native` keyword and a non-generic signature. |
| `@intrinsic` | Satisfies the `native` requirement; expansion itself is name-driven. |

The argument to `@cpp_extern("SYM")` is used **verbatim** as the linker symbol —
it is not mangled, which is what lets the prelude bind LLVM intrinsics directly:

```skip
@cpp_extern("llvm.sin.f64")
native fun sin(val: Float): Float;
```

If the argument is omitted, the symbol defaults to `SKIP_` plus the mangled
function name, so bare `@cpp_extern native fun replaceExn(...)` binds to
`SKIP_replaceExn`.

Both `@cpp_extern` and `@cpp_runtime` mark the function native **even without the
`native` keyword**, and any Skip body is then silently discarded. The prelude
relies on this deliberately, keeping a body as a readable fallback for other back
ends.

`@intrinsic` does not itself trigger any expansion — it only satisfies the rule
that a `native` declaration must carry one of the three. The actual intrinsic
expansion is keyed off the function's *name*.

#### `@cpp_extern` vs `@cpp_runtime`

These two overlap almost entirely, and the prelude uses `@cpp_extern` about
twenty times as often (≈130 vs ≈7), so `@cpp_extern` is the one to reach for by
default. They share everything that matters at the call site: both mark the
function native, discard any Skip body, emit an external LLVM *declaration*
rather than a definition, default the symbol to `SKIP_` + the mangled name, and
count as roots so the declaration is never dead-code eliminated.

There is exactly one behavioural difference. A `@cpp_runtime` function that is
also `native` and **non-generic** is registered in an internal name → function
table, so a *later compiler pass can synthesise a call to it by its Skip name*
even when nothing in the program visibly calls it. The comment at the
registration site (`OuterIstToIR.sk`) states the intent:

> Guarantee we create Functions for all native runtime functions, so later
> stages of the compiler can look them up by name even if they aren't obviously
> used until later (e.g. lowering).

Only a handful of functions actually depend on this, and they are runtime hooks
the compiler emits itself: coroutine lowering looks up `Awaitable.awaitableSuspend`,
and const lowering looks up `print_last_exception_stack_trace_and_exit`. If one
of those carried `@cpp_extern` instead, the pass that needs it would not find it.

So, choosing between them:

- Binding a plain external C, C++ or LLVM symbol — which is almost every native
  declaration — use **`@cpp_extern`**.
- A function the **compiler itself** must be able to call by name from a later
  pass (a coroutine/const/lowering runtime hook) — use **`@cpp_runtime`**, and it
  must be `native` and non-generic for the registration to take effect.

Beyond that one mechanism, `@cpp_runtime` also reads as a convention marker for
"this belongs to the Skip runtime library, and its Skip body is a portable
reference implementation that the native back end replaces." `intern` (identity
fallback) and `multiThreadedTabulate` (*"replaced in the native back end with one
that actually uses threads"*) are written this way. Both are generic, so they get
*only* the convention, not the registration — which is a good reminder that on a
generic function `@cpp_runtime` and `@cpp_extern` are behaviourally identical, and
the choice is purely stylistic.

One shared gotcha worth repeating: because either annotation makes the function
native, a Skip body on a `@cpp_runtime`/`@cpp_extern` function is silently
discarded in this back end. That is exactly what makes the "portable fallback"
pattern work — the body documents the semantics and serves other back ends — but
it means the body you see is not the code that runs.

### Contracts on native functions

| Annotation | Effect | If absent |
| --- | --- | --- |
| `@no_alloc` / `@alloc("none")` | The function allocates nothing on the path that returns to the caller. | **Error** on an external native; derived on an `@intrinsic` |
| `@alloc("bounded")` | The function allocates **one value per call, of fixed shape** — its *length* may depend on the input, its *structure* may not (a built string, an option, a small struct). The caller skips the GC safepoint after the call. | (as above) |
| `@may_alloc` / `@alloc("unbounded")` | The function may allocate **repeatedly or input-proportionally** per call (a collection, a copied graph, a loop inside the native). The caller keeps the GC safepoint. | (as above) |
| `@no_throw` | The function cannot throw. | May throw |

These are **only read for native functions** — `native`, `@cpp_extern` or
`@cpp_runtime` declarations (a `@cpp_extern`/`@cpp_runtime` function with a
fallback body still counts as native: the native backend replaces the body).
On any other function with a body they would be silently ignored, so the
compiler **rejects** them there with an error: the answer is derived from the
body instead.

`@no_throw` defaults to the safe answer when absent, so forgetting it costs an
optimization, never correctness. For native functions that never return, declare
the return type as `: never` (which emits LLVM `noreturn` automatically).

**The allocation contract is not defaulted at all — it is mandatory.** Every
external native (`@cpp_extern` / `@cpp_runtime`) must declare exactly one
allocation contract — `@no_alloc`, `@may_alloc`, or the parameterized
`@alloc("none"|"bounded"|"unbounded")` which maps 1:1 onto the compiler's
`AllocAmount` lattice (`AllocNothing` / `AllocBounded` / `AllocUnbounded`).
Declaring neither, several, a bad `@alloc` parameter, or mixing the binary
forms with `@alloc(...)` is an error:

```skip
@cpp_extern("SKIP_some_native")
native fun f(): Int;              // error: Native functions must declare its
                                  //        allocation contract
```

This one is mandatory rather than defaulted because it is the contract where
being wrong is a memory-safety miscompile rather than a missed optimization, so
it is worth forcing the author to state an intent instead of letting silence
pick an answer.

**Choosing between `bounded` and `unbounded`.** `none` vs the other two is
about *whether* the call allocates at all; `bounded` vs `unbounded` is about
*how much*:

- `bounded` — **one allocation per call, fixed shape.** The classic case is
  building a single string, option, or small struct whose *length* may depend
  on the input but whose *structure* does not. This is the same convention the
  IR itself uses for `StringConcat`/`ArrayAlloc`. Loops or recursion over such
  calls in the *caller* are still promoted to `AllocUnbounded` by
  `funAllocAmount`, so `bounded` only ever skips a GC safepoint after the
  call — it never suppresses a collection.
- `unbounded` — anything that allocates **repeatedly inside the native**, or
  proportionally to its input in *structure*: a collection, a copied graph, a
  loop. The caller keeps the GC safepoint after the call. This is the safe
  answer when in doubt.

The asymmetry is deliberate: wrongly claiming `unbounded` only costs the
caller a safepoint, while wrongly claiming `bounded` (or `none`) skips a
safepoint the program needed — a memory-safety miscompile, not a missed
optimization. Rule of thumb: *one value per call → `bounded`; many, or
input-proportional → `unbounded`.*

The optimizer consumes the value: `@no_alloc`'s `AllocNothing` is what lets a
caller skip the GC safepoint it would otherwise insert after the call
(`gc.sk`'s `shouldGC`, fed via `calleeAllocAmount`/`instrAllocAmount`), so it must
only go on a function that genuinely does not grow the obstack on the path that
returns to its caller. Allocating *only* on an error path that throws or aborts
(rather than returning) does not disqualify it, since that path never returns to
the caller. For when each of the three rungs applies — and why claiming a lower
rung than the native actually needs is a miscompile — see “Choosing between
`bounded` and `unbounded`” above.

On an `@intrinsic`, all of these are **rejected**: an intrinsic never runs as
a function — the inliner replaces every call with the IR it lowers to, so any
allocation is attributed to the caller's own instructions — which means its
allocation behaviour is *derived* from the lowering. Declaring it would be a
hand-maintained duplicate of `intrinsics.sk`, free to drift out of sync.

Historically this was a single `@may_alloc` that defaulted to "allocates
nothing", which put the *unsafe* answer on the forgotten annotation. It was
first inverted to `@no_alloc` (safe default), then made mandatory so there is no
default to forget.

### Exports

| Annotation | Effect |
| --- | --- |
| `@export("NAME")` | Exported on **both** native and wasm targets. |
| `@cpp_export("NAME")` | Exported on native targets only. |
| `@wasm_export("NAME")` | Exported on wasm targets only. |

All three force external linkage and keep the function alive through dead-code
elimination. The target-specific ones take precedence over `@export` when both
carry a name. `@wasm_export` is a **no-op on native targets** — a function marked
only `@wasm_export` is not exported in a native build and may be eliminated.

`@cpp_export` on a **class** means something different: it pins the field layout
(declaration order, naturally aligned) instead of letting the compiler choose,
and keeps the object a real heap object. Such a class must be final and may not
extend a base class — violating that is a compile error during naming (caught by
`skargo check`):
`@cpp_export classes must be final and may not extend any base classes`.

### Data representation

**`@tagged_int`** (and **`@tagged_int("N")`**) opts an immutable, final,
non-generic class with a single immutable integer-like field (`Int`, `UInt64`,
`Int32`, `UInt32`, `Int16`, `UInt16`, `Int8`, `UInt8`, `Char`, or `Bool`) into
an unboxed immediate representation, avoiding heap allocation when stored
polymorphically under a `base class` or inside an `Option`, `value class`, or
`Array`.

```skip
base class Expr {
  fun eval(): Int;
}

@tagged_int
class Lit(n: Int) extends Expr {
  fun eval(): Int {
    this.n
  }
}

@tagged_int("31")
class Var(id: Int) extends Expr {
  fun eval(): Int {
    this.id
  }
}

class Add(lhs: Expr, rhs: Expr) extends Expr {
  fun eval(): Int {
    this.lhs.eval() + this.rhs.eval()
  }
}
```

**Constraints** (checked during naming):

- The class must be final, non-`value`, non-`mutable`, non-`native`, and
  non-generic (no type parameters).
- It must declare (or inherit) exactly one field, and that field must be
  immutable and of type `Int`, `UInt64`, `Int32`, `UInt32`, `Int16`, `UInt16`,
  `Int8`, `UInt8`, `Char`, or `Bool`.
- It may take an optional single string argument **`@tagged_int("N")`** giving
  an explicit positive integer bit width (`1 <= N <= min(inferredBits, 63)`,
  or `<= 61` in a multi-subclass shared `base class` component), where
  `inferredBits` is 21 for `Char`, 1 for `Bool`, and the type width for integer
  types. Omit the argument for full 64-bit `Int`/`UInt64` values with heap
  overflow.
- It cannot be combined with `@cpp_export`.
- At most 4 `@tagged_int` subclasses may share a `base class` (or a transitive
  connected component of shared `base class`es). Ordinary heap subclasses may
  freely coexist under the same `base class`.

**Representation, bounds, and overflow semantics**:

- **Standalone non-overflowing classes (`KTaggedInt`):** a standalone
  `@tagged_int` class (no `extends`) with a narrow field (`<= 32` bits, `Char`,
  or `Bool`) or an explicit `@tagged_int("N")` bound is scalarized directly to
  an `i8`, `i16`, `i32`, or `i64` integer on **both 64-bit native and 32-bit
  `wasm32` targets** (1/2/4/8 bytes in `value class`es and NOSCAN `Array`s,
  zero tagging shifts, zero heap allocation). Whenever `valueBits < storageBits`
  (for example `Bool`, `Char`, `@tagged_int("7")`, `@tagged_int("15")`,
  `@tagged_int("31")`, or `@tagged_int("63")`), `Option<T>` (and `Option` of
  any `value class` containing `T`) packs `None` into unused negative integer
  sentinels starting at `storageMin` with zero extra flag bytes.
- **Polymorphic subclasses and standalone full 64-bit classes (64-bit native):**
  subclasses of a `base class` stay 64-bit pointer-sized so covariant
  `Array<+T>` layouts stay identical between `Array<Sub>` and `Array<Base>`:
  - **Single `@tagged_int` class** in its component: 63-bit values are encoded
    inline as `(n << 1) | 1` (signed `-(1 << 62) .. (1 << 62) - 1`, or unsigned
    `0 .. (1 << 63) - 1` for `UInt64`).
  - **2–4 `@tagged_int` subclasses** sharing a `base class` component: classes
    are assigned deterministic subtags `0..3` sorted by class name, and 61-bit
    values are encoded as `(n << 3) | (subtag << 1) | 1`.
  - **Overflow vs. explicit bounds:** bare 64-bit `Int`/`UInt64` fields fall
    back to a normal NOSCAN heap object when a value exceeds the inline range,
    and `with` updates re-encode back to an immediate whenever the updated value
    fits. Narrow fields (`<= 32` bits, `Char`, `Bool`) and explicitly bounded
    `@tagged_int("N")` classes never overflow: construction and `with` emit a
    cold runtime range check when `N < inferredBits` (constant-folded away for
    in-range literals; traps via `UnreachableWithExplanation` on out-of-range
    values), eliminating heap fallback, write barriers, and GC safepoints.
    When every live subclass of a `base class` is a non-overflowing
    `@tagged_int` class, virtual dispatch, `TypeSwitch`, `GetField`, and `with`
    also omit bit-0 and heap-fallback checks completely.
- **32-bit targets (e.g. `wasm32`):** standalone non-overflowing classes still
  use compact `KTaggedInt` integer storage; polymorphic subclasses and full
  64-bit `@tagged_int` classes transparently fall back to normal heap
  allocation with identical semantics.
- **Canonical BLAKE3 digests (`SKIP_canonical_blake3`):** `(shift, subtag)` is
  assigned deterministically over all declared `@tagged_int` classes in a
  hierarchy component (independent of dead-code elimination). Because tagged
  immediates have no heap header, `SKIP_canonical_blake3` hashes the immediate
  word (`0x09 || raw_word`) without `m_typeIdentity`: two unrelated standalone
  `@tagged_int` classes holding the same `Int` value produce the same canonical
  digest, and 64-bit native digests differ from 32-bit heap digests. Do not rely
  on cross-type or cross-architecture canonical BLAKE3 distinction between
  unrelated `@tagged_int` classes.

### Serialization and schema derivation

**`@serialize`** and **`@schema`** on a concrete `class` or a closed
`base class` (with `children = ...`) synthesize a companion `<Class>MetaClass`
extending `MetaClass<T>` and implementing `Serialization.Serializer<T>`, and
attach `T::meta` (`const meta` for non-generic classes, `static fun meta(...)`
for generic classes).

The generated `<Class>MetaClass` also implements
`schemaDescriptor(): Serialization.SchemaDescriptor`, emitting field types,
optionality/default flags, and any field constraint annotations attached to
constructor parameters:

| Annotation | Target | Arguments |
| --- | --- | --- |
| `@serialize` | Class | none |
| `@schema` | Class | none |
| `@description` | Class, parameter | 1 string |
| `@min`, `@max`, `@exclusive_min`, `@exclusive_max` | Parameter | 1 int or float |
| `@multiple_of` | Parameter | 1 int |
| `@min_length`, `@max_length` | Parameter | 1 int |
| `@pattern`, `@format` | Parameter | 1 string |
| `@min_items`, `@max_items` | Parameter | 1 int |
| `@unique_items` | Parameter | none |
| `@enum` | Parameter | 1+ strings or 1+ ints (uniform kind) |

Constraints:

- Not allowed on `trait`, `extension class`, `native`-constructed classes,
  `open base class`, or `base class` without `children = ...`.
- Positional parameters must be named (`class Point(x: Int, y: Int)`), and mixed
  positional/named constructors are rejected.
- Classes that already declare `meta` are rejected.

### Garbage collection

| Annotation | Effect |
| --- | --- |
| `@gc` | Collect at every return and throw of this function. |
| `@no_gc` | Suppress automatic collection for this function. |

> **Runtime behavior depends on `--[no-]gc`.** By default in the reactive
> backend (`--gc`, alias `--local-gc`, on both native 64-bit and `wasm32`),
> automatic collections trigger on the runtime allocation slow path (not
> compiler-inserted points), and `@gc` lowers to a real nestable region scope
> (`SKIP_gc_region_enter` on entry, `SKIP_gc_region_exit_{void,ptr,ptrs}` on
> every `return`/`throw`, and `SKIP_gc_region_unwind` on exception unwind):
> surviving return values (and directly thrown exceptions) are evacuated into
> the parent region and all dead local scratch blocks are reclaimed in O(1),
> while write-barrier escape detection falls back to a safe O(1) merge if
> caller-owned objects were mutated to point into the `@gc` scope. `localGC()`
> triggers a major collection (`SKIP_gc_collect()`), and `@no_gc` suppresses an
> explicit `@gc` annotation on the same function. What follows describes what
> the annotations tell the *compiler*.

By default a function is given automatic local GC if it is inferred to allocate
an unbounded amount — in practice, if it allocates in a loop or recurses while
allocating.

`@no_gc` beats `@gc`: given both, you get neither, with no error. `@gc` also
makes the function permanently ineligible for inlining, which is why real uses
pair it with `@no_inline`.

### Diagnostics and tooling

**`@synonym("name")`** registers an alternate name for a method, used *only* by
the "Did you mean ...?" suggestion when a lookup fails. It has no effect on name
resolution or dispatch — it does not create a callable alias. It is read only for
class methods; on a top-level function it does nothing.

**`@disasm`** marks a function for disassembly. It does nothing unless the
compiler is invoked with `--disasm-annotated`, in which case the function is
force-compiled and recorded in `!skip.disasm` named LLVM metadata.

### Not annotations

`@anything` and `@param` look like annotations but are compiler-internal
spellings, not built-in annotations:

- `@anything` is how the pretty-printer renders the type checker's internal
  "unconstrained" type. You only ever see it in a compiler type dump.
- `@param0`, `@param1`, ... are synthesized names for unnamed positional
  parameters. The leading `@` is deliberate: no user identifier can start with
  `@`, so the names cannot collide.

Neither has any meaning as a source annotation (the compiler does not recognize
them as built-in annotations, and neither triggers the typo check, so writing
them on a declaration only attaches an unused user-defined annotation).

[#1182]: https://github.com/SkipLabs/skip/issues/1182
[#1345]: https://github.com/SkipLabs/skip/issues/1345

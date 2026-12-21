# Skip Code Notes (Living Style & Lessons Log)

The **canonical** living collection of **style preferences and newly learned
lessons** for writing good **Skip** code across Skip repositories — other repos
(e.g. `mistralai/skjs`) link here instead of keeping their own copy.

For stable language, standard library, tooling/FFI, and SKStore references, see
[`skiplang/docs/`](../skiplang/docs/):
- [language.md](../skiplang/docs/language.md) — core language grammar, types, mutability, purity, patterns, macros
- [modifiers-and-annotations.md](../skiplang/docs/modifiers-and-annotations.md) — modifier & `@annotation` semantics
- [stdlib.md](../skiplang/docs/stdlib.md) — `std` primitives, traits, collections, I/O, first-party packages
- [tooling-and-ffi.md](../skiplang/docs/tooling-and-ffi.md) — `skargo`, `sktest`, `skfmt`, `skc`, C/Wasm FFI
- [SKStore.md](../skiplang/docs/SKStore.md) — reactive store & incremental efficiency

## How to Contribute

- **Read the latest entries before writing `.sk` code**, alongside the relevant
  reference(s) under `skiplang/docs/`.
- **Append an entry whenever you learn a new lesson — above all when the user
  tells you to do something differently.** If the user corrects your Skip code
  (style, pattern, naming, structure, anything), record the correction here in
  its own PR, then apply it to the work in progress. Do not wait to be asked
  twice.
- **Newest entries first.** Keep each entry short: a `###` heading with a
  short title, one or two sentences stating the rule, and a small before/after
  snippet when it helps.
- **Promote durable facts into `skiplang/docs/`, don't duplicate.** If an entry
  is a compiler/stdlib/tooling/FFI/SKStore fact rather than a house style
  preference, add or update it directly in the appropriate `skiplang/docs/*.md`
  file instead of duplicating it here.
- This file is for lessons about writing Skip code (`.sk` sources) in any
  Skip repository. Do not record SKJS-typechecker specifics here — those belong to
  the SKJS project, not to Skip-the-language lessons.
- **Bugs are not lessons.** This log is about how to _write_ Skip code, not
  about things that go wrong. Report bugs as GitHub issues
  (https://github.com/mistralai/skip/issues) — do not log them here.

Entry shape: `### <short title>`, then the rule in one or two sentences, and a
before/after snippet when it helps.

## Log

<!-- Newest entries first. Add yours at the top of this section. -->

### Type-level `this` anywhere in a method triggers per-subclass copydown

A type-level `this` reference anywhere in a base class method — return type (`: this`), parameter type, or local variable annotation in the body (`_: Vector<this>`) — causes the compiler to copy that method into every subclass specialization instead of sharing it via the base class. This multiplies IR size across generic subclass hierarchies (the EagerDir/TEagerDir explosion, #358). Value-level `this` (e.g. `this.tag()`) is different: it dispatches virtually at runtime and does not trigger copying. When the precise self-type is not needed by callers, prefer the explicit base class name over `: this`.

    // worse: copied into every TEagerDir<K,V> specialization
    base class EagerDir {
      fun copy(): this { this }
    }

    // better: compiled once on the non-generic base, shared via methodSources
    base class EagerDir {
      fun copy(): EagerDir { this }
    }

### Model inheritance patterns accurately in copydown/specialization tests

When writing tests for copydown omission or method specialization, use a **non-generic** base class with **generic** subclasses (the EagerDir/TEagerDir pattern). A generic base class confounds the result: its methods are specialized per type argument regardless of copydown behavior, so the test cannot distinguish "copied down per subclass" from "specialized per type argument." Count function definitions in emitted LLVM IR (`--emit llvm-ir`) to verify sharing quantitatively.

    // better: non-generic base + generic subclasses — copydown omission
    // has a measurable effect (1 definition vs N)
    base class CopyBase { fun describe(): String { ... } }
    class SubA<+T>(v: T) extends CopyBase { ... }
    class SubB<K, +T>(k: K, v: T) extends CopyBase { ... }

    // worse: generic base — methods specialized per T regardless of copydown
    base class CopyBase<+T> { fun describe(): String { ... } }
    class SubA<+T>(v: T) extends CopyBase<T> { ... }

### Extract immutable locals before `~>` closures instead of capturing mutable receivers

Pure `~>` closures are deeply `frozen` and cannot capture mutable variables (see [language.md](../skiplang/docs/language.md) — "Pure `~>` closures cannot capture mutable locals"), so reading a field through a captured `mutable` receiver fails to compile. Bind the handle or value you need to an immutable local *outside* the closure and capture that — the same pattern `ReactiveGraphCliSession.run` already uses for `envH`/`flagsH`/`fsH`. This bites in practice when a parameter's type forces a pure closure (e.g. `extraInputs: readonly Map<String, mutable SKStore.TxContext ~> void>`), where switching to `->` is not an option.

    // worse: captures the mutable session; reading session.time inside the
    // pure closure is rejected ("Mutable because of this position")
    extraInputs => Map[Cli.kCliInputsStage => tx ~> session.time.syncAt(tx, t)],

    // better: immutable local captured by the closure
    timeH = session.time;
    extraInputs => Map[Cli.kCliInputsStage => tx ~> timeH.syncAt(tx, t)],

### Prefer nested or-patterns in `is`/`as` and heavy repetition, not stacked `match` arms

Use nested or-patterns (`(...)`) to replace repeated `x is A _ || x is B _` chains and non-exhaustive wildcard boolean matches (`x match { | A _ | B _ -> true | _ -> false }`), and inside `match` arms only when factoring removes heavy repetition (e.g. duplicated match bodies or long repeated sibling fields/tuple elements) and stays compact. Keep stacked top-level `|` arms in `match` when the shared wrapper is trivial (`Some(' ')` / `Some('\t')`, `(_, P1)` / `(_, P2)`) **or** when nesting would force `skfmt` to break a long alternative list across multiple indented lines (e.g. `Some(c @ ('\t' | ...))` or `TWord(_, _, Some(TIs() | ...))`), which adds wrapper noise, deepens indentation, and loses per-arm comments. Keep exhaustive `match` expressions (no `_` wildcard) as `match` so adding a new variant stays a compile error.

    // better: collapse repeated `is` chains and wildcard boolean `match`es
    kind is (KClass _ | KValue _)
    isExit = t -> t is (IR.Return _ | IR.Throw _)

    // worse: multi-line nested or-pattern adds wrapper lines and indentation
    | TWord(
      _,
      _,
      Some(
        TIs()
        | TBetween()
        | TIn()
        | TNot(),
      ),
    ) ->

    // better: keep trivial or long vertical `match` arms stacked at top level
    | TWord(_, _, Some(TIs()))
    | TWord(_, _, Some(TBetween()))
    | TWord(_, _, Some(TIn()))
    | TWord(_, _, Some(TNot())) ->

    // better: keep exhaustive boolean `match`es so new variants fail to compile
    v match {
    | I.Vnone _ -> false
    | I.Vplus _ | I.Vminus _ -> true
    }

### Use mixed parameters for primary subject(s) + named options/flags

When a function, method, or constructor takes 1–2 obvious required inputs plus flags or configuration (especially `Bool`s), put the primary subject(s) positional and the options named (preserving mandatory-ness: don't add a default just because a parameter is named), and standardize on positional-first `(pos){named}` across declarations, calls, and patterns. Also use named parameters to disambiguate when several parameters share a type and their order is both **important** (unlike commutative operations such as `+`/`*`) and **non-obvious** (unlike `-`), as well as for config-only records (`Path.relativeTo{path, base}`, `Range::create{start, length}`); keep simple/pipe/callback APIs pure positional (mixed calls don't work with `|>` and closures can't omit defaults).

    // worse: boolean trap at call sites — `encode(s, true)` is opaque
    fun encode(str: String, urlSafe: Bool = false): Array<UInt8>

    // better: subject positional, defaulted flag named
    fun encode(str: String){urlSafe: Bool = false}: Array<UInt8>
    encode(s)                    // common case: no ceremony
    encode(s){urlSafe => true}   // option is self-documenting

    // same-type params whose order matters and isn't obvious: use named
    fun relativeTo{path: String, base: String}: String
    static fun create{start: Int, length: Int}: Range

### Use the author's affiliation in new file copyright headers

Do not copy `Copyright (c) Facebook, Inc.` headers from legacy files when creating new `.sk` or C files — use the author's affiliation (e.g. `Copyright (c) Mistral AI.` or `Copyright (c) SkipLabs, Inc.`) under the repo's MIT license. When adapting or vendoring third-party algorithms (e.g. BSD-2-Clause, MIT, CC0-1.0), verify license compatibility with MIT and include the full required upstream license notice in the file header.

### Express variant subsets with multiple inheritance instead of runtime `invariant` checks

Skip supports **multiple inheritance** of `base class`es (and `extension class Child extends SubsetBase`), so when a field or parameter only accepts a subset of a sum type's variants, introduce a narrower `base class` for that subset instead of typing it with the full base class and guarding with `invariant(!(k is Excluded()))` plus dead match arms. Pattern matches on the narrower base class stay exhaustive without unreachable arms, and the compiler rejects excluded variants statically at every construction site.

    // worse: runtime invariant + dead match arms for an excluded variant
    base class Kind { children = | A() | B() | C() }
    class Holder(k: Kind) {
      static fun make(k: Kind): Holder {
        invariant(!(k is C()));
        Holder(k)
      }
    }

    // better: subset base class via multiple inheritance — C is statically impossible
    base class Kind { children = | A() | B() | C() }
    base class NonCKind extends Kind
    extension class A extends NonCKind
    extension class B extends NonCKind
    class Holder(k: NonCKind)

### Initialize config-like state in the constructor, not by assigning a mutable field after construction

Make per-run configuration a **non-mutable named constructor field** with a default (using a mixed constructor) and pass it at the construction site, instead of a `mutable` field assigned with `!x = ...` after `Class(...)`. Callers that want defaults still write `mutable Parser(lexer)`, while callers overriding options pass them by name.

    // worse: mutable field, assigned after construction
    mutable class Parser(
      lex: mutable Lexer,
      ...,
      mutable userLiteralSpelling: Bool = false,
    );
    parser = mutable Parser(lexer);
    !parser.userLiteralSpelling = getConfig(context).compilerOptions.userLiteralSpelling;

    // better: non-mutable named field, initialized during construction
    mutable class Parser(
      lex: mutable Lexer,
      ...,
    ){userLiteralSpelling: Bool = false};
    parser = mutable Parser(lexer){
      userLiteralSpelling => getConfig(context).compilerOptions.userLiteralSpelling,
    };

### Use the `Equality` trait for value comparison — `==` usually comes for free

`uses Equality` (`skiplang/prelude/src/core/traits/Equality.sk`) supplies field-wise structural `==`/`!=` — usually write no implementation and compare with `a == b` directly, never via a `kind(): String`/`toString` detour. Override `==` only when structural comparison isn't what you mean; on a variant base class declare it with the explicit base type (`fun ==(other: FieldAccess)`), not `other: this`.

    // no == implementation needed — it comes from the trait:
    value class Money(cents: Int) uses Equality
    a == b   // true iff every field is equal

    // better: custom == only when needed, declared with the explicit base type
    base class FieldAccess uses Equality {
      fun ==(other: FieldAccess): Bool { /* by kind, ignoring pos */ }
    }
    prev.access != f.access   // != also comes from the trait

### Put variant classifiers on the value class, not as statics on an unrelated class

A helper that classifies, compares, or projects the variants of a value class belongs on that class itself — an instance method or trait override in its body — not as a `static fun` on a distant class.

    // worse: static helper on an unrelated class
    // (on TEnv)  static fun accessKind(a: FieldAccess): String { ... }

    // better: on FieldAccess itself
    //            fun ==(other: FieldAccess): Bool { ... }

### Use `.any()` / `.all()` (including on `Range`) or loop return values instead of flag loops

`.any(p)` short-circuits on the first match and `.all(p)` on the first failure — and `Range` is a `Sequence`, so index-based checks can use `Range(0, n).all(i -> ...)` directly instead of a mutable flag. When you genuinely need a loop, return a value from it with `for (...) { if (...) break false } else { true }` rather than mutating a boolean flag before `break void`.

    // worse
    equal = true;
    for (i in Range(0, n)) {
      if (native_eq(a[i], b[i]) != 0) {
        !equal = false;
        break void;
      }
    };
    if (equal) return void;

    // better (Sequence / Range)
    if (Range(0, n).all(i -> native_eq(a[i], b[i]) == 0)) return void;

    // better (when a loop is needed)
    equal = for (i in Range(0, n)) {
      if (native_eq(a[i], b[i]) != 0) break false;
    } else {
      true
    };

### Style rules don't apply to tests

Rules in this log govern `.sk` sources, not test files under `tests/` and `invalid_tests/` (also excluded from `skfmt`, see the `fmt-sk` target in the Makefile) — don't rewrite tests or goldens to satisfy a style rule.

### Prefer exhaustive matches over a wildcard arm

When matching on a variant type, enumerate the arms explicitly instead of ending with `_`, so that adding a new variant forces an explicit decision at every match site; use `_` only when the default is genuinely correct for any future variant, and say why.

    // worse                    // better
    | Some(x) -> f(x)           | Some(x) -> f(x)
    | _ -> default              | None() -> default

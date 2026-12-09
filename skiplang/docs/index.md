# Skiplang Documentation

**Skip** (Skiplang) is a statically typed, ahead-of-time compiled programming language (targeting native binaries via LLVM and WebAssembly via `wasm32-unknown-unknown`) designed for **fast, correct, incremental computation**.

Skip combines functional expressiveness (algebraic data types, exhaustive pattern matching, immutable-by-default data, pure lambdas) with imperative ergonomics (local mutation, loops, mutable collections, classes, zero-overhead value classes) and enforces **mutability and side-effect boundaries in the type system**. Those guarantees power **SKStore**, Skip's built-in reactive engine for fine-grained incremental computation — used in production for Skip's reactive runtime, the SKDB reactive SQL database, `skc`'s own incremental compiler backend, and reactive UIs.

---

## Why Skip?

- **Immutable by default, explicit mutation**: values are deeply immutable (`frozen`) unless explicitly marked `mutable`. Reassigning a local variable requires `!x = ...`, mutating a field requires `obj.!field = ...`, and `readonly` views let code inspect both frozen and mutable values safely.
- **Tracked purity (`~>` vs `->`)**: pure closures (`~>`) cannot capture mutable state, making them safe to memoize, cache, and run in parallel.
- **Native speed + WebAssembly**: `skc` compiles Skip through LLVM 20 to standalone native executables, shared libraries (`cdylib`), and `wasm32-unknown-unknown` modules — with an incremental reactive compiler backend, ThinLTO in release mode, and a thread-local hybrid generational GC (`--gc`, default on both native 64-bit and Wasm32) with nestable O(1) `@gc` region scopes.
- **Built-in incremental reactivity (`SKStore`)**: model derived computations as typed directories (`EHandle`, `LHandle`, `MHandle`, `FixpointDir`). When inputs change, `SKStore` recomputes only the affected keys and stops propagation automatically when outputs don't change.
- **Batteries-included toolchain**: `skargo` (package manager & build driver), `skc` (compiler), `skfmt` (code formatter), `sktest` (test framework), plus a Tree-sitter grammar and VS Code extension (`vscode-skip`).

---

## Documentation Map

### Learn Skip

| Guide | What you'll learn |
| --- | --- |
| [Getting Started](getting-started.md) | Install LLVM 20 + the Skip toolchain, initialize your first `skargo` package, build, test, format, and target Wasm32. |
| [Language Tutorial](tutorial.md) | Progressive hands-on tour: bindings, ADTs, exhaustive pattern matching, mutability & purity, traits & generics, collections, error handling, `SKStore`, and testing. |
| [SKStore Tutorial](skstore-tutorial.md) | Step-by-step reactive incremental programming with `SKStore`: `mkdir`, `.map`, `getArrayFilter`, `.mapReduce`, `LHandle`/`MHandle`, and `runWithGc`. |

### Reference Manuals

| Reference | Scope |
| --- | --- |
| [Core Language Reference](language.md) | Grammar, literals, operators, bindings, classes, traits, variance, mutability, purity, pattern matching, and compile-time macros. |
| [Pattern Matching](patterns.md) | Pattern forms, nested or-patterns, destructuring, guards, exhaustiveness, and unused-arm diagnostics. |
| [Modifiers & Annotations](modifiers-and-annotations.md) | Exhaustive reference for every modifier (`mutable`, `readonly`, `frozen`, `overridable`, `deferred`, `untracked`, ...) and `@annotation`. |
| [Standard Library (`std`)](stdlib.md) | Primitives, traits & macro deriving, iterators, collections, I/O, filesystem, processes, JSON, and first-party `skiplang/*` packages. |
| [SKStore Guide](SKStore.md) | Reactive data model, typed handles (`EHandle`, `LHandle`, `MHandle`), dependency granularity, combinators, `MemoryStrategy` / `DirStorage`, transactions, and incremental efficiency rules. |
| [Hybrid Local GC](local-gc.md) | Thread-local mostly-copying generational Immix GC (`--gc` default on `SKIP64` & `SKIP32`), moving vs. pinning rules, nestable `@gc` region scopes, FFI interactions, and runtime tuning flags. |
| [Tooling, FFI & Wasm](tooling-and-ffi.md) | `skargo` CLI & `Skargo.toml`, `sktest`, `skc` & `skfmt` flags, C/C++ FFI & memory contracts, `build.sk`, and `wasm32-unknown-unknown` JS interop. |

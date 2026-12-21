# Skiplang Tooling, FFI & Wasm Reference

Dense, source-verified reference for `skargo`, `sktest`, `skfmt`, `skc`, C/C++ FFI, `build.sk`, and `wasm32-unknown-unknown`.

Companion docs:
- [language.md](language.md) — core language grammar, types, mutability, patterns, macros
- [modifiers-and-annotations.md](modifiers-and-annotations.md) — full modifier & `@annotation` details
- [stdlib.md](stdlib.md) — `std` prelude primitives, traits, collections, I/O, first-party packages
- [SKStore.md](SKStore.md) — reactive directory store & incremental efficiency

---

## 1. Quick-Hit Gotchas

- **`SKARGO_BIN` leakage in dev tests**: `skargo test` sets `SKARGO_BIN=test`. When a test spawns another merged dev binary (`skc`, `skargo`, etc.), always override `SKARGO_BIN=<binary_name>` in the child env or the child will run its own test harness.
- **No concurrent `skargo` on the same `--target-dir`**: per-unit `state.db` files will race. Use distinct `--target-dir` paths for parallel invocations.
- **Every `@cpp_extern` / `@cpp_runtime` requires an allocation annotation** (`@no_alloc`, `@may_alloc`, or `@alloc("none"|"bounded"|"unbounded")`). `@intrinsic` must **not** carry one; non-native bodied functions cannot carry `@no_alloc`/`@may_alloc`/`@no_throw`.
- **Every `@cpp_extern` / `@cpp_runtime` requires a purity annotation**: `untracked` (side-effecting), `@debug` (opaque to the optimizer), or `@pure` (certified side-effect-free, eligible for CSE). The optimizer CSEs identical calls to tracked natives; without an explicit purity declaration, an impure native would be silently merged. `@pure` cannot be combined with `untracked`.
- **Wasm32 `Bool` ABI trap**: C functions returning `uint32_t` must be declared `: Int32` in Skip (never `: Bool`, which emits `i1` and links as a trapping `bitcast_invalid` stub on `wasm32`). Wrap with an `@always_inline` helper returning `raw(...) != 0`.
- **Wasm32 struct-return (`sret`) ABI trap**: never return a multi-field `value class` or tuple across a `@cpp_extern`, `@cpp_runtime`, or `@export` boundary. `skc` emits a multi-value LLVM aggregate return (`{ ptr, ptr }`), whereas Clang on `wasm32` lowers C struct returns to an `sret` out-parameter (`void (ptr sret(...), ...)`), silently disagreeing on the calling convention. Use a heap-allocated `class` (passed/returned as a single `ptr`) or explicit out-parameters instead.
- **Wasm32 value-class erasure**: never pass value-class arguments (`void`, `Int`, `Bool`) to a generic pointer-signature `@cpp_extern` (like `SKIP_physEq(char*, char*)`); use an `@intrinsic` instead.
- **`--export-function-as` requires the module-qualified name** (e.g. `MyMod.main=skip_main`), otherwise `main` is DCE'd under `--emit=llvm-ir --no-link`.
- **Obstack lifetime across FFI**: Skip values allocated in a call live on the current Obstack and die at `SKIP_destroy_Obstack`; call `SKIP_intern` (persistent refcounted heap) to retain objects across calls.

---

## 2. `skargo` Package Manager & Build Driver (`skiplang/skargo/`)

### Subcommands

Global flags: `-V`/`--version`, `-q`/`--quiet`, `-v`/`--verbose` (repeatable), `--color <auto|always|never>`, `-h`/`--help`, plus Skip runtime args (`--data <FILE>`, `--init <FILE>`, `--capacity <SIZE>`).

| Command | Alias | Key Flags & Behavior |
| --- | --- | --- |
| `skargo check` | `c` | `--manifest-path`, `--target`, `--target-dir`, `--profile`, `-r`/`--release`, `--skcopt` (repeatable), `--mcpu <CPU>`. Type-checks lib + tests; emits `.sklib` for lib deps. Runs `skfmt` first if `.skargoconfig` sets `"format-on-check": true`. |
| `skargo build` | `b` | Same + `--out-dir`, `--lib`, `--bin <NAME>` (repeatable), `--bins`, `--tests`, `--all-targets`, `-j`/`--jobs <N>` (default `1`), `--mcpu <CPU>`, `--one-shot`, `--no-link` (emit LLVM IR only for root binary/cdylib/test targets without linking or copying to `--out-dir`; passes `--emit=llvm-ir-units` when `skc` supports it). |
| `skargo test [filter]` | `t` | Same + `-j`/`--jobs <N>` (default `nproc`), `--build-jobs <N>` (default `min(jobs, 4)`), `--list`, `--junitxml <PATH>`, `--mcpu <CPU>`, `--one-shot`, `-- <ARGS>`. On `wasm32*`, builds `.wasm` test binary without executing it. |
| `skargo run` | `r` | `--manifest-path`, `--target-dir`, `--profile`, `-r`/`--release`, `--bin <NAME>`, `--skcopt`, `--mcpu <CPU>`, `--one-shot`, `-- <ARGS>`. Host only; `--bin` required when >1 `[[bin]]` exists. |
| `skargo fmt` | — | Runs `skfmt -i` on all `*.sk` under package root (skips `target/` and `node_modules/`). |
| `skargo clean` | — | `--manifest-path`, `--target`, `--target-dir`, `--profile`, `-r`/`--release`. Removes `<target_dir>`, or only the matching target/profile subdir when `--target` and/or `--profile`/`--release` is given. |
| `skargo init [path]` | — | `-t`/`--test-harness <FN>`. Creates `Skargo.toml` + `src/`. (No `new` subcommand.) |

### `Skargo.toml` Schema

```toml
[package]
name = "my-pkg"                 # required
version = "0.1.0"               # required (Semver)
test-harness = "SKTest.main"    # optional, default "SKTest.main"
tests = ["tests/custom.sk"]     # optional; overrides default tests/**/*.sk

[lib]
type = ["sklib", "cdylib"]      # defaults to ["sklib"] if [lib] or type is omitted; "cdylib" emits .so / .wasm

[[bin]]
name = "my-bin"                 # required; "test" is FORBIDDEN (reserved)
main = "MyMod.main"             # required entry function

[dependencies]
std = { path = "../prelude" }   # path deps only (optional version = "...")

[dev-dependencies]
sktest = { path = "../sktest" }

[build-dependencies]
cc = { path = "../cc" }

[profile.release]
mcpu = "znver3"                 # optional target CPU forwarded to skc (CLI --mcpu and SKC_MCPU override)
```

- **Implicit targets**: `src/**/*.sk` -> internal `sklib` (also a root target unless `[lib].type` omits `"sklib"`, e.g. `type = ["cdylib"]` emits only `.so`/`.wasm` as a root artifact while keeping the internal `sklib` for same-package bins/tests and downstream dependents); `build.sk` -> host/dev build script; `tests/**/*.sk` -> `test`.
- **Single-package**: no `[workspace]` multi-member table; `skargo` walks upward to find `Skargo.toml`.
- **Profiles** (optional `[profile.<name>]` table supports `mcpu`):
  - `dev` (default): `-O0 --no-inline --no-ipa`, using `skc`'s reactive incremental backend with per-unit `state.db`. When the root package has any `[[bin]]`, folds `tests/` + `SkipInternal.dispatch` into one merged binary copied to each bin and `test`.
  - `release` (`-r`/`--release`): `--release -O2`, using `skc`'s reactive incremental backend (with cross-unit ThinLTO + cache) and per-unit `state.db` for both `build` and `check`.
  - `mcpu` precedence: `--mcpu <CPU>` (explicit `--mcpu ""` clears) > `SKC_MCPU` > `[profile.<name>].mcpu` > omitted (portable default).
- **Environment & config**:
  - `SKC` overrides the `skc` executable; `skargo` defaults `SKIP_CAPACITY=64G` if unset.
  - `.skargoconfig` (JSON searched upward): `"format-on-check"`, `"auto-remove-state"`, `"repositories"`.
- **Incremental `state.db` & parallelism**:
  - Stored per unit at `<target_dir>/.fingerprints/<pkg>-<hash>/state.db` alongside its companion binary-blobs mapping `state.db.blobs` (which stores deduplicated strings and `noscan` persistent allocations in separate 64 KiB segments).
  - **LRU pruning of stale `.fingerprints/` dirs**: each completed or fresh unit records its logical `unit-key` and `last-used` timestamp, and at the end of a non-check build `skargo` enforces two env-configurable LRU bounds (never evicting active units from the current build):
    - `SKARGO_FINGERPRINT_LRU_KEEP` (default `3`; `0` disables; `1` keeps only active): maximum retained `.fingerprints/` directories per active logical unit key (so switching branches/versions/flags keeps recent `state.db` caches warm).
    - `SKARGO_FINGERPRINT_MAX_MB` (default `8192` MiB; `0` disables): soft global size budget across all `.fingerprints/` directories; when exceeded, the globally least-recently-used inactive directories (including legacy directories without `unit-key`) are evicted until within budget.
  - On `skc` exit code `43` (compiler build-id / `LC_UUID` mismatch), `skargo` automatically deletes both `state.db` and `state.db.blobs` and retries with `--init`.
  - `skargo build --one-shot` / `skargo test --one-shot` / `skargo run --one-shot` keeps no compiler state: compiled units get `skc --one-shot` and no `--init`/`--data`, so `skc` runs its reactive backend with an ephemeral one-shot `SKStore.Context` (`oneShot => true`, `--gc` active) and releases intermediate directories as downstream stages drain. It is opt-in, for builds that are never reused incrementally and must keep memory low (the compiler's `make` stage builds and CI test jobs use it). Units that are only checked keep their `state.db`. The mode is part of each unit's artifact hash (`deps/` and `.fingerprints/`), so one-shot and incremental builds never clobber each other's binaries, `state.db`, or saved `link-args`.
  - Units with `>= 100` source files compile serially ("heavy unit") even under `-j N` to cap peak RSS, releasing the lock once they enter their external `clang++` link step.

---

## 3. `sktest` & `bin/run-sktest.sh`

Annotate top-level functions inside a `module` with `@test` (a module is required because `SKTest` splits `#functionName` on `.` into `(suite, test)`). Signatures: `() -> void` or `untracked () ~> void`.

```skip
module alias T = SKTest;
module MathTest;

@test
fun testAdd(): void {
  T.expectEq(1 + 1, 2);
  T.expectNe(1, 2);
  T.expectTrue(true, "optional message");
  T.expectFalse(false);
  T.expectThrow(() -> invariant_violation("boom"));
}

module end;
```

- **Assertions (`module SKTest`)**: `expectEq<T: frozen & Equality>`, `expectNe`, `expectCmp(actual, expected, cmpFn, msg?)`, `expectTrue`, `expectFalse`, `expectThrow(f, msg?)`, `fail(msg?)`, and host-only `expectStdout(f, expectedFile)` (untracked; call from an untracked context).
- **Sharded tests (`@test_sharded`)**: annotate `untracked Shard ~> void` (or `Shard -> void`) functions inside a `module` with `@test_sharded`. Each expands into `name_0`..`name_{nshards-1}` (or `name` when `nshards == 1`; wasm32 always uses `1`). `SKTest.Shard{index, count}` provides `slice(items)` (modulo partitioning) and `sliceBy(items, key)` (group-preserving partitioning).
- **Host runner flags**: `[filter]` (substring on suite name), `-j`/`--jobs <N>` (default `8`), `--shards <N>` (overrides `SKTEST_SHARDS`, default `min(jobs, 8)`), `--shard <I/N>` (0-based cross-container shard, overrides `SKTEST_SHARD`), `--list`, `--junitxml <PATH>`, `-v`/`--verbose`. Env `SKTEST_FILTERS` takes whitespace/newline-separated exact suite names; `SKTEST_SHARDS` sets the default `@test_sharded` count; `SKTEST_SHARD` (`<index>/<total>`) partitions the sorted matching tests across containers.
- **`bin/run-sktest.sh` env vars**: `SKTEST_JOBS`, `SKTEST_PROFILE`, `SKTEST_SKCOPT`, `SKTEST_ONE_SHOT` (`1` forwards `--one-shot` when supported by `skargo test`), `SKTEST_JUNIT`, `SKTEST_SHARD`. Invokes `skargo test` directly; under Buildkite (`BUILDKITE_PARALLEL_JOB_COUNT > 1`), sets `SKTEST_SHARD` automatically.

---

## 4. `skc` & `skfmt`

### Key `skc` Flags (`skiplang/compiler/src/driver/Config.sk`)

`skc` requires LLVM 20 on `PATH`.

| Category | Flags | Notes |
| --- | --- | --- |
| Emission | `--emit <link\|sklib\|cdylib\|llvm-ir\|llvm-ir-units>`, `-o <PATH>`, `--sklib-name <N>`, `--[no-]link` | `--no-link` prints `---LINK_ARGS_BEGIN---`..`---LINK_ARGS_END---` on native. `--emit=llvm-ir-units` writes per-unit `<output>.objs/*.ll` IR files in parallel (byte-identical to a normal link build) while skipping `clang++ -c` object compilation, `llvm-link`, and linking. |
| Modes | `--check`, `--one-shot`, `--batch <MANIFEST>`, `--init <DB>`, `--data <DB>`, `--capacity <SIZE>` | `--one-shot` rejects `--init`, `--data`, `--batch`. |
| Target & libs | `--target <TRIPLE>`, `--mcpu <CPU>`, `--sysroot <DIR>`, `-l <name[=path]>`, `-L <DIR>`, `--[no-]std`, `--link-args "<ARGS>"` | `wasm32*` => 4-byte pointers, 8-byte stack align. `--mcpu <CPU>` (also readable from `SKC_MCPU`, omitted by default for portability) forwards `-march=<CPU>` on x86/x86_64 or `-mcpu=<CPU>` on aarch64/arm64/wasm32 (and `-mllvm -mcpu=<CPU>` to `wasm-ld` ThinLTO). |
| Exports | `--export-function <FN>`, `--export-function-as <Skip=CSym>`, `--export-module <MOD>` | Default for `--emit=link`: `main=skip_main`. Qualify with module name. |
| Opt & debug | `-O`/`--opt-level <N>` (default `3`), `-g`/`--debug-info` (off by default), `--release`, `--debug`, `--[no-]inline`, `--[no-]ipa`, `--[no-]thinlto`, `--[no-]verify` | `-g`/`--debug-info` enables DWARF debug info independently of `--release` and `-O`. `--thinlto` is off by default so release builds link directly via Filin (opt in with `--thinlto` for cross-unit ThinLTO via `lld`/`wasm-ld`). The thread-local hybrid generational Immix GC is always enabled (for both native 64-bit and `wasm32`, including `--one-shot`). `--disasm-function <FN>`, `--disasm-file <F>`, `--disasm-annotated`, `--disasm-all` record matching functions in `!skip.disasm` named LLVM metadata (`!{!"<id>", !"<symbol>"[, !"<file>", i32 <line>, i32 <col>]}`). `SKC_STATE_BREAKDOWN=1` dumps per-directory persistent heap breakdown after incremental compiles (ignored under `--one-shot`). `SKC_COMPACT_THRESHOLD` (default `0.0` / off so incremental `--data` builds incur zero compaction pause; opt in with e.g. `0.5` or `1.0`) controls non-blocking (`sync = false`) threshold-based persistent `state.db` compaction at the end of successful incremental `--data` runs via `MSPersistent{compactThreshold}` (always off on `--init`, `--batch`, `--one-shot`, and non-`--data` runs). `SKC_COMPILE_WORKERS` (default `8`, clamped to `1..64`) overrides the parallel `clang++ -c` worker count and `ld.lld`/`wasm-ld` `--threads`/`--thinlto-jobs` per `skc` invocation on dedicated high-core, high-RAM runners. |
| Declarative build | `--plan <plan.toml>`, `--module <build.toml>`, `--profiles <profiles.toml>`, `--root <MOD>`, `--manifest <external.info>`, `--compile-commands <compile_commands.json>` | Runs external steps (`[[extern]]` with `inputs ∪ depfile`), C/C++ header traversal (`-MMD -MF`), binary resources (LLVM IR -> `.o`), Skip compilation, and linking inside one single SKStore `state.db` (zero intermediate `.sklib`). Works with persistent and `--one-shot` modes. |
| Internal (hidden) | `--backend <text\|llvm\|both>` (default `text`) | Hidden from `--help` via `Cli.Arg::hidden()`. Selector for the differential IR verification harness of the libLLVM migration (issue #91, `skiplang/compiler/tools/ir_verification.py`); `llvm`/`both` exit "not implemented yet" until the libLLVM emission lands. |

### `skfmt`

```sh
skfmt -i path/to/file.sk                 # format in place
skfmt --assume-filename foo.sk < foo.sk  # stdin -> stdout
```

`-i`/`--inplace` cannot be combined with `-`; `--assume-filename` is only valid with `-`.

---

## 5. C/C++ FFI & Memory Model

### FFI & Export Annotations

| Annotation | Target | Semantics |
| --- | --- | --- |
| `@cpp_extern` / `@cpp_extern("SYM")` | `native fun` | Calls C symbol `SYM` (or `SKIP_<mangled>`). Requires an alloc annotation and a purity annotation (`untracked`, `@debug`, or `@pure`). |
| `@cpp_runtime` / `@cpp_runtime("SYM")` | non-generic `native fun` | Same, plus registered for compiler-synthesized runtime calls. Requires an alloc annotation and a purity annotation (`untracked`, `@debug`, or `@pure`). |
| `@intrinsic` | `native fun` | Compiler-lowered intrinsic. Must **not** have an alloc annotation. |
| `@pure` | `@cpp_extern`/`@cpp_runtime` | Certifies the native as side-effect-free; calls with frozen arguments/results may be CSE'd. Cannot be combined with `untracked`. |
| `@no_alloc` / `@alloc("none")` | `@cpp_extern`/`@cpp_runtime` | Promises zero Skip heap allocation. |
| `@alloc("bounded")` | `@cpp_extern`/`@cpp_runtime` | Promises bounded Skip allocation. |
| `@may_alloc` / `@alloc("unbounded")` | `@cpp_extern`/`@cpp_runtime` | Promises arbitrary Skip allocation. |
| `@no_throw` | `@cpp_extern`/`@cpp_runtime` | Optional exception contract (use return type `: never` for non-returning natives). |
| `@export("NAME")` | `fun` | Exports symbol `"NAME"` on **both** native and wasm32. |
| `@cpp_export("NAME")` | `fun` or final rootless `class` | **Native only**: exports function `"NAME"`, or pins field layout in declaration order on a final rootless `class`. |
| `@wasm_export("NAME")` | `fun` | **Wasm only**: exports `"NAME"` from `.wasm`. |

Precedence when multiple export annotations exist: target-specific (`@cpp_export` / `@wasm_export`) > `@export` > `@cpp_extern` > `@cpp_runtime` > `--export-function-as`.

**Architectural invariant — no cross-call hidden state behind exports**: never build process-global mutable registries, `open`/`close` integer handle tables, or ambient cross-call state behind `@export` / `@wasm_export` / `@cpp_export` / `@cpp_extern` entrypoints. Hidden mutable state breaks pure reactive/incremental semantics and compiler CSE/purity assumptions (do not work around it with `@debug`, `untracked`, or `@allow_tracked_call`). Keep exported FFI entrypoints stateless and explicit, rooting any persistent state in `SKStore` (`ContextGraph`, named slots, `EHandle`).

### C ABI Type Mapping

| Skip Type | LLVM IR | C (`runtime.h`) | Notes |
| --- | --- | --- | --- |
| `Int` / `UInt64` | `i64` | `int64_t` (`SkipInt`) / `uint64_t` | Always 64-bit, even on `wasm32`. |
| `Int128` / `UInt128` | `i128` | Two `uint64_t` halves (`uint64_t out[2]`, low word first) or `(int64_t lo, int64_t hi)` | 8-byte aligned in Skip heap objects on 64-bit (4-byte aligned on `wasm32`), which is incompatible with C's 16-byte-aligned `__int128` struct fields (`@cpp_export` classes disallow `Int128` fields). For portable `@cpp_extern` across `x86_64`, `aarch64`, and `wasm32`, pass a caller-owned `uint64_t out[2]` buffer (low word first) or `(int64_t lo, int64_t hi)` halves rather than direct `i128` C ABI parameters/returns (`wasm32` codegen lowers `i128` return via an implicit output pointer `(i32 out, i64 lo, i64 hi) -> ()`, `x86_64` Clang lowers `__int128` returns as `{i64, i64}`, and `aarch64` AAPCS64 uses an even register pair). On `wasm32`, weak compiler-rt `i128` helpers (`__multi3`, `__divti3`, `__udivti3`, `__modti3`, `__umodti3`, `__ashlti3`, `__lshrti3`, `__ashrti3`) are provided in `runtime32_specific.c`. |
| `Int32` / `UInt32` | `i32` | `int32_t` / `uint32_t` | Exact 32-bit match. Use for C `uint32_t` bool returns! |
| `Int16` / `UInt16` | `i16 zeroext` | `int16_t` / `uint16_t` | Zero-extended. |
| `Int8` / `UInt8` | `i8 zeroext` | `int8_t` / `uint8_t` | Zero-extended. |
| `Char` | `i32` | `uint32_t` | Unicode scalar value. |
| `Float` | `double` | `double` | IEEE-754 f64. |
| `Bool` | `i1 zeroext` | **Avoid on wasm32** | Mismatches C `i32`/`uint32_t`; declare `Int32` + wrap. |
| `String` | `ptr` | `char*` (`sk_string_t*` − 8) | NUL-terminated UTF-8 with 8-byte `{hash, size}` header before pointer (`{size, hash}` on `SKIP32`). |
| `Array<T>` | `ptr` | `sk_array_t*` | Header before data: `[pad (64-bit)], uint32_t len, void** vtable, T data[]`. |
| `class` | `ptr` | `sk_class_inst_t*` | `void** vtable` followed by fields (`@cpp_export` pins field order). |
| `Runtime.NonGCPointer`, `Unsafe.Ptr<T>` | `ptr` | `void*` / `T*` | Untracked raw C pointer (not walked by interning). |
| `Runtime.GCPointer` | `ptr` | `char*` | Skip-managed heap pointer. |
| `SKStore.ExternalPointer` | `ptr` | `sk_extern_ptr_t*` | Refcounted interned wrapper with destructor (`SKIP_create_external_pointer`; disallowed in file-backed `--init`/`--data` mode). |

Safe `Bool` wrapper pattern for C `uint32_t` externs:

```skip
@cpp_extern("SKIP_physEq")
@no_alloc
native fun physEqRaw<T>(T, T): Int32;

@always_inline
fun physEq<T>(a: T, b: T): Bool {
  physEqRaw(a, b) != 0
}
```

### Multi-Value `value class` Returns & Parameters

Non-empty `value class`es (and tuples) are recursively scalarized into their leaf scalar types `(T0, T1, ...)` across `@cpp_export` and `@cpp_extern` boundaries with zero heap allocation:

- **Field order (positional only)**: FFI `value class`es must use **positional** fields (`value class Foo(a: T0, b: T1, ...)`), so scalar leaf order always matches declaration order. Named-field `value class Foo{...}` types are rejected at FFI boundaries (`@cpp_export`, `@cpp_extern`, `@cpp_runtime`, `@wasm_export`, `@export`, and `@cpp_export` class fields), including when nested inside positional `value class`es, tuples, or `Option<T>`.
- **Scalar unboxing**: single-scalar immutable final `class`es (e.g. `class Wrapper(x: Int)`) unbox to their scalar leaf (not `ptr`), and `Option<T>` lowers to a `SentinelOption` (reusing a pointer/bool slot) or a `FlagOption` (`i1` + payload). When writing a C or LLVM IR shim, inspect the exact lowered signatures with `skc --emit=llvm-ir`.
- **Parameters**: a `value class` parameter is flattened into individual scalar parameters in leaf order (with `zeroext` on `i1`/`i8`/`i16` leaves; empty `value class`es contribute zero parameters).
- **Return LLVM IR**:
  - 0 leaves (`void`, empty `value class`): `void`
  - 1 leaf: the scalar type itself (`zeroext` on `i1`/`i8`/`i16`)
  - 2+ leaves: LLVM aggregate struct `{ T0, T1, ... }` with **no** `zeroext`/`signext` return attribute (LLVM forbids extension attributes on aggregate returns).

| Interop Boundary | Supported Shapes | ABI Details & Limits |
| --- | --- | --- |
| **LLVM IR ↔ LLVM IR** (native 64-bit) | Any `{ T0, T1, ... }` | Exact IR signature match for any arity (e.g. `{ i8, ptr, ptr }`, `{ i1, i8, i16 }`, `{ double, i64 }`). Returned in registers up to 3 integer/pointer slots on `x86_64` (`rax`, `rdx`, `rcx`; 4+ spill via hidden caller pointer) and up to 8 integer/pointer slots on `aarch64` (`x0`..`x7`). Mark foreign LLVM IR functions `uwtable` if Skip exceptions (`SKIP_throw`) may unwind through them. |
| **`x86_64` SysV C** | 2-word structs `<= 16 B` | C `struct { int64_t; void*; }` (`{ i64, ptr }`) and `struct { double; int64_t; }` (`{ double, i64 }`) match directly. C structs `> 16 B` (e.g. 3-field `{ int8_t; void*; void*; }`) are lowered by Clang to `sret` and do **not** match Skip's `{ i8, ptr, ptr }`; use an LLVM IR shim, a heap `class`, or out-parameters. |
| **`aarch64` / `arm64` AAPCS64 C** | 2-word integer/pointer structs `<= 16 B` | C `struct { int64_t; void*; }` (lowered by Clang to `[2 x i64]` in `x0, x1`) matches Skip's `{ i64, ptr }` at the machine ABI level (compile the C side without `-flto` so LLVM's LTO linker does not reject `[2 x i64]` vs `{ i64, ptr }`). Mixed float/int structs (`struct { double; int64_t; }`) do **not** match C (`x0, x1` in C vs `d0, x0` in LLVM `{ double, i64 }`), and C structs `> 16 B` use `sret` (`x8`). |
| **`wasm32` C** | None (0 or 1 leaf only) | Clang lowers **every** multi-field C struct return to `sret`; never return multi-field `value class`es across C FFI on `wasm32`. |

**GC soundness (`--gc` on native 64-bit)**:
- Every `SGCPointer` slot returned from a `@cpp_extern` (`@may_alloc`) or `@cpp_export` multi-value `value class` is rooted across subsequent safepoints in the caller via native stack scanning.
- `@gc` functions returning a multi-field `value class` evacuate all GC pointer slots on region exit (`SKIP_gc_region_exit_void` for 0, `SKIP_gc_region_exit_ptr` for 1, `SKIP_gc_region_exit_ptrs` for 2+), preserving aliased pointers, shared subgraphs, and `Option` sentinels, and unwind cleanly via `SKIP_gc_region_unwind` on exception.

### Two Heaps & FFI Lifetime Rules

1. **Thread-local hybrid generational GC (`gc_heap.c`)**:
   - Always active on both `SKIP64` and `SKIP32` (including `--one-shot`): a thread-local hybrid generational Immix mark-region collector (`gc_heap.c`, 64 KiB blocks / 128-byte lines, `SCAN`/`NOSCAN` spaces, inlined allocation and write-barrier fast paths in `preamble64.ll`/`preamble32.ll` — see [local-gc.md](local-gc.md) for the full design, moving/pinning rules, and invariants). On both `SKIP64` (native stack scanning) and `SKIP32` (exact shadow-stack frames), root-referenced young blocks are pinned while surviving objects from non-pinned nursery blocks are evacuated into dense `OLD` blocks; explicit `@gc`-annotated functions (nestable) and top-level `SKIP_new_Obstack()` / `SKIP_destroy_Obstack*()` / `SKIP_collect_Obstack_with_value()` scopes are reclaimed in O(1) (guarded by write-barrier escape detection that falls back to a safe merge into the parent region). `SKIP_Obstack_allocated_bytes()` reports live GC block + large-object bytes so `SKStore` slice checkpoints work seamlessly. Native `SKIP64`-only runtime tuning/diagnostic env vars: `SK_GC_PROFILE` (`balanced` default / `memory` / `speed`), `SK_GC_STATS`, `SK_GC_STRESS`, `SK_GC_VERIFY_WB`, `SK_GC_NURSERY_KB`, `SK_GC_THRESHOLD_KB`, `SK_GC_THREADS`.
   - **Standalone Obstack runtime (`obstack.c`)**: when used directly from C without GC hooks active on `SKIP64`, `SKIP_Obstack_alloc` is inlined via thread-local `SKIP_obstack_head`/`SKIP_obstack_end` in `preamble64.ll` (with cold `SKIP_Obstack_alloc_slow`, routing directly to the GC hook when `sk_obstack_gc_alloc_hook != NULL`), and freed `PAGE_SIZE` (8 MiB) pages are cached in a bounded thread-safe warm pool (2 pages / 16 MiB max; released on `SKIP_collect_Obstack_with_value`, `MEMORY_CHECK`, or explicitly via `SKIP_Obstack_trim_pool()`), while large pages (`> PAGE_SIZE`) are freed directly. `preamble64.ll` also inlines `@SKIP_String_eq` (pointer equality -> 8-byte `(hash, size)` header check -> `memcmp`), `@SKIP_String_hash`, `@SKIP_String_byteSize`, and `@SKIP_String_getByte`. `preamble32.ll` (wasm32) gives `@SKIP_String_eq` the same pointer + cached-header fast path with the SKIP32 header layout (`{ size @ -8, hash @ -4 }`, read as one `i64` load with align 4 since wasm32 heap strings are only 4-byte aligned), falling through to the unchanged `@SKIP_String_cmp` byte loop when the headers match — not `memcmp`, whose wasm32 runtime implementation (a signed byte loop in `memory.c`) measures slower than `SKIP_String_cmp` for full equal scans.
2. **Persistent / interned heap**: refcounted allocations (`sk_palloc` / `sk_palloc_noscan`) backed by 64 KiB homogeneous segments with hole-punching (`FALLOC_FL_PUNCH_HOLE` / `MADV_DONTNEED`) and persistent string deduplication.
   - On `SKIP64`: `mmap`'d at fixed base addresses (main pointer graph + companion `.blobs` mapping for strings/`noscan` objects), 64 GiB default sparse virtual capacity (`--capacity` > `SKIP_CAPACITY` > `64G`), optionally file-backed via `--init`/`--data` or opened after startup via `Runtime.openPersistentHeap(path){create, capacity?}` (one-way switch that must be called while single-threaded before creating any `SKStore.Context` or `ExternalPointer`; `capacity` is only valid with `create => true` with precedence explicit `capacity` > `SKIP_CAPACITY` > `64G`; rebinds startup `const` globals to the file's `pconsts` and deep-copies any live pre-open bootstrap graph/blobs references on intern; on macOS, an ASLR-enabled process may re-exec from `main()` with ASLR disabled via `sk_disable_aslr`, so call `openPersistentHeap` before non-idempotent side effects; query current state with `Runtime.isPersistentHeapOpen()`; `Runtime.ensureNoAslr()` is `untracked` and performs the early ASLR-disabling re-exec explicitly when required). Binaries that want to parse `--init`/`--data`/`--capacity` themselves without the C runtime intercepting `argv` can export `@export("SKIP_disable_runtime_cli_args") fun disableRuntimeCliArgs(): Int32 { Int32::truncate(1) }` (weak default archive fallback returns `0`, preserving backwards compatibility for existing binaries such as `skjs` and `mistigri`; runs inside `SKIP_memory_init` before `SKIP_new_Obstack()` and `SKIP_initializeSkip()`, so it must be `@no_alloc` and must not read any `const` globals).
   - On `SKIP32` (`wasm32`): 1 GiB linear memory (`--initial-memory=1073741824`); the 64 KiB shadow stack sits at the start of linear memory (`--stack-first`), so a stack overflow traps on the out-of-bounds access below address 0 instead of growing down into the data segment; dual-pool 64 KiB persistent segments grow upward from `__heap_base`, obstack grows downward from the top.
   - Use `SKIP_intern` / `SKIP_intern_shared` to deep-copy an obstack or local-GC graph into persistent refcounted memory before returning/storing it across FFI boundaries or threads.

---

## 6. Declarative Builds, `build.sk` & Native C Linking

### Declarative Builds (`[build]` in `Skargo.toml` & `skc --plan`)

Packages can declare target-conditional Skip sources, C/C++ units, binary resources, and external build steps directly in `Skargo.toml` instead of writing a `build.sk`. When a package graph uses `[build]` (or `SKARGO_DECLARATIVE=1`) and has no `build.sk`, `skargo` acts as a stateless planner: it expands globs, `profiles.toml` flag groups/SDKs, `pkg-config`, and transitive `export-include` paths into one flat `plan.toml`, then invokes `skc --plan` once with a single `state-*.db` (no per-module `.sklib` and no incremental state in `skargo`).

- **`[build]` sections in `Skargo.toml`**:
  - `profiles = ["profiles.toml"]` — optional profile files (workspace `profiles.toml` is auto-loaded if present; built-in groups: `recommended-c`, `no-werror`, `pic`, `skip64`, `skip32-wasm`, `tls-local-exec`, `opt-size`, and link group `lld`).
  - `[build.target.<all|native|wasm32|linux|macos|triple>]`: `extra-sources`, `preambles`, `link-groups`, `wasm-version-symbol`.
  - `[[build.c]]`: `name`, `target`, `cpp`, `sources`, `exclude`, `include`, `export-include` (propagated transitively to dependents), `defines`, `flags` (named flag groups only; raw `-...` flags are rejected in `build.toml`), `sdks`, `pkg-config`, `depends-on-extern`.
  - `[[build.resource]]`: `target`, `files` (embedded directly via LLVM IR `constant [N x i8]` + `_len` -> `.o`).
  - `[[build.extern]]`: `name`, `target`, `cwd`, `command`, `inputs`, `outputs`, `depfile` (standard GNU Make `.d`, e.g. Cargo/Rust, Zig, `glslc`, `cbindgen`), `env-inputs`, `always-run`, `link-libs` (`.so`/`.dylib`/`.a`), `link-args`, `generated-headers`, `generated-sources`.
  - `[build.env]`: `git-commit-hash = true`, `vars = { ... }`.
- **Standalone `skc`**: `skc` knows nothing about `skargo`; it accepts `--plan <plan.toml>` directly (or `--module <build.toml> [--profiles <profiles.toml>] --root <MOD>`) and atomically emits `--manifest <external.info>` and `--compile-commands <compile_commands.json>` on success. Both `--plan` and `--module` remain compatible with `-l`/`-L`/`--sysroot` `.sklib` dependencies and positional `.sk` files.

### Legacy `build.sk` (Deprecated)

> **Deprecated**: `build.sk` is deprecated in favor of declarative `[build]` in `Skargo.toml` and emits a deprecation warning when executed. New packages should use `[build]` (`[[build.c]]`, `[[build.llvm]]`, `[[build.resource]]`, `[[build.extern]]`, `[build.target.*]`, `[build.env]`). All in-repo packages (including `prelude` and `compiler`) now use declarative `[build]`; the `build.sk` runner remains temporarily for external packages not yet migrated.

Place `build.sk` at the package root (compiled host/dev with `[build-dependencies]`).

- **Env vars provided to `build.sk`**: `SKARGO_MANIFEST_DIR`, `OUT_DIR`, `NAME`, `PROFILE`, `OPT_LEVEL`, `DEBUG`, `VERBOSE`, `HOST`, `TARGET`, `RELOCATION_MODEL`.
- **Stdout directives printed by `build.sk`**:
  - `skargo:skc-link-lib=<LIB_OR_PATH>` — link static library / `.a` / `.bc`.
  - `skargo:skc-link-arg=<ARG>` — pass linker flag (`-L...`, `-l...`).
  - `skargo:skc-preamble=<PATH>` — pass LLVM preamble to `skc`.
  - `skargo:skc-extra-source=<PATH>` — add target-specific `.sk` source.
  - `skargo:skc-env=<KEY>=<VALUE>` — expose compile-time value readable via `#env ("KEY")`.
  - `skargo:rerun-if-changed=<PATH>` — override default build-script invalidation tracking.
- **Helper crates**:
  - `skiplang/cc` (`Cc.Build()`): compiles C/C++ sources in parallel with `clang`/`clang++` (concurrency controlled via `.jobs(n)`, `CC_JOBS`, or `SKARGO_JOBS`, default `8`, max `16`), archives them, and emits `skargo:skc-link-lib=...`.
  - `skiplang/pkg-config` (`PkgConfig.Config().probe(...)`): queries `pkg-config` and emits `-L`/`-l`/link-lib directives.
- **Prelude runtime note**: adding/removing C files under `skiplang/prelude/runtime/` requires updating **both** `skiplang/prelude/Skargo.toml` and `skiplang/prelude/runtime/Makefile` (plus `preamble/` for new `@cpp_extern` intrinsics).

---

## 7. Wasm Target (`wasm32-unknown-unknown`) & JS Interop

- **Build / compile-check**:
  - `skargo build --target wasm32-unknown-unknown`
  - `skargo test --target wasm32-unknown-unknown` (builds `.wasm` test binary; does not execute it)
- **Pipeline (`compile.sk` / `reactive/Link.sk`)**: `llvm-link` (legacy) or per-unit `clang++ -c -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false` (reactive) -> `wasm-ld --initial-memory=1073741824 --no-entry -allow-undefined --stack-first --export-if-defined=__cpp_exception --export-if-defined=SKIP_clearExn -mllvm -wasm-enable-eh -mllvm -wasm-use-legacy-eh=false -mllvm -exception-model=wasm -mllvm -mattr=+exception-handling` (standardized Wasm EH `try_table`; `--stack-first` places the shadow stack at the start of linear memory so an overflow traps rather than corrupting the data segment — wasm-ld flag since LLVM 19, default since LLVM 22). Standalone C builds that compile `runtime32_specific.c` must pass `-fwasm-exceptions -mllvm -wasm-use-legacy-eh=false`.
- **Exports**: every `@wasm_export` / `@export` function and `--export-function-as` target (e.g. `skip_main` for `--emit=link`), plus the C runtime, compiler-synthesized, and linker symbols required by the JS/Wasm host (`__heap_base`, `SKIP_initializeSkip`, `SKIP_Obstack_alloc`, `SKIP_new_Obstack`, `SKIP_destroy_Obstack`, `sk_string_create`, `sk_string_alloc`, `sk_string_set_hash`, `SKIP_String_byteSize`, `SKIP_skstore_init`, `SKIP_skstore_end_of_init`, `SKIP_reanchor_heap_end`, `SKIP_get_persistent_size`, `SKIP_get_version`, `sk_pop_dirty_page`), `--export-if-defined` EH symbols (`__cpp_exception`, `SKIP_clearExn`), and `--export-if-defined` GC bridge hooks (`SKIP_gc_get_frame`, `SKIP_gc_restore_frame`, `SKIP_gc_pin`, `SKIP_gc_clear_pins`) in the reactive linker.
- **TS/JS runtime (`skiplang/prelude/ts/`)**:
  - Bootstrap via `loadWasm` / `run` (`sk_node.ts`, `sk_browser.ts`) + `Utils.init()`.
  - Wrap JS->Wasm calls in `Utils.runWithGc(fn)` (`SKIP_new_Obstack` + save `SKIP_gc_get_frame` -> run -> clone proxy handles -> clear `SKIP_gc_clear_pins` on outermost exit -> `SKIP_destroy_Obstack`, restoring `SKIP_gc_restore_frame` on throw, unwrapping `WebAssembly.Exception` before obstack teardown, and clearing `SKIP_clearExn`/pins + destroying `obsPos` in `finally`).
  - Marshal strings/typed arrays via `importString`/`exportString` (using `sk_string_alloc` + `sk_string_set_hash` when exported and pinning exported handles via `SKIP_gc_pin` across multi-argument calls) and `importBytes`/`exportBytes` (`sk_types.ts`).
  - **Exception interop**: `SKIP_throw` throws directly in Wasm via `__builtin_wasm_throw(0, exc)` using the exported `__cpp_exception` tag, and `@SKIP_etry` catches natively via `try_table`/`catchpad`. At JS->Wasm boundaries (`Utils.{main,runWithGc,runCheckError,init}`), `Utils.unwrapWasmException` decodes escaping `WebAssembly.Exception`s into `SkError` (preferring `SKIP_formatExceptionChain` for `Caused by:` chains, preserving `WebAssembly.Exception.stack`, or returning the original JS error for `ExternalException`), invokes `env.onException()`, and clears `exn`/`sk_gc_exn_root` via `SKIP_clearExn`. At Wasm->JS callback boundaries (`skipruntime_module.ts`, `skdb_skdb.ts`), `Utils.throwExternalException` converts JS errors into Wasm throws via `SKIP_throwExternalException` so Skip `try`/`catch` blocks can catch them, and `ExternalException.backtrace()` surfaces JS `Error.stack` via `SKIP_external_exception_stack`.

---

## 8. In-process Declarative FFI Binding Generation (`[[bind]]`)

Declarative `build.toml` (`skc --module`) and `plan.toml` (`skc --plan`) plans
support `[[bind]]` sections that run `skbind` / `skbind-js` **in-process** as an
`SKStore` reactive graph inside `skc` (no intermediate `abi.json` file and no
subprocess):

```toml
[[bind]]
name = "c"
lang = "c"            # "c" (standalone DLL bindings.generated.h) or "js" (TS/Wasm/N-API)
out = "dist/include"
target = "all"        # optional in build.toml (all / native / wasm32 / linux / macos)
```

`skc` extracts a typed `Skbind.AbiDocument` directly from `OuterIst`
(`AbiEmit.extract`), writes per-symbol entries into `Skbind.AbiDirs` (persisted
in `state.db` under `/declbuild/bind/<lang>/<name>/` and in a dedicated
`declbuild/bind/...` stage in `ContextGraph`), runs `SkbindC.graph` (`lang = "c"`,
emitting `bindings.generated.h` for standalone `--emit=cdylib` DLLs) or
`SkbindJs.graph` (`lang = "js"`), and updates only changed files in `out` via
`Skbind.writeGeneratedFiles`.


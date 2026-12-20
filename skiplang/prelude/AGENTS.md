# skiplang/prelude — agent instructions

Standard library (`std`), SKStore reactive engine, C/C++ native + Wasm runtime, and TS runtime bindings. Root [AGENTS.md](../../AGENTS.md) and [docs/skip-code-notes.md](../../docs/skip-code-notes.md) apply; see [skiplang/docs/stdlib.md](../docs/stdlib.md), [skiplang/docs/SKStore.md](../docs/SKStore.md), and [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md).

## Layout

| Path | Contents |
| --- | --- |
| `src/core/` | Primitives (`Array`, `String`, `Int`, `Float`, ...), language types (`Option`, `Result`, `Iterator`), traits (`Equality`, `Orderable`, `Hashable`, `Show`) |
| `src/stdlib/` | Collections (`Map`, `Set`, `Vector`, `SortedMap`, `SortedSet`), `filesystem/`, `parsing/`, `serialization/`, `testing/` |
| `src/skstore/` | Reactive directory store (`Context.sk`, `EagerDir.sk`, `LazyDir.sk`, `FixedDir.sk`, `Handle.sk`, `ParallelMap.sk`) |
| `runtime/` | C/C++ runtime (`memory.c`, `palloc.c`, `obstack.c`, `copy.c`, `intern.c`, `hash.c`, `string.c`, `ryu/`, `runtime64_specific.cpp`, `runtime32_specific.c`) |
| `runtime/tests/` | Standalone native + Wasm C regression tests — see [runtime/tests/README.md](runtime/tests/README.md) |
| `preamble/` | LLVM IR preambles (`preamble64.ll`, `preamble32.ll`) |
| `ts/{binding,wasm,worker}/` | `@skiplang/std`, `@skip-wasm/std`, `@skip-wasm/worker` |
| `Skargo.toml`, `profiles.toml`, `Makefile` | Builds `libskip_runtime{64,32}`, `libbacktrace.a`, `libstd.sklib` |

## Build & test

- **Skip test suite**: `SKTEST_JOBS=8 ../../bin/run-sktest.sh` (or `skargo test <filter>` for one suite).
- **Standalone runtime C/Wasm tests**: `bash runtime/tests/run.sh` (runs native + Wasm checks on Linux; native portable + macOS persistent-heap/growth checks on macOS).
- **Wasm compile check**: `skargo test --target wasm32-unknown-unknown` builds (does not execute) the Wasm test target.
- **TS bindings**: from repo root, `make check-ts`.
- **Benchmarks** (from repo root): `./benchmarks/run.py run --suite <runtime-gc|runtime-obstack|runtime-graph|prelude|skstore>` or `./benchmarks/run.py ab --base origin/main --for-diff --markdown` (see [benchmarks/README.md](../../benchmarks/README.md)).

## Gotchas

- **Every package depends on `std`**: changes to `src/` or `runtime/` (outside `tests/` and `runtime/tests/`) trigger nearly the full CI matrix, and runtime/Makefile/libbacktrace edits enable `candidate_toolchain: true` (waiting on `compiler`).
- **CI Docker image input**: all of `skiplang/prelude/` (`src/`, `Skargo.toml`, `profiles.toml`, `Makefile`, `runtime/`, `libbacktrace/`) is baked into `mistralaishared.azurecr.io/skip/ci:latest` via `make STAGE=0`. Merging a change triggers `skip-docker-publish` on `main`; also check downstream [skjs](../../HACKING.md#downstream-skjs).
- **Dual build files for runtime C files**: when adding/removing runtime `.c` files, update **both** `Skargo.toml` and `runtime/Makefile` (and `preamble/` if adding new `@cpp_extern` intrinsics).
- **Wasm ABI**: match `@cpp_extern` return/argument types to the C ABI (e.g. `Int32` for `uint32_t`, never `Bool`); see [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md).
- **Incremental performance invariants (`FixpointDir.sk` / `src/skstore/` / `runtime/`)**:
  - Keep incremental update work strictly `O(|dirty|)` (never introduce `O(|V|+|E|)` scans, Cartesian `|L|*|R|` scans, or synchronous `O(|total_graph|)` compaction/`MS_SYNC` on the incremental hot path).
  - No-op updates and value-equal rewrites must do zero downstream recomputation; long multi-edit/delete/revert trajectories must keep tombstones, lazy caches, and `state.db` bounded and match a fresh cold build.
  - Persistent heap (`SKIP_intern_shared`) + `--gc` + `parallel_map` must never persist non-interned GC/obstack pointers across `--init` → `--data` process restarts.
  - Run `skargo test Fixpoint` (including `testFixpointIntensiveIncrementalMatchesCold`, `testBoolFixpointIntensiveIncrementalMatchesCold`, and `testFixpointMultiNodeDirtyWavePerformance`) and `skargo test IncrementalInvariants` on `SKStore` changes, and benchmark any perf/memory change A/B on real large graphs (`skc`, `skargo`, `skdb`, `skipruntime`) — not only synthetic microbenchmarks.
- **Persistent heap compaction & fragmentation invariants (`runtime/palloc.c` / `src/skstore/Context.sk`)**: isolate interned strings in `binfo->str_partial` (never mixing pinned strings into `binfo->pool.partial` ephemeral `noscan` segments); keep `partial` lists bucketed by fill ratio (`O(1)`, preferring fuller segments so sparse segments drain to `FALLOC_FL_PUNCH_HOLE`); keep `compact_unreclaimable_segs` persisted inside `sk_pool_t` (`ginfo->pool` / `binfo->pool`, decremented when partial segments empty), never in process-local `static` variables; thread the caller's `sync` flag through `SKIP_palloc_compact_if_needed_sync` rather than hardcoding `MS_SYNC`; keep `ExternalPointer`, `Mutex`, and `Condition` (auto-registered on freeze + via `pallocRegisterPinnedTypes`) pinned in place and excluded from cloning/`noscan` dedup; bump `SK_MAPPING_MAGIC`/`SK_BLOBS_MAGIC` whenever persistent mapping header structs change. Verify with `bash runtime/tests/run.sh` (including `persistent_compact_and_blake3.c` `str_partial` isolation, sparse-segment draining, cross-reopen baseline, and throughput checks).
- **Docs maintenance**: when changing public `std` APIs (`src/{core,stdlib}/`), `SKStore` APIs/invariants (`src/skstore/`), or C/Wasm runtime FFI contracts (`runtime/`, `preamble/`, `ts/`), update [skiplang/docs/stdlib.md](../docs/stdlib.md), [skiplang/docs/SKStore.md](../docs/SKStore.md), or [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md) in the same PR.
- **Semver**: bump `version` in `Skargo.toml` in the same PR.

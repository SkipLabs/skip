# skiplang/compiler — agent instructions

`skc` compiler and `skfmt` formatter: sources in `src/`, language tests in `tests/` and `invalid_tests/`, Python backend/profiling tools in `tools/`, bootstrap IR in the `bootstrap/` submodule. Root [AGENTS.md](../../AGENTS.md) and [docs/skip-code-notes.md](../../docs/skip-code-notes.md) apply; see [skiplang/docs/language.md](../docs/language.md), [skiplang/docs/modifiers-and-annotations.md](../docs/modifiers-and-annotations.md), [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md), and [skiplang/docs/compiler-incremental-backend-review.md](../docs/compiler-incremental-backend-review.md).

## Source pipeline map (`src/`)

| Stage | Key files |
| --- | --- |
| Entry, driver & format | `driver/main.sk`, `driver/Config.sk`, `driver/compile.sk`, `driver/sklib.sk`, `driver/Preamble.sk`, `format/skfmt.sk`, `format/printer.sk` |
| Declarative build | `declbuild/Driver.sk`, `declbuild/Graph.sk`, `declbuild/Plan.sk`, `declbuild/Runner.sk` |
| Lex & parse | `frontend/SkipLexer.sk`, `frontend/SkipParser.sk`, `frontend/SkipParseTree.sk`, `frontend/skipParse.sk`, `frontend/convertTree.sk` |
| Naming & inheritance | `frontend/skipNaming.sk`, `frontend/skipInherit.sk`, `frontend/skipExpand.sk`, `frontend/skipCheckVariance.sk` |
| Typechecking & patterns | `frontend/skipTypes.sk`, `frontend/skipTyping.sk`, `frontend/skipTypingUtils.sk`, `frontend/skipExhaustivePatterns.sk` |
| OuterIst lowering | `frontend/skipMakeOuterIst.sk`, `frontend/skipLowerMatches.sk`, `frontend/skipLowerOuterIst.sk`, `frontend/skipOptimizeLocals.sk`, `frontend/skipValidateOuterIst.sk` |
| Reactive specialization & IR | `backend/Frontend.sk`, `backend/Pipeline.sk`, `backend/Specialize.sk`, `backend/Convert.sk`, `backend/IR.sk`, `backend/Layout.sk`, `backend/Hierarchy.sk` |
| Reactive optimization & lowering | `backend/Inline.sk`, `backend/CSE.sk`, `backend/Effects.sk`, `backend/Escape.sk`, `backend/Alloc.sk`, `backend/GC.sk`, `backend/Coroutines.sk`, `backend/Verify.sk` |
| Reactive LLVM emission & link | `backend/Emit.sk`, `backend/Link.sk`, `backend/Text.sk`, `backend/DWARF.md` |

## Build

- `make STAGE=1` — builds `stage0` (from `bootstrap/*.ll.gz`) then `stage1/{bin,lib}` in parallel (`JOBS=min(nproc,8)`, `JOBS=1` for serial; `--jobs $(SKARGO_JOBS)` inside skargo). Concurrent skargo invocations use disjoint target dirs (`state.db` race, #1581): `skc` builds in `stageN/target` (followed by `stageN/lib/libstd.sklib` reusing `stageN/target` as `Fresh`, #1985), while `skfmt` and `skargo` build concurrently in `stageN/target-skfmt` and `stageN/target-skargo`.
- `make` refuses to build if the `bootstrap` submodule is out of sync — run `git submodule update --init skiplang/compiler/bootstrap` first.
- Never edit `bootstrap/*.ll.gz` by hand; bump via `bin/bump_bootstrap.sh` only.

## Test

- **Language suite** (needs `make STAGE=1` first; use `SKTEST_PROFILE=release` — dev merged binary exceeds CI memory budget):
  `SKTEST_PROFILE=release SKTEST_JOBS=8 PATH=$PWD/stage1/bin:$PATH ../../bin/run-sktest.sh`
  Filter a single test/suite: `PATH=$PWD/stage1/bin:$PATH skargo test --profile release <filter>`
- **Test layout**:
  - `tests/<Suite>/<Name>.sk` + `<Name>.exp` — valid tests (`@exptest`, stdout compared to `.exp`).
  - `invalid_tests/<suite>/<name>.sk` + `.exp_err` (and `.exp`) — compile-error tests, batch-compiled via `skc --batch`.
  - Both directories are excluded from `skfmt` (`fmt-sk`) and from `docs/skip-code-notes.md` style rules.
- **Backend regressions** (needs `make STAGE=1` first; see [tools/README.md](tools/README.md) for profiling/sharding):
  `python3 tools/run_backend_tests.py --compiler stage1/bin/skc --sysroot stage1/target/host/release/deps --legacy-compiler stage0/bin/skc --scratch /tmp/skc-backend-checks`
  Do not run `python3 -m unittest` directly without the wrapper env vars — it skips compiler regressions.
- **Runtime C/Wasm tests**: `bash ../prelude/runtime/tests/run.sh`
- **Benchmarks** (from repo root): `./benchmarks/run.py run --suite compiler` or `./benchmarks/run.py ab --base origin/main --for-diff --markdown` (add `--include-heavy` for `compiler/skc-self-compile`; see [benchmarks/README.md](../../benchmarks/README.md)).

## Gotchas

- **Gitignored outputs**: `build/`, `stage0/`, `stage1/`, `runs/`, `tools/runs/`, `tools/__pycache__/` — never commit them.
- **`state.db` identity**: per-unit persistent caches check the executable's GNU build-id (macOS: `LC_UUID`) and exit 43 on mismatch; `skargo` discards stale `state.db` and rebuilds with `--init`.
- **Release vs incremental builds**: both `dev` and `release` profiles in `skargo` use `skc`'s reactive incremental backend with per-unit `state.db`. `--one-shot` (disposable one-shot `SKStore.Context` on the reactive backend, rejects `--init`/`--data`/`--batch`) is available explicitly. The `make` stage builds pass `skargo build --one-shot` (when that stage's skargo and skc support it; `SKARGO_ONE_SHOT=0` disables it) so the compiler self-build avoids writing persistent `state.db` files.
- **Merged dev-build `SKARGO_BIN`**: when invoking `skc` from a `skargo test` subprocess, prefix with `env SKARGO_BIN=skc` so dev hardlinks don't dispatch back to the test harness (#1451).
- **Reactive backend performance invariants (`src/backend/`)**: preserve `O(|dirty|)` incremental work (counted per intermediate phase, not only `.o` output reuse), zero `O(|total_graph|)` work (such as synchronous full `state.db` compaction; `MSPersistent{compactThreshold}` stays `0.0` by default on `--data`, `--init`, and `--batch`, opt-in only via `SKC_COMPACT_THRESHOLD` with `sync = false`), no-op / non-line-shifting comment edits (or without `-g`) doing zero recompilation/relink, structural keys (no global counters), bounded `parallelMap` worker fan-out (default `kCompileWorkers = 8`, overridable via `SKC_COMPILE_WORKERS` clamped to `1..64`, never `0` for `clang++` subprocesses), compact field packing, GC × `--init`/`--data` persistence safety, and benchmark any perf/memory change A/B on large graphs (`skc`, `skargo`, `skdb`) — see [src/backend/README.md](src/backend/README.md#performance-invariants-do-not-regress).
- **Docs maintenance**: when changing grammar, type/visibility/pattern/macro semantics, modifiers/annotations, or `skc`/`skfmt` CLI flags, update [skiplang/docs/language.md](../docs/language.md), [skiplang/docs/modifiers-and-annotations.md](../docs/modifiers-and-annotations.md), and/or [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md) in the same PR.
- **Grammar maintenance**: when changing Skiplang syntax, keywords, literals, operators, annotations, or parser rules, update [skiplang/tree-sitter-skip/](../tree-sitter-skip/) (`grammar.js`, `queries/`, tests) in the same PR and open a matching PR on [SkipLabs/vscode-skip](https://github.com/SkipLabs/vscode-skip) (`syntaxes/skip.tmLanguage.json`).
- **Downstream & CI**: changes here also trigger `skargo` tests in CI; test [skjs](../../HACKING.md#downstream-skjs) before merging toolchain-breaking changes, and bump `Skargo.toml` `version` in the same PR.

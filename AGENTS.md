# Skip — agent instructions

Monorepo for the **Skip** reactive framework (`skipruntime-ts/`), the **Skiplang** toolchain (`skiplang/`), and **SKDB** (`sql/`). Human overview: [README.md](README.md); setup: [INSTALL.md](INSTALL.md). Nested `AGENTS.md` files take precedence for their subtree (closest file wins):

- [skiplang/compiler/AGENTS.md](skiplang/compiler/AGENTS.md) — `skc` / `skfmt` compiler, bootstrap, backend regressions
- [skiplang/prelude/AGENTS.md](skiplang/prelude/AGENTS.md) — `std`, SKStore, native/Wasm C runtime
- [skiplang/skargo/AGENTS.md](skiplang/skargo/AGENTS.md) — `skargo` package manager & build driver
- [skipruntime-ts/AGENTS.md](skipruntime-ts/AGENTS.md) — Skip reactive runtime (TS, Wasm, native addon, adapters, FFI)
- [sql/AGENTS.md](sql/AGENTS.md) — SKDB (Skip SQL engine, Wasm/TS client, Java server)

## Repo map

| Path | Contents |
| --- | --- |
| `skiplang/compiler/` | `skc` compiler, `skfmt`, language suite (`tests/`, `invalid_tests/`), `bootstrap` submodule |
| `skiplang/prelude/` | `std` library (`src/core/`, `src/stdlib/`, `src/skstore/`), C/Wasm runtime (`runtime/`), TS bindings (`ts/`) |
| `skiplang/skargo/` | `skargo` build/test driver (`src/`, `tests/`) |
| `skiplang/{arparser,cc,cli,pkg-config,semver,skapi,skauth,skbigint,skcompress,skcsv,skdate,skglob,skjson,skregex,sktest,skurl,sqlparser,toml,tui}/` | Supporting Skiplang packages |
| `skiplang/tree-sitter-skip/` | Tree-sitter grammar, highlight/tag queries, and corpus tests for Skiplang |
| `skiplang/docs/` | Agent-oriented Skiplang references: [language.md](skiplang/docs/language.md), [stdlib.md](skiplang/docs/stdlib.md), [tooling-and-ffi.md](skiplang/docs/tooling-and-ffi.md), [SKStore.md](skiplang/docs/SKStore.md), [modifiers-and-annotations.md](skiplang/docs/modifiers-and-annotations.md), [patterns.md](skiplang/docs/patterns.md), plus compiler internals |
| `skipruntime-ts/` | `@skipruntime/*`, `@skip-adapter/*`, `@skiplabs/skip` workspaces + `skiplang/{core,ffi}/` |
| `sql/` | SKDB native/Wasm engine (`src/`), TS client (`ts/`), Java server (`server/`), SQL tests |
| `examples/` | End-to-end Docker apps (`hackernews`, `chatroom`, `blogger`, `cache_invalidation`) |
| `benchmarks/` | Reproducible fine-grained performance/memory/size benchmarks (not run on CI) — see [benchmarks/README.md](benchmarks/README.md) |
| `bin/` | CI, release, formatting, bootstrap-bump, and merge-bot scripts — see [bin/README.md](bin/README.md) |
| `.buildkite/` | Buildkite CI entrypoints (`pipeline.yml`, `docker-publish.yml`, `bump-bootstrap.yml`) and dynamic pipeline generators |

## Commands (from repo root unless noted)

| Task | Command |
| --- | --- |
| Format / verify format | `make fmt` / `make check-fmt` (`skfmt`, `clang-format`, `prettier`, `black`) |
| Lint shell + merge-bot tests | `make check-sh` |
| Lint & static-analyze C/C++ | `make check-c` |
| Typecheck & lint all TS | `make check-ts` (no native build needed) |
| Build stage1 compiler | `cd skiplang/compiler && make STAGE=1` (`JOBS=1` for serial) |
| Test a Skiplang package | `cd <pkg> && SKTEST_JOBS=8 ../../bin/run-sktest.sh` (filter one suite: `skargo test <filter>`) |
| Test compiler language suite | `cd skiplang/compiler && SKTEST_PROFILE=release SKTEST_JOBS=8 PATH=$PWD/stage1/bin:$PATH ../../bin/run-sktest.sh` |
| Test compiler backend regressions | `cd skiplang/compiler && python3 tools/run_backend_tests.py --compiler stage1/bin/skc --sysroot stage1/target/host/release/deps --legacy-compiler stage0/bin/skc --scratch /tmp/skc-backend-checks` |
| Test runtime C/Wasm suite | `bash skiplang/prelude/runtime/tests/run.sh` |
| Test Skip runtime (Node / Bun) | `make test-skipruntime-ts` / `make test-skipruntime-ts-bun` |
| Test SKDB (native / Wasm+TS) | `make test-native` / `make test-wasm` |
| Top-level dev test bundle | `make test` (prelude, skjson, skipruntime-ts, skdb native + wasm) |
| Discover / A-B benchmarks for diff | `./benchmarks/run.py for-diff` / `./benchmarks/run.py ab --base origin/main --for-diff --markdown` |

## Do / don't

- **Before writing `.sk` code**: consult the relevant reference(s) under `skiplang/docs/` ([language.md](skiplang/docs/language.md), [stdlib.md](skiplang/docs/stdlib.md), [tooling-and-ffi.md](skiplang/docs/tooling-and-ffi.md), [SKStore.md](skiplang/docs/SKStore.md), [modifiers-and-annotations.md](skiplang/docs/modifiers-and-annotations.md)) and [docs/skip-code-notes.md](docs/skip-code-notes.md) (house style & recent lessons). Append new style/workflow lessons — especially user corrections — to `docs/skip-code-notes.md` in their own commit/PR; report bugs as GitHub issues, not notes.
- **Keep `skiplang/docs/` in sync**: whenever a PR changes user-visible language rules, modifiers/annotations, `std` APIs, `SKStore` semantics/performance invariants, `skargo`/`skc`/`sktest`/`skfmt` flags, or C/Wasm FFI contracts, update the corresponding doc(s) under `skiplang/docs/` in the same PR and compile-check any added/edited `.sk` snippets:
  - `skiplang/compiler/src/` -> `language.md`, `modifiers-and-annotations.md`, `tooling-and-ffi.md`
  - `skiplang/prelude/src/{core,stdlib}/`, first-party `skiplang/*` packages -> `stdlib.md`
  - `skiplang/prelude/src/skstore/` -> `SKStore.md`
  - `skiplang/skargo/`, `skiplang/sktest/`, `skiplang/prelude/{runtime,preamble,ts}/` -> `tooling-and-ffi.md`
- **Keep syntax grammars in sync**: whenever a PR changes Skiplang syntax, keywords, literals, operators, annotations, or parser rules (`skiplang/compiler/src/frontend/{SkipLexer,SkipParser,TokenKind,keywords}.sk`), update `skiplang/tree-sitter-skip/` (`grammar.js`, `queries/`, and tests; verify with `npx tree-sitter generate && npx tree-sitter test` and parsing all valid repo `.sk` files) in the same PR and open a matching PR on [SkipLabs/vscode-skip](https://github.com/SkipLabs/vscode-skip) (`syntaxes/skip.tmLanguage.json`).
- **Keep `benchmarks/` in sync for perf, memory, or size work**: whenever a PR targets or claims a performance, memory/RSS, GC pause, binary/Wasm size, IR/vtable, or throughput improvement — or modifies a hot path — run the matching benchmarks (`./benchmarks/run.py for-diff` / `ab --base origin/main --for-diff --markdown`) and report the reproducible command and before/after numbers in the PR body. If no existing benchmark isolates the new measure you care about, add a fine-grained benchmark under `benchmarks/` in the same PR (following [benchmarks/README.md](benchmarks/README.md#adding-a-new-benchmark): register accurate `source_paths` globs + PR number in `benchmarks/lib/suite_*.py`, update `benchmarks/README.md`, and never commit a `Skargo.toml` under `benchmarks/`).
- **Tests**: add or update tests with every code change. Run only the narrowest relevant suite locally; don't run full CI unless needed. Adding or editing benchmark workloads under `benchmarks/` (`suite_*.py`, `*.c`, `*.sk`, `*.mjs`) does not require unit tests (verify locally with `--quick` or via the `run-benchmarks` PR label; `make check-sh` smoke-checks catalog registration); changes to benchmark harness plumbing (`benchmarks/lib/{bench_harness,catalog}.py`, `benchmarks/run.py`, `bin/ci_benchmarks.py`) should update `benchmarks/test_harness.py` or `bin/ci_benchmarks.py selftest`.
- **No cross-call hidden state behind `@export` / `@wasm_export` / `@cpp_export` / `@cpp_extern`**: never introduce process-global mutable registries, `open`/`close` integer handle tables, or hidden cross-call state behind exported FFI entrypoints, and never paper over side effects in tracked code with `@debug`/`untracked`/`@allow_tracked_call` workarounds. Keep exported boundaries stateless and explicit — root persistent state in `SKStore` (`ContextGraph`, named slots, `EHandle`) and expose typed stateless entrypoints directly.
- **No non-trivial embedded code in strings or configs**: avoid embedding multi-line scripts or non-trivial code inside YAML workflows, Makefiles, shell heredocs, or source strings — place it in a dedicated source file (e.g. under `bin/` or the relevant module) so formatters (`make check-fmt`), linters (`make check-sh`), typecheckers, and tests cover it.
- **Incremental hot-path & performance PR gate**: never add `O(|total_graph|)` work (synchronous full-heap compaction, whole-directory scans, unconditional `MS_SYNC`, full table rebuilds) onto the incremental hot path (`SKStore` commit / `skc --data` edit / `SKDB` update / `skipruntime` update). Any performance or memory optimization touching `SKStore`, `skiplang/prelude/runtime/` (`palloc`, `gc_heap`, `intern`, `copy`, `obstack`), or `skiplang/compiler/src/backend/` must include a reproducible A/B benchmark on real large graphs (`skc`, `skargo`, `skdb`, and/or `skipruntime`) measuring cold build **and** incremental edit latency (p50/p99), peak RSS, and multi-edit `state.db` growth — tiny synthetic microbenchmarks alone are not sufficient.
- **Never commit build artifacts or caches**: `skiplang/compiler/{build,stage*,runs,tools/runs}/`, `**/state.db`, `target/`, `build/`, `.env` — all gitignored.
- **Never edit `skiplang/compiler/bootstrap/*.ll.gz` directly**: bump the submodule via `bin/bump_bootstrap.sh` only.
- **Never invoke `npm` directly for `skipruntime-ts` dev builds**: use `make` targets (sets `SKIPRUNTIME_VERSION`, `LDFLAGS`, `LD_LIBRARY_PATH`).
- **Never push to `main`**: always open a PR.

## Commits

- **Split work into small, reviewable, single-purpose commits** — if a commit is splittable, split it; never dump a multi-part change into one catch-all commit. One logical change per commit; red flags include `"and"`, `"also"`, or `";"` in the subject, or a bullet list in the commit description.
- **Separate mechanical from behavioral changes**: put renames, formatting/refactors, and dead-code removals in their own commits, usually *before* behavioral changes.
- **Pin behavior with tests first**: for a bug fix or behavior change, ideally add tests in an earlier commit to pin current behavior, then apply the fix and update test expectations in a later commit so the impact is directly visible in the diff.
- **Separate distinct fixes, guardrails, and sub-features**: each independent fix, validation, or sub-feature gets its own commit.
- **Keep unrelated docs or version bumps separate** when they are not strictly part of a single tiny fix, and keep every commit self-contained (compiles and passes formatting).
- **Prefer multiple logical commits in one PR** over stacked PRs, unless a stack is genuinely warranted (e.g., independent merge order or cross-cutting size).
- **Skip commit signing when unavailable**: if the SSH/GPG signing agent is unavailable or refuses to sign (e.g. locked screen, Touch ID timeout, or headless environment), fall back to `git commit --no-gpg-sign` instead of blocking on signing.

## PRs

- **PR body**: include summary + motivation. For sensitive paths (`skiplang/compiler/`, `skiplang/prelude/runtime/`, `skiplang/skargo/`, `.buildkite/`), describe the validation you ran and note any CI critical-path impact.
- **Metrics in PR description**: whenever a PR changes behavior that has a meaningful quantitative dimension (performance, memory/RSS, IR/binary size, throughput, duplication counts, error rates, etc.), include a **Metrics** section in the PR description with before/after numbers and the reproducible command used to measure them. This doubles as a direction check — if you cannot name a metric that should improve, reconsider whether the PR is going in the right direction. When existing CI measurements do not cover the metric, add a small measurement test or benchmark to the same PR (e.g. counting function definitions in emitted IR via `--emit llvm-ir`, or a fine-grained entry under `benchmarks/`). Do not rely solely on full-build RSS numbers when a direct measurement is possible.
- **Measured CI time & resource impact table**: any PR that changes CI pipelines, sharding, resource classes, caches, job selection, or test execution (`.buildkite/`, `bin/ci_*.sh`, `bin/bump_bootstrap.sh`, or PRs that add/change CI jobs or heavy tests) must measure **both wall-clock / critical-path time and compute resource usage** (pod count, resource class, vCPU-min, GiB-min, and artifact/cache transfers) against recent real Buildkite runs on `main` (plus the PR's own Buildkite run) and include a **before/after Markdown table** in the PR description. Verify that any wall-clock gain justifies added compute/pod overhead (check whether compile/setup time dominates or existing pod CPUs are underutilized before fanning out to extra shards).
- **No push-and-merge onto another author's PR**: do not push semantic or API changes (including automated review rewrites) onto another author's PR and merge before they review; put review changes in a separate follow-up PR or wait for the author's explicit sign-off.
- **No stale verification claims**: any edit to verified code or type declarations invalidates prior verification; never add, retain, or update "verified" or "refused" claims in docs or PR descriptions without re-running the verifier on the final commit (for `skipruntime-ts/typesafety/README.md`, `scripts/check.ts` and `scripts/check-tscert.ts` drift-check every row in CI).
- **Semver bump required**: any PR changing a Skip package (`Skargo.toml` under `skiplang/`, `sql/`, or `skipruntime-ts/skiplang/`) must bump its `version` in that `Skargo.toml` in the same PR — minor for API/feature changes, patch for fixes.

## CI & deeper docs

- Buildkite gates PRs via the build-level `buildkite/skip` status. Doc-only (`*.md`/`*.mdx`) and `.gitignore`-only diffs run no build/test jobs.
- CI time budget (keep full pipeline < 15–20 min), CI Docker image publishing, downstream `skjs` impact, and merge-bot details: [HACKING.md](HACKING.md).

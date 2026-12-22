# skiplang/skargo — agent instructions

`skargo` build tool and package manager for Skiplang. Root [AGENTS.md](../../AGENTS.md), [docs/skip-code-notes.md](../../docs/skip-code-notes.md), and [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md) apply.

## Layout

| Path | Contents |
| --- | --- |
| `src/main.sk`, `src/commands/` | CLI entry and subcommands (`check`, `build`, `test`, `run`, `clean`, `fmt`, `init`, ...) |
| `src/manifest.sk`, `src/workspace.sk`, `src/solver.sk` | `Skargo.toml` parsing, target discovery, dependency resolution |
| `src/build_context.sk`, `src/build_runner.sk`, `src/skc.sk` | Unit graph, parallel compilation (`--jobs`), `skc` invocation, fingerprinting & `state.db` handling |
| `tests/` | Integration suites spawning `skargo` + `skc` against temp fixtures |

## Build & test

- **Run tests** (CI runs against `stage1/bin/skc` from `skiplang/compiler`):
  `SKTEST_JOBS=4 ../../bin/run-sktest.sh`
  With a locally built stage1 compiler:
  `PATH="$PWD/../compiler/stage1/bin:$PATH" SKTEST_SKCOPT=--release SKTEST_JOBS=4 ../../bin/run-sktest.sh`
  Filter one suite: `skargo test <filter>` (e.g. `skargo test incremental_build`).
- **Benchmarks** (from repo root): `./benchmarks/run.py run compiler/skargo-shared-target-dir` (`--suite compiler` for broader `skargo` compile/check runs) or `./benchmarks/run.py ab --base origin/main --for-diff --markdown` (see [benchmarks/README.md](../../benchmarks/README.md)).

## Gotchas

- **CI coupling**: changes in `skiplang/skargo/` always trigger the `compiler` job in Buildkite so `skargo` tests run against the checkout's `stage1` compiler (`candidate_compiler: True`), and compiler changes re-run `skargo` tests.
- **Sibling binaries in dev tests**: in `dev` profile, `skargo test` builds the package's `[[bin]]` targets alongside `test` into `target/host/dev/` (using `skc --plan` multi-`[[output]]` when a package has multiple binaries) so integration tests can spawn sibling binaries directly without a merged dispatcher.
- **Per-unit `state.db` & parallelism**: concurrent `skargo` invocations must not share a `--target-dir` (they race on per-unit `state.db`, #1581). Inside one invocation, `--jobs` parallelizes independent units while keeping heavy units (>=100 sources) exclusive.
- **Release vs dev**: both `dev` (`-O0 --no-inline --no-ipa`) and `release` (`--release -O2`) use `skc`'s reactive incremental backend with per-unit `state.db`. `skargo build --one-shot`, `skargo test --one-shot`, and `skargo run --one-shot` opt out of `state.db`: compiled units get `skc --one-shot` (disposable one-shot `SKStore.Context`), isolated under a separate artifact hash.
- **Docs maintenance**: when changing `skargo` subcommands, flags, `Skargo.toml` schema, `build.sk` directives, profiles, or `state.db`/`SKARGO_BIN` behavior, update [skiplang/docs/tooling-and-ffi.md](../docs/tooling-and-ffi.md) in the same PR.
- **Semver**: bump `version` in `Skargo.toml` in the same PR.

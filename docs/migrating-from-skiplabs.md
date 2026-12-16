# Migrating from `SkipLabs/skip` to `mistralai/skip`

This guide covers switching existing checkouts, downstream repositories (such as [Mistigri](https://github.com/mistralai/mistigri)), and long-lived Skip feature branches (such as `mistigri/runtime`) from public `SkipLabs/skip` to Mistral's internal `mistralai/skip` repository.

## Contents

- [1. What changed vs. `SkipLabs/skip`](#1-what-changed-vs-skiplabsskip)
- [2. Switching an existing local checkout](#2-switching-an-existing-local-checkout)
- [3. Migrating a Skip branch forked from `SkipLabs/skip` (e.g. `mistigri/runtime`)](#3-migrating-a-skip-branch-forked-from-skiplabsskip-eg-mistigriruntime)
- [4. Updating `mistralai/mistigri` to use `mistralai/skip`](#4-updating-mistralaimistigri-to-use-mistralaiskip)
- [5. Optional: internal CI Docker image, Blokhus, and Buildkite CI](#5-optional-internal-ci-docker-image-blokhus-and-buildkite-ci)

---

## 1. What changed vs. `SkipLabs/skip`

| Area | `SkipLabs/skip` (public) | `mistralai/skip` (internal) |
| --- | --- | --- |
| Repository URL | `https://github.com/SkipLabs/skip.git` | `https://github.com/mistralai/skip.git` (private) |
| Bootstrap submodule (`skiplang/compiler/bootstrap`) | `https://github.com/SkipLabs/skiplang-bootstrap.git` | `https://github.com/mistralai/skiplang-bootstrap.git` (private) |
| `libbacktrace` submodule (`skiplang/prelude/libbacktrace`) | `https://github.com/ianlancetaylor/libbacktrace.git` | Unchanged |
| `www/docs_site` submodule | `https://github.com/SkipLabs/docs_site.git` | Removed (`mistralai/skip#42`) |
| Companion `skjs` repo | `https://github.com/SkipLabs/skjs.git` | `https://github.com/mistralai/skjs.git` |
| PR CI | CircleCI / GitHub Actions | Buildkite (`buildkite/skip`) on `ci-swedencentral-canary` |
| Prebuilt CI Docker image | `docker.io/skiplabs/ci` | `mistralaishared.azurecr.io/skip/ci:latest` (multi-arch `amd64` + `arm64`, built by `skip-docker-publish`) |
| Git history divergence | Common ancestor `1f91e8403` (2026-12-14) | Internal CI/infra commits plus replayed upstream PRs (`#2140`–`#2184` in `mistralai/skip#33`, with new SHAs) |

### Authentication note (private repos & submodule)

Both `mistralai/skip` and its `skiplang/compiler/bootstrap` submodule (`mistralai/skiplang-bootstrap`) are private GitHub repositories. Make sure Git can authenticate non-interactively before cloning or updating submodules:

- **HTTPS (recommended for laptops and headless machines):** `gh auth login && gh auth setup-git`
- **SSH:** configure `url."git@github.com:".insteadOf = "https://github.com/"` if you prefer SSH keys for submodules (`.gitmodules` uses HTTPS URLs).

---

## 2. Switching an existing local checkout

To switch an existing `~/skip` checkout from `SkipLabs/skip` to `mistralai/skip` without losing local branches or re-cloning:

```bash
cd ~/skip

# Keep the public repo as `skiplabs` for reference/rebasing, and make `origin` internal
git remote rename origin skiplabs
git remote add origin https://github.com/mistralai/skip.git
git fetch origin main

# Track internal main
git branch --set-upstream-to=origin/main main

# IMPORTANT: point local submodule config at mistralai/skiplang-bootstrap
git submodule sync --recursive
git submodule update --init --recursive skiplang/compiler/bootstrap skiplang/prelude/libbacktrace
```

> **Why `git submodule sync --recursive` is required:** Git caches the old `SkipLabs/skiplang-bootstrap.git` URL in `.git/config`. Without syncing, `git submodule update` fails to find internal bootstrap commits published to `mistralai/skiplang-bootstrap`.

For a fresh clone:

```bash
git clone --recursive https://github.com/mistralai/skip.git ~/skip
```

---

## 3. Migrating a Skip branch forked from `SkipLabs/skip` (e.g. `mistigri/runtime`)

Because `mistralai/skip` and `SkipLabs/skip` share history up to `1f91e8403` (2026-12-14) and upstream PRs after `1f91e8403` (`#2140`–`#2184`) were replayed onto `mistralai/skip` with new commit SHAs (`mistralai/skip#33`), **do not run a plain `git merge origin/main` or `git rebase origin/main`** on a branch forked from `SkipLabs/skip/main` after `1f91e8403`. Doing so replays already-integrated upstream commits and creates duplicate conflicts.

Instead, always use `git rebase --onto` from the branch's upstream fork point so only the branch's own commits are replayed.

### Step-by-step recipe for `mistigri/runtime`

1. **Wait for (or base on) the upstream re-integration**:
   Ensure `mistralai/skip#33` (and ideally its follow-up fixes `#35`–`#39`, notably `#35`'s `@tagged_int` `palloc.c` guard, `#37`'s `parallel_map.cpp` GC root pin fix, and `#39`'s SKStore fixes) is merged into `origin/main` first.

2. **Fetch both remotes and identify the upstream fork point**:
   ```bash
   cd ~/skip
   git fetch origin main
   git fetch skiplabs main mistigri/runtime

   # Upstream commit where mistigri/runtime forked from SkipLabs/skip/main
   # (as of 2026-12-16, this is 6c7a83440 / #2172)
   UPSTREAM_BASE=$(git merge-base skiplabs/main skiplabs/mistigri/runtime)
   git log --oneline "$UPSTREAM_BASE..skiplabs/mistigri/runtime"
   ```

3. **Replay only the `mistigri/runtime` commits onto `mistralai/skip` `main`**:
   ```bash
   # Create a local branch from the current skiplabs/mistigri/runtime tip
   git checkout -B mistigri/runtime skiplabs/mistigri/runtime

   # Replay only $UPSTREAM_BASE..mistigri/runtime onto origin/main
   git rebase --onto origin/main "$UPSTREAM_BASE" mistigri/runtime
   ```

   Use `git rebase -i --onto origin/main "$UPSTREAM_BASE" mistigri/runtime` if you want to drop commits already superseded on `origin/main` (see the overlap table below).

4. **Reconciling `mistigri/runtime` commits against `mistralai/skip`**:

   As of `SkipLabs/skip@mistigri/runtime` (`2da12bfc0`, 22 commits on top of `6c7a83440`), the commits fall into two groups:

   | Status | `mistigri/runtime` commits | Action during rebase / upstreaming |
   | --- | --- | --- |
   | **Already in `mistralai/skip` (`#33` + `#35`–`#39`)** | `7a2fe155d` (`@tagged_int`), `da19d80f6`, `7604624f1` | Reconcile against `#2103` (`8659ff9f0`) + `#35` (`palloc.c` `sk_is_tagged_int` guard). Check whether `da19d80f6` (`Emit.sk` `typeSwitchRedirect`) or `7604624f1` (`hash.c` / `native_eq.c`) are still needed on top of `#2103` and keep only the missing delta. |
   | **Partially overlaps `mistralai/skip` (`#33` + `#37`)** | `60a6b1438` (persistent work-stealing thread pool + `atomicDeps` mode) | `#2179` + `#37` provide the lazy global thread pool and `PinAllGuard` in `parallel_map.cpp`. Keep only the `atomicDeps` (`SKStore.Context::mcreate{atomicDeps => true}`) / Mistigri-specific worker extensions not covered by `#2179`. |
   | **Mistigri-specific — carry or PR to `mistralai/skip` `main`** | `47c20b808` (`SKIP_obstack_allocated` byte counters) | Keep — referenced directly by Mistigri's `native/files_memory.c`. |
   | **Mistigri-specific — carry or PR to `mistralai/skip` `main`** | `69ec31392` (`Unsafe.unsafeGenericCast` / `SKIP_unsafe_cast`) | Keep — called by Mistigri's `src/IR/Direct.sk`. |
   | **Mistigri-specific — carry or PR to `mistralai/skip` `main`** | `5bd6a438b` (weak `SKIP_disable_vtable_arena_default()` hook) | Keep if used by direct-vtable hosts. |
   | **Mistigri-specific — carry or PR to `mistralai/skip` `main`** | `59ead7c27`, `e4b452dc0` (`ContextDir::deriveDag` & `SKIP_skstore_parallel_dag`) | Keep and verify against `#2174` (128-bit `DirId` / nameless dirs) and `#39` (`ContextDir` / `FeedDir` fixes). |
   | **Mistigri-specific — carry or PR to `mistralai/skip` `main`** | `72c8d5ac3`, `0d4a99f0f`–`2da12bfc0` (Immix defrag, hugepage, purge & GC fast-path stack in `gc_heap.c` / `parallel_map.cpp`) | Keep (consider squashing the reverted `bd904e0b2`/`7be50e7d8`/`2da12bfc0` trio into clean history). |

5. **Sync submodules, rebuild `stage1`, and push to `mistralai/skip`**:
   ```bash
   git submodule sync --recursive
   git submodule update --init --recursive skiplang/compiler/bootstrap skiplang/prelude/libbacktrace

   # Rebuild stage1 compiler (serial build; see AGENTS.md)
   make -C skiplang/compiler STAGE=1

   # Run narrow Skip tests first
   cd skiplang/prelude && SKTEST_JOBS=8 ../../bin/run-sktest.sh
   bash skiplang/prelude/runtime/tests/run.sh

   # Push branch to internal mistralai/skip
   git push -u origin mistigri/runtime
   ```

   **Long-term goal:** open small, single-purpose PRs from `mistigri/runtime` into `mistralai/skip` `main` (each gets full Buildkite CI via `buildkite/skip`) so Mistigri can eventually track `mistralai/skip` `main` directly with zero fork delta.

---

## 4. Updating `mistralai/mistigri` to use `mistralai/skip`

Once `mistigri/runtime` (or its changes on `main`) is pushed to `mistralai/skip`, update `mistralai/mistigri`:

### Files to update in `mistralai/mistigri`

| File | Change |
| --- | --- |
| `tools/setup.sh` | Change `SKIP_URL="${MISTIGRI_SKIP_URL:-https://github.com/SkipLabs/skip.git}"` to `https://github.com/mistralai/skip.git`. Keep `SKIP_BRANCH=mistigri/runtime` until all Mistigri runtime commits land on `mistralai/skip` `main`, then switch to `main`. |
| `AGENTS.md` | Update the Skip commit pin to the new SHA on `mistralai/skip` and note `github.com/mistralai/skip`. |
| `WORKFLOW.md` | Replace `https://github.com/SkipLabs/skip.git` / `github.com/SkipLabs/skip` with `mistralai/skip` (and `pikatchu/Mistigri` with `mistralai/mistigri`). |
| `README.md` & `docs/getting-started.md` | Replace `SkipLabs/skip` and `pikatchu/Mistigri` links/clone commands with `mistralai/skip` and `mistralai/mistigri`. |
| `bench/agent_loop_skjs.py` | Update reference comment from `SkipLabs/skjs` to `mistralai/skjs`. |

### API & build compatibility checklist (moving onto `mistralai/skip#33`+)

- **`Skargo.toml` & `build.sk`**: Mistigri points `std` and `cc` at `build/deps/skip/skiplang/{prelude,cc}` (symlinked by `dev-env.sh` / `tools/setup.sh` to `$MISTIGRI_SKIP_ROOT`). `build.sk` continues to work via Skargo's hybrid declarative build bridge (`#2144`/`#2181`); `#2181` also adds declarative `[[llvm]]` support if Mistigri later wants Skargo-managed LLVM IR units.
- **`withRegionValue` / `*RegionFold*` (`#2172`)**: Deprecated in `DeprecatedRegions.sk`, not removed — existing Mistigri calls still compile; migrate to `@gc` incrementally.
- **`Iterator#sizeHint()` (`#2184`)**: Changed from `?Int` to value class `SizeHint`. Mistigri's `IrParallelTheoremTask.sizeHint: Int` field is unrelated, but any custom `Iterator` implementation overriding `sizeHint()` must return `SizeHint`.
- **Removed global `read_line`/`read_to_end` (`#2166`)**: Mistigri's `BufferedReader.read_line()` (`src/IR/KernelStub.sk`) is unaffected.
- **Compiler `src/` layout (`#2168`)**: `skiplang/compiler/src/` is organized into `frontend/`, `backend/`, `driver/`, and `format/` — update any script or doc path that referenced flat `skiplang/compiler/src/*.sk` paths.
- **Heap invalidation**: A Skip persistent heap (`build/mistigri.heap`) is tied to the exact compiled binary and runtime layout. Always regenerate the heap after switching Skip commits.

### Verification sequence in `mistralai/mistigri`

```bash
# 1. Point Mistigri at your migrated ~/skip checkout
export MISTIGRI_SKIP_ROOT=~/skip
rm -f build/deps/skip && ln -s "$MISTIGRI_SKIP_ROOT" build/deps/skip
source ./dev-env.sh

# 2. Verify toolchain pins and layout
tools/setup.sh doctor

# 3. Fast validation on the small build (~75s build + ~30s heap + 181 soundness tests)
tools/lean_ir_direct/dev/small.sh build
tools/lean_ir_direct/dev/small.sh init
python3 tests/test_incr_production.py

# 4. Full compiled validation once the small build is green (~10 min, needs 32+ GB RAM)
tools/setup.sh compiled
```

---

## 5. Optional: internal CI Docker image, Blokhus, and Buildkite CI

- **Prebuilt toolchain & LLVM 20 image (`mistralaishared.azurecr.io/skip/ci:latest`)**:
  Ships LLVM 20 (`clang`, `lld`, `llvm-link`, `opt`), CMake, Python 3, `curl`, and a prebuilt stage0 `skc`/`skargo`/`skfmt` for both `linux/amd64` and `linux/arm64`. See [HACKING.md](../HACKING.md#using-the-internal-ci-image-locally-and-on-blokhus) for `az login && az acr login --name mistralaishared` on laptops/Linux and native `Sandbox.create(image="mistralaishared.azurecr.io/skip/ci:latest")` usage on Blokhus.
  *(Note: Mistigri's full compiled build still requires its pinned Lean 4, compiled Mathlib, and 32–64 GB RAM.)*
- **Buildkite CI on `mistralai/skip`**:
  Opening a PR against `mistralai/skip` `main` automatically runs `buildkite/skip` (compiler, prelude, runtime C/Wasm tests, SKDB, skipruntime, skargo, filin, and backend regressions). Merging runtime/compiler changes to `main` automatically triggers `skip-docker-publish` to refresh `mistralaishared.azurecr.io/skip/ci:latest`.

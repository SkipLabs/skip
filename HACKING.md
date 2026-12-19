# Hacking on skip

Contributor guide for CI, Docker image publishing, the merge bot, and local packaging workflows. For quick build/test commands, repo layout, and commit/PR policy, see [AGENTS.md](AGENTS.md).

## Contents

- [Developer workflow](#developer-workflow)
- [Code formatting](#code-formatting)
- [Continuous integration](#continuous-integration)
- [Publishing CI Docker images](#publishing-ci-docker-images)
- [Using the internal CI image locally and on Blokhus](#using-the-internal-ci-image-locally-and-on-blokhus)
- [Merge bot](#merge-bot)
- [Building skip client in Docker against unreleased skip packages](#building-skip-client-in-docker-against-unreleased-skip-packages)
- [Migrating branches from before the history rewrite](#migrating-branches-from-before-the-history-rewrite)

### Developer workflow

TL;DR: During development, do not invoke `npm` commands directly, use the `make` targets.

The npm package configuration files are set up to optimize the end-user scenario, where the native addon uses a binary release of the skipruntime. In contrast, during development it is generally desired to use the currently unreleased version of the skipruntime. To support both of these scenarios, directly invoked `npm` commands follow code paths that lead to using released skipruntime binaries, and `npm` commands invoked by `make` follow code paths that lead to building the current skipruntime sources and using that. In particular, `skipruntime-ts/Makefile` sets `SKIPRUNTIME_VERSION`, `LDFLAGS`, and `LD_LIBRARY_PATH` environment variables.

### Code formatting

CI (`fast-checks`) runs `make check-fmt` (`skfmt`, `clang-format`, `prettier`, `black`) and `make check-sh` (`shellcheck` + `bin/merge-bot.sh --selftest`).
Run `make fmt` then `make check-fmt` locally before pushing, or install the git pre-commit hook with `make setup-git-hooks`.

### Continuous integration

PR CI runs on Buildkite (`ci-swedencentral-canary`):

- `.buildkite/pipeline.yml` runs the `setup` step (Warden checkout via `/opt/ci-tools/bin/warden-cli`, then `.buildkite/generate_pipeline.sh` -> `.buildkite/generate_pipeline.py`), backed by the change-impact selector (`bin/ci_select_jobs.sh`) and step helpers (`bin/ci_*.sh`), reporting a single build-level `buildkite/skip` status.
- `.buildkite/test_generate_pipeline.sh` and `.buildkite/test_generate_pipeline.py` validate the generated YAML and job selection as part of `make check-sh`.
- All Buildkite jobs run inside `mistralaishared.azurecr.io/skip/ci:latest` (configured on `setup` in `.buildkite/pipeline.yml`, built multi-arch from `main` by `skip-docker-publish`).

#### CI time budget

Keep a full Buildkite pipeline (first job start to last job end, for a PR that
triggers every job) **under 15-20 minutes**. Slow CI delays every merge and
encourages batching unrelated changes.

- When a PR adds tests or changes CI steps, sharding, caches, or resource
  classes (`.buildkite/`, `bin/ci_*.sh`, `bin/bump_bootstrap.sh`), measure
  **both wall-clock / critical-path time and compute resource usage** (pod
  count, resource class, vCPU-min, GiB-min, and artifact/cache transfer
  overhead) against recent Buildkite runs on `main` (plus the PR's own
  Buildkite run; for scheduled/manual pipelines such as `bump-bootstrap`,
  baseline against recent scheduled/manual Buildkite logs), and include a
  **before/after Markdown table** in the PR description. Verify that any
  wall-clock reduction justifies added compute/pod overhead (for example,
  avoid fanning out to extra pods when serial compile or checkout/artifact
  setup dominates and raising in-pod parallelism on one runner wins on both
  wall time and vCPU-min). The PR CI critical path today is `compiler` (the
  stage1 build) followed by the jobs that wait for it (`compiler-tests`,
  `skargo`, `backend-regressions`).
- If a change pushes the pipeline past the budget, fix that in the same PR:
  run the work concurrently, split it into a job that runs in parallel, or move
  checks that don't need to gate every PR (e.g. for disabled experimental
  options) to a scheduled job. If that isn't possible, open an issue with the
  measurements before merging.
- Long Python test suites should report per-test durations (as
  `skiplang/compiler/tools/run_backend_tests.py` does) so regressions in a
  single test are visible in the CI log.
- `backend-regressions` runs in a single `xlarge` container by default and
  supports parallel sharding via its `shards` field in
  `.buildkite/generate_pipeline.py`. See
  [`skiplang/compiler/tools/README.md`](skiplang/compiler/tools/README.md#sharding-in-ci)
  for how modules are balanced and how to refresh their expected durations.
- The native-addon release rehearsal is its own `native-addon-unreleased` job,
  scheduled beside `skipruntime`, so its from-source Docker rebuild runs in
  parallel with the runtime tests instead of after them.
- Doc-only and `.gitignore`-only changes schedule no jobs at all — not even
  `fast-checks`, whose formatters and shellcheck cover neither — so only
  only `setup` runs (`bin/ci_select_jobs.sh`);
  keep it that way for other paths that cannot affect a build or a check.
- Likewise, a `bin/` script triggers only the jobs that actually execute it:
  the job-relevant scripts are listed in `BIN_*_SCRIPTS` at the top of
  `bin/ci_select_jobs.sh` (e.g. `bin/merge-bot.sh` is covered by
  `fast-checks` alone, since `make check-sh` runs its selftest). List a
  script there only when a job's steps, Makefiles or Dockerfiles run it.

### Publishing CI Docker images

Buildkite jobs run inside `mistralaishared.azurecr.io/skip/ci`, built
multi-arch (`linux/amd64` + `linux/arm64`) from `docker-bake.hcl`. It carries a
prebuilt stage0 compiler (`skc`, `skargo`, `skfmt`) built from the pinned
`skiplang/compiler/bootstrap` submodule, plus the apt/npm/pip tooling from
`bin/apt-install.sh` and the Dockerfiles:

- `mistralaishared.azurecr.io/skip/ci:latest` (and immutable `:<YYYYMMDD>-<sha>`)
  — full `ci-image` target (includes Java/Gradle, Bun, Playwright browsers, and
  `sqlite3`), used by `skdb`, `skdb-wasm`, `skipruntime-bun`, and `benchmarks`.
- `mistralaishared.azurecr.io/skip/ci:core` (and immutable `:core-<YYYYMMDD>-<sha>`)
  — slim `skip` target (`skip-base` + `skiplang-toolchain`, without Java/Gradle,
  Bun, or Playwright browsers), built alongside `ci-image` in the same
  `docker buildx bake` invocation on the same ACR repository and used as the
  default image for all other Buildkite jobs (`setup`, compiler, tests,
  packages, `skip-docker-publish`, and `bump-bootstrap`).

The main-only Buildkite `skip-docker-publish` pipeline
(`.buildkite/docker-publish.yml` -> `.buildkite/generate_docker_publish.py`)
rebuilds and publishes both tags automatically on every `main` push that touches
a Docker input (`DOCKER_INPUT_PATHSPECS`), and can also be triggered manually
via the Buildkite UI or API (or `SKIP_DOCKER_PUBLISH_FORCE=1`). To roll back
`:latest` to a previously published immutable tag or digest without rebuilding,
trigger `skip-docker-publish` on `main` with
`RETAG_LATEST_SOURCE=<YYYYMMDD>-<sha>` (or `sha256:...`). To roll back `:core`,
additionally set `RETAG_TARGET_TAG=core` with
`RETAG_LATEST_SOURCE=core-<YYYYMMDD>-<sha>` (or `sha256:...`).

The image's stage0 toolchain is built by `make STAGE=0` in the root
`Dockerfile` from `skiplang/compiler` **and the prelude it builds**, so all of
`skiplang/prelude/` — `src/`, `Skargo.toml`, `profiles.toml`, `Makefile`, `runtime/`,
`libbacktrace/` — is an image input, not just the runtime. A std API change
like #1743 lands green (its own jobs use the candidate toolchain) but leaves
the published `libstd.sklib` stale, and every later PR whose jobs use the
image's toolchain then fails compiling `prelude/build.sk` until a republish
(#1373, #1749). That is why the push-triggered publish exists: it shrinks
that window from up to a week to minutes.

Trigger `skip-docker-publish` manually on `main` (Buildkite UI → `skip-docker-publish` → New Build, with `SKIP_DOCKER_PUBLISH_FORCE=1` if no Docker input changed) whenever a change **both**:

1. **changes what goes into an image**: anything under `skiplang/prelude/`,
   a bootstrap bump (`skiplang/compiler/bootstrap/`), `skiplang/compiler/Makefile`,
   `bin/apt-install.sh`, `requirements-dev.txt`, a Dockerfile or
   `docker-bake.hcl`; **and**
2. **is needed by CI before the next publish**, in a job that uses the
   image's toolchain rather than building its own. For example, Skip code that
   needs the newer compiler from a bootstrap bump, or a test that needs a newly
   added apt/npm/pip tool. The jobs that use the image's toolchain are
   `skip-package-build`/`skip-package-tests`, `skdb`, `skdb-wasm`, `check-ts`,
   `skipruntime` and `skipruntime-bun`. `compiler` and `skargo` use the
   compiler built from the PR itself, so they never need a republish.

A change that meets only the first condition is already covered by the `main`
push trigger on `skip-docker-publish`. A PR's own CI always runs against the
already-published image, so it cannot validate an image change; the publish
after merge is the first real test.

Buildkite PR CI never builds the images. The publish builds the compiler inside
rootless BuildKit on `amd64` (`cpu-8x32gi`) and `arm64` (`arm-8x16gi`), so a
bootstrap or runtime change can pass PR CI and still break the image publish
(#1589). After merging one, verify the resulting `skip-docker-publish` run
succeeds (or trigger it manually with `SKIP_DOCKER_PUBLISH_FORCE=1`). A failed
publish pushes nothing, so `:latest` keeps the last good multi-arch image.

#### Downstream: skjs

[skjs](https://github.com/mistralai/skjs) depends on both. Its CI runs in `mistralaishared.azurecr.io/skip/ci:latest`, and it clones this repository's
`main` next to it (`../skip`) for `std`, `cli`, `cc` and `sktest`. So skjs
builds this repository's current `main` sources with the compiler from the last
published image. A compiler or runtime change can therefore break skjs on
merge, or on the next publish, even when this repository's CI is green.

Before merging a change to the compiler, the prelude (including its runtime) or
skargo, also test skjs against it: check out skjs next to this branch as
`../skip` and run `make test`, or run skjs's CI against the branch. After a
publish that changes the toolchain, check that skjs's next CI run on `main` is
still green.

#### Downstream: Mistigri

[Mistigri](https://github.com/mistralai/mistigri) builds its Skip runtime and
compiler directly from a Skip checkout (`MISTIGRI_SKIP_ROOT` / `build/deps/skip`).
See [docs/migrating-from-skiplabs.md](docs/migrating-from-skiplabs.md) for the
complete guide to moving Mistigri and its `mistigri/runtime` branch from
`SkipLabs/skip` onto `mistralai/skip`.

### Using the internal CI image locally and on Blokhus

`mistralaishared.azurecr.io/skip/ci:latest` is a multi-arch (`linux/amd64` and
`linux/arm64`) image containing the full Skiplang stage0 toolchain (`skc`,
`skargo`, `skfmt`), LLVM 20, Node/Playwright (`PLAYWRIGHT_BROWSERS_PATH=/opt/ms-playwright`),
Python/formatters, and SKDB dependencies. Use it instead of installing native
dependencies locally.

#### Laptop or Linux machine

Requires a Mistral Azure account with `AcrPull` on `mistralaishared` (request
via `#it` if `az login` fails):

```bash
az login
az acr login --name mistralaishared
docker pull mistralaishared.azurecr.io/skip/ci:latest

# Open an interactive shell mounted on your checkout
docker run --rm -it -v "$PWD:/work" -w /work mistralaishared.azurecr.io/skip/ci:latest bash
```

On Apple Silicon macOS (Colima / Docker Desktop), `docker pull` automatically
fetches the native `linux/arm64` variant. To pin a specific build instead of
`:latest`, use one of the immutable `:<YYYYMMDD>-<sha>` tags published by
`skip-docker-publish`.

When developing `skjs` against a sibling `../skip` checkout, pass the image to
the Docker Make targets:

```bash
make test-in-docker DOCKER_IMAGE=mistralaishared.azurecr.io/skip/ci:latest
```

#### Blokhus sandboxes

Blokhus natively supports pulling from `mistralaishared.azurecr.io`, so you can
pass the image directly when creating a sandbox (see Blokhus docs at
`https://blokhus-ui.cheetah-koi.ts.net/docs`):

```python
from blokhus import Sandbox

async with await Sandbox.create(
    image="mistralaishared.azurecr.io/skip/ci:latest",
) as sandbox:
    ...
```

### Merge bot

`bin/merge-bot.sh` (driven by the `.vibe/skills/merge-bot` skill) runs the merge
queue. A PR is ready when **auto-merge is enabled and its CI is green**; PRs
with red CI are never considered. Among ready PRs the bot acts on **one at a
time**: green + up-to-date PRs are simply waited on until auto-merge lands them
(and no rebase is scheduled until they have merged); green + not-up-to-date PRs
(`BEHIND`/conflicting, i.e. `main` moved ahead) are rebased onto `main` —
fastest expected CI first (the PR's last pipeline wall time, else a
changed-paths heuristic) — then pushed with `--force-with-lease`. Run from a
clone of this repo and the bot reuses that clone, doing the git work in
`git worktree`s under `~/.cache/skip-merge-bot` (never in your checkout's
working tree, no second clone); run from elsewhere and it keeps a dedicated
clone under `~/.cache/skip-merge-bot`. Fork-headed
PRs are included when they allow maintainer edits ("Allow edits from
maintainers"), which lets maintainers push to the fork's branch; the bot then
pushes the rebase to the fork. If `main` moves again while the bot waits on a
rebased PR (strict required checks block merging a `BEHIND` PR), the bot
re-rebases, up to `MERGE_BOT_REBASE_ATTEMPTS` (default 3) rounds. Rebase
conflicts (and CI failures the rebase triggers) are handed to a sub-agent
(`.vibe/skills/merge-bot/references/fix-conflicts.md` / `fix-ci.md`); if a fix
is non-trivial, the bot comments on the PR, disables auto-merge, and skips it
for now. Otherwise it waits until GitHub's auto-merge actually lands the PR
before moving to the next one.

Run it interactively through the `merge-bot` skill, or unattended with
`bin/merge-bot.sh run` (see `bin/merge-bot.sh --help`; `--dry-run` previews
without pushing). After landing a CI fix on `main`, `bin/merge-bot.sh
retry-red` retries the open auto-merge PRs whose CI is currently red: it
rebases each onto `main` and pushes (re-triggering CI on the new head), one
at a time, then runs the normal process loop — red-CI PRs are otherwise never
considered. PRs already up-to-date with a still-red head are only reported
(their CI must be re-run by hand). `retry-red --include-unautod` additionally
retries red PRs whose auto-merge the bot itself disabled (recognizable by the
bot's "disabled auto-merge" comment): auto-merge is re-enabled for them first,
then they go through the same rebase+push+wait loop. `bin/merge-bot.sh board` prints a one-shot dashboard (bot
alive?, scheduling decision, queue with per-PR buckets, in-flight worktrees,
recent log); `bin/merge-bot.sh watch [seconds]` shows it as a live full-screen
TUI (q to quit). While `run`/`process` is going, the bot auto-updates itself:
when a newer `bin/merge-bot.sh` lands on `origin/main`, it re-execs the new
version mid-loop (set `MERGE_BOT_NO_SELF_UPDATE=1` to disable).
Because Buildkite reports a single `buildkite/skip` status on GitHub,
`watch`/`board`/`wait` exclude Wiz/GitGuardian security scanners from CI
check counts and show `bk #<num> <elapsed>/~<est>` by default; set
`BUILDKITE_API_TOKEN` (a read-only `read_builds` token, or configure
`~/.config/bk.yaml`) to display live per-job counts (`14/34 jobs`).
`bin/merge-bot.sh --selftest` unit-tests the
readiness/CI-estimate logic and runs as part of `make check-sh`.
The bot also proactively monitors `main`'s CI status (`check-main` /
`fix-main`, `M` in the TUI): when `main` turns red (or a PR fixer flags a
pre-existing `main` regression without opening a fix PR), it activates the
`main-broken` gate and spawns `references/fix-main-ci.md` once per broken SHA
to retry a flake, open a reviewable fix PR, or file a deduplicated issue.
It also includes the integrated Dependabot security-PR/alert watch and
lockfile hygiene checker (`bin/merge-bot.sh dependabot`, run periodically by
`run` and accessible via `D` in the TUI): it reviews/nudges Dependabot PRs and
automatically opens security-bump PRs for uncovered Dependabot alerts (since
GitHub's built-in Dependabot Security Updates are disabled org-wide).

#### Reusing the bot from another repo

Repos that keep a skip checkout next to them (e.g. skjs) should not copy this
bot; a thin `bin/merge-bot.sh` wrapper that execs `../skip/bin/merge-bot.sh`
is enough. The script is parameterized for that:

- the state dir defaults to `~/.cache/<repo>-merge-bot` (repo name from
  `--repo`/origin), so each repo gets its own clone/worktrees/lock;
- `MERGE_BOT_PATH_EST` overrides the changed-paths CI heuristic body (jq, `$p`
  = changed paths → expected CI seconds) with the other repo's layout;
- `MERGE_BOT_REFERENCES_DIR` points at a dir with fixer briefs
  (`fix-conflicts.md` / `fix-ci.md`); files missing there fall back to the
  bundled `.vibe/skills/merge-bot/references/`;
- the skill itself can be shared verbatim: symlink
  `.vibe/skills/merge-bot/SKILL.md` to
  `../../../../skip/.vibe/skills/merge-bot/SKILL.md` (from
  `<repo>/.vibe/skills/merge-bot/` up to the parent dir that holds the skip
  checkout) and keep only local overrides (e.g. a repo-specific
  `references/fix-ci.md`) in `.vibe/skills/merge-bot/`.

### Building skip client in Docker against unreleased skip packages

Sometimes it is useful to be able to build a skip client against locally modified, unreleased, skip framework packages.

In some cases, `npm link` can be used to create a symbolic link in the client code's `node_modules` that points to the locally modified skip package.
If the client runs in docker, however, this approach does not work since the target of the link will not be available in the container.

An alternative is to use `npm pack`. For example:
```
> cd path/to/skip
> mkdir path/to/client/pack
> npm pack --pack-destination path/to/client/pack -w skipruntime-ts/core
```
This creates a tarball of the `@skipruntime/core` package in `path/to/client/pack` directory.
Any other packages desired from the list of workspaces in `skip/package.json` can be added with `-w` flags.
Then the client's `package.json` needs to be modified to install from the tarball instead of the network.
Modify `package.json` replacing a line such as:
```
    "@skipruntime/core": "0.0.12",
```
with
```
    "@skipruntime/core": "file:/./pack/skipruntime-core-0.0.12.tgz",
```
Next check the client's `Dockerfile` to ensure that the `pack` directory is copied into the container; for example it may be necessary to add `COPY pack pack` before `RUN npm install`.
Then proceed with the client build, such as:
```
> cd path/to/client
> docker compose up --build
```

### Migrating branches from before the history rewrite

The repository's history was rewritten to purge large generated bootstrap
binaries from every commit; they are now provided by the `compiler/bootstrap`
and `prebuild` submodules. Because this re-hashed every commit past the rewrite
point, any branch created before the rewrite is stranded on the *old* history:
it shares no recent ancestor with `main`, cannot be merged, and shows up as
thousands of phantom changes in comparisons.

`bin/migrate-old-history-branches.sh` re-anchors such branches onto the current
history. It replays only each branch's own commits onto the new-history *twin*
of the exact commit it forked from — it does not rebase them forward onto a
newer base — so a branch's content is preserved byte-for-byte and any stacking
between your branches is kept intact. The old history is never fetched, so the
purged binaries are not re-imported into your repository.

```
# preview your local branches (no changes are made)
bin/migrate-old-history-branches.sh

# migrate them in place (originals saved under refs/migrate-backup/*)
bin/migrate-old-history-branches.sh --apply

# migrate and push the branches of a remote, e.g. your fork
bin/migrate-old-history-branches.sh --remote <remote> --apply --push
```

Run with `--help` for all options. Branches with complex history (for example,
merges of the old mainline) are reported as needing manual attention rather than
being migrated automatically.

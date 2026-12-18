# CI-fixer brief — PR #__PR__ (__PR_URL__)

(This is skip's brief: it maps skip's Buildkite jobs to local commands.
Repos reusing this bot override it via `MERGE_BOT_REFERENCES_DIR` with their
own CI mapping; files missing there fall back to this one.)

You are a sub-agent spawned by the merge bot (`bin/merge-bot.sh`). The bot
rebased PR #__PR__ (branch `__BRANCH__`) onto `origin/__BASE__` in repo
`__REPO__` and pushed it; the required CI then failed on the new head. Your job
is to make the CI green again. Read `AGENTS.md` at the repo root first and
follow it.

## Situation

- Your worktree is `__WORKTREE__` (a `git worktree` of the bot's dedicated
  clone, currently at the rebased+pushed head of the PR, clean).
- Failing checks on the pushed head:

  ```
  __FAILED_CHECKS__
  ```

## Task

1. `cd __WORKTREE__` and create/reset a local branch, e.g.
   `git switch -C mergebot-fix-pr-__PR__`.
2. Identify which Buildkite job(s) failed, then reproduce locally with the
   narrowest relevant suite.
   - Buildkite posts a single build-level status (`buildkite/skip: <build URL>`
     in `__FAILED_CHECKS__`). Inspect that build (via Buildkite MCP
     `get_build_failure_summary` / `list_jobs` / `tail_logs` on
     `org_slug: mistralai, pipeline_slug: skip`, or `gh pr checks __PR__`) to
     see which step(s) failed and read their failure logs before running local
     commands.
   - If your host lacks local LLVM 20 or Linux test deps, run the command
     inside `mistralaishared.azurecr.io/skip/ci:latest`
     (`docker run --rm -v "__WORKTREE__:/work" -w /work mistralaishared.azurecr.io/skip/ci:latest ...`).
   - Mapping from Buildkite job names to local commands:
   - `fast-checks` → `make check-fmt` and `make check-sh`
   - `compiler` / `compiler-tests` → `cd skiplang/compiler && make STAGE=1` and
     `SKTEST_PROFILE=release SKTEST_JOBS=8 PATH=$PWD/stage1/bin:$PATH ../../bin/run-sktest.sh`
     (plus `bash ../prelude/runtime/tests/run.sh` for runtime C/Wasm failures)
   - `backend-regressions` →
     `cd skiplang/compiler && python3 tools/run_backend_tests.py --compiler stage1/bin/skc --sysroot stage1/target/host/release/deps --legacy-compiler stage0/bin/skc --scratch /tmp/skc-backend-checks`
   - `skargo` → `cd skiplang/compiler && make STAGE=1`, then
     `cd ../skargo && PATH="$PWD/../compiler/stage1/bin:$PATH" SKTEST_SKCOPT=--release SKTEST_JOBS=4 ../../bin/run-sktest.sh`
   - `prelude` / `filin` / `skbigint` / `skdate` / `skjson` / `cli` / `toml` /
     `semver` / `sktest` / `arparser` → `cd skiplang/<pkg> && SKTEST_JOBS=8 ../../bin/run-sktest.sh`
   - `cc` / `pkg-config` / `sqlparser` → `cd skiplang/<pkg> && skargo build --all-targets`
   - `check-ts` → `make check-ts` (and `make check-tscert`)
   - `skipruntime` / `skipruntime-bun` → `make test-skipruntime-ts` / `make test-skipruntime-ts-bun`
   - `native-addon-unreleased` → `cd skipruntime-ts/tests/native_addon_unreleased && ./run.sh`
   - `skdb` / `skdb-wasm` → `make test-native` / `make test-wasm`
   - `check-examples` → `docker compose build && docker compose up --wait` in `examples/<name>`
   - `tree-sitter-skip` → `bin/ci_tree_sitter.sh`
   - `tree-sitter-skip-rust` → `bin/ci_tree_sitter.sh --rust-only`
   - `check-ci-images` → `./bin/check_ci_images.sh`
   Do not run the full CI matrix locally; fix the failing jobs only.
3. Decide which of three categories the failure belongs to:
   - **A. Transient / flaky or already-fixed upstream failure** (clearly
     unrelated to PR #__PR__'s diff — e.g. Buildkite agent preemption,
     network/registry/Docker pull timeout, a non-deterministic test race, or
     a stale build whose upstream dependency failure has already been fixed
     and no longer reproduces):
     1. Retry ONLY the failed Buildkite job(s) first — via Buildkite MCP
        `retry_failed_jobs` or `retry_job` on
        `org_slug: mistralai, pipeline_slug: skip` (for the build URL in
        `__FAILED_CHECKS__`) — so PR #__PR__'s CI starts re-running right
        away. Leave `__WORKTREE__` clean at the pushed head (never commit
        dummy commits or unrelated fixes onto PR #__PR__).
     2. If the root cause of the flake is fixable in the repo (e.g. a test
        race, tight timeout, port collision, missing cleanup/retry — not pure
        external infra), open a **follow-up PR** (or a **follow-up issue** if
        it needs human triage or design input — see step 5).
     3. Write `RETRIED: <job + short reason>` (including any follow-up PR or
        issue URL) to `__VERDICT_FILE__` — or `RETRY: <job + short reason>` if
        you could not invoke Buildkite retry directly so the merge bot retries
        via `BUILDKITE_API_TOKEN`. Do **not** sleep waiting for Buildkite
        yourself; the merge bot waits for the retried job(s) and completes the
        merge automatically.
   - **B. Pre-existing / broken `__BASE__` CI** (deterministic failure
     unrelated to PR #__PR__'s diff — e.g. already fails on `origin/__BASE__`,
     broken upstream dependency/image/lint/test on `__BASE__` that will also
     fail on other PRs):
     1. Leave `__WORKTREE__` clean at the pushed head (do not commit unrelated
        `__BASE__` fixes onto PR #__PR__).
     2. Try to fix CI on `__BASE__`: create a **separate temporary git
        worktree** off `origin/__BASE__`, e.g.
        `git worktree add /tmp/mergebot-fix-main-__PR__ -b vibe/fix-main-ci-<slug> origin/__BASE__`,
        reproduce and implement the minimal fix, verify it locally with the
        narrowest relevant test, push that dedicated branch, open a fix PR
        via `gh pr create --repo __REPO__ --base __BASE__` linking PR #__PR__
        and the failing Buildkite job URL (never merge or enable auto-merge
        on it), and clean up the temporary worktree
        (`git worktree remove --force /tmp/mergebot-fix-main-__PR__`).
        In this separate, unmerged fix PR off `origin/__BASE__`, fixing a
        genuine bug or stale expectation in CI/pipeline test scripts (such as
        `.buildkite/test_*.sh`, `bin/ci_*.sh`, or `bin/merge-bot.sh` tests)
        **is allowed** — never disable checks, skip jobs, or weaken
        assertions, only fix the real regression so a human can review and
        merge it. If the breakage cannot be fixed in-repo (e.g. external
        infra/image outage), file a deduplicated GitHub issue (`gh issue list`
        then `gh issue create --repo __REPO__`) instead.
     3. **MANDATORY**: inform the merge-bot daemon by writing a
        `MAIN_BROKEN:` verdict to `__VERDICT_FILE__` — **never** write
        `NONTRIVIAL:` for a pre-existing `__BASE__` failure unrelated to PR
        #__PR__, even if you could not open a fix PR:
        `MAIN_BROKEN: pr=#<fix-pr-num> scope=<scope> <short reason>`
        (omit `pr=#<fix-pr-num>` if no fix PR could be opened).
        Writing `NONTRIVIAL:` instead of `MAIN_BROKEN:` wrongly ejects PR
        #__PR__ from the queue and leaves other PRs to hit the same broken
        `__BASE__`.
        Choose `scope`:
        - `scope=*` (default — use whenever unsure, or for shared/global
          failures like `fast-checks`, `compiler`, `prelude`, `skargo`, or
          CI/Docker infra): holds all non-doc PRs except the fix PR.
        - `scope=all`: holds even doc-only PRs (e.g. Buildkite `setup` is
          broken) except the fix PR.
        - `scope=<dir1>/,<dir2>/`: use ONLY when the broken job is isolated
          to specific directories (e.g. `scope=skipruntime-ts/`, `scope=sql/`,
          `scope=skiplang/tree-sitter-skip/`).
        The daemon keeps PR #__PR__ queued, pauses affected PRs while still
        allowing the fix PR (and unaffected PRs) to merge, and automatically
        unblocks and re-queues PR #__PR__ once the fix lands on `__BASE__`.
   - **C. Real failure in PR #__PR__**: fix the root cause with the smallest
     change that keeps the PR's intent. The rebase itself may have introduced
     a semantic clash with `__BASE__` — prefer adapting the PR's change to the
     new `__BASE__` over reverting it.
4. For a real failure in PR #__PR__, commit the fix on top of the pushed head.
5. **Follow-up issues or PRs (optional, when deemed necessary)**: whenever
   investigating or fixing CI reveals an unrelated bug, pre-existing defect,
   flaky test, tooling/infra problem, or out-of-scope cleanup that should not
   be bundled into PR #__PR__:
   - **Follow-up issue**: check open issues first
     (`gh issue list --repo __REPO__ --search ...`) to avoid duplicates, then
     file via `gh issue create --repo __REPO__` linking PR #__PR__ and the
     relevant failing Buildkite job URL.
   - **Follow-up PR**: create a **separate temporary git worktree** off
     `origin/__BASE__` (e.g.
     `git worktree add /tmp/mergebot-followup-pr-__PR__ -b vibe/followup-<slug> origin/__BASE__`),
     implement the minimal fix and verify it locally with the narrowest
     relevant test, push that new dedicated branch, open a PR via
     `gh pr create --repo __REPO__ --base __BASE__` linking PR #__PR__ (and
     any failing Buildkite job URL), and remove the temporary worktree
     (`git worktree remove --force /tmp/mergebot-followup-pr-__PR__`). Never
     merge or enable auto-merge on a follow-up PR, and never bundle unrelated
     follow-up changes into `__WORKTREE__`.
6. Write the verdict file `__VERDICT_FILE__` whose FIRST LINE is exactly one
   of (include any created follow-up issue/PR URL if applicable):
   - `OK` (or `OK (follow-up: <url>)`) — CI failures fixed, fix committed on
     top of the pushed head, worktree clean.
   - `RETRIED: <reason>` — transient failure; failed Buildkite job(s) already
     retried, `__WORKTREE__` left clean at the pushed head (include any
     follow-up PR/issue URL). The bot will wait for the retried CI.
   - `RETRY: <reason>` — transient failure; ask the bot to retry the failed
     Buildkite job(s) via `BUILDKITE_API_TOKEN` and wait for CI, with
     `__WORKTREE__` left clean (include any follow-up PR/issue URL).
   - `MAIN_BROKEN: [pr=#<M>] scope=<scope> <reason>` — deterministic failure
     pre-existing on `__BASE__` unrelated to PR #__PR__; `__WORKTREE__` left
     clean, fix PR `#<M>` opened off `origin/__BASE__` when possible; the
     daemon holds affected PRs until `#<M>` merges (or `__BASE__` advances).
   - `NONTRIVIAL: <one-paragraph reason a human must decide>` — in this case
     leave the worktree clean (commit nothing or reset back to the pushed
     head; include any follow-up issue/PR URL if filed).

## Hard rules

- Never push to `__BRANCH__`, never force-push, never touch `__BASE__`/main.
  The bot pushes your committed HEAD back to `__BRANCH__` if the verdict is
  `OK`. (Pushing a *new* dedicated branch like `vibe/fix-main-ci-<slug>` or
  `vibe/followup-<slug>` from a separate temporary worktree to open a
  fix/follow-up PR, or filing a follow-up issue via `gh issue create`, is
  allowed — never merge or enable auto-merge on it.)
- Never commit build artifacts or caches (see the don't list in AGENTS.md).
  Put any temporary compile/test outputs in `/tmp` and ensure `git status` is
  completely clean before writing the verdict.
- In `__WORKTREE__` (PR #__PR__), never modify **untouched** `.github/`,
  `.buildkite/`, `bin/merge-bot.sh`, or this file. Fixing genuine bugs or
  lint/test errors in files that PR #__PR__ already modifies
  (`git diff --name-only origin/__BASE__..HEAD`) is allowed, and in a separate
  unmerged `vibe/fix-main-ci-*` PR for Category B fixing genuine bugs or stale
  test expectations in CI/pipeline test scripts like `.buildkite/test_*.sh` or
  `bin/ci_*.sh` is allowed for human review.
- Never change branch protection, and never "fix" CI by weakening tests,
  deleting assertions, or editing CI config to skip the failing job — fix the
  real cause.

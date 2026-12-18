---
name: merge-bot
description: >-
  Operate this repo's merge queue and integrated Dependabot security-PR watch
  with bin/merge-bot.sh: land green queued PRs one at a time (waiting on
  up-to-date PRs, rebasing BEHIND/conflicting PRs fastest expected CI first,
  fixing conflicts/CI via sub-agents), triage/review open Dependabot security
  bump PRs, nudge reviewed BEHIND Dependabot PRs with @dependabot rebase, and
  check package-lock.json hygiene. Load when the user asks to run the merge
  bot, process the merge queue, run the Dependabot watch or review Dependabot
  PRs on this repo, or mentions bin/merge-bot.sh.
---

# merge-bot

`bin/merge-bot.sh` is the merge-queue bot for this repo; this skill is the
operator manual that drives it.

## Readiness rules

- A PR is **ready** iff **auto-merge is enabled (or the `merge-queue` label is
  set)** on it **and its CI is green** on the current head. The `merge-queue`
  label (`MERGE_BOT_QUEUE_LABEL`, default `merge-queue`) lets maintainers queue
  a PR even when GitHub hides the "Enable auto-merge" button (e.g. already
  up-to-date + green, or stacked PRs): if added by a non-maintainer, the bot
  removes the label and posts a one-time notice; otherwise, if the PR is green
  and up-to-date it merges it directly (picking the one with the longest
  expected CI first when several are up-to-date) and removes the label, and if
  behind it enables auto-merge and rebases normally, keeping the label until
  the PR is actually merged (or un-queued on failure). Drafts and PRs in
  `MERGE_BOT_SKIP_LABELS` are never touched. **Fork-headed PRs are handled only
  when they allow maintainer edits** ("Allow edits from maintainers",
  `maintainerCanModify: true`) — that grants us, as base-repo maintainers, push
  access to the fork's branch, and the bot pushes the rebase there (`push`
  targets the fork's repo URL in that case). Fork PRs without it are never
  touched.
- **Red CI → do not consider the PR at all** (no rebase, no comment, no
  un-auto-merge). Pending CI → not ready to rebase; however, if an up-to-date
  auto-merge PR already has non-red CI running, `run` waits for it to settle
  before picking another PR (in case someone else is merging something). When
  **several** PRs are racing concurrently, `run` keeps only the one with the
  longest expected CI, adds the `merge-queue` label to the others, disables
  their auto-merge, and comments on them so they stay queued without racing.
- **Stacked PRs → deferred until their parent merges.** A PR whose
  `baseRefName` is not the target branch (`main`), or whose body declares
  `Stacked on #N` / `Based on #N` / `Depends on #N` while `#N` is still open,
  is excluded from `scan`/`pick`/`retry-red` and shown in the `stacked` bucket
  on `board`/`watch`. Once the parent PR merges (and, for non-`main` bases,
  GitHub retargets the child to `main`), the child becomes eligible on the next
  scan. When rebasing a formerly stacked PR, any already-landed parent commit
  whose only remaining conflict is a `Skargo.toml` version bump is skipped
  automatically rather than re-committed as a duplicate version bump.
- Among ready PRs, exactly **one is acted on at a time**:
  - **green + up-to-date** → nothing to do but wait: GitHub auto-merge lands
    it. The bot waits until it is actually MERGED before scheduling any rebase
    (so rebases always happen onto a stable `main`).
  - **green + not up-to-date** (`BEHIND`, `DIRTY`, or `CONFLICTING` — `main`
    moved ahead) → rebase needed. If several, the **fastest expected CI**
    goes first (last pipeline wall time, else a changed-paths heuristic;
    ties → oldest PR).

`bin/merge-bot.sh pick` prints the scheduling decision as JSON:
`{"action":"wait","pr":N}` / `{"action":"rebase","pr":N,"est":S}` / `{"action":"idle"}`.

## The loop (one PR at a time)

```bash
dec=$(bin/merge-bot.sh pick)
action=$(jq -r .action <<<"$dec")
```

- `idle` → wait a bit and retry, or stop if the user asked for a single pass.
- `wait` → `bin/merge-bot.sh wait N <merge-wait>` with a short budget (default
  900s, `MERGE_BOT_MERGE_WAIT`): GitHub merges green + up-to-date PRs almost
  immediately, so there is little to wait for. Only then go back to `pick`.
  (Exit 0 = merged; 15 = it went `BEHIND` while we waited → it becomes a
  rebase candidate, just go back to `pick`; 12 = CI went red meanwhile → not
  considered anymore; 13 = timeout → comment + `unauto`; 14 = auto-merge was
  disabled → just continue.)
- `rebase` → process PR `N`:

  1. `out=$(bin/merge-bot.sh prepare N)`; `rc=$?`
     - rc 11 → not processable (draft / no auto-merge / fork / rebase stuck
       without conflicts): note it, back to `pick`.
     - rc 0 → rebased cleanly; `out` is JSON with `new_head`. Go to step 3.
       (Conflicts that only touch `version = "..."` lines in `Skargo.toml`
       files are auto-resolved by `prepare` itself — the PR's intended bump
       kind (patch/minor/major vs the merge-base version) is applied on top of
       main's version — so
       rc 0 can also mean "version bump clash handled scriptedly".)
     - rc 10 → conflicts; `out` is JSON with `worktree`, `conflicted`,
       `verdict_file`. Go to step 2.
  2. **Conflicts — spawn a sub-agent.** Spawn a child session whose first
     message tells it to read
     `.vibe/skills/merge-bot/references/fix-conflicts.md` in this repo and
     follow it, with the template tokens bound to `prepare`'s JSON: `__PR__` =
     `N`, `__WORKTREE__` = `worktree`, `__VERDICT_FILE__` = `verdict_file`,
     `__BRANCH__` / `__BASE__` from the JSON, `__PR_URL__` =
     `https://github.com/<owner>/<repo>/pull/N` (the repo the bot targets,
     auto-detected from origin), `__CONFLICTED_FILES__` =
     `conflicted` joined with newlines. Wait for it, then read the verdict
     file:
     - first line `OK` → rebase complete, worktree clean. Go to step 3.
     - first line `NONTRIVIAL: <reason>` → run `bin/merge-bot.sh abort N`,
       write the comment body from the `comment_nontrivial` template in
       `bin/merge-bot.sh`, post it with `bin/merge-bot.sh comment N body.md`,
       then `bin/merge-bot.sh unauto N`. Skip the PR; back to `pick`.
  3. `bin/merge-bot.sh push N` — force-with-lease push of the rebased head to
     the PR's head branch (in the base repo, or in the fork when the PR allows
     maintainer edits; never anywhere else). This re-triggers CI.
  4. `wout=$(bin/merge-bot.sh wait N)`; `rc=$?`
     - rc 0 → MERGED (auto-merge fired once the required checks configured
       on `main` passed on the new head — see this repo's CI config). Back to
       `pick`.
     - rc 15 → **staled**: `main` moved again while we waited and CI on our
       head finished green; strict required checks mean GitHub won't merge a
       `BEHIND` PR, so the PR needs another rebase. If you are driving manually,
       go back to step 1 (`prepare`) — `bin/merge-bot.sh process N` does this
       re-rebase loop itself, up to `MERGE_BOT_REBASE_ATTEMPTS` (default 3)
       rounds per PR.
     - rc 12 → required CI failed on the new head. Spawn a sub-agent with
       `.vibe/skills/merge-bot/references/fix-ci.md` (tokens: `__PR__`,
       `__WORKTREE__` = `$STATE/work/pr-N` (default
       `~/.cache/<repo>-merge-bot/work/pr-N` (here `~/.cache/skip-merge-bot/work/pr-N`), `__VERDICT_FILE__` =
       `~/.cache/<repo>-merge-bot/verdicts/ci-pr-N`, `__FAILED_CHECKS__` = the
       failing contexts with their Buildkite URLs, `__BRANCH__`/`__BASE__`).
       At most `MERGE_BOT_CI_FIX_ATTEMPTS` (default 2) attempts:
       - verdict `OK` → `bin/merge-bot.sh push N` again, back to `wait`.
       - verdict `NONTRIVIAL: <reason>` (or attempts exhausted) → `abort N`,
         comment (failing contexts + pushed head sha, see `comment_ci_failed`
         in the script), `bin/merge-bot.sh unauto N`. Back to `pick`.
     - rc 13 → timeout: comment (see `comment_timeout`), `unauto N`, back to
       `pick`.
     - rc 14 → auto-merge was disabled meanwhile: back to `pick`.
  5. Never have two PRs in flight: don't `prepare` another PR while one is
     between `prepare` and `wait`. (`run` mode and the script's lock enforce
     this.)

## Unified UI & unattended mode

- **Interactive (unified UI):** run `bin/merge-bot.sh` (or `ui` / `watch`) on a
  TTY to open the live dashboard and control everything from one screen (`s`
  start/stop bot, `↑/↓` select PR, `l` enqueue any PR #, `u` unauto, `a` abort
  worktree, `o` open in browser, `P` process selected PR, `R`/`U` retry-red,
  `r` refresh, `?` help, `d` detach, `q` quit). Running `bin/merge-bot.sh run`
  on a TTY launches the same unified UI and starts the bot automatically.
- **Headless / script-facing:** `bin/merge-bot.sh run --headless` (or any
  non-TTY `run`) runs the unattended daemon loop without a UI, spawning fixers
  through `MERGE_BOT_AGENT_CMD` (default: headless `vibe --prompt-file ...`
  over the `references/*.md` briefs with tokens substituted by the script). All
  script-facing subcommands (`scan`, `pick`, `status`, `board`, `prepare`,
  `push`, `abort`, `wait`, `comment`, `enqueue`, `unauto`, `process`,
  `retry-red`, `selftest`) keep their exact CLI arguments. The default fixer
  command runs the session with cwd in `$STATE_DIR/fixer-home` (a non-git
  scratch dir) and the PR worktree passed via `--add-dir`, so fixer sessions
  show up under their own folder in the Vibe sessions list instead of this
  repo's project; the brief tells the agent to `cd` into the worktree. Prefer
  the interactive loop above when you are the one operating the queue.

## Where the bot works

Run the script from any clone of this repo: it detects that the cwd is a
checkout of the target repo and reuses it, doing all git work in `git worktree`s
under the state dir (`~/.cache/<repo>-merge-bot/work`; here `~/.cache/skip-merge-bot/work`) — the checkout's working
tree is never touched, and no second clone is made. Run from elsewhere and it
keeps a dedicated clone under the state dir instead. All other state (lock,
logs, prompts, verdicts) also lives under the state dir, outside the repo.

## Safety rules

- Never push to `main` or to any branch other than the PR's head branch, and
  only via the script's `--force-with-lease` push. Do not push by hand from the
  bot's worktrees under the state dir.
- Never merge or close PRs directly; the bot only rebases/fixes/pushes and
  lets GitHub auto-merge land the PR.
- Never touch a PR whose CI is red, or that has no auto-merge, is a draft, or
  is a fork-headed PR without "Allow edits from maintainers".
- After changing the bot itself, preview with `--dry-run` first.
- `bin/merge-bot.sh watch` is the live TUI while `run` is going (q quits);
  `run` re-execs itself automatically when a newer bot version lands on
  `origin/main` (`MERGE_BOT_NO_SELF_UPDATE=1` disables that).
- All bot state (dedicated clone, worktrees, logs, lock) lives under
  `${XDG_CACHE_HOME:-~/.cache}/<repo>-merge-bot` (e.g. `~/.cache/skip-merge-bot` here; `--state-dir` to override),
  never in your own checkout.

## Integrated Dependabot watch

`bin/merge-bot.sh` owns the Dependabot security-PR watch (repo-agnostic,
working identically on `mistralai/skip`, `mistralai/skjs`, and any repo wrapping
`bin/merge-bot.sh`):

```bash
bin/merge-bot.sh dependabot                     # scan: print NEW / RETRY / OTHER queues + ALERTS
bin/merge-bot.sh dependabot new|retry [--json]  # one queue
bin/merge-bot.sh dependabot alerts [--json]     # list open Dependabot alerts grouped by manifest
bin/merge-bot.sh dependabot fix-alerts [--manifest P] [--limit N] [--force]
                                                # open security-bump PRs for uncovered alerts
bin/merge-bot.sh dependabot triage [--json] [N...] # triage PRs (default: all NEW)
bin/merge-bot.sh dependabot review N [file]     # run LLM review (or post file.md)
bin/merge-bot.sh dependabot auto-merge N        # arm auto-merge (respecting branch ruleset)
bin/merge-bot.sh dependabot nudge N             # @dependabot rebase a reviewed BEHIND PR
bin/merge-bot.sh dependabot locks [--fix]       # verify/fix package-lock.json hygiene
bin/merge-bot.sh dependabot run                 # headless full watch (Job A + Job B + Job C)
```

- **Daemon schedule:** `bin/merge-bot.sh run` automatically runs a Dependabot
  watch pass every `MERGE_BOT_DEPENDABOT_INTERVAL` seconds (default `1800`s =
  30m; `0` disables). In the TUI, press `D` to inspect open Dependabot PRs and
  security alerts, trigger a review (`Enter`), nudge (`n`), or open a fix PR for
  the highest-severity uncovered manifest (`f`).
- **Job A — NEW unreviewed Dependabot PRs** (open PRs from `app/dependabot`
  without a comment containing `AI-generated review by Mistral Vibe`):
  1. Triage (`bin/merge-bot.sh dependabot triage [N...] --json`): bumped
     packages, semver class (pre-1.0 minor = potentially breaking), lockfile
     delta (new install scripts, unexpected changes), closed Dependabot alert /
     GHSA, CI coverage.
  2. Breaking-change review across the **full bumped range `(from, to]`**
     (`references/review-dependabot.md`): upstream changelogs/releases,
     `engines`/peer changes, repo usage (`git grep` + lockfile parents),
     advisory confirmation.
  3. Post one signed review comment via `bin/merge-bot.sh dependabot review N
     review.md` (appends the AI review signature automatically and posts via
     backtick-safe JSON).
  4. Arm auto-merge via `bin/merge-bot.sh dependabot auto-merge N` **only** when
     the verdict is `TRIVIAL_OK` (single-package patch/non-breaking minor
     security fix, clean lockfile delta, no new install scripts, green required
     checks). Auto-merge respects branch ruleset `allowed_merge_methods`
     (falling back to `$QUEUE_LABEL` when GitHub rejects `--auto` on an already
     clean PR). Otherwise leave open for human review.
- **Job B — RETRY reviewed Dependabot PRs** (reviewed + auto-merge enabled +
  `BEHIND`): post `@dependabot rebase` once per head SHA via
  `bin/merge-bot.sh dependabot nudge N` (deduped locally and via an HTML marker
  comment on GitHub). Never hand-rebase, force-push, or use `update-branch` on
  Dependabot branches.
- **Job C — Uncovered Dependabot security alerts** (enabled by default;
  `MERGE_BOT_DEPENDABOT_FIX_ALERTS=0` disables; capped at
  `MERGE_BOT_DEPENDABOT_ALERT_LIMIT`, default `1` manifest per pass): Mistral's
  org-level GitHub Security Configuration enables Dependabot alerts while
  keeping GitHub's built-in Dependabot Security Updates PRs off org-wide. Job C
  queries `repos/$REPO/dependabot/alerts?state=open`, excludes alerts already
  covered by an open PR (via the `<!-- merge-bot:dependabot-alerts:<manifest> -->`
  marker, a Dependabot PR, or a GHSA mention) or lacking a patched version,
  groups the rest by manifest sorted by severity, and spawns
  `references/fix-dependabot-alerts.md` in an isolated worktree to update the
  lockfile, enforce `bin/check_lockfile.py`, push `vibe/dependabot-<slug>`,
  open a PR, and arm auto-merge **only** on `TRIVIAL_OK` (`NEEDS_REVIEW` opens
  the PR without auto-merge; `HOLD` records the group key so it is not retried
  until the manifest's alert set changes).
- **Dependabot hard rules:** never merge directly, never close PRs, never
  hand-edit Dependabot branches, and refer to alerts as `alert NNN (GHSA-...)`
  — **never `#NNN`** (which auto-links to issues/PRs).
- **Lockfile hygiene (`bin/check_lockfile.py` via `dependabot locks`):**
  checks (and with `--fix`, repairs) every tracked `package-lock.json` so the
  root lockfile `name` stays `"skip"` (not a worktree directory name) and all
  `resolved` URLs use `https://registry.npmjs.org/...` (never a local mirror
  URL such as `packages.brightwind.net`).

## Reference

- `bin/merge-bot.sh --help` — commands and exit codes (10 conflicts /
  non-trivial skip, 11 not processable, 12 required CI failed, 13 wait
  timeout, 14 auto-merge off, 15 staled/`BEHIND`).
- `bin/merge-bot.sh check-main` / `fix-main [--force]` — inspect `main` CI
  health (`MERGE_BOT_MAIN_CI_CHECK_INTERVAL`, default 120s) and proactively
  diagnose/open a reviewable fix PR when `main` is broken
  (`MERGE_BOT_MAIN_CI_AUTO_FIX=1`; TUI key `M`).
- `references/fix-conflicts.md` — conflict-fixer brief.
- `references/fix-ci.md` — CI-fixer brief.
- `references/fix-main-ci.md` — proactive broken-`main` CI-fixer brief.
- `references/review-dependabot.md` — Dependabot security-bump review brief.
- `references/fix-dependabot-alerts.md` — automated uncovered-alert bump brief.
- this repo's contributor docs, "Merge bot" section (HACKING.md here).

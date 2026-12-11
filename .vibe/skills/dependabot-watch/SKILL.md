---
name: dependabot-watch
description: >-
  Run the recurring Dependabot watch on SkipLabs/skip: triage open security
  bump PRs from app/dependabot, do a full-range breaking-change review, post a
  signed review comment on each new PR, and set auto-merge (rebase only) when
  the bump is trivial and green. Load when the user asks to run the Dependabot
  watch, review Dependabot PRs on this repo, or mentions the dependabot watch
  cron.
---

# dependabot-watch

Recurring watch over Dependabot PRs on **SkipLabs/skip**. Dependabot here is
scoped to **security updates only**: `.github/dependabot.yml` on `main` is
`version: 2` + `updates: []` (version-update flood intentionally off); security
PRs come from the repo settings toggle (`dependabot_security_updates: enabled`).

## How it runs

Scheduled via the `cron` tool, every **12h** (interval 43200s). The cron prompt
is exactly the two jobs below. Run the same two jobs manually whenever the user
fires the watch. After each run, report briefly what was found and done.

## CLI entry point

The Dependabot watch is integrated into **`bin/merge-bot.sh dependabot`** (and
runs automatically inside `bin/merge-bot.sh run` every
`MERGE_BOT_DEPENDABOT_INTERVAL` seconds, default 1800s, across both
`SkipLabs/skip` and `SkipLabs/skjs`). `bin/dependabot-watch.sh` remains as a
thin compatibility wrapper delegating to `bin/merge-bot.sh dependabot`:

```bash
bin/merge-bot.sh dependabot              # scan: print NEW / RETRY queues
bin/merge-bot.sh dependabot new|retry    # one queue
bin/merge-bot.sh dependabot review N [f] # review PR (or post review file.md)
bin/merge-bot.sh dependabot auto-merge N # arm auto-merge (--rebase/--merge)
bin/merge-bot.sh dependabot nudge N      # @dependabot rebase a stuck PR
bin/merge-bot.sh dependabot run          # headless full watch (LLM review)
bin/dependabot-watch.sh triage [N...]    # triage PRs (default: all NEW)
bin/dependabot-watch.sh locks [--fix]    # lockfile hygiene over all locks
```

## Scripts (mechanical steps are scripted, not prompt prose)

All under `.vibe/skills/dependabot-watch/scripts/` (what the wrapper calls):

| Script | Does |
|---|---|
| `watch.sh [--json]` | Read-only report of both queues (wraps `scan.py`) |
| `scan.py [--json] [--new-only\|--retry-only]` | Lists open `app/dependabot` PRs, split into NEW (no review comment yet) and RETRY (reviewed + auto-merge + BEHIND) |
| `post_review.py N body.md` | Posts the review comment, backtick-safe (`gh api --input -` JSON), appends the signature if missing |
| `auto_merge.sh N` | `gh pr merge N --auto --rebase` — arms auto-merge, never merges |
| `nudge_rebase.sh N` | Posts `@dependabot rebase` on a reviewed BEHIND PR (true rebase, not `update-branch`) |
| `check_lockfile.py [--fix] [--expect-name NAME] LOCK...` | Verifies/fixes lockfile hygiene: top-level `name` and `registry.npmjs.org`-only `resolved` URLs |

## Job A — NEW Dependabot PRs

List them with `scripts/scan.py --new-only` (open PRs authored by
`app/dependabot` without a comment containing
`AI-generated review by Mistral Vibe`). For each:

1. **Triage** (read-only helper:
   `python3 ~/.vibe/skills/dependabot-review/scripts/triage.py SkipLabs/skip [PRs...] --json`):
   deps + from->to + semver class, changed files, lockfile delta
   (added/removed/changed packages, new install scripts, unexpected changes),
   which Dependabot alert/GHSA it closes, CI check results.
2. **Breaking-change check across the FULL bumped range** `(from, to]`: read
   upstream changelogs/releases for every release in the range (`npm view`,
   GitHub releases/CHANGELOG, diffs for majors), note `engines`/peer changes,
   and check how the repo uses the package (`git grep` + lockfile parent
   analysis). Confirm the bumped version actually fixes the advisory it closes.
   Pre-1.0 packages: minor = breaking.
3. **Post one review comment** with `scripts/post_review.py N review.md`:
   risk level, releases read + findings, advisory confirmation, CI coverage of
   the changed manifest, usage check, verdict (`merge` / `hold: reason`). The
   script appends the signature
   `-- AI-generated review by Mistral Vibe; model version not pinned in this session.`
   if missing.
4. **If verdict OK AND trivial** (single-package patch/minor security fix, clean
   lockfile delta, no new install scripts, green required checks, no breaking
   changes): run `scripts/auto_merge.sh N`. Otherwise leave the PR open for the
   user.

## Job B — RETRY reviewed PRs

`scripts/scan.py --retry-only` lists open Dependabot PRs that DO have the
review comment AND have auto-merge enabled but are still OPEN with
`mergeStateStatus` BEHIND. For each, run `scripts/nudge_rebase.sh N`
(`@dependabot rebase`) so auto-merge can proceed once checks pass.
**Do not** rebase by hand and **do not** use `update-branch` — it creates a
merge commit; merge-bot handles rebasing queued PRs on its own.

## Hard rules

- **Never merge yourself.** Only set auto-merge; merge-bot lands PRs.
- **Rebase-only history.** Never update a branch with a merge commit
  (`update-branch` included). For Dependabot PRs use `@dependabot rebase`;
  set auto-merge with `--rebase`. Don't hand-rebase PRs at all — merge-bot does it.
- Never close PRs, never change repo settings, never hand-edit Dependabot
  branches, never force-push.
- Refer to Dependabot alerts as `alert NNN (GHSA-...)` — **never `#NNN`**, that
  auto-links to issues/PRs.
- Required checks on `main` (strict): `ci/circleci: fast-checks`,
  `ci/circleci: setup`, `ci/circleci: ci/all-checks`.

## Lockfile hygiene (when regenerating locks)

Enforced by `scripts/check_lockfile.py`:

```bash
# check mode (CI-style, exit 1 on violation):
scripts/check_lockfile.py --expect-name skip package-lock.json
# fix mode after regenerating in a worktree:
scripts/check_lockfile.py --fix --expect-name skip package-lock.json
```

- Never rename a lockfile, and never change its top-level `name` field: npm
  leaks the worktree dir name into it. Root lockfile `name` must stay `"skip"` —
  either name worktrees `.../<id>/skip` or let `--fix` restore the field.
- `resolved` URLs must stay `https://registry.npmjs.org/...`. The local mirror
  leaks `packages.brightwind.net` URLs in — `--fix` restores them to
  `registry.npmjs.org` (integrity hashes are unchanged; the mirror serves
  identical tarballs), or CI `npm ci` fails.

## Tooling gotchas

- SSH push hangs: push/fetch via
  `https://x-access-token:$(gh auth token)@github.com/SkipLabs/skip.git`
  (PR heads: `+refs/pull/N/head:refs/remotes/pr/N`).
- Shell backticks mangle `gh ... --body "..."`: post comments/PR bodies via
  `python3 json.dumps` + `gh api --input -`.
- `gh search prs --json` has no `headRefName` field; cross-check search results
  against the pulls API (`select(.user.login == "dependabot[bot]")`), the search
  index lags.
- Root `npm ci`/`npm update` on macOS needs `--force` (EBADPLATFORM for the
  linux-only `@skipruntime/native`); pnpm via `npx --yes pnpm@10.13.1`.
- Work in worktrees, never in the main checkout.

## Known residual alerts (as of last run)

- Critical cross-spawn GHSA-ghv9-86vm-4v8m in alerts 543, 536, 537, 538
  (`www/package-lock.json`, `examples/cache_invalidation/edge_service/pnpm-lock.yaml`,
  `examples/blogger/www/package-lock.json`, `examples/blogger/reactive_service/package-lock.json`):
  in-range fix 7.0.6 -> 7.1.2 (same as merged #1921-#1923); awaiting Dependabot
  auto-PRs, or hand-open one PR bumping all four if it stays slow.
- Medium minimatch GHSA-g3hv-75wg-m249 in alert 535 (`www/package-lock.json`):
  blocked — typedoc requires minimatch <11 (root override already forces ^11.0.8).

# Conflict-fixer brief — PR #__PR__ (__PR_URL__)

You are a sub-agent spawned by the merge bot (`bin/merge-bot.sh`) to resolve
rebase conflicts. Read `AGENTS.md` at the repo root first and follow it.

## Situation

- Repo: `__REPO__`. The bot works in a dedicated clone (not anyone's
  checkout); your worktree is `__WORKTREE__`, a `git worktree` of that clone
  checked out at the PR head.
- PR #__PR__, branch `__BRANCH__`, is being rebased onto `origin/__BASE__`;
  the `git rebase` is currently paused mid-rebase on conflicts.
- Conflicted files:

  ```
  __CONFLICTED_FILES__
  ```

## Task

1. `cd __WORKTREE__` and inspect `git status`, `git diff`, and the rebase todo.
2. Check if the paused commit (`REBASE_HEAD`) came from an already-merged
   parent PR of a stacked PR (all of its substantive changes are already in
   `origin/__BASE__`, leaving only a duplicate hunk or `Skargo.toml` version
   conflict). If so, run `git rebase --skip` instead of re-applying it or
   bumping `Skargo.toml` again.
3. Otherwise, resolve every conflict, preserving both sides' intent: the PR's
   change and whatever landed on `__BASE__`. Read the surrounding code and both
   versions (`git log -p` on the PR's commits and on `origin/__BASE__`) before
   choosing.
4. If a resolution needs to build or test, run only the narrowest relevant
   check (e.g. `make check-sh`, the formatter on touched files, the matching
   test suite — see this repo's contributor docs). Do not run full CI locally.
5. `git add` the resolved files, then `GIT_EDITOR=true git rebase --continue`
   (repeat for each paused commit).
6. When the rebase completes, verify `git status` is clean and
   `git log --oneline origin/__BASE__..HEAD` shows exactly the PR's commits.
7. **Follow-up issues or PRs (optional, when deemed necessary)**: if resolving
   the conflicts exposes an unrelated bug, pre-existing defect, doc/API drift,
   or follow-up cleanup that should not be bundled into PR #__PR__:
   - **Follow-up issue**: check open issues first
     (`gh issue list --repo __REPO__ --search ...`) to avoid duplicates, then
     file via `gh issue create --repo __REPO__` linking PR #__PR__.
   - **Follow-up PR**: create a **separate temporary git worktree** off
     `origin/__BASE__` (e.g.
     `git worktree add /tmp/mergebot-followup-pr-__PR__ -b vibe/followup-<slug> origin/__BASE__`),
     implement and locally verify the minimal change, push that new dedicated
     branch, open a PR via `gh pr create --repo __REPO__ --base __BASE__`
     linking PR #__PR__, and remove the temporary worktree
     (`git worktree remove --force /tmp/mergebot-followup-pr-__PR__`). Never
     merge or enable auto-merge on a follow-up PR, and never bundle unrelated
     follow-up changes into `__WORKTREE__`.
8. Write the verdict file `__VERDICT_FILE__` whose FIRST LINE is exactly one
   of (include any created follow-up issue/PR URL if applicable):
   - `OK` (or `OK (follow-up: <url>)`) — conflicts resolved, rebase complete,
     worktree clean.
   - `NONTRIVIAL: <one-paragraph reason a human must decide>` — in this case
     run `git rebase --abort` first so the worktree is left clean.

## Hard rules

- Never push to `__BRANCH__`, never force-push, never switch branches in
  `__WORKTREE__`, never touch `__BASE__`/main. The bot pushes `__WORKTREE__`;
  you only resolve and continue the rebase. (Pushing a *new* dedicated branch
  like `vibe/followup-<slug>` from a separate temporary worktree to open a
  follow-up PR, or filing a follow-up issue via `gh issue create`, is allowed
  — never merge or enable auto-merge on a follow-up PR.)
- Never commit build artifacts or caches (see the don't list in AGENTS.md).
  Put any temporary compile/test outputs in `/tmp` and ensure `git status` is
  completely clean before writing the `OK` verdict.
- Keep the original commits' authorship (rebase preserves it). If you make
  substantive changes while resolving, amend the commit.
- Do not modify `.github/`, `.buildkite/`, repo settings, `bin/merge-bot.sh`,
  or this file.

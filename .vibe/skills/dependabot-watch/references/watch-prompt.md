Dependabot watch (mistralai/skip) — full run.

Two jobs each run:

A) NEW dependabot PRs: list open PRs authored by app/dependabot on
mistralai/skip that do NOT yet have a comment containing "AI-generated review
by Mistral Vibe". For each new PR:
1. Triage it (deps + from->to + semver class, changed files, lockfile delta:
   added/removed/changed packages, new install scripts, unexpected changes;
   which Dependabot alert/GHSA it closes; CI check results).
2. Breaking-change check across the FULL bumped range: read upstream
   changelog/releases for every release in (from, to] (npm view, GitHub
   releases/CHANGELOG, compare diffs for majors), note engines/peer changes,
   and check how the repo uses the package (git grep + lockfile parent
   analysis). Confirm the bumped version actually fixes the advisory it
   closes.
3. Post one review comment on the PR: risk level, releases read + findings,
   advisory confirmation, CI coverage of the changed manifest, usage check,
   verdict (merge / hold: reason). Sign "-- AI-generated review by Mistral
   Vibe; model version not pinned in this session."
4. If verdict OK AND trivial (single-package patch/minor security fix, clean
   lockfile delta, no new install scripts, green required checks, no breaking
   changes): set auto-merge with REBASE only. Otherwise leave open for the
   user.

B) RETRY reviewed PRs: list open dependabot PRs that DO have the
"AI-generated review" comment AND have auto-merge enabled but are still OPEN
with mergeStateStatus BEHIND — post `@dependabot rebase` on those so
auto-merge can proceed once checks pass.

Mechanical steps go through the scripts (bin/dependabot-watch.sh or
.vibe/skills/dependabot-watch/scripts/): scan.py, post_review.py,
auto_merge.sh (--auto --rebase), nudge_rebase.sh. The changelog reading and
the verdict are yours.

Hard rules: never merge a PR yourself (no `gh pr merge` without --auto);
never update a branch with a merge commit — rebase only (`@dependabot rebase`
for Dependabot PRs; never `update-branch`); never close PRs; never change
repo settings; never hand-edit Dependabot branches; never force-push; refer to
alerts as "alert NNN (GHSA-...)", never "#NNN". Report briefly what you found
and did.

#!/usr/bin/env bash
# Dependabot watch — thin compatibility wrapper delegating to `bin/merge-bot.sh
# dependabot ...` (plus `triage` and `locks`). Works for mistralai/skip,
# mistralai/skjs, and any repo wrapping bin/merge-bot.sh.
#
# Usage:
#   bin/dependabot-watch.sh                  # scan: print NEW / RETRY queues
#   bin/dependabot-watch.sh scan [--json]    # scan open Dependabot PRs
#   bin/dependabot-watch.sh new | retry      # one queue only
#   bin/dependabot-watch.sh triage [N...]    # triage PRs (default: all NEW)
#   bin/dependabot-watch.sh review N [file]  # review PR (or post file.md)
#   bin/dependabot-watch.sh auto-merge N     # arm auto-merge (--rebase/--merge)
#   bin/dependabot-watch.sh nudge N          # @dependabot rebase a stuck PR
#   bin/dependabot-watch.sh locks [--fix]    # lockfile hygiene over all locks
#   bin/dependabot-watch.sh run              # headless full watch (LLM review)
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
bot="$script_dir/merge-bot.sh"
scripts="$script_dir/../.vibe/skills/dependabot-watch/scripts"

cmd=${1:-scan}
shift || true

case "$cmd" in
    scan | new | retry | review | auto-merge | nudge | run)
        exec "$bot" dependabot "$cmd" "$@"
        ;;
    triage)
        repo=${MERGE_BOT_REPO:-$(gh repo view --json nameWithOwner --jq .nameWithOwner)}
        if [ $# -eq 0 ]; then
            set --
            while IFS= read -r n; do
                [ -n "$n" ] && set -- "$@" "$n"
            done < <("$bot" dependabot new --json | jq -r '.[].number')
        fi
        exec python3 "$HOME/.vibe/skills/dependabot-review/scripts/triage.py" \
            "$repo" "$@"
        ;;
    locks)
        [ -d "$scripts" ] || { echo "error: $scripts not found" >&2; exit 1; }
        rc=0
        while IFS= read -r lock; do
            if [ "$lock" = "package-lock.json" ]; then
                root_name=$(basename "$(git rev-parse --show-toplevel)")
                python3 "$scripts/check_lockfile.py" "$@" \
                    --expect-name "$root_name" "$lock" || rc=1
            else
                python3 "$scripts/check_lockfile.py" "$@" "$lock" || rc=1
            fi
        done < <(git ls-files '*package-lock.json')
        exit $rc
        ;;
    *)
        echo "unknown command: $cmd" >&2
        sed -n '6,15p' "$0" >&2
        exit 2
        ;;
esac

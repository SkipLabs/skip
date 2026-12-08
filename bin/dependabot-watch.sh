#!/usr/bin/env bash
# Dependabot watch for SkipLabs/skip — CLI entry point, a thin wrapper around
# .vibe/skills/dependabot-watch/scripts/ (same scripts the dependabot-watch
# skill and the cron prompt drive). Like bin/merge-bot.sh, runnable from the
# repo root.
#
# Usage:
#   bin/dependabot-watch.sh                  # scan: print NEW / RETRY queues
#   bin/dependabot-watch.sh scan [--json]    # pass-through to scan.py
#   bin/dependabot-watch.sh new | retry      # one queue only
#   bin/dependabot-watch.sh triage [N...]    # triage PRs (default: all NEW)
#   bin/dependabot-watch.sh review N file.md # post review comment (+signature)
#   bin/dependabot-watch.sh auto-merge N     # arm auto-merge, REBASE only
#   bin/dependabot-watch.sh nudge N          # @dependabot rebase a stuck PR
#   bin/dependabot-watch.sh locks [--fix]    # lockfile hygiene over all locks
#   bin/dependabot-watch.sh run              # headless full watch (LLM review)
set -euo pipefail

repo=$(git rev-parse --show-toplevel)
scripts="$repo/.vibe/skills/dependabot-watch/scripts"
if [ ! -d "$scripts" ]; then
    echo "error: $scripts not found — merge PR #1950 (dependabot-watch skill) first" >&2
    exit 1
fi

cmd=${1:-scan}
shift || true

case "$cmd" in
    scan)
        exec python3 "$scripts/scan.py" "$@"
        ;;
    new)
        exec python3 "$scripts/scan.py" --new-only "$@"
        ;;
    retry)
        exec python3 "$scripts/scan.py" --retry-only "$@"
        ;;
    triage)
        if [ $# -eq 0 ]; then
            set --
            while IFS= read -r n; do
                set -- "$@" "$n"
            done < <(python3 "$scripts/scan.py" --json | jq -r '.new[].number')
        fi
        exec python3 "$HOME/.vibe/skills/dependabot-review/scripts/triage.py" \
            SkipLabs/skip "$@"
        ;;
    review)
        [ $# -eq 2 ] || { echo "usage: $0 review PR_NUMBER body.md" >&2; exit 2; }
        exec python3 "$scripts/post_review.py" "$1" "$2"
        ;;
    auto-merge)
        [ $# -eq 1 ] || { echo "usage: $0 auto-merge PR_NUMBER" >&2; exit 2; }
        exec bash "$scripts/auto_merge.sh" "$1"
        ;;
    nudge)
        [ $# -eq 1 ] || { echo "usage: $0 nudge PR_NUMBER" >&2; exit 2; }
        exec bash "$scripts/nudge_rebase.sh" "$1"
        ;;
    locks)
        [ "${1:-}" = "--fix" ] && shift
        rc=0
        while IFS= read -r lock; do
            if [ "$lock" = "package-lock.json" ]; then
                python3 "$scripts/check_lockfile.py" "$@" \
                    --expect-name skip "$lock" || rc=1
            else
                python3 "$scripts/check_lockfile.py" "$@" "$lock" || rc=1
            fi
        done < <(git ls-files '*package-lock.json')
        exit $rc
        ;;
    run)
        prompt="$repo/.vibe/skills/dependabot-watch/references/watch-prompt.md"
        # shellcheck disable=SC2086
        exec ${DEPENDABOT_WATCH_AGENT_CMD:-vibe --prompt-file} "$prompt"
        ;;
    *)
        echo "unknown command: $cmd" >&2
        sed -n '3,17p' "$0" >&2
        exit 2
        ;;
esac

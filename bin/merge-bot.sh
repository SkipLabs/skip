#!/usr/bin/env bash
#
# merge-bot.sh — merge-queue bot for this repository (mistralai/skip)
#
# A PR is "ready" when auto-merge is enabled on it AND its CI is green on the
# current head. PRs with red CI are never considered. Drafts and PRs carrying a
# skip label are never considered either. Fork-headed PRs are only handled when
# they allow maintainer edits ("Allow edits from maintainers",
# maintainerCanModify=true): that grants base-repo maintainers push access to
# the fork's branch, so the bot can push the rebase there; other fork PRs are
# never touched. Among ready PRs the bot acts on ONE at a time:
#
#   - green + auto-merge + up-to-date  -> nothing to do but wait: GitHub
#     auto-merge lands it. The bot waits until it is MERGED before scheduling
#     any rebase (so rebases always happen onto a stable main).
#   - green + auto-merge + NOT up-to-date (BEHIND / conflicting, i.e. main moved
#     ahead) -> this is the bot's job: rebase the branch onto origin/main in a
#     dedicated clone (never in your checkout) and push with --force-with-lease.
#     When several need a rebase, the one with the fastest expected CI goes
#     first (last pipeline wall time, else a changed-paths heuristic; ties ->
#     oldest PR).
#
#   Rebase conflicts are handed to a sub-agent
#   (.vibe/skills/merge-bot/references/fix-conflicts.md). If the pushed rebase
#   turns CI red, a second fixer pass
#   (.vibe/skills/merge-bot/references/fix-ci.md) tries to fix it (bounded
#   attempts). If a fix is definitely NONTRIVIAL, the bot comments on the PR,
#   disables auto-merge, and skips the PR for now. Otherwise it waits until CI
#   is green again and GitHub auto-merge actually MERGES the PR, and only then
#   moves to the next one.
#
# Usage: bin/merge-bot.sh [options] [command] [args]
#
# Interactive UI (user-facing, on a TTY):
#   (no command)         Launch the unified TUI dashboard + bot controller
#   ui [--start] [sec]   Same as bare invocation (--start auto-starts the bot;
#   watch [sec]          default 5s refresh; non-TTY/NO_COLOR falls back to board)
#   run                  On a TTY, launches the unified UI with --start
#
#   UI keybindings:
#     j / ↓, k / ↑       Select PR in queue
#     s                  Start / stop the merge-bot daemon
#     l                  Enqueue any PR # (auto-merge, or merge-queue label)
#     o / u / a / P      Open in browser / unauto / abort worktree / process PR
#     R / U              Run retry-red / retry-red --include-unautod
#     r / ? / d / q      Refresh / help / detach (leave bot running) / quit
#
# Script-facing CLI commands (non-interactive, keep exact args):
#   run --headless       Run the unattended daemon loop (auto-updates from main
#                        unless MERGE_BOT_NO_SELF_UPDATE=1)
#   board                One-shot plain-text dashboard (decision, queue, log)
#   scan                 List ready PRs as JSON (up-to-date first, then fastest CI)
#   pick                 Print scheduling decision as JSON (wait / rebase / idle)
#   status <pr>          Print one PR's current state as JSON
#   enqueue <pr>         Enable auto-merge, or add `merge-queue` if already clean
#   unauto <pr>          Disable auto-merge and remove `merge-queue` on the PR
#   prepare <pr>         Rebase PR onto origin/main in a worktree (auto-resolves
#                        version-only Skargo.toml conflicts; exit 0 clean,
#                        10 conflicts, 11 not processable)
#   push <pr>            Force-with-lease push the prepared worktree head
#   abort <pr>           Abort any in-progress rebase and drop the worktree
#   wait <pr> [timeout]  Wait until MERGED (exit 0 merged, 11 closed, 12 CI red,
#                        13 timeout, 14 auto-merge off, 15 staled/BEHIND)
#   comment <pr> <file>  Post a PR comment from a file
#   process <pr>         Run prepare [+ conflict fixer] + push + wait/fix-CI loop
#   retry-red [--include-unautod] [pr]
#                        Rebase & re-trigger CI on red-CI queued PRs (optional
#                        single PR #; --include-unautod also retries bot-disabled)
#   retry-ci <pr>        Retry failed Buildkite job(s) on a PR via Buildkite API
#   dependabot [scan|new|retry|alerts|fix-alerts [--manifest P] [--limit N]|triage [pr...]|review <pr> [file]|auto-merge <pr>|nudge <pr>|locks [--fix]|run]
#                        Integrated Dependabot security-PR/alert watch and lockfile hygiene
#   pause | resume       Gracefully pause/resume the running daemon
#   mark-main-broken [--fix-pr N] [--scope SCOPE] <reason>
#                        Gate affected PRs while main CI is broken (until fix lands)
#   clear-main-broken    Clear the main-broken gate and re-queue held PRs
#   check-main [--json]  Check main branch CI status and main-broken gate state
#   fix-main [--force]   Diagnose broken main CI and open a reviewable fix PR
#   --selftest           Run built-in jq, fast-path, and TUI unit tests and exit
#
# Options (also settable via env vars):
#   --repo OWNER/REPO    Target repo (default: parsed from origin; MERGE_BOT_REPO)
#   --state-dir DIR      Bot state (clone, worktrees, logs, lock)
#                        (default: $XDG_CACHE_HOME/<repo>-merge-bot, e.g.
#                        ~/.cache/skip-merge-bot for mistralai/skip;
#                        MERGE_BOT_STATE_DIR to override)
#   --dry-run            Never push/comment/disable auto-merge (MERGE_BOT_DRY_RUN=1)
#   --poll-seconds N     Poll interval (default 60; MERGE_BOT_POLL_SECONDS)
#   --ci-timeout N       Max seconds to wait for CI/merge per wait (default 7200;
#                        MERGE_BOT_CI_TIMEOUT)
#   --merge-wait N       Max seconds to wait for a green+up-to-date PR to merge
#                        before scheduling a rebase (default 900; GitHub merges
#                        those almost immediately; MERGE_BOT_MERGE_WAIT)
#   --ci-fix-attempts N  Max sub-agent fix attempts when our rebase turns CI red
#                        (default 2; MERGE_BOT_CI_FIX_ATTEMPTS)
#   --rebase-attempts N  Max prepare+push rounds per PR (re-rebase when staled
#                        while waiting, re-prepare when the push lease is
#                        rejected) (default 3; MERGE_BOT_REBASE_ATTEMPTS)
#   --push-settle N      Seconds after a push to ignore stale GitHub mergeability
#                        or failure snapshots while CI/merge-commit recompute
#                        (default 15; MERGE_BOT_PUSH_SETTLE_SECONDS)
#   --agent-cmd CMD      Fixer command template for `process`/`run`. Tokens
#                        __WORKTREE__ __PROMPT__ __PR__ __VERDICT__ __STATE_DIR__
#                        __FIXER_HOME__ are substituted. Default: headless
#                        `vibe --prompt-file ...` using the skill's
#                        references/*.md briefs (MERGE_BOT_AGENT_CMD)
#   --skip-labels A,B    Ignore PRs carrying any of these labels
#                        (MERGE_BOT_SKIP_LABELS)
#   MERGE_BOT_QUEUE_LABEL    Opt-in label that queues a PR without GitHub
#                            auto-merge (default: merge-queue; maintainers only).
#                            Green+up-to-date labeled PRs are merged directly;
#                            behind labeled PRs are promoted to auto-merge before
#                            rebasing; red-CI labeled PRs are also considered
#                            (rebased and/or handed to the CI fixer).
#   MERGE_BOT_PATH_EST       jq body overriding the changed-paths CI heuristic
#                            (path_est; $p = changed file paths -> seconds),
#                            for repos reusing this script
#   MERGE_BOT_REFERENCES_DIR dir with fixer briefs (fix-conflicts.md /
#                            fix-ci.md) overriding the bundled
#                            .vibe/skills/merge-bot/references/ (missing files
#                            fall back to the bundled ones)
#   MERGE_BOT_NOTIFY         Optional alert when a PR is un-queued for human
#                            intervention: 1 (macOS Notification / notify-send),
#                            bell (terminal BEL), or 0 (default: off)
#   BUILDKITE_API_TOKEN      Optional Buildkite API token (`read_builds` scope;
#                            also read from MERGE_BOT_BUILDKITE_TOKEN or
#                            ~/.config/bk.yaml). When set, pending Buildkite
#                            builds show live per-job counts (`14/34 jobs`);
#                            otherwise they show `bk #<num> <elapsed>/~<est>`.
#   --no-remote-lock     Disable the shared remote CAS leader lease on
#                        refs/notes/merge-bot-lock (MERGE_BOT_REMOTE_LOCK=0)
#   -h, --help           Show this help
#
# Exit codes: 0 ok/merged, 1 usage error, 10 conflicts or non-trivial skip,
#   11 not processable/closed, 12 required CI failed, 13 wait timeout,
#   14 auto-merge off, 15 staled while waiting (re-rebase), 16 remote lease lost
#
# When run from a clone of the repo, the bot reuses that checkout and works in
# git worktrees (registered under .git/worktrees — the checkout's working tree
# is never touched); otherwise it keeps a dedicated clone under --state-dir.
# All other state (worktrees, lock, logs) lives under --state-dir, outside the
# repo. The bot never pushes anywhere but the PR's head branch (in the base
# repo, or the fork when it allows maintainer edits), always with
# --force-with-lease.
#
# See HACKING.md ("Merge bot") and .vibe/skills/merge-bot/SKILL.md.
#
set -euo pipefail

# macOS shells often inherit a tiny soft open-file limit (256), which causes
# Vibe fixer sub-agents to hit `[Errno 24] Too many open files` (EMFILE).
# Raise the soft limit up to 4096 (clamped to the hard limit) on startup.
raise_nofile_limit() {
    local cur hard target=4096
    cur=$(ulimit -Sn 2>/dev/null || echo 0)
    [[ "$cur" =~ ^[0-9]+$ ]] || return 0
    [ "$cur" -ge "$target" ] && return 0
    hard=$(ulimit -Hn 2>/dev/null || echo unlimited)
    if [[ "$hard" =~ ^[0-9]+$ ]] && [ "$hard" -lt "$target" ]; then
        target=$hard
    fi
    ulimit -Sn "$target" 2>/dev/null || true
}
raise_nofile_limit

# The TUI draws box-drawing (multibyte) characters; in the C locale bash string
# ops are byte-based and would mangle them, so switch to C.UTF-8 when the
# current locale is not UTF-8 and the locale exists.
case "${LC_ALL:-${LC_CTYPE:-${LANG:-}}}" in
    *[Uu][Tt][Ff]*8* | *UTF8* | *utf8*) : ;;
    *)
        if locale -a 2>/dev/null | grep -qi '^C\.UTF-8$'; then
            export LC_ALL=C.UTF-8
        fi
        ;;
esac

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

REPO=${MERGE_BOT_REPO:-}
REPO_DIR="" # set when cwd is already a checkout of REPO (reuse it via worktrees)
CLONE="" # set by ensure_clone
STATE_DIR=${MERGE_BOT_STATE_DIR:-} # empty -> derived from repo name in resolve_repo
STATE_DIR_EXPLICIT=${MERGE_BOT_STATE_DIR:+1}
REFERENCES_DIR=${MERGE_BOT_REFERENCES_DIR:-} # empty -> bundled .vibe/skills/merge-bot/references
POLL_SECONDS=${MERGE_BOT_POLL_SECONDS:-60}
CI_TIMEOUT=${MERGE_BOT_CI_TIMEOUT:-7200}
MERGE_WAIT=${MERGE_BOT_MERGE_WAIT:-900} # green+up-to-date PRs merge almost immediately
CI_FIX_ATTEMPTS=${MERGE_BOT_CI_FIX_ATTEMPTS:-2}
REBASE_ATTEMPTS=${MERGE_BOT_REBASE_ATTEMPTS:-3} # re-rebase when staled while waiting
AGENT_CMD=${MERGE_BOT_AGENT_CMD:-}
DRY_RUN=${MERGE_BOT_DRY_RUN:-0}
SKIP_LABELS=${MERGE_BOT_SKIP_LABELS:-}
QUEUE_LABEL=${MERGE_BOT_QUEUE_LABEL:-merge-queue}
NOTIFY=${MERGE_BOT_NOTIFY:-0}
DEPENDABOT_INTERVAL=${MERGE_BOT_DEPENDABOT_INTERVAL:-1800} # seconds between daemon Dependabot watch passes (0 = disabled)
DEPENDABOT_FIX_ALERTS=${MERGE_BOT_DEPENDABOT_FIX_ALERTS:-1} # 1 = auto-open security-bump PRs for uncovered Dependabot alerts in `dependabot run`
DEPENDABOT_ALERT_LIMIT=${MERGE_BOT_DEPENDABOT_ALERT_LIMIT:-1} # max uncovered manifest groups to open PRs for per `dependabot run` pass
DEPENDABOT_REVIEW_MARKER='AI-generated review by Mistral Vibe'
DEPENDABOT_REVIEW_SIGNATURE='-- AI-generated review by Mistral Vibe; model version not pinned in this session.'
MAIN_CI_CHECK_INTERVAL=${MERGE_BOT_MAIN_CI_CHECK_INTERVAL:-120} # seconds between proactive main-branch CI health checks (0 = disabled)
MAIN_CI_AUTO_FIX=${MERGE_BOT_MAIN_CI_AUTO_FIX:-1} # 1 = auto-spawn fix-main-ci.md once per broken main SHA; 0 = gate-only
BASE_BRANCH=main
PUSH_SETTLE_SECONDS=${MERGE_BOT_PUSH_SETTLE_SECONDS:-15} # grace window for GitHub to recompute mergeability after a push
HEAD_APPEAR_GRACE=${MERGE_BOT_HEAD_APPEAR_GRACE:-60} # max seconds to wait for a pushed head before assuming an external push superseded it
RETRY_SETTLE_SECONDS=${MERGE_BOT_RETRY_SETTLE_SECONDS:-60} # grace window after retrying failed Buildkite jobs before status flips PENDING
REMOTE_LOCK=${MERGE_BOT_REMOTE_LOCK:-1} # 1 = atomic remote CAS leader lease on $REMOTE_LOCK_REF (multi-user safe)
REMOTE_LOCK_REF=${MERGE_BOT_REMOTE_LOCK_REF:-refs/notes/merge-bot-lock}
LEASE_TTL=${MERGE_BOT_LEASE_TTL:-180} # seconds before an unrenewed remote lease expires for automatic failover
LEASE_RENEW_SECONDS=${MERGE_BOT_LEASE_RENEW:-45} # background heartbeat renewal cadence (< LEASE_TTL / 3)
# Branch protection on main requires the Buildkite commit status context
# (`buildkite/skip` on mistralai/skip, `buildkite/skjs` on mistralai/skjs).
# Red-CI detection inspects all `buildkite/*` StatusContexts (plus legacy
# `ci/circleci:*` contexts for backwards compatibility) and any CheckRuns.

EXIT_CONFLICT=10
EXIT_NOT_READY=11
EXIT_CI_FAILED=12
EXIT_TIMEOUT=13
EXIT_AUTO_OFF=14
EXIT_STALE=15 # PR went BEHIND again while we waited (main moved) -> re-rebase
EXIT_LEASE_LOST=16 # another merge-bot instance took over the remote lease -> yield to standby
EXIT_MAIN_BROKEN=17 # CI fixer determined main CI is broken unrelated to the PR -> gate affected PRs

# Rebase rewrites commits; signing may need a keyring/agent that is
# unavailable headless, so never sign bot-created commits.
GIT_SIGN_OPTS=(-c commit.gpgsign=false -c tag.gpgsign=false)

# Default fixer: headless Vibe run with the skill's brief (tokens substituted
# by make_prompt/run_fixer). The session runs with cwd in FIXER_HOME (a
# non-git scratch dir) and the PR worktree added via --add-dir, so the fixer
# session is grouped under its own folder in the Vibe sessions list instead of
# the repo's project; the prompt tells the agent to `cd __WORKTREE__`.
DEFAULT_AGENT_CMD='vibe --workdir __FIXER_HOME__ --add-dir __WORKTREE__ --prompt-file __PROMPT__ --output-dir __STATE_DIR__/agent-runs/pr-__PR__ --approval-policy auto-approve --trust --max-turns 120 --time-limit 3600'

# ANSI palette for the TUI (`watch`); empty when NO_COLOR is set or stdout is
# not a terminal, so plain `board` output stays clean.
if [ -n "${NO_COLOR:-}" ] || [ ! -t 1 ]; then
    C_RESET="" C_BOLD="" C_DIM="" C_REV="" C_RED="" C_GREEN="" C_YELLOW="" C_BLUE="" C_CYAN=""
else
    C_RESET=$'\033[0m' C_BOLD=$'\033[1m' C_DIM=$'\033[2m' C_REV=$'\033[7m'
    C_RED=$'\033[31m' C_GREEN=$'\033[32m' C_YELLOW=$'\033[33m'
    C_BLUE=$'\033[34m' C_CYAN=$'\033[36m'
fi

die() { echo "error: $*" >&2; exit 1; }
usage() { sed -n '3,/^set -euo pipefail/{/^set -euo pipefail/d;s/^#\{0,1\} \{0,1\}//;p;}' "$0"; }

LOG_FILE=""
LOG_STDERR_IS_FILE=0
init_log_file() { # detect when stderr is already redirected to $LOG_FILE so log() never duplicates lines
    LOG_STDERR_IS_FILE=0
    if [ "${MERGE_BOT_STDERR_IS_LOG:-0}" = "1" ]; then
        LOG_STDERR_IS_FILE=1
        return 0
    fi
    if [ -n "$LOG_FILE" ] && [ -e "$LOG_FILE" ] && command -v perl >/dev/null 2>&1; then
        if perl -e 'my @a=stat(STDERR); my @b=stat($ARGV[0]); exit((@a && @b && $a[0]==$b[0] && $a[1]==$b[1]) ? 0 : 1)' "$LOG_FILE"; then
            LOG_STDERR_IS_FILE=1
        fi
    fi
}
log() {
    local line
    line="[$(date -u +%Y-%m-%dT%H:%M:%SZ)] $*"
    echo "$line" >&2
    if [ -n "$LOG_FILE" ] && [ "$LOG_STDERR_IS_FILE" != "1" ]; then
        echo "$line" >>"$LOG_FILE"
    fi
}

rotate_log_if_large() { # keep the log bounded (~2 MiB -> rotate once to .log.1)
    [ -n "$LOG_FILE" ] && [ -f "$LOG_FILE" ] || return 0
    local sz
    sz=$(wc -c <"$LOG_FILE" 2>/dev/null | tr -d ' ' || echo 0)
    if [ "${sz:-0}" -gt 2097152 ]; then
        mv -f "$LOG_FILE" "${LOG_FILE}.1" 2>/dev/null || true
    fi
}

parse_repo_url() { # echoes OWNER/REPO for a github remote url, or empty
    printf '%s' "$1" | sed -E 's#^(https?://|git@)github\.com[:/]##; s#\.git$##'
}

resolve_repo() {
    if [ -z "$REPO" ]; then
        local url
        url=$(git remote get-url origin 2>/dev/null) ||
            die "MERGE_BOT_REPO not set and no git origin in cwd (use --repo OWNER/REPO)"
        REPO=$(parse_repo_url "$url")
        case "$REPO" in
            */*) ;;
            *) die "cannot parse OWNER/REPO from origin url: $url" ;;
        esac
    fi
    # Default state dir is per-repo: ~/.cache/<repo>-merge-bot (e.g.
    # ~/.cache/skip-merge-bot for mistralai/skip, ~/.cache/skjs-merge-bot for
    # mistralai/skjs) unless --state-dir / MERGE_BOT_STATE_DIR said otherwise.
    if [ -z "$STATE_DIR_EXPLICIT" ] && [ -z "$STATE_DIR" ]; then
        STATE_DIR=${XDG_CACHE_HOME:-$HOME/.cache}/$(printf '%s' "${REPO##*/}" | tr '[:upper:]' '[:lower:]')-merge-bot
    fi
    # If the current directory is already a checkout of REPO, reuse it: the
    # bot then works in git worktrees (registered under .git/worktrees, never
    # touching the checkout's working tree) instead of making a second clone.
    if [ -z "$REPO_DIR" ] && git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        local top common url
        top=$(git rev-parse --show-toplevel 2>/dev/null || true)
        common=$(git rev-parse --git-common-dir 2>/dev/null || true)
        if [ -n "$top" ] && [ -n "$common" ]; then
            case "$common" in
                "$top/.git") REPO_DIR=$top ;;
                *) REPO_DIR=$(cd "$common/.." 2>/dev/null && pwd) ;;
            esac
            url=$(git -C "$REPO_DIR" remote get-url origin 2>/dev/null || true)
            if [ "$(parse_repo_url "$url")" != "$REPO" ]; then REPO_DIR=""; fi
        fi
    fi
}

GH_BIN=${MERGE_BOT_GH_BIN:-gh}
GH_RETRIES=${MERGE_BOT_GH_RETRIES:-3}
GH_RETRY_BASE_SLEEP=${MERGE_BOT_GH_RETRY_BASE_SLEEP:-2}

gh_is_transient_err() { # $1 = stderr text; rc 0 iff retryable 5xx / network failure
    grep -qiE 'HTTP 50[0234]\b|50[0234] (Internal Server Error|Bad Gateway|Service Unavailable|Gateway Timeout)|error connecting to|connection reset|TLS handshake timeout|unexpected EOF|i/o timeout|temporarily unavailable' <<<"$1"
}

gh_retry() { # runs $GH_BIN "$@" with short exponential backoff on transient 5xx / network errors
    local attempt=1 rc=0 errfile errtxt delay
    errfile=$(mktemp)
    while :; do
        rc=0
        "$GH_BIN" "$@" 2>"$errfile" || rc=$?
        if [ "$rc" -eq 0 ]; then
            [ -s "$errfile" ] && cat "$errfile" >&2
            rm -f "$errfile"
            return 0
        fi
        errtxt=$(cat "$errfile" 2>/dev/null || true)
        if [ "$attempt" -lt "$GH_RETRIES" ] && gh_is_transient_err "$errtxt"; then
            delay=$((GH_RETRY_BASE_SLEEP * attempt))
            log "gh transient error (attempt $attempt/$GH_RETRIES; retrying in ${delay}s): $(head -n 1 "$errfile" 2>/dev/null || true)"
            [ "$delay" -gt 0 ] && sleep "$delay"
            attempt=$((attempt + 1))
            continue
        fi
        [ -s "$errfile" ] && cat "$errfile" >&2
        rm -f "$errfile"
        return "$rc"
    done
}

ghw() { gh_retry -R "$REPO" "$@"; }
gha() { gh_retry api "$@"; } # gh api takes no -R; endpoints carry repos/$REPO explicitly

acquire_lock() {
    # Portable single-instance lock (flock is not available on macOS):
    # an atomic mkdir lockdir with the holder's pid; stale locks of dead pids
    # are reclaimed. Re-entrant within one process (subshells share $$), so
    # run -> process -> prepare/push can all call it.
    mkdir -p "$STATE_DIR"
    local lockdir="$STATE_DIR/lock.d"
    if [ -d "$lockdir" ] && [ "$(cat "$lockdir/pid" 2>/dev/null || true)" = "$$" ]; then
        return 0
    fi
    if ! mkdir "$lockdir" 2>/dev/null; then
        local pid
        pid=$(cat "$lockdir/pid" 2>/dev/null || true)
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            die "another merge-bot instance (pid $pid) holds $lockdir (state-dir: $STATE_DIR)"
        fi
        log "reclaiming stale lock (pid ${pid:-unknown} is gone)"
        rm -rf "$lockdir"
        mkdir "$lockdir" || die "cannot acquire lock $lockdir"
    fi
    echo $$ >"$lockdir/pid"
    trap 'rc=$?; if [ "${IN_HEADLESS_RUN:-0}" = "1" ] && [ "$rc" -ne 0 ]; then log "merge-bot daemon exiting (rc=$rc)"; fi; if [ "$(cat "'"$lockdir"'/pid" 2>/dev/null || true)" = "$$" ]; then if [ "${SELF_UPDATING:-0}" != "1" ]; then remote_lease_heartbeat_stop; remote_lease_release; fi; rm -rf "'"$lockdir"'" "'"$STATE_DIR"'/current-action" "'"$STATE_DIR"'/remote-lease-peer.json"; fi' EXIT
}

set_bot_action() { # [--keep-ts] $1 = short human-readable status of what the running bot is doing right now
    [ -n "$STATE_DIR" ] || return 0
    local keep_ts=0 ts="" cur_raw
    if [ "${1:-}" = "--keep-ts" ]; then
        keep_ts=1
        shift
    fi
    if [ "$keep_ts" = "1" ] && [ -f "$STATE_DIR/current-action" ]; then
        cur_raw=$(head -n 1 "$STATE_DIR/current-action" 2>/dev/null || true)
        if [[ "$cur_raw" == *$'\t'* ]]; then
            ts=${cur_raw%%$'\t'*}
        fi
    fi
    [[ "$ts" =~ ^[0-9]+$ ]] || ts=$(date +%s)
    if printf '%s\t%s\n' "$ts" "$1" >"$STATE_DIR/current-action.tmp.$$" 2>/dev/null; then
        mv -f "$STATE_DIR/current-action.tmp.$$" "$STATE_DIR/current-action" 2>/dev/null || true
    fi
}

is_paused() { [ -n "${STATE_DIR:-}" ] && [ -f "$STATE_DIR/paused" ]; }

cmd_pause() {
    resolve_repo
    mkdir -p "$STATE_DIR"
    date -u +%Y-%m-%dT%H:%M:%SZ >"$STATE_DIR/paused"
    log "merge-bot paused (will finish current PR, then hold)"
}

cmd_resume() {
    resolve_repo
    rm -f "$STATE_DIR/paused"
    log "merge-bot resumed"
}

main_broken_json() { # echoes JSON object from $STATE_DIR/main-broken.json, or "null"
    local f="${STATE_DIR:-}/main-broken.json"
    if [ -n "${STATE_DIR:-}" ] && [ -f "$f" ]; then
        jq -ce 'if type == "object" then . else error end' "$f" 2>/dev/null && return 0
    fi
    printf 'null\n'
}

set_main_broken() { # $1=fix_pr(num or empty) $2=scope(default "*") $3=reason [$4=trigger_pr] [$5=main_sha] [$6=source]
    local fix_pr=${1:-} scope=${2:-*} reason=${3:-"main CI broken"} trigger_pr=${4:-} main_sha=${5:-} source=${6:-}
    [ -n "${STATE_DIR:-}" ] || return 0
    mkdir -p "$STATE_DIR"
    [ -n "$scope" ] || scope="*"
    local prev retry_json="[]" fix_pr_json="null" trig_json="null" now_iso
    prev=$(main_broken_json)
    if [ "$prev" != "null" ]; then
        retry_json=$(jq -c '.retry_prs // []' <<<"$prev" 2>/dev/null || echo '[]')
        if [ -z "$fix_pr" ]; then
            fix_pr=$(jq -r '.fix_pr // ""' <<<"$prev" 2>/dev/null || true)
        fi
        if [ -z "$main_sha" ]; then
            main_sha=$(jq -r '.main_sha // ""' <<<"$prev" 2>/dev/null || true)
        fi
        if [ -z "$source" ]; then
            source=$(jq -r '.source // ""' <<<"$prev" 2>/dev/null || true)
        fi
    fi
    [ -n "$source" ] || source="pr-fixer"
    if [[ "$fix_pr" =~ ^[0-9]+$ ]]; then fix_pr_json=$fix_pr; fi
    if [[ "$trigger_pr" =~ ^[0-9]+$ ]]; then
        trig_json=$trigger_pr
        retry_json=$(jq -c --argjson n "$trigger_pr" '(. + [$n]) | unique | sort' <<<"$retry_json" 2>/dev/null || echo "[$trigger_pr]")
    fi
    now_iso=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    local tmpf="$STATE_DIR/main-broken.json.tmp.$$"
    if jq -nc \
        --arg since "$now_iso" \
        --arg main_sha "$main_sha" \
        --argjson fix_pr "$fix_pr_json" \
        --arg scope "$scope" \
        --arg reason "$reason" \
        --arg source "$source" \
        --argjson trigger_pr "$trig_json" \
        --argjson retry_prs "$retry_json" \
        '{since:$since, main_sha:$main_sha, fix_pr:$fix_pr, scope:$scope, reason:$reason, source:$source, trigger_pr:$trigger_pr, retry_prs:$retry_prs}' \
        >"$tmpf" 2>/dev/null; then
        mv -f "$tmpf" "$STATE_DIR/main-broken.json" 2>/dev/null || rm -f "$tmpf"
    else
        rm -f "$tmpf"
    fi
}

requeue_main_broken_prs() { # $1=json array of PR numbers held during main-broken
    local prs_json=${1:-'[]'} n pj st is_q has_ql
    [ -n "$QUEUE_LABEL" ] || return 0
    while IFS= read -r n; do
        [[ "$n" =~ ^[0-9]+$ ]] || continue
        if [ "$DRY_RUN" = "1" ]; then
            log "DRY-RUN: would re-queue PR #$n via '$QUEUE_LABEL' after main-broken cleared"
            continue
        fi
        pj=$(ghw pr view "$n" --json state,autoMergeRequest,labels,statusCheckRollup 2>>"$LOG_FILE" || true)
        [ -n "$pj" ] || continue
        st=$(jq -r '.state // ""' <<<"$pj" 2>/dev/null || true)
        [ "$st" = "OPEN" ] || continue
        is_q=$(jq -r --arg ql "$QUEUE_LABEL" '(.autoMergeRequest != null) or (([.labels[]?.name // ""] | index($ql)) != null)' <<<"$pj" 2>/dev/null || echo false)
        [ "$is_q" = "true" ] || continue
        has_ql=$(jq -r --arg ql "$QUEUE_LABEL" '([.labels[]?.name // ""] | index($ql)) != null' <<<"$pj" 2>/dev/null || echo false)
        if [ "$has_ql" != "true" ]; then
            if ghw pr edit "$n" --add-label "$QUEUE_LABEL" >/dev/null 2>>"$LOG_FILE"; then
                log "main-broken cleared: re-queued PR #$n via '$QUEUE_LABEL'"
            else
                log "main-broken cleared: failed to re-queue PR #$n via '$QUEUE_LABEL'"
            fi
        fi
    done < <(jq -r '.[]' <<<"$prs_json" 2>/dev/null)
}

clear_main_broken() { # [--requeue]
    local requeue=0
    [ "${1:-}" = "--requeue" ] && requeue=1
    local prev retry_json="[]"
    prev=$(main_broken_json)
    if [ "$prev" != "null" ]; then
        retry_json=$(jq -c '.retry_prs // []' <<<"$prev" 2>/dev/null || echo '[]')
    fi
    rm -f "${STATE_DIR:-}/main-broken.json"
    if [ "$requeue" = "1" ] && [ "$retry_json" != "[]" ]; then
        requeue_main_broken_prs "$retry_json"
    fi
}

maybe_clear_main_broken() { # check if the main-broken fix PR merged (or main advanced, or main-ci recovered) and clear gate
    local mb fix_pr main_sha source st cur_sha
    mb=$(main_broken_json)
    [ "$mb" != "null" ] || return 0
    fix_pr=$(jq -r '.fix_pr // ""' <<<"$mb" 2>/dev/null || true)
    main_sha=$(jq -r '.main_sha // ""' <<<"$mb" 2>/dev/null || true)
    source=$(jq -r '.source // ""' <<<"$mb" 2>/dev/null || true)
    if [ -n "$fix_pr" ]; then
        st=$(ghw pr view "$fix_pr" --json state --jq .state 2>>"$LOG_FILE" || true)
        if [ "$st" = "MERGED" ]; then
            log "main-broken gate cleared: fix PR #$fix_pr merged into $BASE_BRANCH"
            clear_main_broken --requeue
            return 0
        fi
        if [ "$st" = "CLOSED" ] && [ -n "$main_sha" ]; then
            cur_sha=$(gha "repos/$REPO/git/ref/heads/$BASE_BRANCH" --jq .object.sha 2>>"$LOG_FILE" || true)
            if [ -n "$cur_sha" ] && [ "$cur_sha" != "$main_sha" ]; then
                log "main-broken gate cleared: fix PR #$fix_pr closed and $BASE_BRANCH advanced ($main_sha -> $cur_sha)"
                clear_main_broken --requeue
                return 0
            fi
        fi
        return 0
    fi
    if [ -n "$main_sha" ]; then
        cur_sha=$(gha "repos/$REPO/git/ref/heads/$BASE_BRANCH" --jq .object.sha 2>>"$LOG_FILE" || true)
        if [ -n "$cur_sha" ] && [ "$cur_sha" != "$main_sha" ]; then
            log "main-broken gate cleared: $BASE_BRANCH advanced ($main_sha -> $cur_sha)"
            clear_main_broken --requeue
            return 0
        fi
        # Only auto-clear on the same SHA when the gate came from red main CI
        # itself (e.g. a retried Buildkite job on main turned green). Do NOT
        # clear a pr-fixer gate here because some repos run 0 steps on main.
        if [ "$source" = "main-ci" ] && [ -n "$cur_sha" ] && [ "$cur_sha" = "$main_sha" ]; then
            local mci mstate
            mci=$(main_ci_status_json "$BASE_BRANCH" 2>/dev/null || true)
            mstate=$(jq -r '.state // ""' <<<"$mci" 2>/dev/null || true)
            if [ "$mstate" = "green" ]; then
                log "main-broken gate cleared: $BASE_BRANCH CI recovered to green on ${cur_sha:0:9}"
                clear_main_broken --requeue
                return 0
            fi
        fi
    fi
}

main_ci_status_json() { # [$1=ref (default $BASE_BRANCH)] -> echoes {sha, state, failed, pending, passed_count}
    resolve_repo
    local ref=${1:-$BASE_BRANCH} st_raw cr_raw
    st_raw=$(gha "repos/$REPO/commits/$ref/status" 2>>"$LOG_FILE" || true)
    if [ -z "$st_raw" ] || ! jq -e 'type == "object" and has("sha")' <<<"$st_raw" >/dev/null 2>&1; then
        printf '{"sha":"","state":"none","failed":[],"pending":[],"passed_count":0}\n'
        return 1
    fi
    cr_raw=$(gha "repos/$REPO/commits/$ref/check-runs?per_page=100" 2>/dev/null || echo '{"check_runs":[]}')
    if [ -z "$cr_raw" ] || ! jq -e 'type == "object"' <<<"$cr_raw" >/dev/null 2>&1; then
        cr_raw='{"check_runs":[]}'
    fi
    jq -nc --argjson st "$st_raw" --argjson cr "$cr_raw" "$JQ_MAIN_CI_STATUS"
}

main_fix_already_attempted() { # $1=main_sha — rc 0 iff main-CI fixer already ran for this SHA
    local sha=$1 f="${STATE_DIR:-}/main-fix-attempted"
    [ -n "$sha" ] && [ -n "${STATE_DIR:-}" ] && [ -f "$f" ] && grep -Fxq "$sha" "$f" 2>/dev/null
}

mark_main_fix_attempted() { # $1=main_sha — record SHA in rolling $STATE_DIR/main-fix-attempted
    local sha=$1 f="${STATE_DIR:-}/main-fix-attempted"
    [ -n "$sha" ] && [ -n "${STATE_DIR:-}" ] || return 0
    mkdir -p "$STATE_DIR"
    if ! grep -Fxq "$sha" "$f" 2>/dev/null; then
        printf '%s\n' "$sha" >>"$f" 2>/dev/null || true
    fi
    local nlines
    nlines=$(wc -l <"$f" 2>/dev/null | tr -d ' ' || echo 0)
    if [ "${nlines:-0}" -gt 200 ]; then
        if tail -n 100 "$f" >"$f.tmp.$$" 2>/dev/null; then
            mv -f "$f.tmp.$$" "$f" 2>/dev/null || rm -f "$f.tmp.$$"
        else
            rm -f "$f.tmp.$$"
        fi
    fi
}

MAIN_FIXER_OUTCOME=""
MAIN_FIXER_REASON=""
MAIN_FIXER_PR=""
MAIN_FIXER_ISSUE=""
MAIN_FIXER_SCOPE="*"

parse_main_fixer_verdict() { # $1=verdict_file [$2=fallback]; sets MAIN_FIXER_OUTCOME (fixed|retried|retry|unfixable), MAIN_FIXER_REASON, MAIN_FIXER_PR, MAIN_FIXER_ISSUE, MAIN_FIXER_SCOPE
    local vfile=$1 fallback=${2:-"no verdict written by main-CI fixer"} line=""
    MAIN_FIXER_OUTCOME="unfixable"
    MAIN_FIXER_REASON=$fallback
    MAIN_FIXER_PR=""
    MAIN_FIXER_ISSUE=""
    MAIN_FIXER_SCOPE="*"
    if [ -f "$vfile" ]; then
        line=$(head -n 1 "$vfile" 2>/dev/null | tr -d '\r' | sed -E 's/^[[:space:]]+//; s/[[:space:]]+$//' || true)
    fi
    local re_pr='(^|[[:space:](])pr=#?([0-9]+)'
    local re_pr_url='/pull/([0-9]+)'
    local re_issue='(^|[[:space:](])issue=#?([0-9]+)'
    local re_issue_url='/issues/([0-9]+)'
    local re_scope='(^|[[:space:](])scope=([^[:space:])]+)'
    case "$line" in
        FIXED | FIXED[[:space:]:-]*)
            MAIN_FIXER_OUTCOME="fixed"
            MAIN_FIXER_REASON=${line#FIXED}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#*:}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#"${MAIN_FIXER_REASON%%[![:space:]]*}"}
            ;;
        RETRIED | RETRIED[[:space:]:-]*)
            MAIN_FIXER_OUTCOME="retried"
            MAIN_FIXER_REASON=${line#RETRIED}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#*:}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#"${MAIN_FIXER_REASON%%[![:space:]]*}"}
            ;;
        RETRY | RETRY[[:space:]:-]*)
            MAIN_FIXER_OUTCOME="retry"
            MAIN_FIXER_REASON=${line#RETRY}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#*:}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#"${MAIN_FIXER_REASON%%[![:space:]]*}"}
            ;;
        UNFIXABLE | UNFIXABLE[[:space:]:-]*)
            MAIN_FIXER_OUTCOME="unfixable"
            MAIN_FIXER_REASON=${line#UNFIXABLE}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#*:}
            MAIN_FIXER_REASON=${MAIN_FIXER_REASON#"${MAIN_FIXER_REASON%%[![:space:]]*}"}
            ;;
        *)
            MAIN_FIXER_OUTCOME="unfixable"
            [ -n "$line" ] && MAIN_FIXER_REASON=$line
            ;;
    esac
    if [[ "$MAIN_FIXER_REASON" =~ $re_pr ]]; then
        MAIN_FIXER_PR="${BASH_REMATCH[2]}"
    elif [[ "$MAIN_FIXER_REASON" =~ $re_pr_url ]]; then
        MAIN_FIXER_PR="${BASH_REMATCH[1]}"
    fi
    if [[ "$MAIN_FIXER_REASON" =~ $re_issue ]]; then
        MAIN_FIXER_ISSUE="${BASH_REMATCH[2]}"
    elif [[ "$MAIN_FIXER_REASON" =~ $re_issue_url ]]; then
        MAIN_FIXER_ISSUE="${BASH_REMATCH[1]}"
    fi
    if [[ "$MAIN_FIXER_REASON" =~ $re_scope ]]; then
        MAIN_FIXER_SCOPE="${BASH_REMATCH[2]}"
    fi
}

run_main_ci_fixer() { # $1=main_sha $2=failed_checks_text [$3=force(0|1)] — diagnose broken main CI and open a reviewable fix PR
    local main_sha=$1 failed_text=${2:-"CI failed on $BASE_BRANCH"} force=${3:-0}
    resolve_repo
    [ -n "$main_sha" ] || return 1
    if [ "$force" != "1" ] && main_fix_already_attempted "$main_sha"; then
        log "main-ci: already ran fixer for $BASE_BRANCH@${main_sha:0:9}; skipping (use 'fix-main --force' to retry)"
        return 0
    fi
    local ref_file=""
    if [ -n "$REFERENCES_DIR" ] && [ -f "$REFERENCES_DIR/fix-main-ci.md" ]; then
        ref_file="$REFERENCES_DIR/fix-main-ci.md"
    elif [ -f "$SCRIPT_DIR/../.vibe/skills/merge-bot/references/fix-main-ci.md" ]; then
        ref_file="$SCRIPT_DIR/../.vibe/skills/merge-bot/references/fix-main-ci.md"
    elif [ -n "${MERGE_BOT_SOURCE_REPO:-}" ] && [ -f "$MERGE_BOT_SOURCE_REPO/.vibe/skills/merge-bot/references/fix-main-ci.md" ]; then
        ref_file="$MERGE_BOT_SOURCE_REPO/.vibe/skills/merge-bot/references/fix-main-ci.md"
    else
        log "main-ci: fix-main-ci.md reference not found; cannot diagnose $BASE_BRANCH@${main_sha:0:9}"
        return 1
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would spawn main-CI fixer for $BASE_BRANCH@${main_sha:0:9} ($failed_text)"
        return 0
    fi
    ensure_clone
    remote_lease_guard "fix broken $BASE_BRANCH@${main_sha:0:9}" || return $?
    local cmd="$AGENT_CMD"
    if [ -z "$cmd" ]; then
        command -v vibe >/dev/null 2>&1 || {
            log "main-ci: no fixer agent available (vibe not on PATH; set MERGE_BOT_AGENT_CMD)"
            return 1
        }
        cmd="$DEFAULT_AGENT_CMD"
    fi
    mark_main_fix_attempted "$main_sha"
    mkdir -p "$STATE_DIR/prompts" "$STATE_DIR/verdicts" "$STATE_DIR/agent-runs" "$STATE_DIR/work" "$STATE_DIR/fixer-home"
    local short_sha="${main_sha:0:12}" ts wt prompt_file verdict_file fixer_home
    ts=$(date +%s)
    wt="$STATE_DIR/work/main-fix-${short_sha}"
    prompt_file="$STATE_DIR/prompts/fix-main-${short_sha}-${ts}.md"
    verdict_file="$STATE_DIR/verdicts/main-ci-${short_sha}.txt"
    fixer_home="$STATE_DIR/fixer-home"
    rm -f "$verdict_file"
    git -C "$CLONE" fetch --quiet origin "$BASE_BRANCH" 2>>"$LOG_FILE" || {
        log "main-ci: git fetch origin $BASE_BRANCH failed"
        return 1
    }
    git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || true
    rm -rf "$wt"
    git -C "$CLONE" worktree add -q --detach "$wt" "origin/$BASE_BRANCH" 2>>"$LOG_FILE" || {
        log "main-ci: failed to create worktree $wt at origin/$BASE_BRANCH"
        return 1
    }
    python3 - "$ref_file" "$prompt_file" "$REPO" "$BASE_BRANCH" "$main_sha" "$wt" "$failed_text" "$verdict_file" <<'PYEOF'
import sys
src, dst, repo, base, sha, wt, failed, vf = sys.argv[1:]
text = open(src).read()
for k, v in [
    ("__REPO__", repo), ("__BASE__", base), ("__MAIN_SHA__", sha),
    ("__WORKTREE__", wt), ("__FAILED_CHECKS__", failed),
    ("__VERDICT_FILE__", vf),
]:
    text = text.replace(k, v)
open(dst, "w").write(text)
PYEOF
    cmd=${cmd//__FIXER_HOME__/$fixer_home}
    cmd=${cmd//__WORKTREE__/$wt}
    cmd=${cmd//__PROMPT__/$prompt_file}
    cmd=${cmd//__STATE_DIR__/$STATE_DIR}
    cmd=${cmd//__PR__/main-$short_sha}
    log "main-ci: spawning fixer agent for broken $BASE_BRANCH@${main_sha:0:9}"
    set_bot_action "fixing broken $BASE_BRANCH CI (${main_sha:0:9})"
    local arc=0
    bash -c "$cmd" >>"$LOG_FILE" 2>&1 || arc=$?
    git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
    parse_main_fixer_verdict "$verdict_file" "agent exit=$arc"
    log "main-ci: fixer finished (rc=$arc outcome=$MAIN_FIXER_OUTCOME pr=${MAIN_FIXER_PR:-none} issue=${MAIN_FIXER_ISSUE:-none} scope=$MAIN_FIXER_SCOPE): $MAIN_FIXER_REASON"
    case "$MAIN_FIXER_OUTCOME" in
        fixed)
            set_main_broken "$MAIN_FIXER_PR" "$MAIN_FIXER_SCOPE" "$MAIN_FIXER_REASON" "" "$main_sha"
            notify_human "merge-bot ($REPO)" "main CI broken — opened fix PR #${MAIN_FIXER_PR:-?} (scope=$MAIN_FIXER_SCOPE)"
            ;;
        retried)
            set_main_broken "" "$MAIN_FIXER_SCOPE" "retried failing $BASE_BRANCH CI job(s): $MAIN_FIXER_REASON" "" "$main_sha"
            ;;
        retry)
            local bk_url
            bk_url=$(printf '%s\n' "$failed_text" | grep -oE 'https://buildkite\.com/[^[:space:])]+' | head -n 1 || true)
            if [ -n "$bk_url" ] && retry_buildkite_build_url "$BASE_BRANCH@${main_sha:0:9}" "$bk_url"; then
                set_main_broken "" "$MAIN_FIXER_SCOPE" "retried failing $BASE_BRANCH CI job(s): $MAIN_FIXER_REASON" "" "$main_sha"
            else
                set_main_broken "" "$MAIN_FIXER_SCOPE" "transient failure on $BASE_BRANCH (retry failed): $MAIN_FIXER_REASON" "" "$main_sha"
            fi
            ;;
        *)
            local ureason="$MAIN_FIXER_REASON"
            if [ -n "$MAIN_FIXER_ISSUE" ] && [[ "$ureason" != *"#${MAIN_FIXER_ISSUE}"* ]]; then
                ureason="${ureason} (issue #${MAIN_FIXER_ISSUE})"
            fi
            set_main_broken "" "$MAIN_FIXER_SCOPE" "$ureason" "" "$main_sha"
            notify_human "merge-bot ($REPO)" "main CI broken (needs human fix, scope=$MAIN_FIXER_SCOPE): $ureason"
            ;;
    esac
    return 0
}

maybe_check_main_ci() { # proactively check $BASE_BRANCH CI health; gate & auto-fix when red
    [ "${MAIN_CI_CHECK_INTERVAL:-0}" -gt 0 ] || return 0
    local stamp_file="$STATE_DIR/main-ci-last-check" now_s last_s=0
    now_s=$(date +%s)
    if [ -f "$stamp_file" ]; then
        last_s=$(cat "$stamp_file" 2>/dev/null || echo 0)
        [[ "$last_s" =~ ^[0-9]+$ ]] || last_s=0
    fi
    if [ $((now_s - last_s)) -lt "$MAIN_CI_CHECK_INTERVAL" ]; then
        return 0
    fi
    mkdir -p "$STATE_DIR"
    printf '%s\n' "$now_s" >"$stamp_file" 2>/dev/null || true
    local mci sha state
    mci=$(main_ci_status_json "$BASE_BRANCH") || return 0
    sha=$(jq -r '.sha // ""' <<<"$mci")
    state=$(jq -r '.state // "none"' <<<"$mci")
    [ -n "$sha" ] && [ "$state" = "red" ] || return 0
    local failed_summary failed_lines mb cur_mb_sha cur_mb_fpr
    failed_summary=$(jq -r '[.failed[] | "\(.name): \(.description // "failed")\(if (.url // "") != "" then " (\(.url))" else "" end)"] | join("; ")' <<<"$mci")
    failed_lines=$(jq -r '.failed[] | "\(.name): \(.description // "failed") \(.url // "")"' <<<"$mci")
    mb=$(main_broken_json)
    cur_mb_sha=$(jq -r 'if . != null then (.main_sha // "") else "" end' <<<"$mb" 2>/dev/null || true)
    cur_mb_fpr=$(jq -r 'if . != null then (.fix_pr // "") else "" end' <<<"$mb" 2>/dev/null || true)
    if [ "$mb" = "null" ] || [ "$cur_mb_sha" != "$sha" ]; then
        log "main-ci: detected RED CI on $BASE_BRANCH@${sha:0:9}: $failed_summary"
        set_main_broken "" "*" "$failed_summary" "" "$sha" "main-ci"
        notify_human "merge-bot ($REPO)" "main CI is RED on ${sha:0:9}: $failed_summary"
        cur_mb_fpr=""
    fi
    if [ "${MAIN_CI_AUTO_FIX:-1}" = "1" ] && [ -z "$cur_mb_fpr" ] && ! main_fix_already_attempted "$sha"; then
        run_main_ci_fixer "$sha" "$failed_lines" || log "main-ci: fixer failed for $BASE_BRANCH@${sha:0:9}"
    fi
}

cmd_check_main() { # [--json] — inspect $BASE_BRANCH CI health and active main-broken gate
    local as_json=0
    while [ $# -gt 0 ]; do
        case "$1" in
            --json) as_json=1; shift ;;
            *) die "check-main: unknown argument: $1" ;;
        esac
    done
    resolve_repo
    local mci mb
    mci=$(main_ci_status_json "$BASE_BRANCH") || die "check-main: failed to query $REPO/$BASE_BRANCH status"
    mb=$(main_broken_json)
    if [ "$as_json" = "1" ]; then
        jq -n --argjson ci "$mci" --argjson gate "$mb" '{ci:$ci, main_broken:$gate}'
        return 0
    fi
    echo "$REPO ($BASE_BRANCH @ $(jq -r '.sha[0:9]' <<<"$mci")): CI=$(jq -r '.state' <<<"$mci") (passed=$(jq -r '.passed_count' <<<"$mci"), pending=$(jq '.pending | length' <<<"$mci"), failed=$(jq '.failed | length' <<<"$mci"))"
    jq -r '.failed[] | "  FAIL \(.name): \(.description // "failed") \(.url // "")"' <<<"$mci"
    if [ "$mb" != "null" ]; then
        echo "gate: ACTIVE (source=$(jq -r '.source // "?"' <<<"$mb"), scope=$(jq -r '.scope // "*"' <<<"$mb"), fix_pr=$(jq -r '.fix_pr // "none"' <<<"$mb")): $(jq -r '.reason // ""' <<<"$mb")"
    else
        echo "gate: clear"
    fi
}

cmd_fix_main() { # [--force] — diagnose broken $BASE_BRANCH CI and open a reviewable fix PR
    local force=0
    while [ $# -gt 0 ]; do
        case "$1" in
            --force) force=1; shift ;;
            *) die "fix-main: unknown argument: $1" ;;
        esac
    done
    resolve_repo
    local mci sha state failed_lines mb
    mci=$(main_ci_status_json "$BASE_BRANCH" 2>/dev/null || echo '{"sha":"","state":"none","failed":[]}')
    sha=$(jq -r '.sha // ""' <<<"$mci")
    state=$(jq -r '.state // "none"' <<<"$mci")
    mb=$(main_broken_json)
    if [ "$state" = "red" ]; then
        failed_lines=$(jq -r '.failed[] | "\(.name): \(.description // "failed") \(.url // "")"' <<<"$mci")
        if [ "$mb" = "null" ] && [ "$DRY_RUN" != "1" ]; then
            set_main_broken "" "*" "$failed_lines" "" "$sha" "main-ci"
        fi
        run_main_ci_fixer "$sha" "$failed_lines" "$force"
        return $?
    fi
    if [ "$mb" != "null" ]; then
        local mb_sha mb_reason
        mb_sha=$(jq -r '.main_sha // ""' <<<"$mb")
        [ -n "$mb_sha" ] || mb_sha=$sha
        mb_reason=$(jq -r '.reason // "main CI broken"' <<<"$mb")
        run_main_ci_fixer "$mb_sha" "$mb_reason" "$force"
        return $?
    fi
    log "fix-main: $BASE_BRANCH@${sha:0:9} CI is $state and no main-broken gate is active; nothing to fix"
    return 0
}

cmd_mark_main_broken() { # [--fix-pr N] [--scope SCOPE] [--trigger-pr N] <reason...>
    resolve_repo
    local fix_pr="" scope="*" trigger_pr="" main_sha=""
    while [ $# -gt 0 ]; do
        case "$1" in
            --fix-pr) [ $# -ge 2 ] || die "mark-main-broken: --fix-pr requires a PR number"; fix_pr=${2#\#}; shift 2 ;;
            --scope) [ $# -ge 2 ] || die "mark-main-broken: --scope requires a value"; scope=$2; shift 2 ;;
            --trigger-pr) [ $# -ge 2 ] || die "mark-main-broken: --trigger-pr requires a PR number"; trigger_pr=${2#\#}; shift 2 ;;
            *) break ;;
        esac
    done
    local reason="$*"
    [ -n "$reason" ] || reason="main CI broken"
    main_sha=$(gha "repos/$REPO/git/ref/heads/$BASE_BRANCH" --jq .object.sha 2>>"$LOG_FILE" || true)
    set_main_broken "$fix_pr" "$scope" "$reason" "$trigger_pr" "$main_sha" "manual"
    log "main-broken gate set: fix_pr=${fix_pr:-<none>} scope=$scope reason=$reason"
}

cmd_clear_main_broken() { # [--no-requeue]
    resolve_repo
    if [ "${1:-}" = "--no-requeue" ]; then
        clear_main_broken
    else
        clear_main_broken --requeue
    fi
    log "main-broken gate cleared manually"
}

# ---------------------------------------------------------------------------
# multi-user remote leader lease (atomic CAS on $REMOTE_LOCK_REF)
# ---------------------------------------------------------------------------
# Prevents duplicate rebases, fixer runs, and comments when multiple users run
# merge-bot concurrently on the same repository, without ever permanently
# blocking: clean stop/pause releases immediately, and a crashed or sleeping
# leader expires after $LEASE_TTL seconds so any standby instance takes over
# atomically via `git push --force-with-lease`.

LEASE_USER=""
LEASE_HOST=""
INSTANCE_ID=${MERGE_BOT_INSTANCE_ID:-}
LEASE_HEARTBEAT_PID=""
LEASE_SEEN_OID=""
LEASE_SEEN_AT=0
LEASE_LAST_CHANGED_AT=0

init_remote_lease_identity() {
    [ -n "$LEASE_USER" ] || LEASE_USER=${USER:-$(whoami 2>/dev/null || echo unknown)}
    [ -n "$LEASE_HOST" ] || LEASE_HOST=$(hostname -s 2>/dev/null || hostname 2>/dev/null || echo unknown)
    if [ -z "$INSTANCE_ID" ]; then
        INSTANCE_ID="${LEASE_USER}@${LEASE_HOST}:$$:$(date +%s):${RANDOM}"
    fi
}

remote_lease_read() { # echoes JSON: {present:false} or {present:true, oid, id, user, host, pid, updated_at, expires_at, ttl_s, action}; rc 2 on transport error
    local out oid body
    if ! out=$(git -C "$CLONE" ls-remote origin "$REMOTE_LOCK_REF" 2>/dev/null); then
        return 2
    fi
    oid=$(awk '{print $1; exit}' <<<"$out")
    if [ -z "$oid" ]; then
        printf '{"present":false}\n'
        return 0
    fi
    if ! git -C "$CLONE" cat-file -e "${oid}^{commit}" 2>/dev/null; then
        if ! git -C "$CLONE" fetch -q --no-tags origin "+${REMOTE_LOCK_REF}:refs/merge-bot/remote-lock" 2>/dev/null; then
            # Ref may have just been deleted between ls-remote and fetch; re-check once.
            out=$(git -C "$CLONE" ls-remote origin "$REMOTE_LOCK_REF" 2>/dev/null || true)
            if [ -z "$out" ]; then
                printf '{"present":false}\n'
                return 0
            fi
            return 2
        fi
    fi
    body=$(git -C "$CLONE" log -1 --format=%B "$oid" 2>/dev/null || true)
    if [ -n "$body" ] && jq -e 'type == "object"' <<<"$body" >/dev/null 2>&1; then
        jq -c --arg oid "$oid" '{
            present: true,
            oid: $oid,
            id: (.id // ""),
            user: (.user // "unknown"),
            host: (.host // "unknown"),
            pid: (.pid // 0),
            updated_at: (.updated_at // 0),
            expires_at: (.expires_at // 0),
            ttl_s: (.ttl_s // 180),
            action: (.action // "")
        }' <<<"$body"
    else
        # Malformed/corrupt commit body -> treat as expired so any instance can recover cleanly.
        jq -nc --arg oid "$oid" '{present:true, oid:$oid, id:"", user:"unknown", host:"unknown", pid:0, updated_at:0, expires_at:0, ttl_s:0, action:""}'
    fi
}

remote_lease_commit() { # $1=action -> echoes new orphan commit OID in $CLONE
    local act=$1 ttl=$LEASE_TTL now exp empty_tree payload
    init_remote_lease_identity
    now=$(date -u +%s)
    exp=$((now + ttl))
    empty_tree=$(git -C "$CLONE" hash-object -w -t tree /dev/null)
    payload=$(jq -nc \
        --arg id "$INSTANCE_ID" \
        --arg user "$LEASE_USER" \
        --arg host "$LEASE_HOST" \
        --argjson pid "$$" \
        --argjson updated_at "$now" \
        --argjson expires_at "$exp" \
        --argjson ttl_s "$ttl" \
        --arg action "$act" \
        '{id:$id, user:$user, host:$host, pid:$pid, updated_at:$updated_at, expires_at:$expires_at, ttl_s:$ttl_s, action:$action}')
    printf '%s\n' "$payload" | GIT_AUTHOR_NAME="merge-bot" GIT_AUTHOR_EMAIL="merge-bot@local" \
        GIT_COMMITTER_NAME="merge-bot" GIT_COMMITTER_EMAIL="merge-bot@local" \
        git -C "$CLONE" "${GIT_SIGN_OPTS[@]}" commit-tree "$empty_tree"
}

remote_lease_is_expired() { # $1=lease_json (present:true) -> rc 0 iff expired and safe to take over
    local j=$1 oid exp ttl now
    oid=$(jq -r '.oid // ""' <<<"$j")
    exp=$(jq -r '.expires_at // 0' <<<"$j")
    ttl=$(jq -r '.ttl_s // 180' <<<"$j")
    [[ "$exp" =~ ^[0-9]+$ ]] || exp=0
    [[ "$ttl" =~ ^[0-9]+$ ]] || ttl=$LEASE_TTL
    [ "$ttl" -lt 10 ] && ttl=10
    now=$(date -u +%s)
    # Track monotonic observation of the remote OID so clock skew in either
    # direction cannot permanently block failover or steal an actively renewed lease.
    if [ "$oid" != "$LEASE_SEEN_OID" ]; then
        if [ -n "$LEASE_SEEN_OID" ]; then
            LEASE_LAST_CHANGED_AT=$SECONDS
        fi
        LEASE_SEEN_OID=$oid
        LEASE_SEEN_AT=$SECONDS
    fi
    # If we observed the peer actively advance its OID recently, it is alive
    # even if its wall clock lags behind ours.
    if [ "$LEASE_LAST_CHANGED_AT" -gt 0 ] && [ $((SECONDS - LEASE_LAST_CHANGED_AT)) -lt $((LEASE_RENEW_SECONDS + 15)) ]; then
        return 1
    fi
    # Monotonic fallback: if the exact same OID has not changed for ttl + 30s
    # while we watched it, take over even if the peer's clock was far in the future.
    if [ $((SECONDS - LEASE_SEEN_AT)) -ge $((ttl + 30)) ]; then
        return 0
    fi
    [ "$now" -ge "$exp" ]
}

remote_lease_write_oid() { # $1=oid
    mkdir -p "$STATE_DIR"
    printf '%s\n' "$1" >"$STATE_DIR/remote-lease-oid.tmp.$$"
    mv -f "$STATE_DIR/remote-lease-oid.tmp.$$" "$STATE_DIR/remote-lease-oid"
}

remote_lease_current_action() { # echoes current-action text without timestamp prefix
    local raw=""
    if [ -n "${STATE_DIR:-}" ] && [ -f "$STATE_DIR/current-action" ]; then
        raw=$(head -n 1 "$STATE_DIR/current-action" 2>/dev/null || true)
        if [[ "$raw" == *$'\t'* ]]; then
            raw=${raw#*$'\t'}
        fi
    fi
    printf '%s' "$raw"
}

remote_lease_try_acquire() { # $1=action -> rc 0 acquired/held, 1 held by active peer (standby), 2 error
    local act=$1 j rc=0 present oid holder_id new_oid push_err
    init_remote_lease_identity
    j=$(remote_lease_read) || rc=$?
    if [ "$rc" -ne 0 ] || [ -z "$j" ]; then
        return 2
    fi
    present=$(jq -r '.present // false' <<<"$j")
    oid=$(jq -r '.oid // ""' <<<"$j")
    holder_id=$(jq -r '.id // ""' <<<"$j")
    if [ "$present" = "true" ] && [ "$holder_id" != "$INSTANCE_ID" ]; then
        if ! remote_lease_is_expired "$j"; then
            mkdir -p "$STATE_DIR"
            printf '%s\n' "$j" >"$STATE_DIR/remote-lease-peer.json.tmp.$$"
            mv -f "$STATE_DIR/remote-lease-peer.json.tmp.$$" "$STATE_DIR/remote-lease-peer.json"
            return 1
        fi
    fi
    # Atomic CAS: empty expected OID creates only if absent; non-empty expected
    # OID swaps only if the ref still points at the exact OID we just inspected.
    new_oid=$(remote_lease_commit "$act") || return 2
    if push_err=$(git -C "$CLONE" push -q --force-with-lease="${REMOTE_LOCK_REF}:${oid}" origin "${new_oid}:${REMOTE_LOCK_REF}" 2>&1); then
        remote_lease_write_oid "$new_oid"
        rm -f "$STATE_DIR/remote-lease-lost" "$STATE_DIR/remote-lease-peer.json"
        LEASE_SEEN_OID=$new_oid
        LEASE_SEEN_AT=$SECONDS
        LEASE_LAST_CHANGED_AT=0
        return 0
    fi
    # Stale CAS rejection means another instance won the race cleanly -> standby.
    if [[ "$push_err" == *"stale info"* ]] || [[ "$push_err" == *"rejected"* ]] || [[ "$push_err" == *"non-fast-forward"* ]]; then
        j=$(remote_lease_read 2>/dev/null || true)
        if [ -n "$j" ] && [ "$(jq -r '.present // false' <<<"$j")" = "true" ]; then
            mkdir -p "$STATE_DIR"
            printf '%s\n' "$j" >"$STATE_DIR/remote-lease-peer.json.tmp.$$"
            mv -f "$STATE_DIR/remote-lease-peer.json.tmp.$$" "$STATE_DIR/remote-lease-peer.json"
        fi
        return 1
    fi
    log "remote-lease: push failed ($push_err)"
    return 2
}

remote_lease_renew() { # $1=action -> rc 0 renewed, 1 lease lost to another instance, 2 transient error
    local act=$1 cur_oid new_oid push_err cur_remote
    [ -f "$STATE_DIR/remote-lease-oid" ] || return 1
    cur_oid=$(cat "$STATE_DIR/remote-lease-oid" 2>/dev/null || true)
    [ -n "$cur_oid" ] || return 1
    new_oid=$(remote_lease_commit "$act") || return 2
    if push_err=$(git -C "$CLONE" push -q --force-with-lease="${REMOTE_LOCK_REF}:${cur_oid}" origin "${new_oid}:${REMOTE_LOCK_REF}" 2>&1); then
        remote_lease_write_oid "$new_oid"
        return 0
    fi
    if [[ "$push_err" == *"stale info"* ]] || [[ "$push_err" == *"rejected"* ]] || [[ "$push_err" == *"non-fast-forward"* ]]; then
        cur_remote=$(git -C "$CLONE" ls-remote origin "$REMOTE_LOCK_REF" 2>/dev/null | awk '{print $1; exit}' || true)
        if [ "$cur_remote" != "$cur_oid" ]; then
            touch "$STATE_DIR/remote-lease-lost" 2>/dev/null || true
            rm -f "$STATE_DIR/remote-lease-oid"
            return 1
        fi
    fi
    return 2
}

remote_lease_release() { # atomically deletes $REMOTE_LOCK_REF iff it still points at our OID
    local cur_oid
    [ -n "${STATE_DIR:-}" ] || return 0
    [ -f "$STATE_DIR/remote-lease-oid" ] || return 0
    cur_oid=$(cat "$STATE_DIR/remote-lease-oid" 2>/dev/null || true)
    rm -f "$STATE_DIR/remote-lease-oid" "$STATE_DIR/remote-lease-lost"
    if [ -n "$cur_oid" ] && [ -n "${CLONE:-}" ] && [ -d "$CLONE" ]; then
        git -C "$CLONE" push -q --force-with-lease="${REMOTE_LOCK_REF}:${cur_oid}" origin ":${REMOTE_LOCK_REF}" >/dev/null 2>&1 || true
    fi
    return 0
}

remote_lease_verify() { # fast fencing check before any GitHub mutation -> rc 0 if still leader, 1 if lost
    [ "$REMOTE_LOCK" = "1" ] || return 0
    [ "$DRY_RUN" = "1" ] && return 0
    [ -f "$STATE_DIR/remote-lease-lost" ] && return 1
    [ -f "$STATE_DIR/remote-lease-oid" ] || return 1
    local cur_oid remote_oid out
    cur_oid=$(cat "$STATE_DIR/remote-lease-oid" 2>/dev/null || true)
    [ -n "$cur_oid" ] || return 1
    if ! out=$(git -C "$CLONE" ls-remote origin "$REMOTE_LOCK_REF" 2>/dev/null); then
        # Transient network error: do not falsely drop leadership here; the
        # next GitHub API/push call will fail safely if offline anyway.
        return 0
    fi
    remote_oid=$(awk '{print $1; exit}' <<<"$out")
    if [ "$remote_oid" != "$cur_oid" ]; then
        touch "$STATE_DIR/remote-lease-lost" 2>/dev/null || true
        rm -f "$STATE_DIR/remote-lease-oid"
        return 1
    fi
    return 0
}

remote_lease_guard() { # $1=context -> returns 0 if safe to mutate, EXIT_LEASE_LOST if remote lease was lost
    [ "${IN_HEADLESS_RUN:-0}" = "1" ] || return 0
    [ "$REMOTE_LOCK" = "1" ] || return 0
    [ "$DRY_RUN" = "1" ] && return 0
    if ! remote_lease_verify; then
        log "remote-lease: lost leadership before $1; aborting action and yielding to standby"
        return "$EXIT_LEASE_LOST"
    fi
    return 0
}

remote_lease_heartbeat_stop() {
    if [ -n "$LEASE_HEARTBEAT_PID" ]; then
        kill "$LEASE_HEARTBEAT_PID" 2>/dev/null || true
        wait "$LEASE_HEARTBEAT_PID" 2>/dev/null || true
        LEASE_HEARTBEAT_PID=""
    fi
}

remote_lease_heartbeat_start() { # starts background lease renewer tied to $$
    remote_lease_heartbeat_stop
    [ "$REMOTE_LOCK" = "1" ] || return 0
    [ "$DRY_RUN" = "1" ] && return 0
    local leader_pid=$$
    (
        trap 'exit 0' INT TERM
        local elapsed=0 act rc
        while kill -0 "$leader_pid" 2>/dev/null; do
            sleep 5
            elapsed=$((elapsed + 5))
            if [ "$elapsed" -ge "$LEASE_RENEW_SECONDS" ]; then
                elapsed=0
                [ -f "$STATE_DIR/remote-lease-oid" ] || exit 0
                act=$(remote_lease_current_action)
                rc=0
                remote_lease_renew "${act:-running}" || rc=$?
                if [ "$rc" = "1" ]; then
                    log "remote-lease: heartbeat lost lease (another instance took over)"
                    exit 0
                fi
            fi
        done
    ) </dev/null >/dev/null 2>&1 &
    LEASE_HEARTBEAT_PID=$!
}

remote_lease_ensure_leader() { # rc 0 = we hold active remote lease (or disabled/dry-run); rc 1 = standby
    [ "$REMOTE_LOCK" = "1" ] || return 0
    [ "$DRY_RUN" = "1" ] && return 0
    if [ -f "$STATE_DIR/remote-lease-oid" ] && [ ! -f "$STATE_DIR/remote-lease-lost" ]; then
        if remote_lease_verify; then
            if [ -z "$LEASE_HEARTBEAT_PID" ] || ! kill -0 "$LEASE_HEARTBEAT_PID" 2>/dev/null; then
                remote_lease_heartbeat_start
            fi
            return 0
        fi
        remote_lease_heartbeat_stop
        log "remote-lease: leadership lost; dropping to standby"
    fi
    local rc=0
    remote_lease_try_acquire "checking queue" || rc=$?
    if [ "$rc" = "0" ]; then
        log "remote-lease: acquired leadership ($INSTANCE_ID)"
        remote_lease_heartbeat_start
        return 0
    fi
    remote_lease_heartbeat_stop
    if [ "$rc" = "1" ] && [ -f "$STATE_DIR/remote-lease-peer.json" ]; then
        local pj p_user p_host p_act p_exp now rem_s detail=""
        pj=$(cat "$STATE_DIR/remote-lease-peer.json" 2>/dev/null || true)
        p_user=$(jq -r '.user // "unknown"' <<<"$pj" 2>/dev/null || echo "unknown")
        p_host=$(jq -r '.host // "unknown"' <<<"$pj" 2>/dev/null || echo "unknown")
        p_act=$(jq -r '.action // ""' <<<"$pj" 2>/dev/null || true)
        p_exp=$(jq -r '.expires_at // 0' <<<"$pj" 2>/dev/null || echo 0)
        now=$(date -u +%s)
        rem_s=$((p_exp - now))
        [ "$rem_s" -lt 0 ] && rem_s=0
        if [ -n "$p_act" ]; then
            detail=" ($p_act · TTL $(tui_fmt_dur "$rem_s"))"
        else
            detail=" (TTL $(tui_fmt_dur "$rem_s"))"
        fi
        set_bot_action "standby — active: ${p_user}@${p_host}${detail}"
    else
        set_bot_action "standby — remote lease check failed; retrying"
    fi
    return 1
}

record_history() { # $1=pr $2=outcome $3=detail [$4=duration_s]
    [ -n "${STATE_DIR:-}" ] || return 0
    local pr=$1 outcome=$2 detail=${3:-} dur=${4:-0} hf="$STATE_DIR/history.jsonl"
    [[ "$pr" =~ ^[0-9]+$ ]] || return 0
    [[ "$dur" =~ ^[0-9]+$ ]] || dur=0
    mkdir -p "$STATE_DIR"
    local ts dt tm
    ts=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    dt=$(date -u +%Y-%m-%d)
    tm=$(date +%H:%M:%S)
    jq -nc --arg ts "$ts" --arg date "$dt" --arg time "$tm" \
        --argjson pr "$pr" --arg outcome "$outcome" --arg detail "$detail" --argjson dur_s "$dur" \
        '{ts:$ts, date:$date, time:$time, pr:$pr, outcome:$outcome, detail:$detail, dur_s:$dur_s}' >>"$hf" 2>/dev/null || true
    local nlines
    nlines=$(wc -l <"$hf" 2>/dev/null | tr -d ' ' || echo 0)
    if [ "${nlines:-0}" -gt 600 ]; then
        if tail -n 500 "$hf" >"$hf.tmp.$$" 2>/dev/null; then
            mv -f "$hf.tmp.$$" "$hf" 2>/dev/null || rm -f "$hf.tmp.$$"
        else
            rm -f "$hf.tmp.$$"
        fi
    fi
}

# ---------------------------------------------------------------------------
# jq programs (shared by scan/pick and --selftest)
#
# Readiness: a PR is ready iff auto-merge is enabled and its CI is green on
# the current head. Red CI -> never considered. Pending CI -> not ready yet.
# ---------------------------------------------------------------------------

# The changed-paths CI heuristic (path_est in the jq programs below) is the one
# repo-specific knob: repos reusing this script (e.g. skjs through a thin
# wrapper) can override just its body via MERGE_BOT_PATH_EST — a jq expression
# with `$p` (the array of changed file paths) in scope, returning the expected
# CI seconds.
default_path_est_body() {
    # Calibrated from live Buildkite wall-clock runs on mistralai/skip
    # (builds #141-#350 with Azure Blob caches + ACR CI image + parallel shards)
    # and aligned with bin/ci_select_jobs.sh:
    # docs ~17-22s, fast-checks (bin/merge-bot.sh etc.) ~58-75s,
    # leaf skiplang/* & prelude/tests ~158s, sql ~221s,
    # skipruntime-ts/examples/prelude/ts/prelude/runtime/tests ~234-240s,
    # compiler/prelude/skargo/pipeline plumbing ~428-553s (median ~470s / 8m).
    # shellcheck disable=SC2016 # single quotes intentional: jq program, not shell
    printf '%s' 'if ($p | length) == 0 then 300
   elif ($p | all(test("\\.md$|\\.mdx$|^docs/|^\\.github/|^\\.gitignore$|^CHANGELOG|^LICENSE"))) then 20
   elif ($p | any(
     test("^skiplang/(compiler|skargo)/|^Dockerfile|^docker-bake|^\\.buildkite/(pipeline\\.yml|generate_pipeline\\.)|^bin/(ci_select_jobs\\.sh|ci_bk_annotate\\.py|ci_bk_cache\\.sh|ci_compiler_|ci_backend_regressions\\.sh|ci_stage0_|ci_install_candidate_toolchain\\.sh|run-sktest\\.sh)$")
     or (test("^skiplang/prelude/") and (test("^skiplang/prelude/(tests/|runtime/tests/|ts/)") | not))
   )) then 480
   elif ($p | any(test("^skipruntime-ts/|^examples/|^skiplang/prelude/(ts|runtime/tests)/|^(Makefile|package\\.json|package-lock\\.json|prebuild\\.mts)$"))) then 240
   elif ($p | any(test("^sql/"))) then 220
   elif ($p | any(test("^skiplang/"))) then 160
   else 75 end'
}

build_jq_defs() { # $1 = path_est body; sets JQ_DEFS
    # shellcheck disable=SC2016 # single quotes intentional: jq program, not shell
    JQ_DEFS='
def rollup: .statusCheckRollup // [];
def failed_checks:
  [ rollup[]? | select(
      (.__typename == "StatusContext" and (.state | IN("FAILURE", "ERROR")))
      or (.__typename == "CheckRun"
          and ((.conclusion // "") | IN("FAILURE", "ERROR", "TIMED_OUT", "ACTION_REQUIRED", "CANCELLED", "STALE")))
    ) | (if .__typename == "StatusContext" then .context else .name end) ];
def pending_checks:
  [ rollup[]? | select(
      (.__typename == "StatusContext" and ((.state // "") | IN("PENDING", "EXPECTED", "REQUESTED")))
      or (.__typename == "CheckRun"
          and ((.status // "") | IN("QUEUED", "IN_PROGRESS", "WAITING", "PENDING", "REQUESTED")))
    ) | (if .__typename == "StatusContext" then .context else .name end) ];
def has_ci_context:
  # Org-wide security CheckRuns (Wiz, GitGuardian) complete within seconds of a
  # push before Buildkite posts its `buildkite/*` StatusContext. Require at
  # least one CI StatusContext (`buildkite/*` or legacy `ci/circleci:*`) before
  # declaring CI complete/green.
  any(rollup[]?;
      .__typename == "StatusContext"
      and ((.context // "") | (startswith("buildkite/") or startswith("ci/circleci:"))));
def ci_state:
  if (failed_checks | length) > 0 then "red"
  elif (pending_checks | length) > 0 or (has_ci_context | not) then "pending"
  else "green" end;
def needs_rebase:
  (.mergeStateStatus | IN("BEHIND", "DIRTY", "UNKNOWN")) or (.mergeable == "CONFLICTING");
def is_security_check:
  .__typename == "CheckRun"
  and ((.name // "") | (startswith("Wiz ") or startswith("GitGuardian")));
def ci_rollup:
  [ rollup[]? | select(is_security_check | not) ];
def sec_rollup:
  [ rollup[]? | select(is_security_check) ];
def ci_pending_checks:
  [ ci_rollup[]? | select(
      (.__typename == "StatusContext" and ((.state // "") | IN("PENDING", "EXPECTED", "REQUESTED")))
      or (.__typename == "CheckRun"
          and ((.status // "") | IN("QUEUED", "IN_PROGRESS", "WAITING", "PENDING", "REQUESTED")))
    ) ];
def sec_pending_checks:
  [ sec_rollup[]? | select(
      (.status // "") | IN("QUEUED", "IN_PROGRESS", "WAITING", "PENDING", "REQUESTED")
    ) ];
def bk_ctx:
  [ rollup[]?
    | select(.__typename == "StatusContext" and ((.context // "") | startswith("buildkite/")))
  ] | first // null;
def bk_build_num:
  (.bkJobs.build // null) // (
    bk_ctx as $b |
    if $b == null then null
    else
      ((($b.targetUrl // "") | capture("/builds/(?<n>[0-9]+)")? | .n | tonumber) //
       (($b.description // "") | capture("Build #(?<n>[0-9]+)")? | .n | tonumber) // null)
    end
  );
def bk_started_at:
  (bk_ctx as $b | if $b == null then null else ($b.createdAt // $b.startedAt // null) end);
def ci_checks_done:
  if (.bkJobs.total // 0) > 0 then (.bkJobs.done // 0)
  else ((ci_rollup | length) - (ci_pending_checks | length)) end;
def ci_checks_total:
  if (.bkJobs.total // 0) > 0 then (.bkJobs.total // 0)
  else (ci_rollup | length) end;
def ci_checks_kind:
  if (.bkJobs.total // 0) > 0 then "jobs"
  elif (ci_rollup | length) == 0 then "queued"
  elif ((ci_rollup | length) == 1 and bk_ctx != null) then "buildkite"
  else "checks" end;
def wall_rollup:
  # Exclude SKIPPED/NEUTRAL CheckRuns and org-wide security scanners (Wiz,
  # GitGuardian) so non-CI CheckRuns completing before or after the Buildkite
  # StatusContext do not skew pipeline_wall.
  [ rollup[]? | select(
      (is_security_check | not)
      and ((.__typename != "CheckRun") or ((.conclusion // "") | IN("SKIPPED", "NEUTRAL") | not))
    ) ];
def bk_desc_seconds:
  # Buildkite posts a single StatusContext whose description carries the exact
  # finished build duration, e.g. "Build #75 passed (9 minutes, 37 seconds)"
  # or "Build #77 passed (26 seconds)".
  [ rollup[]?
    | select(.__typename == "StatusContext"
             and ((.context // "") | startswith("buildkite/"))
             and (.description != null))
    | .description
    | capture("\\((?<dur>[^)]+)\\)")?
    | .dur
    | (([scan("([0-9]+)\\s+hours?") | .[0] | tonumber] | add // 0) * 3600)
      + (([scan("([0-9]+)\\s+minutes?") | .[0] | tonumber] | add // 0) * 60)
      + ([scan("([0-9]+)\\s+seconds?") | .[0] | tonumber] | add // 0)
    | select(. > 0)
  ] | first // null;
def pipeline_wall:
  bk_desc_seconds // (
    wall_rollup as $r |
    [$r[] | (.startedAt // .createdAt // empty)] as $s |
    [$r[] | (.completedAt // .createdAt // .startedAt // empty)] as $e |
    if (($s | length) > 0 and ($e | length) > 0)
    then (($e | max | fromdateiso8601) - ($s | min | fromdateiso8601))
    else null end
  );
def path_est:
  ([.files[]?.path // empty] as $p |
   '"$1"');
def ci_est:
  # For green CI, pipeline_wall is the exact completed build duration.
  # For red CI, a fast-fail (e.g. 30s lint error on an 8m compiler PR) must not
  # under-estimate future CI: prefer a prior green observedCiSeconds, otherwise
  # take max(pipeline_wall, path_est). While pending, fall back to
  # observedCiSeconds then path_est.
  if ci_state == "green" then
    (pipeline_wall // 0) as $w |
    if $w > 0 then (if $w < 15 then 15 else $w end)
    elif (.observedCiSeconds // 0) > 0 then (if .observedCiSeconds < 15 then 15 else .observedCiSeconds end)
    else path_est end
  elif ci_state == "red" then
    if (.observedCiSeconds // 0) > 0 then (if .observedCiSeconds < 15 then 15 else .observedCiSeconds end)
    else
      (pipeline_wall // 0) as $w |
      path_est as $pe |
      (if $w > $pe then $w else $pe end) | if . < 15 then 15 else . end
    end
  else
    if (.observedCiSeconds // 0) > 0 then (if .observedCiSeconds < 15 then 15 else .observedCiSeconds end)
    else path_est end
  end;
def has_queue_label($ql):
  ($ql != "") and (([.labels[]?.name // ""] | index($ql)) != null);
def is_queued($ql):
  (.autoMergeRequest != null) or has_queue_label($ql);
def is_dependabot:
  ((.author.login // "") | IN("app/dependabot", "dependabot[bot]"));
def is_doc_only:
  ((.files // []) | length) > 0
  and ((.files // []) | all((.path // "") | test("(\\.mdx?$|^\\.gitignore$)")));
def is_blocked_by_main_broken($mb):
  if $mb == null then false
  elif ($mb.fix_pr != null and (.number == $mb.fix_pr)) then false
  else
    ($mb.scope // "*") as $sc |
    if $sc == "all" then true
    elif $sc == "*" then (is_doc_only | not)
    else
      ($sc | split(",") | map(gsub("^\\s+|\\s+$"; "")) | map(select(length > 0))) as $pats |
      if ($pats | length) == 0 then (is_doc_only | not)
      elif ((.files // []) | length) == 0 then true
      else ([.files[]?.path // "" | . as $f | any($pats[]; . as $p | ($f | startswith($p)) or ($f == $p))] | any)
      end
    end
  end;
def stacked_info($by_num; $by_branch; $base):
  . as $pr |
  ($pr.baseRefName // $base) as $b |
  if $b != $base then
    ($by_branch[$b] // null) as $p |
    {
      stacked: true,
      parent: $p,
      reason: (if $p != null then "base=#\($p)" else "base=\($b)" end)
    }
  else
    ([ ($pr.body // "")
       | scan("(?i)(?:^|[^a-z])(?:(?:stacked|based)\\s+on\\s+(?:a\\s+rebase\\s+of\\s+)?(?:PR\\s+)?#([0-9]+)|depends\\s+on\\s+(?:PR\\s+)?#([0-9]+))")
       | (.[0] // .[1])
       | select($by_num[.] != null)
       | tonumber
       | select(. != $pr.number) ] | first // null) as $p |
    if $p != null then
      {stacked: true, parent: $p, reason: "stacked-on=#\($p)"}
    else
      {stacked: false, parent: null, reason: null}
    end
  end;
'
}

PATH_EST_BODY=${MERGE_BOT_PATH_EST:-}
[ -n "$PATH_EST_BODY" ] || PATH_EST_BODY=$(default_path_est_body)
build_jq_defs "$PATH_EST_BODY"

build_jq_programs() { # sets JQ_CLASSIFY/JQ_EST/JQ_SCAN/JQ_PICK from $JQ_DEFS
# Input: one PR object. Output: classification
# shellcheck disable=SC2016,SC2034
JQ_CLASSIFY="$JQ_DEFS"'
{
  considered: ((.autoMergeRequest != null) and (.isDraft | not) and (ci_state == "green")),
  ciState: ci_state,
  failed_checks: failed_checks,
  pending_count: (pending_checks | length),
  needsRebase: needs_rebase,
  upToDate: (needs_rebase | not)
}'

# Input: one PR object. Output: expected CI seconds (number)
# shellcheck disable=SC2016,SC2034
JQ_EST="$JQ_DEFS"'ci_est'

# Input: array of PR objects; args: --arg owner, --arg base, --arg qlabel, --argjson skip.
# Output: ready PRs (green CI + auto-merge/queue-label, OR red CI + queue-label,
# not stacked on an unmerged parent), green up-to-date first, then green
# needs-rebase (fastest expected CI first), then red queue-label PRs (fastest
# expected CI first), ties by PR number.
# shellcheck disable=SC2016
JQ_SCAN="$JQ_DEFS"'
([ .[] | {key: (.number | tostring), value: true} ] | from_entries) as $by_num |
([ .[] | select(.headRefName != null) | {key: .headRefName, value: .number} ] | from_entries) as $by_branch |
[ .[]
  | select(is_queued($qlabel) and (.isDraft | not))
  | select((.headRepositoryOwner.login // "") == $owner or (.maintainerCanModify == true))
  | select(($skip | length) == 0
           or ([.labels[]?.name // ""] as $ls | $ls | all(. as $l | $skip | index($l) == null)))
  | select((stacked_info($by_num; $by_branch; $base) | .stacked) | not)
  | select(is_blocked_by_main_broken($ARGS.named.mb // null) | not)
  | . as $pr
  | ($pr | ci_state) as $cs
  | select($cs == "green" or ($cs == "red" and has_queue_label($qlabel)))
  | ($pr | needs_rebase) as $nr
  # Never hand-rebase / force-push Dependabot branches; @dependabot rebase handles them.
  | select((($pr | is_dependabot) and $nr) | not)
  | {
      number, title,
      branch: .headRefName,
      author: .author.login,
      mergeStateStatus, mergeable,
      ciState: $cs,
      needsRebase: $nr,
      upToDate: ($nr | not),
      viaLabel: ((.autoMergeRequest == null) and has_queue_label($qlabel)),
      hasQueueLabel: has_queue_label($qlabel),
      failed_checks: ($pr | failed_checks),
      expectedCiSeconds: ($pr | ci_est),
      headOwner: .headRepositoryOwner.login,
      fork: ((.headRepositoryOwner.login // "") != $owner),
      headRepoUrl: ("https://github.com/" + (.headRepositoryOwner.login // "") + "/" + (.headRepository.name // "") + ".git")
    }
] | sort_by(if (.ciState == "green" and .upToDate) then [0, (if .viaLabel then 1 else 0 end), -(.expectedCiSeconds // 0), .number] elif .ciState == "green" then [1, 0, .expectedCiSeconds, .number] else [2, 0, .expectedCiSeconds, .number] end)'

# Input: array of PR objects; args: --arg owner, --arg base, --arg qlabel, --argjson skip.
# Output: red-CI queued PRs (retry-red candidates), fastest expected CI first.
# Same eligibility filters as JQ_SCAN, but selects red instead of green —
# retry-red is the explicit override of the "red CI -> never considered" rule.
# shellcheck disable=SC2016
JQ_SCAN_RED="$JQ_DEFS"'
([ .[] | {key: (.number | tostring), value: true} ] | from_entries) as $by_num |
([ .[] | select(.headRefName != null) | {key: .headRefName, value: .number} ] | from_entries) as $by_branch |
[ .[]
  | select(is_queued($qlabel) and (.isDraft | not))
  | select((.headRepositoryOwner.login // "") == $owner or (.maintainerCanModify == true))
  | select(($skip | length) == 0
           or ([.labels[]?.name // ""] as $ls | $ls | all(. as $l | $skip | index($l) == null)))
  | select((stacked_info($by_num; $by_branch; $base) | .stacked) | not)
  | . as $pr
  | ($pr | ci_state) as $cs
  | select($cs == "red")
  | ($pr | needs_rebase) as $nr
  | {
      number, title,
      branch: .headRefName,
      mergeStateStatus, mergeable,
      ciState: $cs,
      needsRebase: $nr,
      upToDate: ($nr | not),
      hasQueueLabel: has_queue_label($qlabel),
      failed_checks: ($pr | failed_checks),
      expectedCiSeconds: ($pr | ci_est),
      fork: ((.headRepositoryOwner.login // "") != $owner)
    }
] | sort_by(.expectedCiSeconds, .number)'

# Input: array of PR objects; args: --arg owner, --arg base, --arg qlabel, --argjson skip.
# Output: red-CI PRs WITHOUT auto-merge or queue label (retry-red
# --include-unautod candidates: PRs the bot itself disabled auto-merge on).
# Same filters as JQ_SCAN_RED minus the queued requirement.
# shellcheck disable=SC2016
JQ_SCAN_RED_NOAUTO="$JQ_DEFS"'
([ .[] | {key: (.number | tostring), value: true} ] | from_entries) as $by_num |
([ .[] | select(.headRefName != null) | {key: .headRefName, value: .number} ] | from_entries) as $by_branch |
[ .[]
  | select((.isDraft | not))
  | select((.headRepositoryOwner.login // "") == $owner or (.maintainerCanModify == true))
  | select(($skip | length) == 0
           or ([.labels[]?.name // ""] as $ls | $ls | all(. as $l | $skip | index($l) == null)))
  | select((stacked_info($by_num; $by_branch; $base) | .stacked) | not)
  | select(is_queued($qlabel) | not)
  | . as $pr
  | ($pr | ci_state) as $cs
  | select($cs == "red")
  | ($pr | needs_rebase) as $nr
  | { number, title, branch: .headRefName, mergeStateStatus, mergeable, ciState: $cs,
      needsRebase: $nr, upToDate: ($nr | not), hasQueueLabel: false,
      failed_checks: ($pr | failed_checks), expectedCiSeconds: ($pr | ci_est) }
] | sort_by(.expectedCiSeconds, .number)'

# Input: array of PR objects; args: --arg owner, --arg base, --arg qlabel, --argjson skip.
# Output: auto-merge PRs that are NOT behind and currently have non-red CI
# running (possibly about to be merged by GitHub, e.g. someone else merging).
# Checked before every `pick` in cmd_run so we don't rebase another PR into a
# race with an already in-flight merge. Label-only PRs (without
# autoMergeRequest) are excluded here because GitHub will not merge them on
# its own.
# shellcheck disable=SC2016
JQ_INFLIGHT="$JQ_DEFS"'
([ .[] | {key: (.number | tostring), value: true} ] | from_entries) as $by_num |
([ .[] | select(.headRefName != null) | {key: .headRefName, value: .number} ] | from_entries) as $by_branch |
[ .[]
  | select(.autoMergeRequest != null and (.isDraft | not))
  | select(($skip | length) == 0
           or ([.labels[]?.name // ""] as $ls | $ls | all(. as $l | $skip | index($l) == null)))
  | select((stacked_info($by_num; $by_branch; $base) | .stacked) | not)
  | select((needs_rebase | not) and (ci_state == "pending"))
  | {
      number, title, branch: .headRefName, headRefOid, mergeStateStatus,
      expectedCiSeconds: ci_est,
      checksDone: ci_checks_done,
      checksTotal: ci_checks_total,
      checksKind: ci_checks_kind,
      bkBuild: bk_build_num,
      bkRunning: (.bkJobs.running // 0),
      bkStartedAt: bk_started_at,
      secDone: ((sec_rollup | length) - (sec_pending_checks | length)),
      secTotal: (sec_rollup | length)
    }
] | sort_by(-(.expectedCiSeconds // 0), .number)'

# Input: scan output array. Output: scheduling decision.
# shellcheck disable=SC2016
JQ_PICK="$JQ_DEFS"'
if ([.[] | select(.upToDate and ((.ciState // "green") == "green"))] | length) > 0 then
  ([.[] | select(.upToDate and ((.ciState // "green") == "green"))] | sort_by((if (.viaLabel // false) then 1 else 0 end), -(.expectedCiSeconds // 0), .number) | .[0]) as $p |
  (if ($p.viaLabel // false) then {action: "wait", pr: $p.number, viaLabel: true}
   elif ($p.hasQueueLabel // false) then {action: "wait", pr: $p.number, hasQueueLabel: true}
   else {action: "wait", pr: $p.number} end)
elif ([.[] | select(.needsRebase and ((.ciState // "green") == "green"))] | length) > 0 then
  ([.[] | select(.needsRebase and ((.ciState // "green") == "green"))] | sort_by(.expectedCiSeconds, .number) | .[0]) as $p |
  (if ($p.viaLabel // false) then {action: "rebase", pr: $p.number, est: $p.expectedCiSeconds, viaLabel: true}
   else {action: "rebase", pr: $p.number, est: $p.expectedCiSeconds} end)
elif ([.[] | select((.ciState // "") == "red" and (.hasQueueLabel // false))] | length) > 0 then
  ([.[] | select((.ciState // "") == "red" and (.hasQueueLabel // false))] | sort_by(.expectedCiSeconds, .number) | .[0]) as $p |
  ((if $p.needsRebase then {action: "rebase", pr: $p.number, est: $p.expectedCiSeconds, hasQueueLabel: true, ciState: "red"}
    else {action: "fix-ci", pr: $p.number, est: $p.expectedCiSeconds, hasQueueLabel: true, ciState: "red"} end)
   + (if ($p.viaLabel // false) then {viaLabel: true} else {} end))
else
  {action: "idle"}
end'

# Input: one PR object (cmd_wait poll). Args: --arg head, --argjson head_seen,
# --argjson push_lag (1 while still within the post-push grace window).
# Output: {action: "merged"|"closed"|"auto-merge-off"|"ci-failed"|"stale"|"wait",
#          failed: "...", mss: "...", mergeable: "...", pending: N,
#          head_matches: bool, rollup_len: N}.
#
# Guard against GitHub's post-push recomputation lag:
#   - After we push a new head $head, GitHub takes a few seconds to update
#     headRefOid, recompute mergeStateStatus/mergeable, and register new CI
#     checks. While $head is given and .headRefOid != $head (and we have not
#     yet observed .headRefOid == $head), the rollup and DIRTY/CONFLICTING/
#     BEHIND fields still describe the OLD head — keep waiting instead of
#     falsely triggering CI-fix or re-rebase!
#   - Even once .headRefOid == $head, GitHub may still show the old head's
#     DIRTY/CONFLICTING status for a few seconds until its merge-commit
#     recomputation finishes (during which mergeable is often UNKNOWN, or
#     still CONFLICTING from before the push). While $push_lag == 1, suppress
#     DIRTY/CONFLICTING until GitHub settles (typically 2-5s).
#   - Once we HAVE seen $head (head_seen == 1) and later .headRefOid changes
#     to a DIFFERENT sha, someone else force-pushed the branch: immediately
#     treat DIRTY/CONFLICTING or CI failure normally (do not ignore it).
#   - For BEHIND: only report stale once CI on the head is complete
#     (pending == 0), rollup is non-empty, and (when $head is given)
#     .headRefOid == $head.
# shellcheck disable=SC2016
JQ_WAIT_EVAL="$JQ_DEFS"'
def wait_failed:
  [ rollup[]?
    | select((.__typename == "StatusContext"
              and ((.context // "") | (startswith("ci/circleci:") or startswith("buildkite/")))
              and (.state | IN("FAILURE", "ERROR")))
             or (.__typename == "CheckRun"
                 and ((.conclusion // "") | IN("FAILURE", "ERROR", "TIMED_OUT", "ACTION_REQUIRED", "CANCELLED", "STALE"))))
    | (if .__typename == "StatusContext" then .context else .name end) ];
(.state) as $st |
(.mergeStateStatus // "") as $mss |
(.mergeable // "") as $mbl |
(pending_checks | length) as $pend |
(rollup | length) as $rlen |
has_ci_context as $has_ci |
(wait_failed | join(", ")) as $fail |
($head == "" or .headRefOid == $head) as $head_ok |
# Stale snapshot: we pushed $head, GitHub has not reported it yet
($head != "" and ($head_seen == 0) and (.headRefOid != $head)) as $old_snap |
# After pushing, GitHub may briefly show the previous head failure or
# DIRTY/CONFLICTING state even right as headRefOid flips; suppress until
# push_lag ends (default 15s).
(if $st == "MERGED" then "merged"
 elif $st == "CLOSED" then "closed"
 elif (is_queued($qlabel) | not) then "auto-merge-off"
 elif $old_snap then "wait"
 elif (($fail | length) > 0 and ($push_lag == 0)) then "ci-failed"
 elif (($mbl == "CONFLICTING" or $mss == "DIRTY") and ($push_lag == 0)) then "stale"
 elif ($pend == 0 and $mss == "BEHIND" and $has_ci and $head_ok and ($push_lag == 0)) then "stale"
 elif ($pend == 0 and ($mss | IN("CLEAN", "HAS_HOOKS")) and $has_ci and $head_ok and ($push_lag == 0) and has_queue_label($qlabel)) then "ready-to-merge"
 else "wait" end) as $act |
{
  action: $act,
  failed: $fail,
  mss: $mss,
  mergeable: $mbl,
  pending: $pend,
  checks_done: ci_checks_done,
  checks_total: ci_checks_total,
  checks_kind: ci_checks_kind,
  bk_build: bk_build_num,
  bk_running: (.bkJobs.running // 0),
  bk_started_at: bk_started_at,
  sec_done: ((sec_rollup | length) - (sec_pending_checks | length)),
  sec_total: (sec_rollup | length),
  est: ci_est,
  head_matches: $head_ok,
  rollup_len: $rlen
}'

# Input: array of PR objects (gh pr list); args: --arg base, --arg qlabel.
# Output: dashboard rows for all queued PRs (auto-merge or queue label):
# bucket = rebase | wait-merge | fix-red | ci-running | stacked | blocked-main | ignored-red.
# shellcheck disable=SC2016
JQ_DASH="$JQ_DEFS"'
([ .[] | {key: (.number | tostring), value: true} ] | from_entries) as $by_num |
([ .[] | select(.headRefName != null) | {key: .headRefName, value: .number} ] | from_entries) as $by_branch |
[ .[]
  | select(is_queued($qlabel) and (.isDraft | not))
  | . as $pr
  | (ci_state) as $cs
  | (needs_rebase) as $nr
  | (stacked_info($by_num; $by_branch; $base)) as $st
  | {
      number, title,
      author: (.author.login // ""),
      branch: .headRefName,
      head: ((.headRefOid // "") | .[0:8]),
      mss: .mergeStateStatus,
      ci: $cs,
      failed: failed_checks,
      checksDone: ci_checks_done,
      checksTotal: ci_checks_total,
      checksKind: ci_checks_kind,
      bkBuild: bk_build_num,
      bkRunning: (.bkJobs.running // 0),
      bkStartedAt: bk_started_at,
      secDone: ((sec_rollup | length) - (sec_pending_checks | length)),
      secTotal: (sec_rollup | length),
      est: ci_est,
      hasAuto: (.autoMergeRequest != null),
      hasLabel: has_queue_label($qlabel),
      viaLabel: ((.autoMergeRequest == null) and has_queue_label($qlabel)),
      stackedOn: $st.parent,
      stackedReason: $st.reason,
      bucket: (if $st.stacked then "stacked"
               elif is_blocked_by_main_broken($ARGS.named.mb // null) then "blocked-main"
               elif $cs == "red" then (if has_queue_label($qlabel) then "fix-red" else "ignored-red" end)
               elif $cs == "pending" then "ci-running"
               elif ($nr | not) then "wait-merge"
               else "rebase" end)
    }
] | sort_by((.bucket as $b | {"rebase": 0, "wait-merge": 1, "fix-red": 2, "ci-running": 3, "stacked": 4, "blocked-main": 5, "ignored-red": 6}[$b]), .est, .number)'

# Input: array of open PRs with comments; args: --arg qlabel.
# Output: open un-queued PRs whose auto-merge was disabled by merge-bot.
# shellcheck disable=SC2016
JQ_BOT_DISABLED="$JQ_DEFS"'
[ .[]
  | select((.isDraft // false | not) and (is_queued($qlabel) | not))
  | select(([.comments[]? | select((.body // "") | test("merge-bot") and test("disabled auto-merge"))] | length) > 0)
  | {
      number, title,
      mss: (.mergeStateStatus // ""),
      ci: ci_state
    }
] | sort_by(.number)'

# Input: array of open PRs with comments; args: --arg marker.
# Output: {new: [...], retry: [...], other: [...]} for open non-draft Dependabot PRs.
#   new   = no review comment containing $marker yet
#   retry = reviewed, auto-merge enabled, mergeStateStatus == BEHIND
#   other = reviewed, not needing retry
# shellcheck disable=SC2016
JQ_DEPENDABOT="$JQ_DEFS"'
([ .[]
  | select((.isDraft // false | not) and is_dependabot)
  | (([.comments[]? | select((.body // "") | contains($marker))] | length) > 0) as $rev
  | {
      number, title,
      head: (.headRefName // ""),
      headRefOid: (.headRefOid // ""),
      mergeStateStatus: (.mergeStateStatus // ""),
      auto_merge: (.autoMergeRequest != null),
      ci: ci_state,
      reviewed: $rev
    }
] | sort_by(.number)) as $all |
{
  new:   [$all[] | select(.reviewed | not)],
  retry: [$all[] | select(.reviewed and .auto_merge and (.mergeStateStatus == "BEHIND"))],
  other: [$all[] | select(.reviewed and ((.auto_merge and (.mergeStateStatus == "BEHIND")) | not))]
}'

# shellcheck disable=SC2016
JQ_MAIN_CI_STATUS='
def is_sec_name:
  (. // "") | (startswith("Wiz ") or startswith("GitGuardian") or startswith("CodeQL"));
([($st.statuses // [])[]? | select((.context | is_sec_name) | not) |
  {
    name: (.context // ""),
    state: ((.state // "") | ascii_downcase),
    url: (.target_url // ""),
    description: (.description // "")
  }]
 + [($cr.check_runs // [])[]? | select((.name | is_sec_name) | not) |
  {
    name: (.name // ""),
    state: (
      if (.status // "") != "completed" then "pending"
      elif ((.conclusion // "") | IN("failure", "timed_out", "action_required", "startup_failure")) then "failure"
      elif ((.conclusion // "") | IN("success", "neutral", "skipped")) then "success"
      else "pending" end
    ),
    url: (.html_url // .details_url // ""),
    description: (.output.title // .conclusion // .status // "")
  }]) as $items |
([$items[] | select(.state | IN("failure", "error")) | {name, url, description}]) as $failed |
([$items[] | select(.state == "pending") | {name, url, description}]) as $pending |
([$items[] | select(.state == "success")] | length) as $passed |
{
  sha: ($st.sha // ""),
  state: (
    if ($failed | length) > 0 then "red"
    elif ($pending | length) > 0 then "pending"
    elif $passed > 0 then "green"
    else "none" end
  ),
  failed: $failed,
  pending: $pending,
  passed_count: $passed
}'

# shellcheck disable=SC2016
JQ_DEPENDABOT_ALERTS='
def sev_rank:
  if . == "critical" then 0
  elif . == "high" then 1
  elif . == "medium" then 2
  elif . == "low" then 3
  else 4 end;
def norm_alert:
  {
    number: .number,
    manifest: (.dependency.manifest_path // ""),
    package: (.dependency.package.name // .security_vulnerability.package.name // ""),
    ecosystem: (.dependency.package.ecosystem // .security_vulnerability.package.ecosystem // ""),
    scope: (.dependency.scope // ""),
    ghsa: (.security_advisory.ghsa_id // ""),
    cve: (.security_advisory.cve_id // ""),
    severity: ((.security_advisory.severity // .security_vulnerability.severity // "unknown") | ascii_downcase),
    vulnerable_range: (.security_vulnerability.vulnerable_version_range // ""),
    patched_version: (.security_vulnerability.first_patched_version.identifier // null),
    summary: (.security_advisory.summary // "")
  } | . + {sev_rank: (.severity | sev_rank)};
def covering_pr($prs):
  .manifest as $m | .package as $pkg | .ghsa as $ghsa |
  ("<!-- merge-bot:dependabot-alerts:" + $m + " -->") as $marker |
  ([$prs[]? | select(
    ((.body // "") | contains($marker))
    or ((.is_dep // false) and (
      ((.files // []) | index($m) != null)
      or (($pkg != "") and (((.title // "") | ascii_downcase) | contains($pkg | ascii_downcase)))
    ))
    or (($ghsa != "") and ((((.title // "") + "\n" + (.body // "")) | contains($ghsa))))
  ) | .number] | first // null);
([.[]? | select((.state // "open") == "open") | norm_alert | . + {covered_by: covering_pr($open_prs)}]) as $all |
([$all[] | select(.covered_by == null and (.patched_version != null and .patched_version != ""))]
  | group_by(.manifest)
  | map({
      manifest: .[0].manifest,
      ecosystem: .[0].ecosystem,
      max_sev_rank: ([.[].sev_rank] | min),
      max_severity: (min_by(.sev_rank).severity),
      alert_count: length,
      packages: ([.[].package] | unique | sort),
      key: (.[0].manifest + ":" + ([.[].number] | sort | map(tostring) | join(","))),
      alerts: (sort_by(.sev_rank, .number))
    })
  | sort_by(.max_sev_rank, .manifest)) as $groups |
{
  total: ($all | length),
  uncovered_count: ([$groups[].alert_count] | add // 0),
  uncovered_groups: $groups,
  covered: ([$all[] | select(.covered_by != null)] | sort_by(.sev_rank, .number)),
  unpatchable: ([$all[] | select(.covered_by == null and (.patched_version == null or .patched_version == ""))] | sort_by(.sev_rank, .number))
}'
}

build_jq_programs

# ---------------------------------------------------------------------------
# read-only commands
# ---------------------------------------------------------------------------

read_ci_observed() { # echoes JSON object {"<pr>": <seconds>, ...} from $STATE_DIR/ci-observed.json
    local f="$STATE_DIR/ci-observed.json"
    if [ -f "$f" ] && jq -e 'type == "object"' "$f" >/dev/null 2>&1; then
        cat "$f"
    else
        printf '{}'
    fi
}

# Choose the cleanest completed CI duration for a green PR: prefer Buildkite's
# exact reported `pipeline_wall` over the bot's wait-loop wall-clock (which
# includes push-lag, polling overshoot, auto-merge delay, and retries).
resolve_observed_ci_seconds() { # $1 = pr JSON, [$2 = fallback wait elapsed seconds]
    local pr_json=$1 fallback=${2:-} w=""
    w=$(jq -r "$JQ_DEFS"'if ci_state == "green" then (pipeline_wall // empty | floor) else empty end' <<<"$pr_json" 2>/dev/null || true)
    if [[ "$w" =~ ^[0-9]+$ ]] && [ "$w" -ge 15 ]; then
        printf '%s' "$w"
    elif [[ "$fallback" =~ ^[0-9]+$ ]] && [ "$fallback" -ge 15 ]; then
        printf '%s' "$fallback"
    fi
}

record_ci_duration() { # $1 = pr, $2 = elapsed seconds
    local n=$1 sec=$2 f="$STATE_DIR/ci-observed.json" cur tmp
    [[ "$n" =~ ^[0-9]+$ && "$sec" =~ ^[0-9]+$ ]] || return 0
    [ "$sec" -ge 15 ] || return 0
    mkdir -p "$STATE_DIR"
    cur=$(read_ci_observed)
    tmp="$f.tmp.$$"
    # Keep the latest 200 entries so the cache stays bounded.
    if printf '%s' "$cur" | jq -c --arg k "$n" --argjson v "$sec" \
        '.[$k] = $v | if (keys | length) > 200 then (to_entries | .[-200:] | from_entries) else . end' \
        >"$tmp" 2>/dev/null; then
        mv -f "$tmp" "$f" 2>/dev/null || rm -f "$tmp"
    else
        rm -f "$tmp"
    fi
}

seed_observed_ci_from_prs() { # $1 = PR array JSON — persist completed green pipeline_wall durations before rebase
    local prs=$1 f="$STATE_DIR/ci-observed.json" updates cur merged tmp
    [ -n "${STATE_DIR:-}" ] || return 0
    updates=$(jq -c "$JQ_DEFS"'
        [.[] | select(ci_state == "green")
             | (pipeline_wall // 0 | floor) as $w
             | select($w >= 15 and .number != null)
             | {key: (.number | tostring), value: $w}]
        | from_entries' <<<"$prs" 2>/dev/null || echo '{}')
    [ "$updates" != '{}' ] && [ -n "$updates" ] || return 0
    cur=$(read_ci_observed)
    if jq -ne --argjson cur "$cur" --argjson upd "$updates" '($cur + $upd) == $cur' >/dev/null 2>&1; then
        return 0
    fi
    merged=$(jq -cn --argjson cur "$cur" --argjson upd "$updates" \
        '($cur + $upd) | if (keys | length) > 200 then (to_entries | .[-200:] | from_entries) else . end' 2>/dev/null || return 0)
    mkdir -p "$STATE_DIR" 2>/dev/null || return 0
    tmp="$f.tmp.$$"
    if printf '%s\n' "$merged" >"$tmp" 2>/dev/null; then
        mv -f "$tmp" "$f" 2>/dev/null || rm -f "$tmp"
    else
        rm -f "$tmp"
    fi
}

attach_observed_ci() { # stdin = PR array JSON (or single PR JSON with $1="single" [$2=pr_num])
    local mode=${1:-list} pr_num=${2:-} obs
    obs=$(read_ci_observed)
    if [ "$obs" = '{}' ]; then
        cat
    elif [ "$mode" = "single" ]; then
        jq --argjson obs "$obs" --arg n "$pr_num" \
            '. + {observedCiSeconds: ($obs[(if (.number != null) then (.number | tostring) else $n end)] // null)}'
    else
        jq --argjson obs "$obs" '[.[] | . + {observedCiSeconds: ($obs[(.number | tostring)] // null)}]'
    fi
}

# Merge StatusContext.description (which `gh pr list/view --json statusCheckRollup`
# omits) via a single lightweight GitHub GraphQL query so Buildkite's exact
# finished duration ("Build #N passed (9 minutes, 37 seconds)") and build
# number/state are available without needing a Buildkite API token.
attach_buildkite_statuses() { # stdin = PR array JSON (or single PR JSON with $1="single" $2=pr_num)
    local mode=${1:-list} pr_num=${2:-} input owner name gql raw
    input=$(cat)
    [ -n "${REPO:-}" ] || { printf '%s' "$input"; return 0; }
    owner=${REPO%%/*}
    name=${REPO#*/}
    if [ "$mode" = "single" ] && [[ "$pr_num" =~ ^[0-9]+$ ]]; then
        # shellcheck disable=SC2016 # GraphQL variables, not shell
        gql='query($owner:String!,$name:String!,$num:Int!){repository(owner:$owner,name:$name){pullRequest(number:$num){commits(last:1){nodes{commit{statusCheckRollup{contexts(first:40){nodes{__typename ... on StatusContext{context state description createdAt targetUrl}}}}}}}}}}'
        raw=$(gh_retry api graphql -f query="$gql" -f owner="$owner" -f name="$name" -F num="$pr_num" 2>/dev/null || true)
        if [ -n "$raw" ] && jq -e '.data.repository.pullRequest.commits.nodes[0].commit.statusCheckRollup.contexts.nodes' <<<"$raw" >/dev/null 2>&1; then
            local ctxs
            ctxs=$(jq -c '[.data.repository.pullRequest.commits.nodes[0].commit.statusCheckRollup.contexts.nodes[] | select(.__typename == "StatusContext")] | map({key: .context, value: .}) | from_entries' <<<"$raw" 2>/dev/null || echo '{}')
            printf '%s' "$input" | jq --argjson cm "$ctxs" '
                .statusCheckRollup = [(.statusCheckRollup // [])[] |
                    if .__typename == "StatusContext" and ($cm[.context] != null) then
                        . + {description: ($cm[.context].description // .description),
                             createdAt: ($cm[.context].createdAt // .createdAt),
                             targetUrl: ($cm[.context].targetUrl // .targetUrl)}
                    else . end]'
            return 0
        fi
        printf '%s' "$input"
        return 0
    fi
    # shellcheck disable=SC2016 # GraphQL variables, not shell
    gql='query($owner:String!,$name:String!){repository(owner:$owner,name:$name){pullRequests(states:OPEN,first:100){nodes{number commits(last:1){nodes{commit{statusCheckRollup{contexts(first:40){nodes{__typename ... on StatusContext{context state description createdAt targetUrl}}}}}}}}}}}'
    raw=$(gh_retry api graphql -f query="$gql" -f owner="$owner" -f name="$name" 2>/dev/null || true)
    if [ -n "$raw" ] && jq -e '.data.repository.pullRequests.nodes' <<<"$raw" >/dev/null 2>&1; then
        local by_pr
        by_pr=$(jq -c '
            [.data.repository.pullRequests.nodes[] | {
                key: (.number | tostring),
                value: ([.commits.nodes[0].commit.statusCheckRollup.contexts.nodes[]? | select(.__typename == "StatusContext")] | map({key: .context, value: .}) | from_entries)
            }] | from_entries' <<<"$raw" 2>/dev/null || echo '{}')
        printf '%s' "$input" | jq --argjson bp "$by_pr" '[.[] |
            ($bp[(.number | tostring)] // {}) as $cm |
            .statusCheckRollup = [(.statusCheckRollup // [])[] |
                if .__typename == "StatusContext" and ($cm[.context] != null) then
                    . + {description: ($cm[.context].description // .description),
                         createdAt: ($cm[.context].createdAt // .createdAt),
                         targetUrl: ($cm[.context].targetUrl // .targetUrl)}
                else . end]]'
        return 0
    fi
    printf '%s' "$input"
}


# Optional Buildkite API token lookup for live per-job counts (read_builds scope).
# Checks MERGE_BOT_BUILDKITE_TOKEN, BUILDKITE_API_TOKEN, then ~/.config/bk.yaml.
read_buildkite_token() {
    if [ -n "${MERGE_BOT_BUILDKITE_TOKEN:-}" ]; then
        printf '%s' "$MERGE_BOT_BUILDKITE_TOKEN"
        return 0
    fi
    if [ -n "${BUILDKITE_API_TOKEN:-}" ]; then
        printf '%s' "$BUILDKITE_API_TOKEN"
        return 0
    fi
    local cfg="${XDG_CONFIG_HOME:-$HOME/.config}/bk.yaml" tok=""
    if [ -f "$cfg" ]; then
        tok=$(awk '/^[[:space:]]*(api_token|token):[[:space:]]*/ { sub(/^[[:space:]]*(api_token|token):[[:space:]]*/, ""); gsub(/^["'\'']|["'\'']$/, ""); print; exit }' "$cfg" 2>/dev/null || true)
        [ -n "$tok" ] && printf '%s' "$tok"
    fi
}

# Fetch live script-job counts for pending Buildkite builds when a token is
# configured. Gracefully no-ops if no token is present or on any HTTP error.
enrich_buildkite_jobs() { # stdin = PR array JSON (or single PR JSON with $1="single")
    local mode=${1:-list} input tok
    input=$(cat)
    tok=$(read_buildkite_token)
    if [ -z "$tok" ] || ! command -v curl >/dev/null 2>&1; then
        printf '%s' "$input"
        return 0
    fi
    local targets
    if [ "$mode" = "single" ]; then
        targets=$(jq -r '[.statusCheckRollup[]? | select(.__typename == "StatusContext" and ((.context // "") | startswith("buildkite/")) and ((.state // "") | IN("PENDING","EXPECTED","REQUESTED")) and (.targetUrl != null)) | .targetUrl] | first // empty' <<<"$input" 2>/dev/null || true)
        if [[ "$targets" =~ ^https://buildkite\.com/([^/]+)/([^/]+)/builds/([0-9]+) ]]; then
            local org="${BASH_REMATCH[1]}" pipe="${BASH_REMATCH[2]}" bnum="${BASH_REMATCH[3]}" resp jobs_j
            resp=$(curl -fsS --max-time 3 -H "Authorization: Bearer $tok" \
                "https://api.buildkite.com/v2/organizations/$org/pipelines/$pipe/builds/$bnum" 2>/dev/null || true)
            if [ -n "$resp" ] && jq -e '.jobs | type == "array"' <<<"$resp" >/dev/null 2>&1; then
                jobs_j=$(jq -c --argjson bnum "$bnum" '
                    [.jobs[] | select(.type == "script")] as $js |
                    {
                      build: $bnum,
                      total: ($js | length),
                      done: ([$js[] | select((.state // "") | IN("passed","failed","canceled","skipped","timed_out","broken"))] | length),
                      running: ([$js[] | select((.state // "") | IN("running","assigned","accepted"))] | length)
                    }' <<<"$resp" 2>/dev/null || true)
                if [ -n "$jobs_j" ]; then
                    printf '%s' "$input" | jq --argjson bj "$jobs_j" '. + {bkJobs: $bj}'
                    return 0
                fi
            fi
        fi
        printf '%s' "$input"
        return 0
    fi
    local job_map='{}' count=0 num url
    while IFS=$'\t' read -r num url; do
        if [ -z "$num" ] || [ -z "$url" ]; then continue; fi
        [ "$count" -lt 6 ] || break
        if [[ "$url" =~ ^https://buildkite\.com/([^/]+)/([^/]+)/builds/([0-9]+) ]]; then
            local org="${BASH_REMATCH[1]}" pipe="${BASH_REMATCH[2]}" bnum="${BASH_REMATCH[3]}" resp jobs_j
            resp=$(curl -fsS --max-time 3 -H "Authorization: Bearer $tok" \
                "https://api.buildkite.com/v2/organizations/$org/pipelines/$pipe/builds/$bnum" 2>/dev/null || true)
            if [ -n "$resp" ] && jq -e '.jobs | type == "array"' <<<"$resp" >/dev/null 2>&1; then
                jobs_j=$(jq -c --argjson bnum "$bnum" '
                    [.jobs[] | select(.type == "script")] as $js |
                    {
                      build: $bnum,
                      total: ($js | length),
                      done: ([$js[] | select((.state // "") | IN("passed","failed","canceled","skipped","timed_out","broken"))] | length),
                      running: ([$js[] | select((.state // "") | IN("running","assigned","accepted"))] | length)
                    }' <<<"$resp" 2>/dev/null || true)
                if [ -n "$jobs_j" ]; then
                    job_map=$(jq -c --arg k "$num" --argjson v "$jobs_j" '.[$k] = $v' <<<"$job_map")
                fi
            fi
            count=$((count + 1))
        fi
    done < <(jq -r '.[] | select((.statusCheckRollup // []) | any(.__typename == "StatusContext" and ((.context // "") | startswith("buildkite/")) and ((.state // "") | IN("PENDING","EXPECTED","REQUESTED")))) | [(.number|tostring), ([.statusCheckRollup[] | select(.__typename == "StatusContext" and ((.context // "") | startswith("buildkite/")) and (.targetUrl != null)) | .targetUrl][0] // "")] | @tsv' <<<"$input" 2>/dev/null || true)
    if [ "$job_map" = '{}' ]; then
        printf '%s' "$input"
    else
        printf '%s' "$input" | jq --argjson jm "$job_map" '[.[] | if $jm[(.number|tostring)] != null then . + {bkJobs: $jm[(.number|tostring)]} else . end]'
    fi
}

retry_buildkite_build_url() { # $1=label $2=buildkite_url — retries failed/timed-out Buildkite script jobs via API; rc 0 if retried or already running/passed
    local label=$1 url=$2 tok org pipe bnum resp state retried=0 jid jname
    tok=$(read_buildkite_token)
    if [ -z "$tok" ]; then
        log "$label: cannot retry Buildkite jobs via API (no BUILDKITE_API_TOKEN / MERGE_BOT_BUILDKITE_TOKEN / bk.yaml)"
        return 1
    fi
    command -v curl >/dev/null 2>&1 || { log "$label: curl not found"; return 1; }
    if [[ ! "$url" =~ ^https://buildkite\.com/([^/]+)/([^/]+)/builds/([0-9]+) ]]; then
        log "$label: invalid Buildkite build URL: $url"
        return 1
    fi
    org="${BASH_REMATCH[1]}" pipe="${BASH_REMATCH[2]}" bnum="${BASH_REMATCH[3]}"
    resp=$(curl -fsS --max-time 15 -H "Authorization: Bearer $tok" \
        "https://api.buildkite.com/v2/organizations/$org/pipelines/$pipe/builds/$bnum" 2>>"$LOG_FILE") || {
        log "$label: failed to fetch Buildkite build $org/$pipe#$bnum"
        return 1
    }
    state=$(jq -r '.state // ""' <<<"$resp" 2>/dev/null || true)
    case "$state" in
        running | scheduled | passed)
            log "$label: Buildkite build $org/$pipe#$bnum is already $state"
            return 0
            ;;
    esac
    while IFS=$'\t' read -r jid jname; do
        [ -n "$jid" ] || continue
        if [ "$DRY_RUN" = "1" ]; then
            log "DRY-RUN: would retry Buildkite job $jid ($jname) on $org/$pipe#$bnum"
            retried=$((retried + 1))
            continue
        fi
        if curl -fsS --max-time 15 -X PUT -H "Authorization: Bearer $tok" \
            "https://api.buildkite.com/v2/organizations/$org/pipelines/$pipe/builds/$bnum/jobs/$jid/retry" >/dev/null 2>>"$LOG_FILE"; then
            log "$label: retried Buildkite job '$jname' ($jid) on $org/$pipe#$bnum"
            retried=$((retried + 1))
        else
            log "$label: failed to retry Buildkite job '$jname' ($jid) on $org/$pipe#$bnum (token needs write_builds scope)"
        fi
    done < <(jq -r '.jobs[]? | select(.type == "script" and ((.state // "") | IN("failed", "timed_out")) and (.id != null)) | [.id, (.name // .step_key // .id)] | @tsv' <<<"$resp" 2>/dev/null || true)
    if [ "$retried" -gt 0 ]; then
        return 0
    fi
    log "$label: no retryable failed Buildkite script jobs found on $org/$pipe#$bnum (state=$state)"
    return 1
}

retry_buildkite_failed_jobs() { # $1=pr — retries failed/timed-out Buildkite script jobs via API; rc 0 if retried or already running/passed
    local n=$1 pj url
    resolve_repo
    pj=$(ghw pr view "$n" --json statusCheckRollup 2>>"$LOG_FILE") || return 1
    url=$(jq -r '[.statusCheckRollup[]? | select(.__typename == "StatusContext" and ((.context // "") | startswith("buildkite/")) and (.targetUrl != null)) | .targetUrl] | first // empty' <<<"$pj" 2>/dev/null || true)
    if [ -z "$url" ]; then
        log "PR $n: no Buildkite build URL found in statusCheckRollup"
        return 1
    fi
    retry_buildkite_build_url "PR $n" "$url"
}

cmd_retry_ci() { # $1=pr — CLI helper to retry failed Buildkite jobs on a PR
    local n=${1:-}
    [ -n "$n" ] || die "retry-ci: PR number required"
    retry_buildkite_failed_jobs "$n"
}

scan_json() { # $1 = jq selection program (JQ_SCAN / JQ_SCAN_RED / ...); echoes the selected PR array
    local jqprog=$1 owner skip_json prs
    owner=${REPO%%/*}
    if [ -n "$SKIP_LABELS" ]; then
        skip_json=$(printf '%s' "$SKIP_LABELS" | tr ',' '\n' | jq -R . | jq -s .)
    else
        skip_json='[]'
    fi
    prs=$(ghw pr list --state open --limit 100 \
        --json number,title,baseRefName,headRefName,headRepository,headRepositoryOwner,author,isDraft,autoMergeRequest,maintainerCanModify,mergeStateStatus,mergeable,headRefOid,statusCheckRollup,files,labels,body) || return 1
    if [ -z "$prs" ] || ! jq -e 'type == "array"' <<<"$prs" >/dev/null 2>&1; then
        return 1
    fi
    prs=$(printf '%s' "$prs" | attach_buildkite_statuses | enrich_buildkite_jobs)
    seed_observed_ci_from_prs "$prs"
    prs=$(printf '%s' "$prs" | attach_observed_ci)
    local mb_json
    mb_json=$(main_broken_json)
    printf '%s' "$prs" | jq --arg owner "$owner" --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --argjson skip "$skip_json" --argjson mb "$mb_json" "$jqprog"
}

cmd_scan() {
    resolve_repo
    local out
    out=$(scan_json "$JQ_SCAN")
    jq -r '.[] | "PR #\(.number)\t\(if .upToDate then "up-to-date" else "needs-rebase" end)\test-CI=\(.expectedCiSeconds)s\t\(.mergeStateStatus)\t\(.title)"' <<<"$out" >&2
    printf '%s' "$out"
}

cmd_pick() {
    local out
    out=$(cmd_scan)
    printf '%s' "$out" | jq "$JQ_PICK"
}

cmd_status() {
    resolve_repo
    ghw pr view "$1" --json number,state,title,headRefName,headRefOid,mergeStateStatus,mergeable,isDraft,autoMergeRequest,statusCheckRollup
}

# ---------------------------------------------------------------------------
# dashboard: board_data (JSON snapshot) / board (plain) / watch (TUI)
# ---------------------------------------------------------------------------

bot_pid() { # echoes running bot PID from $STATE_DIR/lock.d/pid if alive, else empty
    local lockdir="$STATE_DIR/lock.d" pid
    [ -d "$lockdir" ] || return 0
    pid=$(cat "$lockdir/pid" 2>/dev/null || true)
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        printf '%s' "$pid"
    fi
}

UI_OWNED_BOT_PID=""

ui_start_bot() { # starts headless `run --headless` in background; echoes PID on stdout
    local pid
    pid=$(bot_pid)
    if [ -n "$pid" ]; then
        printf '%s' "$pid"
        return 0
    fi
    MERGE_BOT_STDERR_IS_LOG=1 nohup bash "$0" ${SELF_GLOBAL_ARGS[@]+"${SELF_GLOBAL_ARGS[@]}"} run --headless >>"$LOG_FILE" 2>&1 </dev/null &
    UI_OWNED_BOT_PID=$!
    # wait briefly for lock acquisition so the header reflects RUNNING
    local i=0
    while [ "$i" -lt 10 ]; do
        pid=$(bot_pid)
        [ -n "$pid" ] && break
        kill -0 "$UI_OWNED_BOT_PID" 2>/dev/null || break
        sleep 0.1
        i=$((i + 1))
    done
    printf '%s' "${pid:-$UI_OWNED_BOT_PID}"
}

ui_stop_bot() { # stops the running bot cleanly via SIGTERM; returns 0 if stopped
    local pid i=0
    pid=$(bot_pid)
    [ -n "$pid" ] || pid=$UI_OWNED_BOT_PID
    [ -n "$pid" ] || return 1
    kill -TERM "$pid" 2>/dev/null || true
    while [ "$i" -lt 20 ]; do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.1
        i=$((i + 1))
    done
    UI_OWNED_BOT_PID=""
    return 0
}

TUI_ACT_PR=""
TUI_ACT_PHASE=""
tui_active_pr_phase() { # $1=current_action -> sets TUI_ACT_PR and TUI_ACT_PHASE (pre-ci|waiting-ci|merging|"")
    local a=$1 re='PR #([0-9]+)'
    TUI_ACT_PR=""
    TUI_ACT_PHASE=""
    [ -n "$a" ] || return 0
    # Dependabot review and standby peer notices are not local active merge PRs.
    [[ "$a" == *"Dependabot"* ]] && return 0
    [[ "$a" == standby* ]] && return 0
    if [[ "$a" =~ $re ]]; then
        TUI_ACT_PR=${BASH_REMATCH[1]}
        case "$a" in
            "fixing CI"* | "rebasing "* | "resolving conflicts"* | "pushing "*)
                TUI_ACT_PHASE="pre-ci"
                ;;
            "waiting for merge"* | "waiting for PR "*" to merge"* | "merging "*)
                TUI_ACT_PHASE="merging"
                ;;
            "waiting"*)
                TUI_ACT_PHASE="waiting-ci"
                ;;
            *)
                TUI_ACT_PR=""
                TUI_ACT_PHASE=""
                ;;
        esac
    fi
}

board_data() { # echoes one JSON blob: now/repo/alive/state_dir/decision/dash/work/log
    resolve_repo
    local now now_local lockdir pid alive cur_act cur_raw cur_ts cur_elapsed_s owner skip_json prs inflight ipr scan dec dash works w head branch dirty logj
    now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    now_local=$(date +%H:%M:%S)
    alive="not running (no lock)"
    cur_act=""
    cur_elapsed_s="null"
    lockdir="$STATE_DIR/lock.d"
    pid=$(bot_pid)
    if [ -n "$pid" ]; then
        alive="RUNNING (pid $pid)"
        if [ -f "$STATE_DIR/current-action" ]; then
            cur_raw=$(head -n 1 "$STATE_DIR/current-action" 2>/dev/null || true)
            if [[ "$cur_raw" == *$'\t'* ]]; then
                cur_ts=${cur_raw%%$'\t'*}
                cur_act=${cur_raw#*$'\t'}
                if [[ "$cur_ts" =~ ^[0-9]+$ ]]; then
                    cur_elapsed_s=$(($(date +%s) - cur_ts))
                    [ "$cur_elapsed_s" -lt 0 ] && cur_elapsed_s=0
                fi
            else
                cur_act=$cur_raw
            fi
        fi
    elif [ -d "$lockdir" ]; then
        pid=$(cat "$lockdir/pid" 2>/dev/null || true)
        alive="not running (stale lock, pid ${pid:-?})"
    fi
    owner=${REPO%%/*}
    if [ -n "$SKIP_LABELS" ]; then
        skip_json=$(printf '%s' "$SKIP_LABELS" | tr ',' '\n' | jq -R . | jq -s .)
    else
        skip_json='[]'
    fi
    prs=$(ghw pr list --state open --limit 100 \
        --json number,title,baseRefName,headRefName,headRepository,headRepositoryOwner,author,isDraft,autoMergeRequest,maintainerCanModify,mergeStateStatus,mergeable,headRefOid,statusCheckRollup,files,labels,body) || return 1
    if [ -z "$prs" ] || ! jq -e 'type == "array"' <<<"$prs" >/dev/null 2>&1; then
        return 1
    fi
    prs=$(printf '%s' "$prs" | attach_buildkite_statuses | enrich_buildkite_jobs)
    seed_observed_ci_from_prs "$prs"
    prs=$(printf '%s' "$prs" | attach_observed_ci)
    local mb_json
    mb_json=$(main_broken_json)
    inflight=$(printf '%s' "$prs" | jq --arg owner "$owner" --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --argjson skip "$skip_json" "$JQ_INFLIGHT" 2>/dev/null || echo '[]')
    scan=$(printf '%s' "$prs" | jq --arg owner "$owner" --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --argjson skip "$skip_json" --argjson mb "$mb_json" "$JQ_SCAN" 2>/dev/null || echo '[]')
    local act_pr=""
    if [ -n "$pid" ]; then
        tui_active_pr_phase "$cur_act"
        act_pr=$TUI_ACT_PR
    fi
    local scan_next=$scan inflight_next=$inflight
    if [ -n "$act_pr" ]; then
        scan_next=$(printf '%s' "$scan" | jq --arg p "$act_pr" '[.[] | select((.number | tostring) != $p)]' 2>/dev/null || echo '[]')
        inflight_next=$(printf '%s' "$inflight" | jq --arg p "$act_pr" '[.[] | select((.number | tostring) != $p)]' 2>/dev/null || echo '[]')
    fi
    dec=$(printf '%s' "$scan_next" | jq "$JQ_PICK" 2>/dev/null || echo '{"action":"error"}')
    ipr=$(jq -r '.[0].number // empty' <<<"$inflight_next")
    if [ -n "$ipr" ]; then
        local icount
        icount=$(jq 'length' <<<"$inflight_next")
        dec=$(jq -nc --argjson pr "$ipr" --argjson count "$icount" --argjson next "$dec" '{action:"wait-inflight", pr:$pr, count:$count, next:$next}')
    fi
    dash=$(printf '%s' "$prs" | jq --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --arg act_pr "$act_pr" --argjson mb "$mb_json" "$JQ_DASH"' | map(select(($act_pr == "") or ((.number | tostring) != $act_pr)))' 2>/dev/null || echo '[]')
    local dep_open=0 dep_alerts=0
    dep_open=$(printf '%s' "$prs" | jq '[.[] | select((.isDraft // false | not) and ((.author.login // "") | IN("app/dependabot", "dependabot[bot]")))] | length' 2>/dev/null || echo 0)
    dep_alerts=$(dependabot_alerts_count_cached 2>/dev/null || echo 0)
    [[ "$dep_alerts" =~ ^[0-9]+$ ]] || dep_alerts=0
    works='[]'
    if [ -d "$STATE_DIR/work" ]; then
        for w in "$STATE_DIR/work"/pr-*/; do
            [ -d "$w" ] || continue
            head=$(git -C "$w" rev-parse --short HEAD 2>/dev/null || echo '?')
            branch=$(git -C "$w" branch --show-current 2>/dev/null || true)
            dirty=no
            [ -n "$(git -C "$w" status --porcelain 2>/dev/null)" ] && dirty=yes
            works=$(jq -c --arg n "$(basename "$w")" --arg h "$head" --arg b "${branch:-<detached>}" --arg d "$dirty" \
                '. + [{name:$n, head:$h, branch:$b, dirty:$d}]' <<<"$works")
        done
    fi
    logj='[]'
    local log_age_s="null"
    if [ -f "$LOG_FILE" ]; then
        log_age_s=$(perl -e 'my $m=(stat($ARGV[0]))[9]; print(defined($m) ? (time - $m) : "null")' "$LOG_FILE" 2>/dev/null || echo "null")
        [[ "$log_age_s" =~ ^-?[0-9]+$ ]] && [ "$log_age_s" -lt 0 ] && log_age_s=0
        [[ "$log_age_s" =~ ^[0-9]+$ ]] || log_age_s="null"
        logj=$(tail -n 500 "$LOG_FILE" 2>/dev/null \
            | perl -pe 's/\e\[[0-9;?]*[ -\/]*[@-~]//g; s/\e\][^\a\e]*(?:\a|\e\\)//g; s/^.*\r//; s/\t/  /g; s/[\x00-\x08\x0b-\x1f\x7f]//g' \
            | jq -R . | jq -s .)
    fi
    local histj='[]' today_j='{"merged":0,"failed":0}'
    if [ -f "$STATE_DIR/history.jsonl" ]; then
        local today_d
        today_d=$(date -u +%Y-%m-%d)
        histj=$(tail -n 50 "$STATE_DIR/history.jsonl" 2>/dev/null | jq -sc 'reverse' 2>/dev/null || echo '[]')
        today_j=$(jq -sc --arg d "$today_d" '{
            merged: ([.[] | select(.date == $d and .outcome == "merged")] | length),
            failed: ([.[] | select(.date == $d and .outcome != "merged")] | length)
        }' "$STATE_DIR/history.jsonl" 2>/dev/null || echo '{"merged":0,"failed":0}')
    fi
    local paused_j=false lease_role="local"
    is_paused && paused_j=true
    if [ -n "$pid" ] && [ "$REMOTE_LOCK" = "1" ]; then
        if [ -f "$STATE_DIR/remote-lease-oid" ] && [ ! -f "$STATE_DIR/remote-lease-lost" ]; then
            lease_role="leader"
        elif [ -f "$STATE_DIR/remote-lease-peer.json" ] || [[ "$cur_act" == standby* ]]; then
            lease_role="standby"
        fi
    fi
    jq -n --arg now "$now" --arg now_local "$now_local" --arg repo "$REPO" --arg alive "$alive" --argjson paused "$paused_j" --arg lease_role "$lease_role" --arg cur "$cur_act" --argjson cur_el "$cur_elapsed_s" --arg sd "$STATE_DIR" \
        --argjson dec "$dec" --argjson racing "$inflight" --argjson dash "$dash" --argjson works "$works" --argjson log "$logj" --argjson log_age "$log_age_s" \
        --argjson history "$histj" --argjson today "$today_j" --argjson dep_open "${dep_open:-0}" --argjson dep_alerts "${dep_alerts:-0}" --argjson mb "$mb_json" \
        '{now:$now, now_local:$now_local, repo:$repo, alive:$alive, paused:$paused, lease_role:$lease_role, current_action:$cur, current_action_elapsed_s:$cur_el, state_dir:$sd, decision:$dec, racing:$racing, dash:$dash, work:$works, log:$log, log_age_s:$log_age, history:$history, today_stats:$today, dependabot_open:$dep_open, dependabot_alerts:$dep_alerts, main_broken:$mb}'
}

cmd_board() {
    local d
    d=$(board_data)
    echo "merge-bot board — $(jq -r '.now // ""' <<<"$d")  repo=$(jq -r '.repo // "?"' <<<"$d")"
    echo "bot: $(jq -r '.alive // "?"' <<<"$d")   state-dir: $(jq -r .state_dir <<<"$d")"
    local cur mb_line
    cur=$(jq -r '.current_action // ""' <<<"$d")
    if [ -n "$cur" ]; then
        echo "current: $cur"
    fi
    mb_line=$(jq -r 'if .main_broken != null then "MAIN CI BROKEN (scope=\(.main_broken.scope // "*")\(if .main_broken.fix_pr != null then ", waiting for fix PR #\(.main_broken.fix_pr)" else "" end)): \(.main_broken.reason // "")" else "" end' <<<"$d")
    if [ -n "$mb_line" ]; then
        echo "gate: $mb_line"
    fi
    echo "next: $(jq -c .decision <<<"$d")"
    if [ "$(jq '(.racing // []) | length' <<<"$d")" -gt 1 ]; then
        echo
        echo "racing (up-to-date + auto-merge + CI running):"
        jq -r '(.racing // [])[] | "  #\(.number)\t\(.mergeStateStatus)\t\(.title)"' <<<"$d"
    fi
    echo
    echo "queue (open PRs with auto-merge):"
    if [ "$(jq '.dash | length' <<<"$d")" = "0" ]; then
        echo "  (none)"
    else
        jq -r '(.dash // [])[] |
            "  #\(.number)  \(.bucket)\t" +
            (if .bucket == "ignored-red" or .bucket == "fix-red" then "failed: \(.failed | join(","))"
             elif .bucket == "blocked-main" then "main CI broken"
             elif .bucket == "stacked" then (.stackedReason // "stacked")
             elif .bucket == "ci-running" then
               (if (.checksKind // "") == "jobs" then "\(.checksDone)/\(.checksTotal) jobs (est=\(.est)s)"
                elif (.checksKind // "") == "buildkite" then "bk" + (if .bkBuild != null then " #\(.bkBuild)" else "" end) + " (est=\(.est)s)"
                elif (.checksKind // "") == "queued" then "CI queued (est=\(.est)s)"
                elif (.checksTotal // 0) > 0 then "\(.checksDone)/\(.checksTotal) checks (est=\(.est)s)"
                else "est-CI=\(.est)s" end)
             else "est-CI=\(.est)s" end) +
            "\t\(.mss)\t\(.title)"' <<<"$d"
    fi
    echo
    echo "in-flight worktrees:"
    if [ "$(jq '.work | length' <<<"$d")" = "0" ]; then
        echo "  (none)"
    else
        jq -r '(.work // [])[] | "  \(.name)  head=\(.head)  branch=\(.branch)  dirty=\(.dirty)"' <<<"$d"
    fi
    echo
    echo "last log lines:"
    if [ "$(jq '.log | length' <<<"$d")" = "0" ]; then
        echo "  (no log yet)"
    else
        jq -r '.log[] | "  " + .' <<<"$d"
    fi
}

tui_fmt_dur() { # $1=seconds -> human-readable duration (45s, 2m, 1m44s, 1h05m)
    local s=$1
    if ! [[ "$s" =~ ^[0-9]+$ ]]; then
        printf '%s' "${s}s"
        return 0
    fi
    if [ "$s" -lt 60 ]; then
        printf '%ds' "$s"
    elif [ "$s" -lt 3600 ]; then
        local m=$((s / 60)) rem=$((s % 60))
        if [ "$rem" -eq 0 ]; then
            printf '%dm' "$m"
        else
            printf '%dm%ds' "$m" "$rem"
        fi
    else
        local h=$((s / 3600)) m=$(((s % 3600) / 60))
        printf '%dh%02dm' "$h" "$m"
    fi
}

tui_iso_elapsed() { # $1=start ISO8601 UTC [$2=now ISO8601 UTC] -> non-negative elapsed seconds or empty
    local start_iso=${1:-} now_iso=${2:-} el
    [ -n "$start_iso" ] && [ "$start_iso" != "null" ] && [ "$start_iso" != "-" ] || return 0
    if [ -n "$now_iso" ] && [ "$now_iso" != "null" ]; then
        el=$(jq -rn --arg s "$start_iso" --arg n "$now_iso" '(($n | fromdateiso8601) - ($s | fromdateiso8601)) | floor' 2>/dev/null || true)
    else
        el=$(jq -rn --arg s "$start_iso" '(now - ($s | fromdateiso8601)) | floor' 2>/dev/null || true)
    fi
    if [[ "$el" =~ ^-?[0-9]+$ ]]; then
        [ "$el" -lt 0 ] && el=0
        printf '%s' "$el"
    fi
}

# Format CI progress cleanly for both single-line Buildkite statuses and
# multi-check CI pipelines:
#   $1=kind (jobs|buildkite|queued|checks) $2=done $3=total $4=bk_build
#   $5=bk_running $6=bk_started_at $7=est_s $8=now_iso [$9=verbose (0|1)]
tui_fmt_ci_progress() {
    local kind=${1:-checks} cdone=${2:-0} ctot=${3:-0} bkb=${4:-} bkrun=${5:-0} bkstart=${6:-} est=${7:-0} now_iso=${8:-} verbose=${9:-0}
    [ "$bkb" = "null" ] || [ "$bkb" = "-" ] && bkb=""
    [ "$bkstart" = "null" ] || [ "$bkstart" = "-" ] && bkstart=""
    case "$kind" in
        jobs)
            if [ "$verbose" = "1" ] && [ "${bkrun:-0}" -gt 0 ]; then
                printf '%s/%s jobs (%s running)' "$cdone" "$ctot" "$bkrun"
            else
                printf '%s/%s jobs' "$cdone" "$ctot"
            fi
            ;;
        buildkite)
            local el="" prefix="bk"
            [ -n "$bkb" ] && prefix="bk #$bkb"
            [ "$verbose" = "1" ] && { prefix="buildkite"; [ -n "$bkb" ] && prefix="buildkite #$bkb"; }
            el=$(tui_iso_elapsed "$bkstart" "$now_iso")
            if [ -n "$el" ] && [ "${est:-0}" -gt 0 ]; then
                printf '%s %s/~%s' "$prefix" "$(tui_fmt_dur "$el")" "$(tui_fmt_dur "$est")"
            elif [ -n "$el" ]; then
                printf '%s %s' "$prefix" "$(tui_fmt_dur "$el")"
            elif [ "${est:-0}" -gt 0 ]; then
                printf '%s ~%s' "$prefix" "$(tui_fmt_dur "$est")"
            else
                printf '%s running' "$prefix"
            fi
            ;;
        queued)
            if [ "${est:-0}" -gt 0 ]; then
                printf 'CI queued ~%s' "$(tui_fmt_dur "$est")"
            else
                printf 'CI queued'
            fi
            ;;
        *)
            if [ "${ctot:-0}" -gt 0 ]; then
                printf '%s/%s checks' "$cdone" "$ctot"
            elif [ "${est:-0}" -gt 0 ]; then
                printf 'est=%s' "$(tui_fmt_dur "$est")"
            fi
            ;;
    esac
}

tui_fit() { # $1=string $2=width -> string truncated/padded to exactly width chars
    local s=$1 w=$2
    # Expand tabs and strip CR/LF so terminal column width matches ${#s} and
    # no line wraps past the box border and pushes the top off-screen.
    s=${s//$'\t'/  }
    s=${s//$'\r'/}
    s=${s//$'\n'/ }
    if [ "${#s}" -gt "$w" ]; then s="${s:0:$w}"; fi
    printf '%s%*s' "$s" "$((w - ${#s}))" ""
}

tui_ellipsize() { # $1=string $2=width -> string trimmed to <= width chars with ellipsis if truncated
    local s=$1 w=$2 ell="…"
    s=${s//$'\t'/  }
    s=${s//$'\r'/}
    s=${s//$'\n'/ }
    [ "$w" -le 0 ] && return 0
    if [ "${#s}" -le "$w" ]; then
        printf '%s' "$s"
        return 0
    fi
    # In single-byte locales (e.g. LC_ALL=C), UTF-8 ellipsis counts as 3 bytes.
    [ "${#ell}" -gt 1 ] && ell="..."
    if [ "$w" -le "${#ell}" ]; then
        printf '%s' "${s:0:$w}"
    else
        printf '%s%s' "${s:0:$((w - ${#ell}))}" "$ell"
    fi
}

TUI_WRAPPED=()
tui_wrap() { # $1=text $2=width [$3=cont_indent]; populates TUI_WRAPPED array without forks
    local s=$1 w=$2 indent=${3:-}
    TUI_WRAPPED=()
    s=${s//$'\t'/  }
    s=${s//$'\r'/}
    s=${s//$'\n'/ }
    if [ "$w" -lt 1 ]; then w=1; fi
    if [ "${#s}" -le "$w" ]; then
        TUI_WRAPPED=("$s")
        return 0
    fi
    local first=1 avail chunk pre nextc
    while [ -n "$s" ]; do
        if [ "$first" = "1" ]; then
            avail=$w
        else
            if [ $((w - ${#indent})) -lt 8 ]; then
                indent=""
            fi
            avail=$((w - ${#indent}))
        fi
        if [ "${#s}" -le "$avail" ]; then
            if [ "$first" = "1" ]; then
                TUI_WRAPPED+=("$s")
            else
                TUI_WRAPPED+=("${indent}${s}")
            fi
            break
        fi
        chunk=${s:0:$avail}
        nextc=${s:$avail:1}
        if [ "$nextc" = " " ]; then
            s=${s:$((avail + 1))}
            while [ "${s:0:1}" = " " ]; do s=${s:1}; done
        else
            pre=${chunk% *}
            if [ "$pre" != "$chunk" ] && [ -n "${pre// /}" ]; then
                chunk=$pre
                s=${s:$((${#pre} + 1))}
                while [ "${s:0:1}" = " " ]; do s=${s:1}; done
            else
                s=${s:$avail}
            fi
        fi
        if [ "$first" = "1" ]; then
            TUI_WRAPPED+=("$chunk")
            first=0
        else
            TUI_WRAPPED+=("${indent}${chunk}")
        fi
    done
}

tui_slice_pan() { # $1=text $2=width $3=pan -> single-line slice shifted right by pan cols with ellipsis
    local s=$1 w=$2 pan=${3:-0} lead="‹"
    s=${s//$'\t'/  }
    s=${s//$'\r'/}
    s=${s//$'\n'/ }
    [ "$w" -le 0 ] && return 0
    if [ "$pan" -le 0 ]; then
        tui_ellipsize "$s" "$w"
        return 0
    fi
    if [ "${#s}" -le "$pan" ]; then
        return 0
    fi
    [ "${#lead}" -gt 1 ] && lead="<"
    if [ "$w" -le "${#lead}" ]; then
        printf '%s' "${s:$pan:$w}"
    else
        printf '%s%s' "$lead" "$(tui_ellipsize "${s:$pan}" "$((w - ${#lead}))")"
    fi
}

tui_push_wrapped() { # $1=ansi_prefix $2=text $3=width [$4=cont_indent]; appends boxed rows to caller's frame[]
    local pfx=$1 text=$2 w=$3 indent=${4:-} seg
    if [ "${UI_WRAP:-1}" = "0" ]; then
        seg=$(tui_slice_pan "$text" "$w" "${UI_PAN:-0}")
        if [ -n "$pfx" ]; then
            frame+=("│ ${pfx}$(tui_fit "$seg" "$w")${C_RESET} │")
        else
            frame+=("│ $(tui_fit "$seg" "$w") │")
        fi
        return 0
    fi
    tui_wrap "$text" "$w" "$indent"
    for seg in ${TUI_WRAPPED[@]+"${TUI_WRAPPED[@]}"}; do
        if [ -n "$pfx" ]; then
            frame+=("│ ${pfx}$(tui_fit "$seg" "$w")${C_RESET} │")
        else
            frame+=("│ $(tui_fit "$seg" "$w") │")
        fi
    done
}

tui_fmt_log_line() { # $1=log line -> shortens leading [YYYY-MM-DDTHH:MM:SSZ] to [HH:MM:SS] for TUI display
    local s=$1 re='^\[[0-9]{4}-[0-9]{2}-[0-9]{2}T([0-9]{2}:[0-9]{2}:[0-9]{2})Z\](.*)$'
    if [[ "$s" =~ $re ]]; then
        printf '[%s]%s' "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
    else
        printf '%s' "$s"
    fi
}

tui_emit_log_rows() { # $1=board_json $2=logroom $3=width; appends up to $logroom boxed LOG rows to caller's frame[]
    local d=$1 logroom=$2 cw=$3 line seg re='^\[[0-9]{4}-[0-9]{2}-[0-9]{2}T([0-9]{2}:[0-9]{2}:[0-9]{2})Z\](.*)$'
    [ "$logroom" -gt 0 ] || return 0
    local -a raw_logs=() wrapped_logs=()
    while IFS= read -r line; do raw_logs+=("$line"); done < <(jq -r '(.log // [])[]' <<<"$d" | tail -n "$logroom")
    for line in ${raw_logs[@]+"${raw_logs[@]}"}; do
        if [[ "$line" =~ $re ]]; then
            line="[${BASH_REMATCH[1]}]${BASH_REMATCH[2]}"
        fi
        if [ "${UI_WRAP:-1}" = "0" ]; then
            wrapped_logs+=("$(tui_slice_pan "$line" "$cw" "${UI_PAN:-0}")")
        else
            tui_wrap "$line" "$cw" "  "
            for seg in ${TUI_WRAPPED[@]+"${TUI_WRAPPED[@]}"}; do
                wrapped_logs+=("$seg")
            done
        fi
    done
    local total=${#wrapped_logs[@]} start=0 i
    if [ "$total" -gt "$logroom" ]; then
        start=$((total - logroom))
    fi
    for ((i = start; i < total; i++)); do
        frame+=("│ ${C_DIM}$(tui_fit "${wrapped_logs[$i]}" "$cw")${C_RESET} │")
    done
}

tui_hline() { # $1=left $2=title (with spaces) $3=right $4=width [$5=dash char, default ─]
    local left=$1 title=$2 right=$3 w=$4 dash=${5:-─} t
    t="$dash$title "
    if [ "${#t}" -gt $((w - 2)) ]; then t="${t:0:$((w - 2))}"; fi
    printf '%s%s%s%s' "$left" "$t" "$(printf '%*s' "$((w - 2 - ${#t}))" '' | tr ' ' "$dash")" "$right"
}

tui_footer() { # $1=interval $2=width -> adaptive footer text (with surrounding spaces) that never chops mid-word
    local interval=$1 w=$2 sep=" · " cand
    local max=$((w - 4))
    [ "$max" -lt 10 ] && max=10
    local -a tiers=(
        " ↑/↓:sel${sep}s:start/stop${sep}p:pause${sep}i:detail${sep}l:enqueue${sep}u:unauto${sep}o:open${sep}R:retry-red${sep}w:wrap${sep}L:log${sep}?:help${sep}q:quit (${interval}s) "
        " ↑/↓:sel${sep}s:start/stop${sep}p:pause${sep}i:detail${sep}l:enqueue${sep}u:unauto${sep}w:wrap${sep}L:log${sep}?:help${sep}q:quit (${interval}s) "
        " ↑/↓:sel${sep}s:start/stop${sep}i:detail${sep}w:wrap${sep}L:log${sep}?:help${sep}q:quit (${interval}s) "
        " ↑/↓:sel${sep}s:bot${sep}w:wrap${sep}L:log${sep}?:help${sep}q:quit (${interval}s) "
        " s:bot${sep}L:log${sep}?:help${sep}q:quit "
        " ?:help${sep}q:quit "
    )
    for cand in "${tiers[@]}"; do
        if [ "${#cand}" -le "$max" ]; then
            printf '%s' "$cand"
            return 0
        fi
    done
    printf ' q:quit '
}

tui_size() { # sets TUI_W and TUI_H from current terminal size (handles resizes)
    local sz="" cols="" lines=""
    if [ -t 1 ] && [ -t 0 ]; then
        # Query kernel TIOCGWINSZ via stty size on stdin/tty (unlike `$(tput cols)`,
        # which sees stdout as a pipe inside command substitution and falls back to 80x24).
        sz=$(stty size <&0 2>/dev/null || stty size </dev/tty 2>/dev/null || true)
        if [ -n "$sz" ]; then
            read -r lines cols <<<"$sz"
        fi
    fi
    TUI_W=${cols:-${COLUMNS:-80}}
    TUI_H=${lines:-${LINES:-24}}
    if [ "$TUI_W" -lt 40 ]; then TUI_W=40; fi
    if [ "$TUI_H" -lt 10 ]; then TUI_H=10; fi
}

UI_SEL_IDX=0
UI_SEL_PR=""
UI_ROW_COUNT=0
UI_MSG=""
UI_HELP=0
UI_LOG_FULL=0
UI_LOG_SCROLL=0
UI_LOG_TOTAL=0
UI_DETAIL=0
UI_HISTORY=0
UI_SKIPPED=0
UI_SKIPPED_JSON='[]'
UI_SKIPPED_IDX=0
UI_SKIPPED_PR=""
UI_SKIPPED_COUNT=0
UI_DEPENDABOT=0
UI_DEP_JSON='{"new":[],"retry":[],"other":[]}'
UI_DEP_ALERTS_JSON='{"total":0,"uncovered_count":0,"uncovered_groups":[],"covered":[],"unpatchable":[]}'
UI_DEP_IDX=0
UI_DEP_PR=""
UI_DEP_COUNT=0
UI_WRAP=1
UI_PAN=0
UI_RESIZED=0

fetch_bot_disabled_prs() { # on-demand query for open un-queued PRs whose auto-merge the bot disabled
    resolve_repo
    local raw
    if ! raw=$(ghw pr list --state open --limit 100 \
        --json number,title,isDraft,mergeStateStatus,statusCheckRollup,autoMergeRequest,labels,comments 2>>"$LOG_FILE"); then
        UI_SKIPPED_JSON='[]'
        return 1
    fi
    UI_SKIPPED_JSON=$(jq -c --arg qlabel "$QUEUE_LABEL" "$JQ_BOT_DISABLED" <<<"$raw" 2>/dev/null || echo '[]')
}
UI_KEY=""
UI_STTY=""
UI_UPDATE_BLOB=""
UI_UPDATE_CHECKED=0

tui_check_update() { # throttled (60s) check for a newer bin/merge-bot.sh on origin/$BASE_BRANCH
    [ -n "${MERGE_BOT_NO_SELF_UPDATE:-}" ] && return 0
    local now_s
    now_s=$(date +%s)
    if [ $((now_s - UI_UPDATE_CHECKED)) -lt 60 ]; then
        return 0
    fi
    UI_UPDATE_CHECKED=$now_s
    UI_UPDATE_BLOB=$(self_update_plan 2>/dev/null || true)
}

tui_reload_self() { # fetches latest script and re-execs TUI cleanly without stopping the daemon
    local blob srepo script_rel next tmp
    blob=$(self_update_plan 2>/dev/null || true)
    if [ -z "$blob" ]; then
        UI_UPDATE_BLOB=""
        UI_MSG="Already on latest version"
        return 1
    fi
    srepo=$(self_update_repo 2>/dev/null || true)
    script_rel=$(self_update_script_rel 2>/dev/null || true)
    if [ -z "$srepo" ] || [ -z "$script_rel" ]; then
        UI_MSG="⚠ Cannot locate source repo for reload"
        return 1
    fi
    mkdir -p "$STATE_DIR"
    next="$STATE_DIR/merge-bot-ui-next.sh"
    tmp="$STATE_DIR/merge-bot-ui-next.tmp.$$"
    if ! git -C "$srepo" show "origin/$BASE_BRANCH:$script_rel" >"$tmp" 2>>"$LOG_FILE"; then
        rm -f "$tmp"
        UI_MSG="⚠ Failed to fetch updated script (see LOG)"
        return 1
    fi
    if ! bash -n "$tmp" 2>>"$LOG_FILE"; then
        rm -f "$tmp"
        UI_MSG="⚠ Updated script failed bash -n; staying on current version"
        return 1
    fi
    mv -f "$tmp" "$next"
    # Restore terminal state and leave any running daemon untouched across exec.
    UI_OWNED_BOT_PID=""
    if [ -n "$UI_STTY" ]; then stty "$UI_STTY" <&0 2>/dev/null || true; fi
    printf '\033[?25h\033[?1049l'
    export MERGE_BOT_REFERENCES_DIR="${REFERENCES_DIR:-$srepo/.vibe/skills/merge-bot/references}"
    export MERGE_BOT_SOURCE_REPO="$srepo"
    export MERGE_BOT_SOURCE_REL="$script_rel"
    export MERGE_BOT_UPDATED_BLOB="$blob"
    export MERGE_BOT_STATE_DIR="$STATE_DIR"
    export MERGE_BOT_REPO="$REPO"
    exec bash "$next" ${SELF_ARGS[@]+"${SELF_ARGS[@]}"}
}

tui_draw() { # $1=board_data json $2=refresh seconds; renders one full-screen frame
    local d=$1 interval=$2 W H cw
    tui_size
    W=$TUI_W
    H=$TUI_H
    cw=$((W - 4)) # inner width: │ + space + content + space + │
    local ver
    ver=$(git -C "${MERGE_BOT_SOURCE_REPO:-$SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo '?')
    local -a frame=()
    local act pr est bucket num mss title line plain col wname head branch dirty
    # daemon status banner + current action line (what the running bot is doing right now)
    local cur_act cur_el alive_str paused_str lease_role bot_badge="STOPPED" daemon_line
    local t_merged t_failed dep_open_cnt dep_alerts_cnt today_str="" now_iso
    now_iso=$(jq -r '.now // ""' <<<"$d")
    cur_act=$(jq -r '.current_action // ""' <<<"$d")
    cur_el=$(jq -r '.current_action_elapsed_s // ""' <<<"$d")
    alive_str=$(jq -r '.alive // ""' <<<"$d")
    paused_str=$(jq -r '.paused // false' <<<"$d")
    lease_role=$(jq -r '.lease_role // ""' <<<"$d")
    t_merged=$(jq -r '.today_stats.merged // 0' <<<"$d")
    t_failed=$(jq -r '.today_stats.failed // 0' <<<"$d")
    dep_open_cnt=$(jq -r '.dependabot_open // 0' <<<"$d")
    dep_alerts_cnt=$(jq -r '.dependabot_alerts // 0' <<<"$d")
    if [ "${t_merged:-0}" -gt 0 ] || [ "${t_failed:-0}" -gt 0 ]; then
        today_str="  · today: ${t_merged} merged"
        [ "${t_failed:-0}" -gt 0 ] && today_str="${today_str}, ${t_failed} failed"
    fi
    if [ "${dep_open_cnt:-0}" -gt 0 ] && [ "${dep_alerts_cnt:-0}" -gt 0 ]; then
        today_str="${today_str}  · dependabot: ${dep_open_cnt} PRs, ${dep_alerts_cnt} alerts (D)"
    elif [ "${dep_open_cnt:-0}" -gt 0 ]; then
        today_str="${today_str}  · dependabot: ${dep_open_cnt} (D)"
    elif [ "${dep_alerts_cnt:-0}" -gt 0 ]; then
        today_str="${today_str}  · dependabot: ${dep_alerts_cnt} alerts (D)"
    fi
    if [[ "$alive_str" == RUNNING* ]]; then
        if [ "$paused_str" = "true" ]; then
            bot_badge="PAUSED"
            tui_push_wrapped "${C_YELLOW}${C_BOLD}" "⏸ DAEMON PAUSED (${alive_str#RUNNING }) — press p to resume${today_str}" "$cw" "  "
        elif [ "$lease_role" = "standby" ] || [[ "$cur_act" == standby* ]]; then
            bot_badge="STANDBY"
            tui_push_wrapped "${C_BLUE}${C_BOLD}" "◎ DAEMON STANDBY (${alive_str#RUNNING }) — auto-failover ready (s:stop)${today_str}" "$cw" "  "
        else
            bot_badge="RUNNING"
            local role_tag=""
            [ "$lease_role" = "leader" ] && role_tag=" [leader]"
            tui_push_wrapped "${C_GREEN}${C_BOLD}" "● DAEMON $alive_str${role_tag}  (s:stop · p:pause)${today_str}" "$cw" "  "
        fi
        if [ -n "$cur_act" ]; then
            if [[ "$cur_el" =~ ^[0-9]+$ ]]; then
                tui_push_wrapped "${C_CYAN}${C_BOLD}" "▶ current: $cur_act ($(tui_fmt_dur "$cur_el"))" "$cw" "           "
            else
                tui_push_wrapped "${C_CYAN}${C_BOLD}" "▶ current: $cur_act" "$cw" "           "
            fi
        fi
    else
        daemon_line="○ DAEMON STOPPED — press s to start"
        if [[ "$alive_str" == *"stale lock"* ]]; then
            daemon_line="${daemon_line}  ${alive_str#not running }"
        fi
        daemon_line="${daemon_line}${today_str}"
        tui_push_wrapped "${C_RED}${C_BOLD}" "$daemon_line" "$cw" "  "
    fi
    local mb_active mb_fpr mb_scope mb_reason mb_banner
    mb_active=$(jq -r 'if .main_broken != null then "1" else "0" end' <<<"$d")
    if [ "$mb_active" = "1" ]; then
        mb_fpr=$(jq -r '.main_broken.fix_pr // ""' <<<"$d")
        mb_scope=$(jq -r '.main_broken.scope // "*"' <<<"$d")
        mb_reason=$(jq -r '.main_broken.reason // "main CI broken"' <<<"$d")
        if [ -n "$mb_fpr" ]; then
            mb_banner="⚠ MAIN CI BROKEN (scope=${mb_scope} · fix PR #${mb_fpr} · C:clear): ${mb_reason}"
        else
            mb_banner="⚠ MAIN CI BROKEN (scope=${mb_scope} · M:fix-main · C:clear): ${mb_reason}"
        fi
        tui_push_wrapped "${C_RED}${C_BOLD}" "$mb_banner" "$cw" "  "
    fi
    # next action line (phase-aware when a PR is actively in progress; otherwise scheduler decision)
    local act_pr="" act_phase=""
    if [[ "$alive_str" == RUNNING* ]]; then
        tui_active_pr_phase "$cur_act"
        act_pr=$TUI_ACT_PR
        act_phase=$TUI_ACT_PHASE
    fi
    act=$(jq -r '.decision.action // "error"' <<<"$d")
    if [ "$act" = "error" ] && jq -e 'has("error")' <<<"$d" >/dev/null 2>&1; then
        tui_push_wrapped "${C_RED}" "⚠ $(jq -r .error <<<"$d") — retrying; see $LOG_FILE" "$cw" "  "
    fi
    local after_str=""
    if [ -n "$act_pr" ]; then
        local d_pr d_act d_est d_via
        d_act=$act
        d_pr=$(jq -r '.decision.pr // ""' <<<"$d")
        d_est=$(jq -r '.decision.est // ""' <<<"$d")
        d_via=$(jq -r '(.decision.hasQueueLabel // .decision.viaLabel // false)' <<<"$d")
        # If .decision still points at the active PR (e.g. wait-inflight), unwrap .decision.next
        if [ "$d_pr" = "$act_pr" ]; then
            if [ "$d_act" = "wait-inflight" ]; then
                d_act=$(jq -r '.decision.next.action // "idle"' <<<"$d")
                d_pr=$(jq -r '.decision.next.pr // ""' <<<"$d")
                d_est=$(jq -r '.decision.next.est // ""' <<<"$d")
                d_via=$(jq -r '(.decision.next.hasQueueLabel // .decision.next.viaLabel // false)' <<<"$d")
            else
                d_act="idle"
                d_pr=""
            fi
        fi
        case "$d_act" in
            wait-inflight)
                [ -n "$d_pr" ] && [ "$d_pr" != "$act_pr" ] && after_str="wait on #$d_pr (CI running)"
                ;;
            rebase)
                [ -n "$d_pr" ] && [ "$d_pr" != "$act_pr" ] && after_str="REBASE #$d_pr (est $(tui_fmt_dur "$d_est"))"
                ;;
            fix-ci)
                [ -n "$d_pr" ] && [ "$d_pr" != "$act_pr" ] && after_str="FIX CI #$d_pr (est $(tui_fmt_dur "$d_est"))"
                ;;
            wait)
                if [ -n "$d_pr" ] && [ "$d_pr" != "$act_pr" ]; then
                    if [ "$d_via" = "true" ]; then
                        after_str="MERGE #$d_pr"
                    else
                        after_str="WAIT #$d_pr"
                    fi
                fi
                ;;
        esac
    fi
    if [ "$act_phase" = "pre-ci" ]; then
        if [ -n "$after_str" ]; then
            tui_push_wrapped "${C_BLUE}" "  next:    waiting for CI on PR #$act_pr · then $after_str" "$cw" "           "
        else
            tui_push_wrapped "${C_BLUE}" "  next:    waiting for CI on PR #$act_pr" "$cw" "           "
        fi
    elif [ "$act_phase" = "waiting-ci" ]; then
        if [ -n "$after_str" ]; then
            tui_push_wrapped "${C_GREEN}" "  next:    waiting for merge on PR #$act_pr · then $after_str" "$cw" "           "
        else
            tui_push_wrapped "${C_GREEN}" "  next:    waiting for merge on PR #$act_pr" "$cw" "           "
        fi
    elif [ "$act_phase" = "merging" ]; then
        if [ -n "$after_str" ]; then
            tui_push_wrapped "${C_YELLOW}" "  next:    $after_str" "$cw" "           "
        else
            tui_push_wrapped "${C_DIM}" "  next:    idle — no other queued PRs right now" "$cw" "           "
        fi
    else
        case "$act" in
            wait-inflight)
                pr=$(jq -r '.decision.pr // "?"' <<<"$d")
                local rcnt nact npr nest next_str=""
                rcnt=$(jq -r '.decision.count // 1' <<<"$d")
                nact=$(jq -r '.decision.next.action // "idle"' <<<"$d")
                case "$nact" in
                    rebase)
                        npr=$(jq -r '.decision.next.pr // "?"' <<<"$d")
                        nest=$(jq -r '.decision.next.est // "?"' <<<"$d")
                        next_str=" · then REBASE #$npr (est $(tui_fmt_dur "$nest"))"
                        ;;
                    fix-ci)
                        npr=$(jq -r '.decision.next.pr // "?"' <<<"$d")
                        nest=$(jq -r '.decision.next.est // "?"' <<<"$d")
                        next_str=" · then FIX CI #$npr (est $(tui_fmt_dur "$nest"))"
                        ;;
                    wait)
                        npr=$(jq -r '.decision.next.pr // "?"' <<<"$d")
                        next_str=" · then WAIT #$npr"
                        ;;
                esac
                if [ "$rcnt" -gt 1 ]; then
                    tui_push_wrapped "${C_BLUE}" "  next:    wait on ${rcnt} racing PRs (up-to-date + CI running)${next_str}" "$cw" "           "
                else
                    tui_push_wrapped "${C_BLUE}" "  next:    wait on #$pr (up-to-date + CI running)${next_str}" "$cw" "           "
                fi ;;
            rebase)
                pr=$(jq -r '.decision.pr // "?"' <<<"$d"); est=$(jq -r '.decision.est // "?"' <<<"$d")
                tui_push_wrapped "${C_YELLOW}" "  next:    REBASE #$pr (est $(tui_fmt_dur "$est"))" "$cw" "           " ;;
            fix-ci)
                pr=$(jq -r '.decision.pr // "?"' <<<"$d"); est=$(jq -r '.decision.est // "?"' <<<"$d")
                tui_push_wrapped "${C_RED}${C_BOLD}" "  next:    FIX CI #$pr (red + '$QUEUE_LABEL', est $(tui_fmt_dur "$est"))" "$cw" "           " ;;
            wait)
                pr=$(jq -r '.decision.pr // "?"' <<<"$d")
                if [ "$(jq -r '(.decision.hasQueueLabel // .decision.viaLabel // false)' <<<"$d")" = "true" ]; then
                    tui_push_wrapped "${C_GREEN}" "  next:    MERGE #$pr (green+up-to-date, queued via '$QUEUE_LABEL')" "$cw" "           "
                else
                    tui_push_wrapped "${C_GREEN}" "  next:    WAIT — #$pr is green+up-to-date, expecting merge" "$cw" "           "
                fi ;;
            idle)
                tui_push_wrapped "${C_DIM}" "  next:    idle — no green+queued PRs right now" "$cw" "           " ;;
            *)
                tui_push_wrapped "" "  next:    $act" "$cw" "           " ;;
        esac
    fi
    if [ "$UI_HELP" = "1" ]; then
        frame+=("$(tui_hline '├' ' HELP & KEYBINDINGS (press ?, h, or Esc to close) ' '┤' "$W")")
        local -a hlines=(
            "  Navigation:"
            "    j / ↓        Select next PR in queue"
            "    k / ↑        Select previous PR in queue"
            "    w            Toggle line wrapping (on by default)"
            "    ← / → (< / >) Pan horizontally by 12 cols (switches to nowrap; 0 resets)"
            "  Bot & Queue:"
            "    s            Start or stop the background merge-bot daemon"
            "    p            Pause or resume daemon gracefully (finishes current PR)"
            "    C            Clear main-broken CI gate and re-queue held PRs"
            "    M            Diagnose broken main CI and open a reviewable fix PR"
            "    l            Enqueue any PR # (enables auto-merge, or adds '${QUEUE_LABEL}' if clean)"
            "    e            Inspect & re-enqueue PRs whose auto-merge the bot disabled"
            "    D            Inspect open Dependabot PRs & security alerts"
            "    r            Refresh dashboard immediately"
            "    R            Retry red-CI queued PRs (queues for running bot, or runs in bg)"
            "    U            Retry red-CI PRs incl. bot-disabled (queues for bot, or runs in bg)"
            "  Selected PR:"
            "    i / Enter    Toggle inline detail view for selected PR"
            "    o            Open selected PR in browser"
            "    u            Remove selected PR from queue (disable auto-merge + '${QUEUE_LABEL}')"
            "    a            Abort rebase & clean up worktree for selected PR"
            "    f            Retry selected red-CI PR (queues for running bot, or runs in bg)"
            "    P            Process selected PR once in background (stop bot first)"
            "  Session:"
            "    L            Toggle scrollable full-screen LOG view (j/k/b/f/g/G)"
            "    H            Toggle recent merge history view"
            "    !            Reload TUI with latest version from origin/${BASE_BRANCH}"
            "    d            Detach UI (leave bot running in background)"
            "    q            Quit UI (stops bot if started from this UI)"
            "    ? / h / Esc  Toggle / close this help screen"
            ""
            "  Queue Buckets (auto-merge enabled OR '${QUEUE_LABEL}' label set):"
            "    wait-merge   Green + up-to-date — GitHub auto-merge (or bot for label) lands it"
            "    ci-running   CI pending (bot waits if up-to-date + auto-merge before picking next)"
            "    rebase       Green + behind/conflicting — picked fastest expected CI first"
            "    fix-red      Red CI + '${QUEUE_LABEL}' — bot will rebase and/or fix/retry CI"
            "    stacked      Deferred until parent PR merges (non-main base or Stacked on #N)"
            "    blocked-main Held while main CI is broken (auto-resumes when fix PR merges; C:clear)"
            "    ignored-red  Red CI (auto-merge only) — skipped until fixed, '${QUEUE_LABEL}' added, or R / U"
        )
        for line in "${hlines[@]}"; do
            frame+=("│ $(tui_fit "$line" "$cw") │")
        done
    elif [ "$UI_LOG_FULL" = "1" ]; then
        local log_age log_hdr
        log_age=$(jq -r '.log_age_s // ""' <<<"$d")
        local extra=0
        [ -n "$UI_MSG" ] && extra=1
        local logroom=$((H - 2 - ${#frame[@]} - 1 - extra))
        [ "$logroom" -lt 0 ] && logroom=0
        local -a all_logrows=()
        local seg
        while IFS= read -r line; do
            tui_wrap "$line" "$cw" "  "
            for seg in ${TUI_WRAPPED[@]+"${TUI_WRAPPED[@]}"}; do
                all_logrows+=("$seg")
            done
        done < <(jq -r '(.log // [])[]' <<<"$d")
        UI_LOG_TOTAL=${#all_logrows[@]}
        local max_scroll=$((UI_LOG_TOTAL - logroom))
        [ "$max_scroll" -lt 0 ] && max_scroll=0
        [ "$UI_LOG_SCROLL" -gt "$max_scroll" ] && UI_LOG_SCROLL=$max_scroll
        [ "$UI_LOG_SCROLL" -lt 0 ] && UI_LOG_SCROLL=0
        local scroll_str="tail"
        [ "$UI_LOG_SCROLL" -gt 0 ] && scroll_str="-${UI_LOG_SCROLL} lines"
        if [[ "$log_age" =~ ^[0-9]+$ ]]; then
            log_hdr=" LOG (last: $(tui_fmt_dur "$log_age") ago · ${scroll_str} · j/k/g/G · L/Esc:close) "
        else
            log_hdr=" LOG (${scroll_str} · j/k/g/G · L/Esc:close) "
        fi
        frame+=("$(tui_hline '├' "$log_hdr" '┤' "$W")")
        if [ "$logroom" -gt 0 ] && [ "$UI_LOG_TOTAL" -gt 0 ]; then
            local s_idx=$((UI_LOG_TOTAL - logroom - UI_LOG_SCROLL))
            [ "$s_idx" -lt 0 ] && s_idx=0
            local e_idx=$((s_idx + logroom))
            [ "$e_idx" -gt "$UI_LOG_TOTAL" ] && e_idx=$UI_LOG_TOTAL
            local li=$s_idx
            while [ "$li" -lt "$e_idx" ]; do
                frame+=("│ ${C_DIM}$(tui_fit "${all_logrows[$li]}" "$cw")${C_RESET} │")
                li=$((li + 1))
            done
        fi
    elif [ "$UI_DETAIL" = "1" ] && [ -n "$UI_SEL_PR" ]; then
        frame+=("$(tui_hline '├' " PR #$UI_SEL_PR DETAIL (press i, Enter, or Esc to close) " '┤' "$W")")
        local dj
        dj=$(jq -c --argjson n "$UI_SEL_PR" '(.dash // [])[] | select(.number == $n)' <<<"$d" 2>/dev/null | head -n 1 || true)
        if [ -z "$dj" ]; then
            tui_push_wrapped "" "  PR #$UI_SEL_PR is no longer in the queue" "$cw" "  "
        else
            local d_title d_author d_branch d_head d_bkt d_mss d_ci d_est d_cdone d_ctot d_ckind d_bkb d_bkrun d_bkst d_sdone d_stot d_via d_sreason d_cistr
            d_title=$(jq -r '.title // ""' <<<"$dj")
            d_author=$(jq -r '.author // "?"' <<<"$dj")
            d_branch=$(jq -r '.branch // "?"' <<<"$dj")
            d_head=$(jq -r '.head // "?"' <<<"$dj")
            d_bkt=$(jq -r '.bucket // "?"' <<<"$dj")
            d_mss=$(jq -r '.mss // "?"' <<<"$dj")
            d_ci=$(jq -r '.ci // "?"' <<<"$dj")
            d_est=$(jq -r '.est // 0' <<<"$dj")
            d_cdone=$(jq -r '.checksDone // 0' <<<"$dj")
            d_ctot=$(jq -r '.checksTotal // 0' <<<"$dj")
            d_ckind=$(jq -r '.checksKind // "checks"' <<<"$dj")
            d_bkb=$(jq -r '.bkBuild // ""' <<<"$dj")
            d_bkrun=$(jq -r '.bkRunning // 0' <<<"$dj")
            d_bkst=$(jq -r '.bkStartedAt // ""' <<<"$dj")
            d_sdone=$(jq -r '.secDone // 0' <<<"$dj")
            d_stot=$(jq -r '.secTotal // 0' <<<"$dj")
            d_sreason=$(jq -r '.stackedReason // ""' <<<"$dj")
            d_via=$(jq -r 'if (.hasAuto // false) and (.hasLabel // false) then "auto+label" elif (.viaLabel // false) or (.hasLabel // false) then "label" else "auto" end' <<<"$dj")
            d_cistr=$(tui_fmt_ci_progress "$d_ckind" "$d_cdone" "$d_ctot" "$d_bkb" "$d_bkrun" "$d_bkst" "$d_est" "$now_iso" 1)
            [ "${d_stot:-0}" -gt 0 ] && d_cistr="${d_cistr}; ${d_sdone}/${d_stot} security"
            tui_push_wrapped "${C_BOLD}" "  #$UI_SEL_PR  $d_title" "$cw" "    "
            tui_push_wrapped "" "  Author: @$d_author   Branch: $d_branch   Head: $d_head" "$cw" "    "
            tui_push_wrapped "" "  Bucket: $d_bkt   Queue: $d_via   Merge: $d_mss" "$cw" "    "
            tui_push_wrapped "" "  CI: $d_ci ($d_cistr)   Est: $(tui_fmt_dur "$d_est")" "$cw" "    "
            if [ "$d_ckind" = "buildkite" ] && [ "$d_ci" = "pending" ] && [ -z "$(read_buildkite_token)" ]; then
                tui_push_wrapped "${C_DIM}" "  Tip: set BUILDKITE_API_TOKEN (read_builds) for live per-job counts" "$cw" "    "
            fi
            if [ -n "$d_sreason" ]; then
                tui_push_wrapped "${C_CYAN}" "  Stacked: $d_sreason" "$cw" "    "
            fi
            local -a dfails=()
            while IFS= read -r line; do [ -n "$line" ] && dfails+=("$line"); done < <(jq -r '(.failed // [])[]' <<<"$dj")
            if [ "${#dfails[@]}" -gt 0 ]; then
                tui_push_wrapped "${C_RED}" "  Failing checks (${#dfails[@]}):" "$cw" "    "
                for line in "${dfails[@]}"; do
                    tui_push_wrapped "${C_RED}" "    - $line" "$cw" "      "
                done
            fi
            # Show latest fixer verdict if present on disk
            if [ -n "${STATE_DIR:-}" ] && [ -d "$STATE_DIR/verdicts" ]; then
                local vfile="" vf vline
                for vf in "$STATE_DIR/verdicts/pr-${UI_SEL_PR}-"*; do
                    [ -f "$vf" ] || continue
                    if [ -z "$vfile" ] || [ "$vf" -nt "$vfile" ]; then
                        vfile=$vf
                    fi
                done
                if [ -n "$vfile" ]; then
                    vline=$(head -n 1 "$vfile" 2>/dev/null || true)
                    tui_push_wrapped "${C_YELLOW}" "  Last fixer verdict: $vline" "$cw" "    "
                fi
            fi
        fi
    elif [ "$UI_HISTORY" = "1" ]; then
        frame+=("$(tui_hline '├' ' RECENT MERGE HISTORY (press H or Esc to close) ' '┤' "$W")")
        local -a hrows=()
        while IFS= read -r line; do [ -n "$line" ] && hrows+=("$line"); done < <(jq -r '(.history // [])[] | [(.date // ""), (.time // ""), (.pr|tostring), (.outcome // ""), ((.dur_s // 0)|tostring), (.detail // "")] | @tsv' <<<"$d")
        if [ "${#hrows[@]}" -eq 0 ]; then
            frame+=("│ $(tui_fit '  (no history recorded yet)' "$cw") │")
        else
            local hhdr hdt htm hpr hout hdur hdet hline hcol
            printf -v hhdr '  %-10s  %-8s  %-6s  %-16s  %-7s  %s' "DATE" "TIME" "PR" "OUTCOME" "DUR" "DETAIL"
            frame+=("│ ${C_DIM}$(tui_fit "$hhdr" "$cw")${C_RESET} │")
            for line in "${hrows[@]}"; do
                IFS=$'\t' read -r hdt htm hpr hout hdur hdet <<<"$line"
                hcol="$C_RESET"
                case "$hout" in
                    merged) hcol="$C_GREEN" ;;
                    conflict-skipped | timeout) hcol="$C_YELLOW" ;;
                    ci-failed | failed) hcol="$C_RED" ;;
                esac
                printf -v hline '  %-10s  %-8s  %-6s  %-16s  %-7s  %s' "$hdt" "$htm" "#$hpr" "$hout" "$(tui_fmt_dur "$hdur")" "$hdet"
                frame+=("│ ${hcol}$(tui_fit "$hline" "$cw")${C_RESET} │")
            done
        fi
    elif [ "$UI_SKIPPED" = "1" ]; then
        frame+=("$(tui_hline '├' ' BOT-DISABLED PRs (Enter: re-enqueue · o: open · e/Esc: close) ' '┤' "$W")")
        local -a srows=()
        while IFS= read -r line; do [ -n "$line" ] && srows+=("$line"); done < <(jq -r '(. // [])[] | [(.number|tostring), (.ci // ""), (.mss // ""), .title] | @tsv' <<<"$UI_SKIPPED_JSON")
        UI_SKIPPED_COUNT=${#srows[@]}
        if [ "$UI_SKIPPED_COUNT" -eq 0 ]; then
            UI_SKIPPED_IDX=0
            UI_SKIPPED_PR=""
            frame+=("│ $(tui_fit '  (none — no open un-queued PRs were disabled by merge-bot)' "$cw") │")
        else
            [ "$UI_SKIPPED_IDX" -ge "$UI_SKIPPED_COUNT" ] && UI_SKIPPED_IDX=$((UI_SKIPPED_COUNT - 1))
            [ "$UI_SKIPPED_IDX" -lt 0 ] && UI_SKIPPED_IDX=0
            local shdr snum sci smss stitle sline scol spfx sidx=0
            printf -v shdr '  %-6s  %-7s  %-8s  %s' "PR" "CI" "STATUS" "TITLE"
            frame+=("│ ${C_DIM}$(tui_fit "$shdr" "$cw")${C_RESET} │")
            for line in "${srows[@]}"; do
                IFS=$'\t' read -r snum sci smss stitle <<<"$line"
                scol="$C_RESET" spfx="  "
                case "$sci" in
                    green) scol="$C_GREEN" ;;
                    pending) scol="$C_BLUE" ;;
                    red) scol="$C_RED" ;;
                esac
                if [ "$sidx" -eq "$UI_SKIPPED_IDX" ]; then
                    UI_SKIPPED_PR=$snum
                    spfx="▸ "
                    scol="${scol}${C_REV}"
                fi
                printf -v sline '%s%-6s  %-7s  %-8s  %s' "$spfx" "#$snum" "$sci" "$smss" "$stitle"
                frame+=("│ ${scol}$(tui_fit "$sline" "$cw")${C_RESET} │")
                sidx=$((sidx + 1))
            done
        fi
    elif [ "$UI_DEPENDABOT" = "1" ]; then
        frame+=("$(tui_hline '├' ' DEPENDABOT PRs & ALERTS (Enter: review · n: nudge · f: fix alerts · o: open · D/Esc: close) ' '┤' "$W")")
        local -a drows=()
        while IFS= read -r line; do [ -n "$line" ] && drows+=("$line"); done < <(jq -r '
            ((.new // [])[]   | ["NEW",   (.number|tostring), (.ci // ""), (.mergeStateStatus // ""), .title]),
            ((.retry // [])[] | ["RETRY", (.number|tostring), (.ci // ""), (.mergeStateStatus // ""), .title]),
            ((.other // [])[] | ["OTHER", (.number|tostring), (.ci // ""), (.mergeStateStatus // ""), .title])
            | @tsv' <<<"$UI_DEP_JSON")
        UI_DEP_COUNT=${#drows[@]}
        if [ "$UI_DEP_COUNT" -eq 0 ]; then
            UI_DEP_IDX=0
            UI_DEP_PR=""
            frame+=("│ $(tui_fit '  (no open Dependabot PRs)' "$cw") │")
        else
            [ "$UI_DEP_IDX" -ge "$UI_DEP_COUNT" ] && UI_DEP_IDX=$((UI_DEP_COUNT - 1))
            [ "$UI_DEP_IDX" -lt 0 ] && UI_DEP_IDX=0
            local dhdr dkind dnum dci dmss dtitle dline dcol dpfx didx=0
            printf -v dhdr '  %-5s  %-6s  %-7s  %-8s  %s' "QUEUE" "PR" "CI" "STATUS" "TITLE"
            frame+=("│ ${C_DIM}$(tui_fit "$dhdr" "$cw")${C_RESET} │")
            for line in "${drows[@]}"; do
                IFS=$'\t' read -r dkind dnum dci dmss dtitle <<<"$line"
                dcol="$C_RESET" dpfx="  "
                case "$dkind" in
                    NEW) dcol="$C_YELLOW" ;;
                    RETRY) dcol="$C_BLUE" ;;
                    OTHER) dcol="$C_DIM" ;;
                esac
                if [ "$didx" -eq "$UI_DEP_IDX" ]; then
                    UI_DEP_PR=$dnum
                    dpfx="▸ "
                    dcol="${dcol}${C_REV}"
                fi
                printf -v dline '%s%-5s  %-6s  %-7s  %-8s  %s' "$dpfx" "$dkind" "#$dnum" "$dci" "$dmss" "$dtitle"
                frame+=("│ ${dcol}$(tui_fit "$dline" "$cw")${C_RESET} │")
                didx=$((didx + 1))
            done
        fi
        local da_tot da_unc da_cov da_unp
        da_tot=$(jq -r '.total // 0' <<<"$UI_DEP_ALERTS_JSON" 2>/dev/null || echo 0)
        if [ "${da_tot:-0}" -gt 0 ]; then
            da_unc=$(jq -r '.uncovered_count // 0' <<<"$UI_DEP_ALERTS_JSON" 2>/dev/null || echo 0)
            da_cov=$(jq -r '(.covered // []) | length' <<<"$UI_DEP_ALERTS_JSON" 2>/dev/null || echo 0)
            da_unp=$(jq -r '(.unpatchable // []) | length' <<<"$UI_DEP_ALERTS_JSON" 2>/dev/null || echo 0)
            frame+=("$(tui_hline '├' " OPEN SECURITY ALERTS (${da_tot} open · ${da_unc} uncovered · ${da_cov} covered) " '┤' "$W")")
            local -a arows=()
            while IFS= read -r line; do [ -n "$line" ] && arows+=("$line"); done < <(jq -r '
                (.uncovered_groups // [])[] |
                [(.max_severity | ascii_upcase), (.alert_count | tostring), .manifest, ((.packages // []) | join(", "))]
                | @tsv' <<<"$UI_DEP_ALERTS_JSON" 2>/dev/null)
            if [ "${#arows[@]}" -eq 0 ]; then
                frame+=("│ $(tui_fit "  (no uncovered patchable alerts — ${da_cov} covered by open PRs, ${da_unp} unpatchable)" "$cw") │")
            else
                local asev acnt aman apkgs acol aline
                for line in "${arows[@]}"; do
                    IFS=$'\t' read -r asev acnt aman apkgs <<<"$line"
                    acol="$C_RESET"
                    case "$asev" in
                        CRITICAL | HIGH) acol="$C_RED" ;;
                        MEDIUM) acol="$C_YELLOW" ;;
                        LOW) acol="$C_DIM" ;;
                    esac
                    printf -v aline '  [%-8s] %2s alert(s)  %s  (%s)' "$asev" "$acnt" "$aman" "$apkgs"
                    frame+=("│ ${acol}$(tui_fit "$aline" "$cw")${C_RESET} │")
                done
                if [ "${da_unp:-0}" -gt 0 ]; then
                    frame+=("│ ${C_DIM}$(tui_fit "  (${da_unp} additional unpatchable alert(s) with no patched version yet)" "$cw")${C_RESET} │")
                fi
            fi
        fi
    else
        local -a racing_rows=()
        while IFS= read -r line; do racing_rows+=("$line"); done < <(jq -r '(.racing // [])[] | [(.number|tostring), (.mergeStateStatus // ""), ((.checksDone // 0)|tostring), ((.checksTotal // 0)|tostring), (.checksKind // "checks"), ((.bkBuild // "-")|tostring), ((.bkRunning // 0)|tostring), (.bkStartedAt // "-"), ((.expectedCiSeconds // 0)|tostring), .title] | @tsv' <<<"$d")
        if [ "${#racing_rows[@]}" -gt 1 ]; then
            frame+=("$(tui_hline '├' ' RACING (up-to-date + auto-merge + CI running) ' '┤' "$W")")
            local w_rpr=4 w_rmss=7 w_rchk=0 rnum rmss rdone rtot rkind rbkb rbkrun rbkst rest rchk rtitle rline rindent
            for line in "${racing_rows[@]}"; do
                IFS=$'\t' read -r rnum rmss rdone rtot rkind rbkb rbkrun rbkst rest rtitle <<<"$line"
                [ $((${#rnum} + 1)) -gt "$w_rpr" ] && w_rpr=$((${#rnum} + 1))
                [ "${#rmss}" -gt "$w_rmss" ] && w_rmss=${#rmss}
                rchk=$(tui_fmt_ci_progress "$rkind" "$rdone" "$rtot" "$rbkb" "$rbkrun" "$rbkst" "$rest" "$now_iso" 0)
                [ "${#rchk}" -gt "$w_rchk" ] && w_rchk=${#rchk}
            done
            if [ "$w_rchk" -gt 0 ]; then
                printf -v rindent '%*s' "$((2 + w_rpr + 2 + w_rchk + 2 + w_rmss + 2))" ""
            else
                printf -v rindent '%*s' "$((2 + w_rpr + 2 + w_rmss + 2))" ""
            fi
            for line in "${racing_rows[@]}"; do
                IFS=$'\t' read -r rnum rmss rdone rtot rkind rbkb rbkrun rbkst rest rtitle <<<"$line"
                if [ "$w_rchk" -gt 0 ]; then
                    rchk=$(tui_fmt_ci_progress "$rkind" "$rdone" "$rtot" "$rbkb" "$rbkrun" "$rbkst" "$rest" "$now_iso" 0)
                    printf -v rline '  %-*s  %-*s  %-*s  %s' "$w_rpr" "#$rnum" "$w_rchk" "$rchk" "$w_rmss" "$rmss" "$rtitle"
                else
                    printf -v rline '  %-*s  %-*s  %s' "$w_rpr" "#$rnum" "$w_rmss" "$rmss" "$rtitle"
                fi
                tui_push_wrapped "${C_BLUE}" "$rline" "$cw" "$rindent"
            done
        fi
        local -a rows=()
        local sreason cdone ctot ckind bkb bkrun bkst failed_s via_s idx=0
        while IFS= read -r line; do rows+=("$line"); done < <(jq -r --arg act_pr "$act_pr" '(.dash // [])[] | select(($act_pr == "") or ((.number | tostring) != $act_pr)) | [
            .bucket,
            (.number|tostring),
            ((.est // 0)|tostring),
            .mss,
            (.stackedReason // "-"),
            ((.checksDone // 0)|tostring),
            ((.checksTotal // 0)|tostring),
            (.checksKind // "checks"),
            ((.bkBuild // "-")|tostring),
            ((.bkRunning // 0)|tostring),
            (.bkStartedAt // "-"),
            (if ((.failed // []) | length) > 0 then
                ((.failed[0] | sub("^(ci/circleci: |buildkite/)"; "")) + (if ((.failed | length) > 1) then " +\((.failed | length) - 1)" else "" end))
             else "-" end),
            (if (.hasAuto // false) and (.hasLabel // false) then "auto+lbl"
             elif (.viaLabel // false) or (.hasLabel // false) then "label"
             else "auto" end),
            .title
        ] | @tsv' <<<"$d")
        UI_ROW_COUNT=${#rows[@]}
        local q_hdr=" QUEUE "
        if [ "$UI_ROW_COUNT" -gt 0 ]; then
            local q_est_sum=0
            q_est_sum=$(jq -r --arg act_pr "$act_pr" --arg now "$now_iso" '
                [(.dash // [])[]
                 | select((($act_pr == "") or ((.number | tostring) != $act_pr))
                          and (.bucket | IN("rebase","fix-red","ci-running")))
                 | (.est // 0) as $e
                 | if .bucket == "ci-running" and (.bkStartedAt // "") != "" and ($now != "") then
                     ((try ($now | fromdateiso8601) catch null) as $nt
                      | (try (.bkStartedAt | fromdateiso8601) catch null) as $st
                      | if ($nt != null and $st != null and $nt > $st) then
                          ($e - ($nt - $st)) | if . > 0 then . else 0 end
                        else $e end)
                   else $e end
                ] | add // 0 | floor' <<<"$d" 2>/dev/null || echo 0)
            local q_plural="PRs"
            [ "$UI_ROW_COUNT" -eq 1 ] && q_plural="PR"
            if [ "${q_est_sum:-0}" -gt 0 ]; then
                q_hdr=" QUEUE (${UI_ROW_COUNT} ${q_plural} · ~$(tui_fmt_dur "$q_est_sum") est) "
            else
                q_hdr=" QUEUE (${UI_ROW_COUNT} ${q_plural}) "
            fi
        fi
        frame+=("$(tui_hline '├' "$q_hdr" '┤' "$W")")
        if [ "$UI_ROW_COUNT" -eq 0 ]; then
            UI_SEL_IDX=0
            UI_SEL_PR=""
            frame+=("│ $(tui_fit '  (none)' "$cw") │")
        else
            [ "$UI_SEL_IDX" -ge "$UI_ROW_COUNT" ] && UI_SEL_IDX=$((UI_ROW_COUNT - 1))
            [ "$UI_SEL_IDX" -lt 0 ] && UI_SEL_IDX=0
            # Compute column widths across all rows for clean alignment; cap DETAIL
            # so a single long failing check name cannot starve every PR title, and
            # drop low-signal columns on narrow terminals.
            local w_pr=4 w_bkt=11 w_via=5 w_det=8 w_mss=7 det max_det=22
            local show_via=1 show_mss=1
            [ "$cw" -lt 88 ] && show_via=0
            [ "$cw" -lt 74 ] && show_mss=0
            for line in ${rows[@]+"${rows[@]}"}; do
                IFS=$'\t' read -r bucket num est mss sreason cdone ctot ckind bkb bkrun bkst failed_s via_s title <<<"$line"
                [ $((${#num} + 1)) -gt "$w_pr" ] && w_pr=$((${#num} + 1))
                [ "${#bucket}" -gt "$w_bkt" ] && w_bkt=${#bucket}
                [ "${#via_s}" -gt "$w_via" ] && w_via=${#via_s}
                if [ "$bucket" = "ignored-red" ] || [ "$bucket" = "fix-red" ]; then
                    if [ -n "$failed_s" ] && [ "$failed_s" != "-" ]; then
                        det="red: $failed_s"
                    else
                        det="red"
                    fi
                elif [ "$bucket" = "blocked-main" ]; then
                    if [ -n "${mb_fpr:-}" ]; then
                        det="wait #$mb_fpr"
                    else
                        det="main broken"
                    fi
                elif [ "$bucket" = "stacked" ]; then
                    det=$sreason
                    [ "$det" = "-" ] && det="stacked"
                elif [ "$bucket" = "ci-running" ]; then
                    det=$(tui_fmt_ci_progress "$ckind" "$cdone" "$ctot" "$bkb" "$bkrun" "$bkst" "$est" "$now_iso" 0)
                    [ -n "$det" ] || det="est=$(tui_fmt_dur "$est")"
                else
                    det="est=$(tui_fmt_dur "$est")"
                fi
                [ "${#det}" -gt "$max_det" ] && det=$(tui_ellipsize "$det" "$max_det")
                [ "${#det}" -gt "$w_det" ] && w_det=${#det}
                [ "${#mss}" -gt "$w_mss" ] && w_mss=${#mss}
            done
            [ "$w_det" -gt "$max_det" ] && w_det=$max_det
            local hdr qindent meta_w
            if [ "$show_via" = "1" ] && [ "$show_mss" = "1" ]; then
                printf -v hdr '  %-*s  %-*s  %-*s  %-*s  %-*s  %s' "$w_pr" "PR" "$w_bkt" "BUCKET" "$w_via" "VIA" "$w_det" "DETAIL" "$w_mss" "STATUS" "TITLE"
                meta_w=$((2 + w_pr + 2 + w_bkt + 2 + w_via + 2 + w_det + 2 + w_mss + 2))
            elif [ "$show_mss" = "1" ]; then
                printf -v hdr '  %-*s  %-*s  %-*s  %-*s  %s' "$w_pr" "PR" "$w_bkt" "BUCKET" "$w_det" "DETAIL" "$w_mss" "STATUS" "TITLE"
                meta_w=$((2 + w_pr + 2 + w_bkt + 2 + w_det + 2 + w_mss + 2))
            else
                printf -v hdr '  %-*s  %-*s  %-*s  %s' "$w_pr" "PR" "$w_bkt" "BUCKET" "$w_det" "DETAIL" "TITLE"
                meta_w=$((2 + w_pr + 2 + w_bkt + 2 + w_det + 2))
            fi
            printf -v qindent '%*s' "$meta_w" ""
            if [ "${UI_WRAP:-1}" = "0" ]; then
                frame+=("│ ${C_DIM}$(tui_fit "$(tui_slice_pan "$hdr" "$cw" "${UI_PAN:-0}")" "$cw")${C_RESET} │")
            else
                frame+=("│ ${C_DIM}$(tui_fit "$hdr" "$cw")${C_RESET} │")
            fi
            for line in ${rows[@]+"${rows[@]}"}; do
                IFS=$'\t' read -r bucket num est mss sreason cdone ctot ckind bkb bkrun bkst failed_s via_s title <<<"$line"
                local col="$C_RESET" prefix="  "
                case "$bucket" in
                    rebase) col="$C_YELLOW" ;;
                    wait-merge) col="$C_GREEN" ;;
                    fix-red) col="${C_RED}${C_BOLD}" ;;
                    ci-running) col="$C_BLUE" ;;
                    stacked) col="$C_CYAN" ;;
                    blocked-main) col="$C_YELLOW" ;;
                    ignored-red) col="$C_RED" ;;
                esac
                if [ "$idx" -eq "$UI_SEL_IDX" ]; then
                    UI_SEL_PR=$num
                    prefix="▸ "
                    col="${col}${C_REV}"
                fi
                if [ "$bucket" = "ignored-red" ] || [ "$bucket" = "fix-red" ]; then
                    if [ -n "$failed_s" ] && [ "$failed_s" != "-" ]; then
                        det="red: $failed_s"
                    else
                        det="red"
                    fi
                elif [ "$bucket" = "blocked-main" ]; then
                    if [ -n "${mb_fpr:-}" ]; then
                        det="wait #$mb_fpr"
                    else
                        det="main broken"
                    fi
                elif [ "$bucket" = "stacked" ]; then
                    det=$sreason
                    [ "$det" = "-" ] && det="stacked"
                elif [ "$bucket" = "ci-running" ]; then
                    det=$(tui_fmt_ci_progress "$ckind" "$cdone" "$ctot" "$bkb" "$bkrun" "$bkst" "$est" "$now_iso" 0)
                    [ -n "$det" ] || det="est=$(tui_fmt_dur "$est")"
                else
                    det="est=$(tui_fmt_dur "$est")"
                fi
                [ "${#det}" -gt "$w_det" ] && det=$(tui_ellipsize "$det" "$w_det")
                if [ "$show_via" = "1" ] && [ "$show_mss" = "1" ]; then
                    printf -v plain '%s%-*s  %-*s  %-*s  %-*s  %-*s  %s' "$prefix" "$w_pr" "#$num" "$w_bkt" "$bucket" "$w_via" "$via_s" "$w_det" "$det" "$w_mss" "$mss" "$title"
                elif [ "$show_mss" = "1" ]; then
                    printf -v plain '%s%-*s  %-*s  %-*s  %-*s  %s' "$prefix" "$w_pr" "#$num" "$w_bkt" "$bucket" "$w_det" "$det" "$w_mss" "$mss" "$title"
                else
                    printf -v plain '%s%-*s  %-*s  %-*s  %s' "$prefix" "$w_pr" "#$num" "$w_bkt" "$bucket" "$w_det" "$det" "$title"
                fi
                tui_push_wrapped "$col" "$plain" "$cw" "$qindent"
                idx=$((idx + 1))
            done
        fi
        rows=()
        while IFS= read -r line; do rows+=("$line"); done < <(jq -r '(.work // [])[] | [.name, .head, .branch, .dirty] | @tsv' <<<"$d")
        if [ "${#rows[@]}" -gt 0 ]; then
            frame+=("$(tui_hline '├' ' IN-FLIGHT WORKTREES ' '┤' "$W")")
            for line in "${rows[@]}"; do
                IFS=$'\t' read -r wname head branch dirty <<<"$line"
                tui_push_wrapped "${C_CYAN}" "  $wname  head=$head  branch=$branch  dirty=$dirty" "$cw" "    "
            done
        fi
        # log fills whatever height remains (reserve 1 row if a status message is active)
        local extra=0
        [ -n "$UI_MSG" ] && extra=1
        local logroom=$((H - 2 - ${#frame[@]} - 1 - extra)) # -2 borders, -1 log separator
        [ "$logroom" -lt 0 ] && logroom=0
        local log_age log_hdr=" LOG "
        log_age=$(jq -r '.log_age_s // ""' <<<"$d")
        if [[ "$log_age" =~ ^[0-9]+$ ]]; then
            log_hdr=" LOG (last: $(tui_fmt_dur "$log_age") ago) "
        fi
        frame+=("$(tui_hline '├' "$log_hdr" '┤' "$W")")
        tui_emit_log_rows "$d" "$logroom" "$cw"
    fi
    if [ -n "$UI_MSG" ]; then
        frame+=("│ ${C_BOLD}$(tui_fit "$(tui_ellipsize "$UI_MSG" "$cw")" "$cw")${C_RESET} │")
    fi
    # pad body so the box fills the full window height (H - 2 inner rows)
    local body_h=$((H - 2))
    while [ "${#frame[@]}" -lt "$body_h" ]; do
        frame+=("│ $(tui_fit "" "$cw") │")
    done
    # render: assemble full frame into one buffer for flicker-free redraw
    local out i footer upd_badge="" mode_badge=""
    [ -n "$UI_UPDATE_BLOB" ] && upd_badge="  [update: !]"
    if [ "${UI_WRAP:-1}" = "0" ]; then
        if [ "${UI_PAN:-0}" -gt 0 ]; then
            mode_badge="  [pan +${UI_PAN}]"
        else
            mode_badge="  [nowrap]"
        fi
    fi
    footer=$(tui_footer "$interval" "$W")
    local hdr_repo hdr_ts hdr_title
    hdr_repo=$(jq -r '.repo // "?"' <<<"$d")
    hdr_ts=$(jq -r '.now_local // .now // ""' <<<"$d")
    hdr_title=" merge-bot  ${hdr_repo}  ${hdr_ts}  [${bot_badge}]${mode_badge}${upd_badge}  v${ver} "
    if [ "${#hdr_title}" -gt $((W - 4)) ]; then
        hdr_title=" ${hdr_repo#*/}  ${hdr_ts}  [${bot_badge}]${mode_badge}${upd_badge} "
    fi
    printf -v out '\033[H%s\n' "${C_BOLD}$(tui_hline '┌' "$hdr_title" '┐' "$W")${C_RESET}"
    for i in "${!frame[@]}"; do
        [ "$i" -ge "$body_h" ] && break
        out+="${frame[$i]}"$'\n'
    done
    out+="$(tui_hline '└' "$footer" '┘' "$W")"$'\033[J'
    printf '%s' "$out"
}

tui_read_key() { # $1=timeout seconds; sets UI_KEY (UP/DOWN/LEFT/RIGHT/ESC/char/empty) without a subshell
    local timeout=$1 key="" seq="" elapsed=0
    UI_KEY=""
    # Poll in 1s ticks so SIGWINCH (window resize) redraws within <=1s on
    # Bash 3.2, where signals do not interrupt a multi-second `read -t`.
    while [ "$elapsed" -lt "$timeout" ]; do
        if IFS= read -r -t 1 -n 1 -s key; then
            if [ "$key" = $'\033' ]; then
                # Bash 3.2 (macOS /bin/bash) requires an integer -t timeout; arrow keys
                # send 2 bytes immediately (`[A`/`[B`/`[C`/`[D` or `OA`-`OD`) so -t 1 returns at once.
                IFS= read -r -t 1 -n 2 -s seq || true
                case "$seq" in
                    '[A' | 'OA') UI_KEY="UP" ;;
                    '[B' | 'OB') UI_KEY="DOWN" ;;
                    '[C' | 'OC') UI_KEY="RIGHT" ;;
                    '[D' | 'OD') UI_KEY="LEFT" ;;
                    *) UI_KEY="ESC" ;;
                esac
            elif [ -z "$key" ] || [ "$key" = $'\n' ] || [ "$key" = $'\r' ]; then
                UI_KEY="ENTER"
            else
                UI_KEY="$key"
            fi
            return 0
        fi
        [ "$UI_RESIZED" = "1" ] && return 0
        elapsed=$((elapsed + 1))
    done
}

tui_prompt_pr() { # $1=prompt text; reads PR number inline at bottom of screen
    local prompt=$1 input=""
    tui_size
    stty echo <&0 2>/dev/null || true
    printf '\033[%d;1H\033[2K\033[?25h%s' "$TUI_H" "$prompt" >&2
    IFS= read -r input || true
    printf '\033[?25l' >&2
    stty -echo <&0 2>/dev/null || true
    input=${input#\#}
    input=$(printf '%s' "$input" | tr -d '[:space:]')
    if [[ "$input" =~ ^[0-9]+$ ]]; then
        printf '%s' "$input"
    fi
}

ui_run_bg() { # [--allow-running] $1=label $2...=subcommand + args
    local allow_running=0
    if [ "${1:-}" = "--allow-running" ]; then
        allow_running=1
        shift
    fi
    local label=$1; shift
    local pid
    pid=$(bot_pid)
    if [ -n "$pid" ] && [ "$allow_running" = "0" ]; then
        UI_MSG="⚠ Bot is running (pid $pid) — press s to stop it before running $label"
        return 1
    fi
    MERGE_BOT_STDERR_IS_LOG=1 nohup bash "$0" ${SELF_GLOBAL_ARGS[@]+"${SELF_GLOBAL_ARGS[@]}"} "$@" >>"$LOG_FILE" 2>&1 </dev/null &
    if [ -n "$pid" ]; then
        UI_MSG="✓ Queuing $label for running bot (pid $pid) — watch LOG"
    else
        UI_MSG="✓ Started $label (pid $!) — watch LOG"
    fi
    return 0
}

tui_dispatch_key() { # $1=key; rc: 0=refresh, 1=quit, 2=detach, 3=local-redraw, 4=reload
    local key=$1 pid pr
    case "$key" in
        q) return 1 ;;
        d) return 2 ;;
        '!') return 4 ;;
        '?' | h)
            UI_HELP=$((1 - UI_HELP))
            UI_LOG_FULL=0
            UI_DETAIL=0
            UI_HISTORY=0
            UI_SKIPPED=0
            UI_DEPENDABOT=0
            return 3
            ;;
        H)
            UI_HISTORY=$((1 - UI_HISTORY))
            UI_HELP=0
            UI_LOG_FULL=0
            UI_LOG_SCROLL=0
            UI_DETAIL=0
            UI_SKIPPED=0
            UI_DEPENDABOT=0
            return 3
            ;;
        e)
            if [ "$UI_SKIPPED" = "1" ]; then
                UI_SKIPPED=0
                return 3
            fi
            UI_SKIPPED=1
            UI_SKIPPED_IDX=0
            UI_HELP=0
            UI_LOG_FULL=0
            UI_LOG_SCROLL=0
            UI_DETAIL=0
            UI_HISTORY=0
            UI_DEPENDABOT=0
            if ! fetch_bot_disabled_prs; then
                UI_MSG="⚠ Failed to fetch bot-disabled PRs (see LOG)"
            fi
            return 3
            ;;
        D)
            if [ "$UI_DEPENDABOT" = "1" ]; then
                UI_DEPENDABOT=0
                return 3
            fi
            UI_DEPENDABOT=1
            UI_DEP_IDX=0
            UI_HELP=0
            UI_LOG_FULL=0
            UI_LOG_SCROLL=0
            UI_DETAIL=0
            UI_HISTORY=0
            UI_SKIPPED=0
            if ! UI_DEP_JSON=$(dependabot_scan_json 2>>"$LOG_FILE"); then
                UI_DEP_JSON='{"new":[],"retry":[],"other":[]}'
                UI_MSG="⚠ Failed to fetch Dependabot PRs (see LOG)"
            fi
            UI_DEP_ALERTS_JSON=$(dependabot_alerts_json 2>>"$LOG_FILE" || echo '{"total":0,"uncovered_count":0,"uncovered_groups":[],"covered":[],"unpatchable":[]}')
            return 3
            ;;
        n)
            if [ "$UI_DEPENDABOT" = "1" ]; then
                if [ -z "$UI_DEP_PR" ]; then
                    UI_MSG="No Dependabot PR selected"
                    return 3
                fi
                if dependabot_nudge "$UI_DEP_PR" >>"$LOG_FILE" 2>&1; then
                    UI_MSG="✓ Posted @dependabot rebase on PR #$UI_DEP_PR"
                else
                    UI_MSG="⚠ Failed to nudge PR #$UI_DEP_PR (see LOG)"
                fi
                return 3
            fi
            return 3
            ;;
        L)
            UI_LOG_FULL=$((1 - UI_LOG_FULL))
            UI_LOG_SCROLL=0
            UI_HELP=0
            UI_DETAIL=0
            UI_HISTORY=0
            UI_SKIPPED=0
            UI_DEPENDABOT=0
            return 3
            ;;
        i | ENTER)
            if [ "$UI_DEPENDABOT" = "1" ] && [ "$key" = "ENTER" ]; then
                if [ -z "$UI_DEP_PR" ]; then
                    UI_MSG="No Dependabot PR selected"
                    return 3
                fi
                ui_run_bg "dependabot review #$UI_DEP_PR" dependabot review "$UI_DEP_PR" || true
                return 0
            fi
            if [ "$UI_SKIPPED" = "1" ] && [ "$key" = "ENTER" ]; then
                if [ -z "$UI_SKIPPED_PR" ]; then
                    UI_MSG="No bot-disabled PR selected"
                    return 3
                fi
                if cmd_enqueue "$UI_SKIPPED_PR" >>"$LOG_FILE" 2>&1; then
                    UI_MSG="✓ Re-enqueued PR #$UI_SKIPPED_PR"
                    fetch_bot_disabled_prs || true
                else
                    UI_MSG="⚠ Failed to re-enqueue PR #$UI_SKIPPED_PR (see LOG)"
                fi
                return 0
            fi
            if [ -z "$UI_SEL_PR" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            UI_DETAIL=$((1 - UI_DETAIL))
            UI_HELP=0
            UI_LOG_FULL=0
            UI_LOG_SCROLL=0
            UI_HISTORY=0
            UI_SKIPPED=0
            UI_DEPENDABOT=0
            return 3
            ;;
        ESC)
            if [ "$UI_HELP" = "1" ]; then
                UI_HELP=0
                return 3
            fi
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_FULL=0
                UI_LOG_SCROLL=0
                return 3
            fi
            if [ "$UI_DETAIL" = "1" ]; then
                UI_DETAIL=0
                return 3
            fi
            if [ "$UI_HISTORY" = "1" ]; then
                UI_HISTORY=0
                return 3
            fi
            if [ "$UI_SKIPPED" = "1" ]; then
                UI_SKIPPED=0
                return 3
            fi
            if [ "$UI_DEPENDABOT" = "1" ]; then
                UI_DEPENDABOT=0
                return 3
            fi
            return 3
            ;;
        j | DOWN)
            if [ "$UI_LOG_FULL" = "1" ]; then
                [ "$UI_LOG_SCROLL" -gt 0 ] && UI_LOG_SCROLL=$((UI_LOG_SCROLL - 1))
                return 3
            fi
            if [ "$UI_SKIPPED" = "1" ]; then
                if [ "$UI_SKIPPED_COUNT" -gt 0 ] && [ "$UI_SKIPPED_IDX" -lt $((UI_SKIPPED_COUNT - 1)) ]; then
                    UI_SKIPPED_IDX=$((UI_SKIPPED_IDX + 1))
                fi
                return 3
            fi
            if [ "$UI_DEPENDABOT" = "1" ]; then
                if [ "$UI_DEP_COUNT" -gt 0 ] && [ "$UI_DEP_IDX" -lt $((UI_DEP_COUNT - 1)) ]; then
                    UI_DEP_IDX=$((UI_DEP_IDX + 1))
                fi
                return 3
            fi
            if [ "$UI_ROW_COUNT" -gt 0 ] && [ "$UI_SEL_IDX" -lt $((UI_ROW_COUNT - 1)) ]; then
                UI_SEL_IDX=$((UI_SEL_IDX + 1))
            fi
            return 3
            ;;
        k | UP)
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_SCROLL=$((UI_LOG_SCROLL + 1))
                return 3
            fi
            if [ "$UI_SKIPPED" = "1" ]; then
                if [ "$UI_SKIPPED_IDX" -gt 0 ]; then
                    UI_SKIPPED_IDX=$((UI_SKIPPED_IDX - 1))
                fi
                return 3
            fi
            if [ "$UI_DEPENDABOT" = "1" ]; then
                if [ "$UI_DEP_IDX" -gt 0 ]; then
                    UI_DEP_IDX=$((UI_DEP_IDX - 1))
                fi
                return 3
            fi
            if [ "$UI_SEL_IDX" -gt 0 ]; then
                UI_SEL_IDX=$((UI_SEL_IDX - 1))
            fi
            return 3
            ;;
        b | '[')
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_SCROLL=$((UI_LOG_SCROLL + 15))
                return 3
            fi
            return 3
            ;;
        ']')
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_SCROLL=$((UI_LOG_SCROLL - 15))
                [ "$UI_LOG_SCROLL" -lt 0 ] && UI_LOG_SCROLL=0
                return 3
            fi
            return 3
            ;;
        g)
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_SCROLL=99999
                return 3
            fi
            return 3
            ;;
        G)
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_SCROLL=0
                return 3
            fi
            return 3
            ;;
        w)
            UI_WRAP=$((1 - UI_WRAP))
            UI_PAN=0
            if [ "$UI_WRAP" = "1" ]; then
                UI_MSG="Wrap: ON"
            else
                UI_MSG="Wrap: OFF (←/→ pan · 0 reset)"
            fi
            return 3
            ;;
        RIGHT | '>')
            UI_WRAP=0
            UI_PAN=$((UI_PAN + 12))
            UI_MSG="Pan +${UI_PAN} (←/→ pan · 0 reset · w wrap)"
            return 3
            ;;
        LEFT | '<')
            if [ "$UI_PAN" -gt 0 ]; then
                UI_PAN=$((UI_PAN - 12))
                [ "$UI_PAN" -lt 0 ] && UI_PAN=0
                if [ "$UI_PAN" -gt 0 ]; then
                    UI_MSG="Pan +${UI_PAN} (←/→ pan · 0 reset · w wrap)"
                else
                    UI_MSG="Pan reset (w to re-enable wrap)"
                fi
            fi
            return 3
            ;;
        0)
            if [ "$UI_PAN" -gt 0 ]; then
                UI_PAN=0
                UI_MSG="Pan reset"
            fi
            return 3
            ;;
        r)
            UI_MSG="Refreshed"
            return 0
            ;;
        s)
            pid=$(bot_pid)
            if [ -n "$pid" ]; then
                ui_stop_bot || true
                UI_MSG="✓ Stopped merge-bot (pid $pid)"
            else
                if pid=$(ui_start_bot); then
                    UI_MSG="✓ Started merge-bot (pid $pid)"
                else
                    UI_MSG="⚠ Failed to start merge-bot (see LOG)"
                fi
            fi
            return 0
            ;;
        p)
            if is_paused; then
                rm -f "$STATE_DIR/paused"
                log "merge-bot resumed (via TUI)"
                UI_MSG="▶ Resumed merge-bot"
            else
                mkdir -p "$STATE_DIR"
                date -u +%Y-%m-%dT%H:%M:%SZ >"$STATE_DIR/paused"
                log "merge-bot paused (via TUI; current PR will finish)"
                UI_MSG="⏸ Paused merge-bot (current PR will finish)"
            fi
            return 0
            ;;
        l)
            pr=$(tui_prompt_pr "Enqueue PR # (blank to cancel): ")
            if [ -z "$pr" ]; then
                UI_MSG="Enqueue cancelled"
                return 3
            fi
            if cmd_enqueue "$pr" >>"$LOG_FILE" 2>&1; then
                UI_MSG="✓ Enqueued PR #$pr"
            else
                UI_MSG="⚠ Failed to enqueue PR #$pr (see LOG)"
            fi
            return 0
            ;;
        u)
            if [ -z "$UI_SEL_PR" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            if cmd_unauto "$UI_SEL_PR" >>"$LOG_FILE" 2>&1; then
                UI_MSG="✓ Removed PR #$UI_SEL_PR from queue (unauto)"
            else
                UI_MSG="⚠ Failed to unauto PR #$UI_SEL_PR (see LOG)"
            fi
            return 0
            ;;
        a)
            if [ -z "$UI_SEL_PR" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            if cmd_abort "$UI_SEL_PR" >>"$LOG_FILE" 2>&1; then
                UI_MSG="✓ Aborted worktree for PR #$UI_SEL_PR"
            else
                UI_MSG="⚠ Failed to abort PR #$UI_SEL_PR (see LOG)"
            fi
            return 0
            ;;
        o)
            local open_pr=$UI_SEL_PR
            [ "$UI_SKIPPED" = "1" ] && open_pr=$UI_SKIPPED_PR
            [ "$UI_DEPENDABOT" = "1" ] && open_pr=$UI_DEP_PR
            if [ -z "$open_pr" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            if ghw pr view "$open_pr" --web >>"$LOG_FILE" 2>&1; then
                UI_MSG="✓ Opened PR #$open_pr in browser"
            else
                UI_MSG="⚠ Failed to open PR #$open_pr"
            fi
            return 3
            ;;
        P)
            if [ -z "$UI_SEL_PR" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            ui_run_bg "process #$UI_SEL_PR" process "$UI_SEL_PR" || true
            return 0
            ;;
        f)
            if [ "$UI_LOG_FULL" = "1" ]; then
                UI_LOG_SCROLL=$((UI_LOG_SCROLL - 15))
                [ "$UI_LOG_SCROLL" -lt 0 ] && UI_LOG_SCROLL=0
                return 3
            fi
            if [ "$UI_DEPENDABOT" = "1" ]; then
                ui_run_bg --allow-running "dependabot fix-alerts" dependabot fix-alerts --limit 1 || true
                return 3
            fi
            if [ -z "$UI_SEL_PR" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            ui_run_bg --allow-running "retry-red #$UI_SEL_PR" retry-red "$UI_SEL_PR" || true
            return 0
            ;;
        R)
            ui_run_bg --allow-running "retry-red" retry-red || true
            return 0
            ;;
        U)
            ui_run_bg --allow-running "retry-red --include-unautod" retry-red --include-unautod || true
            return 0
            ;;
        C)
            if [ "$(main_broken_json)" = "null" ]; then
                UI_MSG="No main-broken gate active"
                return 3
            fi
            clear_main_broken --requeue >>"$LOG_FILE" 2>&1 || true
            UI_MSG="✓ Cleared main-broken gate (held PRs re-queued)"
            return 0
            ;;
        M)
            ui_run_bg --allow-running "fix-main" fix-main --force || true
            return 3
            ;;
        *) return 0 ;;
    esac
}

tui_draw_loading() { # $1=refresh seconds; immediate frame so the screen is never blank while gh queries run
    tui_size
    local W=$TUI_W
    printf '\033[H'
    printf '%s\n' "${C_BOLD}$(tui_hline '┌' " merge-bot  loading… " '┐' "$W")${C_RESET}"
    printf '%s\n' "│ $(tui_fit " gathering PR state (gh api) — press q to quit " "$((W - 4))") │"
    printf '%s\n' "$(tui_hline '└' " refresh ${1}s " '┘' "$W")"
    printf '\033[J'
}

tui_effective_interval() { # $1=base_s $2=err_streak $3=idle_or_stopped (0|1) -> effective poll seconds
    local base=$1 errs=$2 idle=$3 eff
    if [ "$errs" -gt 0 ]; then
        local mult=1 i=0
        while [ "$i" -lt "$errs" ] && [ "$mult" -lt 16 ]; do
            mult=$((mult * 2))
            i=$((i + 1))
        done
        eff=$((base * mult))
        [ "$eff" -gt 60 ] && eff=60
        printf '%d' "$eff"
    elif [ "$idle" = "1" ] && [ "$base" -lt 15 ]; then
        printf '%d' 15
    else
        printf '%d' "$base"
    fi
}

cmd_ui() { # [--start] [interval]
    local start_bot=0 interval=5
    while [ $# -gt 0 ]; do
        case "$1" in
            --start) start_bot=1; shift ;;
            [0-9]*) interval=$1; shift ;;
            *) die "ui: unknown argument: $1" ;;
        esac
    done
    if [ ! -t 1 ] || [ ! -t 0 ] || [ -n "${NO_COLOR:-}" ]; then
        if [ "$start_bot" = "1" ]; then
            cmd_run --headless
            return $?
        fi
        # no terminal (or NO_COLOR): plain refreshing board
        trap 'echo; exit 0' INT TERM
        while :; do
            printf '\033[2J\033[H'
            cmd_board || echo "board failed; see ${LOG_FILE:-the state-dir log}"
            sleep "$interval"
        done
    fi
    if [ "$start_bot" = "1" ]; then
        local spid
        spid=$(bot_pid)
        if [ -n "$spid" ]; then
            UI_MSG="Attached to running merge-bot (pid $spid)"
        elif spid=$(ui_start_bot); then
            UI_MSG="✓ Started merge-bot (pid $spid)"
        else
            UI_MSG="⚠ Failed to start merge-bot (see LOG)"
        fi
    fi
    UI_STTY=$(stty -g <&0 2>/dev/null || true)
    stty -echo <&0 2>/dev/null || true
    printf '\033[?1049h\033[?25l' # alternate screen, hide cursor
    trap 'UI_RESIZED=1' WINCH
    trap 'if [ -n "$UI_OWNED_BOT_PID" ]; then ui_stop_bot || true; fi; if [ -n "$UI_STTY" ]; then stty "$UI_STTY" <&0 2>/dev/null || true; fi; printf "\033[?25h\033[?1049l"; echo; exit 0' INT TERM
    trap 'if [ -n "$UI_STTY" ]; then stty "$UI_STTY" <&0 2>/dev/null || true; fi; printf "\033[?25h\033[?1049l"' EXIT
    tui_draw_loading "$interval" || true
    local d rc skip_fetch=0 err_streak=0 eff_interval="$interval" is_idle=0
    while :; do
        if [ "$skip_fetch" = "0" ] || [ -z "${d:-}" ]; then
            if d=$(board_data 2>>"$LOG_FILE") && [ -n "$d" ] && jq -e 'type == "object"' <<<"$d" >/dev/null 2>&1; then
                err_streak=0
                if jq -e '((.alive // "") | startswith("RUNNING") | not) or (((.dash // []) | length) == 0 and ((.racing // []) | length) == 0)' <<<"$d" >/dev/null 2>&1; then
                    is_idle=1
                else
                    is_idle=0
                fi
            else
                d='{"error":"board_data failed (gh/jq?)"}'
                err_streak=$((err_streak + 1))
                is_idle=0
            fi
            eff_interval=$(tui_effective_interval "$interval" "$err_streak" "$is_idle")
            tui_check_update || true
        fi
        skip_fetch=0
        UI_RESIZED=0
        if ! tui_draw "$d" "$eff_interval" 2>>"$LOG_FILE"; then
            log "ui: tui_draw failed; retrying"
            UI_MSG="⚠ TUI draw error — retrying (see LOG)"
            sleep 1
            continue
        fi
        tui_read_key "$eff_interval" || true
        if [ "$UI_RESIZED" = "1" ] && [ -z "$UI_KEY" ]; then
            skip_fetch=1
            continue
        fi
        if [ -z "$UI_KEY" ]; then
            UI_MSG=""
            if [ -n "$UI_UPDATE_BLOB" ] && [ -z "${MERGE_BOT_NO_SELF_UPDATE:-}" ] &&
                [ "$UI_HELP" = "0" ] && [ "$UI_LOG_FULL" = "0" ] && [ "$UI_DETAIL" = "0" ] && [ "$UI_HISTORY" = "0" ] && [ "$UI_SKIPPED" = "0" ] && [ "$UI_DEPENDABOT" = "0" ]; then
                tui_reload_self || true
            fi
            continue
        fi
        rc=0
        tui_dispatch_key "$UI_KEY" || rc=$?
        case "$rc" in
            1)
                if [ -n "$UI_OWNED_BOT_PID" ]; then
                    ui_stop_bot || true
                fi
                break
                ;;
            2)
                UI_OWNED_BOT_PID=""
                break
                ;;
            3) skip_fetch=1 ;;
            4)
                tui_reload_self || skip_fetch=1
                ;;
        esac
    done
}

cmd_watch() {
    cmd_ui "$@"
}

# ---------------------------------------------------------------------------
# git mechanics (dedicated clone + worktrees under $STATE_DIR)
# ---------------------------------------------------------------------------

CLONE_LOGGED=0

ensure_clone() {
    # Prefer reusing the current checkout when it is a clone of REPO: the bot
    # then works in git worktrees under $STATE_DIR/work (they only register
    # under .git/worktrees — the checkout's working tree is never touched).
    if [ -n "$REPO_DIR" ] && [ -d "$REPO_DIR/.git" ]; then
        CLONE=$REPO_DIR
        if [ "$CLONE_LOGGED" = "0" ]; then
            CLONE_LOGGED=1
            log "using existing checkout $CLONE (worktrees under $STATE_DIR/work)"
        fi
        return 0
    fi
    CLONE="$STATE_DIR/clone"
    if [ ! -d "$CLONE/.git" ]; then
        mkdir -p "$STATE_DIR"
        local url login email
        url=$(gha "repos/$REPO" --jq .clone_url)
        log "cloning $REPO into $CLONE"
        if ! git clone --filter=blob:none "$url" "$CLONE" >>"$LOG_FILE" 2>&1; then
            git clone "$url" "$CLONE" >>"$LOG_FILE" 2>&1
        fi
        login=$(gha user --jq .login)
        email=$(gha user --jq '.email // empty')
        [ -n "$email" ] || email="${login}@users.noreply.github.com"
        git -C "$CLONE" config user.name "$login"
        git -C "$CLONE" config user.email "$email"
        # Dedicated bot clone: never sign (signing may need a keyring/agent
        # that is unavailable headless). In the user's own checkout we pass
        # -c commit.gpgsign=false per command instead of editing their config.
        git -C "$CLONE" config commit.gpgsign false
        git -C "$CLONE" config tag.gpgsign false
    fi
}

# --- self-update --------------------------------------------------------------
# When a newer version of this script has been pushed to origin/$BASE_BRANCH of
# the repo that CONTAINS the script (not $REPO: skjs et al. run a thin wrapper
# that execs this script, so cwd/$CLONE may belong to a different repo —
# comparing against $CLONE there would "update" to the wrapper forever), the
# bot downloads it, sanity-checks it, and re-execs it with the same arguments
# (exec keeps the pid, so the lock stays valid). Skipped when the running file
# has uncommitted local modifications (dev mode), when the running file already
# matches origin/$BASE_BRANCH (or the blob sha we just updated to), or when
# MERGE_BOT_NO_SELF_UPDATE=1.

self_update_repo() { # echoes the toplevel of the repo containing the script
    if [ -n "${MERGE_BOT_SOURCE_REPO:-}" ] && [ -d "$MERGE_BOT_SOURCE_REPO" ]; then
        printf '%s\n' "$MERGE_BOT_SOURCE_REPO"
        return 0
    fi
    git -C "$SCRIPT_DIR" rev-parse --show-toplevel 2>/dev/null
}

self_update_script_rel() { # echoes the repo-relative path of the script
    if [ -n "${MERGE_BOT_SOURCE_REL:-}" ]; then
        printf '%s\n' "$MERGE_BOT_SOURCE_REL"
        return 0
    fi
    local rel
    rel=$(git -C "$SCRIPT_DIR" rev-parse --show-prefix 2>/dev/null) || return 1
    printf '%s\n' "${rel}$(basename "${BASH_SOURCE[0]}")"
}

self_update_plan() { # echoes the remote blob sha when an update is available; else empty
    local srepo script_rel local_blob head_blob remote_blob in_state=0
    [ -n "$CLONE" ] || return 0
    srepo=$(self_update_repo) || return 0
    script_rel=$(self_update_script_rel) || return 0
    if [ "$(cd "$SCRIPT_DIR" && pwd -P)" = "$(cd "$STATE_DIR" 2>/dev/null && pwd -P)" ]; then
        in_state=1
    fi
    local_blob=$(git hash-object "$SCRIPT_DIR/$(basename "${BASH_SOURCE[0]}")" 2>/dev/null) || return 0
    if [ "$in_state" = "0" ]; then
        head_blob=$(git -C "$srepo" rev-parse "HEAD:$script_rel" 2>/dev/null) || head_blob=""
        if [ -n "$head_blob" ] && [ "$local_blob" != "$head_blob" ]; then
            return 0 # running with local modifications: do not auto-update
        fi
    fi
    git -C "$srepo" fetch -q origin "$BASE_BRANCH" >>"$LOG_FILE" 2>&1 || return 0
    remote_blob=$(git -C "$srepo" rev-parse "origin/$BASE_BRANCH:$script_rel" 2>/dev/null) || return 0
    [ "$remote_blob" = "$local_blob" ] && return 0
    # Guard against an infinite re-exec loop if the downloaded copy somehow
    # differs from origin/$BASE_BRANCH on the same blob sha we already tried.
    if [ "$in_state" = "1" ] && [ "${MERGE_BOT_UPDATED_BLOB:-}" = "$remote_blob" ]; then
        return 0
    fi
    echo "$remote_blob"
}

IN_HEADLESS_RUN=0

self_update_exec_args() { # sets SELF_UPDATE_ARGS array for maybe_self_update re-exec
    if [ "${IN_HEADLESS_RUN:-0}" = "1" ]; then
        # A running daemon must never re-exec into interactive cmd_ui (e.g. if
        # originally started as `run` without `--headless` on a TTY).
        SELF_UPDATE_ARGS=(${SELF_GLOBAL_ARGS[@]+"${SELF_GLOBAL_ARGS[@]}"} run --headless)
    else
        SELF_UPDATE_ARGS=(${SELF_ARGS[@]+"${SELF_ARGS[@]}"})
    fi
}

maybe_self_update() {
    [ -n "${MERGE_BOT_NO_SELF_UPDATE:-}" ] && return 0
    local blob srepo script_rel next tmp local_blob
    blob=$(self_update_plan) || return 0
    [ -z "$blob" ] && return 0
    srepo=$(self_update_repo) || return 0
    script_rel=$(self_update_script_rel) || return 0
    next="$STATE_DIR/merge-bot-next.sh"
    tmp="$STATE_DIR/merge-bot-next.tmp.$$"
    if ! git -C "$srepo" show "origin/$BASE_BRANCH:$script_rel" >"$tmp" 2>>"$LOG_FILE"; then
        rm -f "$tmp"
        return 0
    fi
    if ! bash -n "$tmp" 2>>"$LOG_FILE"; then
        log "self-update: fetched $script_rel fails bash -n; keeping current version"
        rm -f "$tmp"
        return 0
    fi
    # Hash the currently running script BEFORE mv -f overwrites $next (which is
    # $0 on multi-hop self-updates).
    local_blob=$(git hash-object "$SCRIPT_DIR/$(basename "${BASH_SOURCE[0]}")" 2>/dev/null || echo '?')
    mv -f "$tmp" "$next"
    # the re-exec'd copy lives in the state dir, outside the repo: preserve
    # any caller-provided MERGE_BOT_REFERENCES_DIR (e.g. skjs wrapper), keep
    # the source repo so subsequent updates still work, and pass state/repo.
    export MERGE_BOT_REFERENCES_DIR="${REFERENCES_DIR:-$srepo/.vibe/skills/merge-bot/references}"
    export MERGE_BOT_SOURCE_REPO="$srepo"
    export MERGE_BOT_SOURCE_REL="$script_rel"
    export MERGE_BOT_UPDATED_BLOB="$blob"
    export MERGE_BOT_STATE_DIR="$STATE_DIR"
    export MERGE_BOT_REPO="$REPO"
    if [ -n "$INSTANCE_ID" ]; then
        export MERGE_BOT_INSTANCE_ID="$INSTANCE_ID"
    fi
    SELF_UPDATING=1
    remote_lease_heartbeat_stop
    self_update_exec_args
    log "self-update: $local_blob -> $blob ($script_rel @ $srepo origin/$BASE_BRANCH); re-exec"
    exec bash "$next" ${SELF_UPDATE_ARGS[@]+"${SELF_UPDATE_ARGS[@]}"}
}

pr_guard() { # $1 = pr json; sets PR_BRANCH/PR_BASE/PR_FORK/PR_HEAD_URL; exits NOT_READY when not processable
    local j=$1 n=$2
    if [ -z "$j" ] || ! jq -e 'type == "object" and (.headRefName // "") != "" and (.headRepositoryOwner.login // "") != ""' <<<"$j" >/dev/null 2>&1; then
        log "PR $n: empty or invalid PR metadata (transient GitHub API error?); aborting"
        return 1
    fi
    PR_BRANCH=$(jq -r .headRefName <<<"$j")
    PR_BASE=$(jq -r .baseRefName <<<"$j")
    local head_owner
    head_owner=$(jq -r .headRepositoryOwner.login <<<"$j")
    PR_HEAD_URL=$(jq -r '"https://github.com/" + .headRepositoryOwner.login + "/" + .headRepository.name + ".git"' <<<"$j")
    PR_FORK=false
    if [ "$head_owner" != "${REPO%%/*}" ]; then
        # Fork-headed PR: we can only push if it allows maintainer edits
        # ("Allow edits from maintainers"), which grants base-repo
        # maintainers push access to the fork's branch.
        if [ "$(jq -r .maintainerCanModify <<<"$j")" = "true" ]; then
            PR_FORK=true
        else
            log "PR $n: head is in fork '$head_owner' without maintainer edits; cannot push; skipping"
            exit "$EXIT_NOT_READY"
        fi
    fi
    local st draft auto qlabel_set
    st=$(jq -r .state <<<"$j")
    draft=$(jq -r .isDraft <<<"$j")
    auto=$(jq -r '.autoMergeRequest != null' <<<"$j")
    qlabel_set=$(jq -r --arg ql "$QUEUE_LABEL" '($ql != "") and (([.labels[]?.name // ""] | index($ql)) != null)' <<<"$j")
    if [ "$st" != "OPEN" ]; then log "PR $n: state=$st, skipping"; exit "$EXIT_NOT_READY"; fi
    if [ "$PR_BASE" != "$BASE_BRANCH" ]; then
        log "PR $n: base branch is '$PR_BASE' (expected '$BASE_BRANCH'); stacked PR — skipping until parent merges"
        exit "$EXIT_NOT_READY"
    fi
    if [ "$draft" = "true" ]; then log "PR $n: draft, skipping"; exit "$EXIT_NOT_READY"; fi
    if [ "$auto" != "true" ] && [ "$qlabel_set" != "true" ]; then
        log "PR $n: auto-merge not enabled and label '$QUEUE_LABEL' not set, skipping"
        exit "$EXIT_NOT_READY"
    fi
}

# --- scripted fast path: version-only Skargo.toml conflicts ------------------
# A rebase commonly clashes on Skargo.toml `version = "..."` lines when both
# sides bumped the same package's semver. When every conflicted file is a
# Skargo.toml whose conflict blocks touch nothing but version lines, resolve
# them in place (applying the PR's intended bump kind — patch/minor/major vs
# the merge-base version — on top of main's version) and continue the rebase without
# spawning a fixer agent.

skargo_version_resolve() { # $1 = worktree ("-" = no git, no base version) $2 = repo-relative conflicted Skargo.toml
    # Rewrites in place; rc 0 = resolved. Resolution rule: the PR side
    # ("theirs") intended some semver bump relative to the merge-base version
    # (git stage 1); apply that same bump kind on top of main's ("ours")
    # version. Without a base version, fall back to the higher version.
    local work=$1 f=$2 tmp base
    # Rebase conflicts only need to check standard conflict markers; also
    # guard against files where git recorded a non-content conflict or multiple
    # commits stop for different reasons.
    if [ "$work" != "-" ]; then
        tmp="$work/$f.mb-fastpath"
    else
        tmp="$f.mb-fastpath"
    fi
    local target="$f"
    if [ "$work" != "-" ]; then
        target="$work/$f"
    fi
    base=""
    if [ "$work" != "-" ]; then
        base=$(git -C "$work" show ":1:$f" 2>/dev/null |
            sed -n 's/^[ \t]*version[ \t]*=[ \t]*"\([^"]*\)".*/\1/p' | head -1)
    fi
    # diff3 / zdiff3 conflict markers include an optional `||||||| ...` base block
    # between `<<<<<<<` and `=======`; match it explicitly so it isn't swallowed
    # into $ours.
    # shellcheck disable=SC2016 # single quotes intentional: perl program
    perl -0777 -e '
        sub vcmp { # dotted-numeric compare (1.10.0 > 1.2.0)
            my ($a, $b) = @_;
            my @a = split /\./, $a;
            my @b = split /\./, $b;
            my $n = @a > @b ? scalar @a : scalar @b;
            for my $i (0 .. $n - 1) {
                my $x = defined $a[$i] ? $a[$i] : "0";
                my $y = defined $b[$i] ? $b[$i] : "0";
                if ($x =~ /^\d+$/ && $y =~ /^\d+$/) {
                    return $x <=> $y if $x != $y;
                } else {
                    my $c = $x cmp $y;
                    return $c if $c;
                }
            }
            return 0;
        }
        sub bump_kind { # "major"/"minor"/"patch" of $v relative to base $b
            my ($b, $v) = @_;
            my @b = split /\./, $b;
            my @v = split /\./, $v;
            return "major" if ($b[0] // 0) != ($v[0] // 0);
            return "minor" if ($b[1] // 0) != ($v[1] // 0);
            return "patch";
        }
        sub apply_bump { # apply bump kind $k to version $o
            my ($o, $k) = @_;
            my @o = split /\./, $o;
            if ($k eq "major") { $o[0] = ($o[0] // 0) + 1; $o[1] = 0; $o[2] = 0; }
            elsif ($k eq "minor") { $o[1] = ($o[1] // 0) + 1; $o[2] = 0; }
            else { $o[2] = ($o[2] // 0) + 1; }
            return join ".", map { defined $_ ? $_ : 0 } @o[0 .. 2];
        }
        my $f = $ARGV[0];
        my $base = $ARGV[1] // "";
        open my $fh, "<", $f or exit 1;
        my $c = do { local $/; <$fh> };
        close $fh;
        my $out = "";
        my $conflicts = 0;
        while (length $c) {
            if ($c =~ s/\A(.*?)^<<<<<<< [^\n]*\n(.*?)(?:^\|\|\|\|\|\|\|[^\n]*\n.*?)?^=======\n(.*?)^>>>>>>> [^\n]*(\n?)//ms) {
                $conflicts++;
                my ($pre, $ours, $theirs, $nl) = ($1, $2, $3, $4);
                $out .= $pre;
                my @ol = grep { /\S/ } split /\n/, $ours;
                my @tl = grep { /\S/ } split /\n/, $theirs;
                my ($ind, $ov, $tv);
                if (@ol == 1 && $ol[0] =~ /^([ \t]*)version[ \t]*=[ \t]*"([^"]+)"[ \t]*$/) {
                    ($ind, $ov) = ($1, $2);
                } else {
                    exit 1; # not a version-only conflict: leave the file alone
                }
                if (@tl == 1 && $tl[0] =~ /^[ \t]*version[ \t]*=[ \t]*"([^"]+)"[ \t]*$/) {
                    ($tv) = ($1);
                } else {
                    exit 1;
                }
                my $keep;
                if ($base ne "" && $ov =~ /^\d+\.\d+\.\d+$/ && $tv =~ /^\d+\.\d+\.\d+$/ && $base =~ /^\d+\.\d+\.\d+$/) {
                    if (vcmp($tv, $base) <= 0) {
                        $keep = $ov; # PR side did not bump: keep the ours version
                    } else {
                        # apply the intended bump kind of the PR side on top of the ours version
                        $keep = apply_bump($ov, bump_kind($base, $tv));
                    }
                } else {
                    $keep = vcmp($ov, $tv) >= 0 ? $ov : $tv; # no base: higher wins
                }
                $out .= "${ind}version = \"$keep\"$nl";
            } else {
                $out .= $c;
                last;
            }
        }
        exit 1 if $conflicts == 0; # no standard conflict markers (e.g. modify/delete)
        print $out;
    ' "$target" "$base" >"$tmp" || { rm -f "$tmp"; return 1; }
    mv "$tmp" "$target"
}

rebase_in_progress() { # $1 = worktree/repo dir
    local gd
    gd=$(git -C "$1" rev-parse --absolute-git-dir 2>/dev/null) || return 1
    [ -d "$gd/rebase-merge" ] || [ -d "$gd/rebase-apply" ]
}

is_skargo_toml() {
    case "$1" in
        Skargo.toml | */Skargo.toml) return 0 ;;
        *) return 1 ;;
    esac
}

is_already_landed_skargo_only_commit() { # $1 = worktree stopped mid-rebase on Skargo.toml-only conflicts
    # When a stacked PR is rebased after its parent PR landed (and the parent
    # was rebased onto a newer main, giving its Skargo.toml a different version),
    # git rebase cannot skip the parent's commit by patch-id: all its real code
    # changes are already in HEAD, leaving only a Skargo.toml conflict. Resolving
    # that conflict would create a phantom 1-line version-bump commit with the
    # parent's commit message. Detect that case (commit originally touched
    # non-Skargo.toml files, yet zero non-Skargo.toml files differ from HEAD) so
    # the caller can `git rebase --skip` it instead.
    local work=$1 rh orig_non_skargo=0 f
    rh=$(git -C "$work" rev-parse --verify -q REBASE_HEAD 2>/dev/null) || return 1
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        if ! is_skargo_toml "$f"; then
            orig_non_skargo=1
            break
        fi
    done < <(git -C "$work" diff-tree --no-commit-id --name-only -r "$rh" 2>/dev/null)
    [ "$orig_non_skargo" = 1 ] || return 1
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        if ! is_skargo_toml "$f"; then
            return 1
        fi
    done < <(git -C "$work" diff --cached --name-only --diff-filter=ACDMRTUXB 2>/dev/null)
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        if ! is_skargo_toml "$f"; then
            return 1
        fi
    done < <(git -C "$work" diff --name-only 2>/dev/null)
    return 0
}

try_skargo_version_fastpath() { # $1 = worktree stopped mid-rebase; rc 0 = rebase completed
    local work=$1 round=0 conflicted f bad rh subj
    while :; do
        round=$((round + 1))
        [ "$round" -gt 100 ] && return 1
        conflicted=$(git -C "$work" diff --name-only --diff-filter=U) || return 1
        [ -z "$conflicted" ] && return 0
        # Pre-check: only proceed if EVERY conflicted file is a Skargo.toml,
        # so we never mutate one file before bailing out on a non-Skargo file.
        bad=0
        while IFS= read -r f; do
            if ! is_skargo_toml "$f"; then
                bad=1
                break
            fi
        done <<<"$conflicted"
        [ "$bad" = 1 ] && return 1
        if is_already_landed_skargo_only_commit "$work"; then
            rh=$(git -C "$work" rev-parse --short REBASE_HEAD 2>/dev/null || echo "?")
            subj=$(git -C "$work" log -1 --format=%s REBASE_HEAD 2>/dev/null || true)
            log "fast-path: skipping already-landed commit $rh ($subj) — only Skargo.toml version differed"
            if git -C "$work" rebase --skip >>"$LOG_FILE" 2>&1; then
                return 0
            fi
            if rebase_in_progress "$work"; then
                continue
            fi
            return 1
        fi
        while IFS= read -r f; do
            skargo_version_resolve "$work" "$f" || { bad=1; break; }
        done <<<"$conflicted"
        [ "$bad" = 1 ] && return 1
        while IFS= read -r f; do git -C "$work" add -- "$f"; done <<<"$conflicted"
        if GIT_EDITOR=true git "${GIT_SIGN_OPTS[@]}" -C "$work" rebase --continue >>"$LOG_FILE" 2>&1; then
            return 0
        fi
        if rebase_in_progress "$work"; then
            continue # stopped on a later commit's conflicts; re-validate those
        fi
        return 1
    done
}

cmd_prepare() {
    local n=$1
    resolve_repo
    acquire_lock
    ensure_clone
    local j
    j=$(ghw pr view "$n" --json number,state,title,headRefName,headRepository,headRepositoryOwner,baseRefName,headRefOid,isDraft,autoMergeRequest,maintainerCanModify,labels)
    pr_guard "$j" "$n"
    local ref="refs/remotes/mergebot/pr-$n-head"
    local work="$STATE_DIR/work/pr-$n"
    local head_remote=origin
    if [ "$PR_FORK" = true ]; then head_remote="$PR_HEAD_URL"; fi
    if ! git -C "$CLONE" fetch origin "+refs/heads/$PR_BASE:refs/remotes/origin/$PR_BASE" >>"$LOG_FILE" 2>&1; then
        log "PR $n: failed to fetch origin/$PR_BASE"
        exit 1
    fi
    if ! git -C "$CLONE" fetch "$head_remote" "+refs/heads/$PR_BRANCH:$ref" >>"$LOG_FILE" 2>&1; then
        git -C "$CLONE" fetch origin "+refs/pull/$n/head:$ref" >>"$LOG_FILE" 2>&1
    fi
    git -C "$CLONE" worktree remove --force "$work" 2>/dev/null || rm -rf "$work"
    git -C "$CLONE" worktree prune
    git -C "$CLONE" worktree add --quiet --detach "$work" "$ref" >>"$LOG_FILE" 2>&1
    local old new rc conflicted
    old=$(git -C "$work" rev-parse HEAD)
    rc=0
    git "${GIT_SIGN_OPTS[@]}" -C "$work" rebase "origin/$PR_BASE" >>"$LOG_FILE" 2>&1 || rc=$?
    if [ "$rc" -ne 0 ]; then
        conflicted=$(git -C "$work" diff --name-only --diff-filter=U | jq -R . | jq -s .)
        if [ "$conflicted" != "[]" ] && try_skargo_version_fastpath "$work"; then
            log "PR $n: version-only Skargo.toml conflicts auto-resolved; rebase complete"
            rc=0
        else
            conflicted=$(git -C "$work" diff --name-only --diff-filter=U | jq -R . | jq -s .)
            if [ "$conflicted" = "[]" ]; then
                # stopped for a non-conflict reason (e.g. commit became empty)
                git -C "$work" rebase --skip >>"$LOG_FILE" 2>&1 || true
                if [ -d "$(git -C "$work" rev-parse --git-path rebase-merge)" ] ||
                    [ -d "$(git -C "$work" rev-parse --git-path rebase-apply)" ]; then
                    log "PR $n: rebase stopped without conflicts (rc=$rc), skipping"
                    exit "$EXIT_NOT_READY"
                fi
            else
                mkdir -p "$STATE_DIR/verdicts" "$STATE_DIR/prompts"
                local verdict="$STATE_DIR/verdicts/pr-$n"
                rm -f "$verdict"
                log "PR $n: rebase conflicts in: $(jq -r 'join(", ")' <<<"$conflicted") (worktree: $work)"
                jq -nc --argjson pr "$n" --arg worktree "$work" --arg branch "$PR_BRANCH" \
                    --arg base "$PR_BASE" --argjson conflicted "$conflicted" \
                    --arg verdict_file "$verdict" --arg old_head "$old" \
                    '{pr:$pr, worktree:$worktree, branch:$branch, base:$base, conflicted:$conflicted, verdict_file:$verdict_file, old_head:$old_head}'
                exit "$EXIT_CONFLICT"
            fi
        fi
    fi
    new=$(git -C "$work" rev-parse HEAD)
    local up_to_date=false
    [ "$old" = "$new" ] && up_to_date=true
    log "PR $n: rebased onto origin/$PR_BASE: $old -> $new (up_to_date=$up_to_date)"
    jq -nc --argjson pr "$n" --arg worktree "$work" --arg branch "$PR_BRANCH" \
        --arg base "$PR_BASE" --arg old_head "$old" --arg new_head "$new" \
        --argjson up_to_date "$up_to_date" \
        '{pr:$pr, worktree:$worktree, branch:$branch, base:$base, old_head:$old_head, new_head:$new_head, up_to_date:$up_to_date}'
}

clean_worktree_build_artifacts() { # $1 = worktree; removes gitignored files + stray untracked compiler artifacts
    local work=$1 f removed=0
    git -C "$work" clean -fdX >>"$LOG_FILE" 2>&1 || true
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        case "$f" in
            *.d | *.o | *.obj | *.a | *.so | *.dylib | *.wasm | *.ll | *.bc | *.gcno | *.gcda)
                rm -f -- "$work/$f"
                removed=$((removed + 1))
                ;;
        esac
    done < <(git -C "$work" ls-files --others --exclude-standard 2>/dev/null)
    if [ "$removed" -gt 0 ]; then
        log "cleaned $removed untracked build artifact(s) in $work before push"
    fi
}

cmd_push() {
    local n=$1
    resolve_repo
    acquire_lock
    ensure_clone
    local work="$STATE_DIR/work/pr-$n"
    [ -d "$work" ] || die "no worktree for PR $n (run: prepare $n)"
    local branch ref old new push_remote pj state
    pj=$(ghw pr view "$n" --json state,headRefName,headRepository,headRepositoryOwner,maintainerCanModify) || {
        log "PR $n: gh pr view failed before push (transient GitHub API error?)"
        return 1
    }
    if [ -z "$pj" ] || ! jq -e 'type == "object" and (.state // "") != ""' <<<"$pj" >/dev/null 2>&1; then
        log "PR $n: empty or invalid PR metadata before push (transient GitHub API error?)"
        return 1
    fi
    state=$(jq -r .state <<<"$pj")
    if [ "$state" = "MERGED" ] || [ "$state" = "CLOSED" ]; then
        log "PR $n: already $state; skipping push"
        jq -nc --argjson pr "$n" --arg state "$state" '{pr:$pr, pushed:false, state:$state}'
        return 0
    fi
    branch=$(jq -r .headRefName <<<"$pj")
    push_remote=origin
    if [ "$(jq -r .headRepositoryOwner.login <<<"$pj")" != "${REPO%%/*}" ]; then
        if [ "$(jq -r .maintainerCanModify <<<"$pj")" = "true" ]; then
            # fork PR with "Allow edits from maintainers": push to the fork branch
            push_remote=$(jq -r '"https://github.com/" + .headRepositoryOwner.login + "/" + .headRepository.name + ".git"' <<<"$pj")
        else
            die "PR $n: head is a fork without maintainer edits; cannot push"
        fi
    fi
    ref="refs/remotes/mergebot/pr-$n-head"
    if ! git -C "$CLONE" fetch "$push_remote" "+refs/heads/$branch:$ref" >>"$LOG_FILE" 2>&1; then
        log "PR $n: could not fetch $push_remote $branch (branch deleted?)"
        return 1
    fi
    old=$(git -C "$CLONE" rev-parse "$ref")
    clean_worktree_build_artifacts "$work"
    if [ -n "$(git -C "$work" status --porcelain)" ] ||
        [ -d "$(git -C "$work" rev-parse --git-path rebase-merge)" ] ||
        [ -d "$(git -C "$work" rev-parse --git-path rebase-apply)" ]; then
        die "worktree for PR $n is dirty or mid-rebase; refusing to push (run: abort $n)"
    fi
    new=$(git -C "$work" rev-parse HEAD)
    if [ "$old" = "$new" ]; then
        log "PR $n: head unchanged ($new), nothing to push"
        jq -nc --argjson pr "$n" --arg head "$new" '{pr:$pr, pushed:false, head:$head}'
        return 0
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would push $new -> $push_remote $branch (force-with-lease=$old)"
        jq -nc --argjson pr "$n" --arg head "$new" '{pr:$pr, pushed:false, dry_run:true, head:$head}'
        return 0
    fi
    remote_lease_guard "push PR #$n" || return $?
    local push_out push_rc=0 cur_remote_head
    push_out=$(git -C "$work" push --force-with-lease="refs/heads/$branch:$old" "$push_remote" "HEAD:refs/heads/$branch" 2>&1) || push_rc=$?
    [ -n "$push_out" ] && printf '%s\n' "$push_out" >>"$LOG_FILE"
    if [ "$push_rc" -ne 0 ]; then
        cur_remote_head=$(git -C "$CLONE" ls-remote "$push_remote" "refs/heads/$branch" 2>/dev/null | awk '{print $1; exit}' || true)
        if [[ "$push_out" == *"stale info"* ]] || [[ "$push_out" == *"non-fast-forward"* ]] ||
            { [ -n "$cur_remote_head" ] && [ "$cur_remote_head" != "$old" ]; }; then
            log "PR $n: push rejected by --force-with-lease (remote branch moved from $old to ${cur_remote_head:-?}); treating as stale"
            return "$EXIT_STALE"
        fi
        return "$push_rc"
    fi
    log "PR $n: pushed $new to $push_remote $branch (lease $old)"
    jq -nc --argjson pr "$n" --arg head "$new" '{pr:$pr, pushed:true, head:$head}'
}

cmd_abort() {
    local n=$1
    resolve_repo
    acquire_lock
    ensure_clone
    local work="$STATE_DIR/work/pr-$n"
    if [ -d "$work" ]; then
        git -C "$work" rebase --abort >/dev/null 2>&1 || true
        git -C "$CLONE" worktree remove --force "$work" 2>/dev/null || rm -rf "$work"
    fi
    git -C "$CLONE" worktree prune
    git -C "$CLONE" update-ref -d "refs/remotes/mergebot/pr-$n-head" 2>/dev/null || true
    git -C "$CLONE" branch -D "mergebot-fix-pr-$n" >/dev/null 2>&1 || true
    log "PR $n: worktree and temp refs cleaned up"
}

LAST_PRUNE_EPOCH=0

# shellcheck disable=SC2120 # --force is passed by bin/test-merge-bot.sh
prune_orphaned_worktrees() { # cleans up pr-* worktrees and mergebot/pr-* refs for MERGED/CLOSED PRs (throttled to 1/hour)
    [ -n "${CLONE:-}" ] && [ -d "$CLONE" ] || return 0
    local now_s
    now_s=$(date +%s)
    if [ "${1:-}" != "--force" ] && [ $((now_s - LAST_PRUNE_EPOCH)) -lt 3600 ]; then
        return 0
    fi
    LAST_PRUNE_EPOCH=$now_s
    local -a cand_prs=()
    local w bn r n seen=" "
    if [ -d "$STATE_DIR/work" ]; then
        for w in "$STATE_DIR/work"/pr-*; do
            [ -d "$w" ] || continue
            bn=$(basename "$w")
            n=${bn#pr-}
            if [[ "$n" =~ ^[0-9]+$ ]] && [[ "$seen" != *" $n "* ]]; then
                seen="${seen}${n} "
                cand_prs+=("$n")
            fi
        done
    fi
    while IFS= read -r r; do
        [ -n "$r" ] || continue
        n=${r#refs/remotes/mergebot/pr-}
        n=${n%-head}
        if [[ "$n" =~ ^[0-9]+$ ]] && [[ "$seen" != *" $n "* ]]; then
            seen="${seen}${n} "
            cand_prs+=("$n")
        fi
    done < <(git -C "$CLONE" for-each-ref --format='%(refname)' 'refs/remotes/mergebot/pr-*-head' 2>/dev/null)
    [ "${#cand_prs[@]}" -gt 0 ] || return 0
    local open_prs st pruned=0
    open_prs=$(ghw pr list --state open --limit 100 --json number --jq '.[].number' 2>/dev/null || true)
    open_prs=" $(printf '%s' "$open_prs" | tr '\n' ' ') "
    for n in "${cand_prs[@]}"; do
        [[ "$open_prs" == *" $n "* ]] && continue
        st=$(ghw pr view "$n" --json state --jq .state 2>/dev/null || true)
        if [ "$st" = "MERGED" ] || [ "$st" = "CLOSED" ]; then
            if [ -d "$STATE_DIR/work/pr-$n" ]; then
                git -C "$STATE_DIR/work/pr-$n" rebase --abort >/dev/null 2>&1 || true
                git -C "$CLONE" worktree remove --force "$STATE_DIR/work/pr-$n" 2>/dev/null || rm -rf "$STATE_DIR/work/pr-$n"
            fi
            git -C "$CLONE" update-ref -d "refs/remotes/mergebot/pr-$n-head" 2>/dev/null || true
            git -C "$CLONE" branch -D "mergebot-fix-pr-$n" >/dev/null 2>&1 || true
            pruned=$((pruned + 1))
        fi
    done
    if [ "$pruned" -gt 0 ]; then
        git -C "$CLONE" worktree prune 2>/dev/null || true
        log "pruned $pruned orphaned worktree(s)/ref(s) for merged/closed PRs"
    fi
}

# ---------------------------------------------------------------------------
# GitHub side: wait / comment / unauto
# ---------------------------------------------------------------------------

# Decide whether cmd_wait's tracked head SHA should stay as-is, mark itself
# seen, or adopt a new remote head after an external push overwrote the branch.
# Without adopting an external push, JQ_WAIT_EVAL keeps `$head_ok == false`
# (or `$old_snap == true`) forever and loops until CI_TIMEOUT even when the new
# head is CLEAN + green with merge-queue.
wait_track_head() { # $1=cur_head $2=expected_head $3=head_seen(0|1) $4=elapsed_s [$5=grace_s]
    local cur=$1 exp=$2 seen=${3:-0} elapsed=${4:-0} grace=${5:-$HEAD_APPEAR_GRACE}
    if [ -z "$exp" ] || [ -z "$cur" ]; then
        printf 'keep'
    elif [ "$cur" = "$exp" ]; then
        printf 'matched'
    elif [ "$seen" = "1" ]; then
        printf 'adopt-moved'
    elif [ "$elapsed" -ge "$grace" ]; then
        printf 'adopt-overwritten'
    else
        printf 'waiting-for-head'
    fi
}

cmd_wait() { # $1=pr [$2=timeout-seconds (default CI_TIMEOUT)] [$3=expected head sha] [$4=settle-seconds]
    local n=$1
    local timeout=${2:-$CI_TIMEOUT}
    local head=${3:-}
    local settle_override=${4:-}
    resolve_repo
    local start_s=$SECONDS
    local deadline=$((SECONDS + timeout))
    local head_seen=0
    local settle_deadline=0 retry_settle=0 last_wait_sig="" last_wait_log_s=-300 last_dedup_s=$SECONDS
    if [ -n "$settle_override" ] && [[ "$settle_override" =~ ^[0-9]+$ ]] && [ "$settle_override" -gt 0 ]; then
        settle_deadline=$((start_s + settle_override))
        retry_settle=1
    elif [ "$settle_override" = "0" ]; then
        settle_deadline=0
    elif [ -n "$head" ]; then
        settle_deadline=$((start_s + PUSH_SETTLE_SECONDS))
    fi
    while :; do
        if [ "${IN_HEADLESS_RUN:-0}" = "1" ] && [ "$REMOTE_LOCK" = "1" ] && [ "$DRY_RUN" != "1" ] && [ -f "$STATE_DIR/remote-lease-lost" ]; then
            log "PR $n: remote lease lost while waiting; yielding to standby"
            jq -nc --argjson pr "$n" '{pr:$pr, result:"lease-lost"}'
            return "$EXIT_LEASE_LOST"
        fi
        local j ev act failed mss mergeable pending checks_done checks_total checks_kind bk_build bk_running bk_started_at est_s rlen head_matches push_lag cur_head pr_state head_track
        if ! j=$(ghw pr view "$n" --json state,mergeStateStatus,mergeable,autoMergeRequest,statusCheckRollup,headRefOid,labels,files 2>>"$LOG_FILE"); then
            log "PR $n: gh pr view failed (transient network error?); retrying in 15s"
            sleep 15
            continue
        fi
        j=$(printf '%s' "$j" | attach_buildkite_statuses single "$n" | enrich_buildkite_jobs single | attach_observed_ci single "$n")
        pr_state=$(jq -r '.state // ""' <<<"$j")
        cur_head=$(jq -r '.headRefOid // ""' <<<"$j")
        if [ "$pr_state" = "OPEN" ] && [ -n "$head" ]; then
            head_track=$(wait_track_head "$cur_head" "$head" "$head_seen" $((SECONDS - start_s)) "$HEAD_APPEAR_GRACE")
            case "$head_track" in
                matched)
                    head_seen=1
                    ;;
                adopt-moved)
                    log "PR $n: branch head moved externally (${head:0:8} -> ${cur_head:0:8}); tracking new head"
                    head=$cur_head
                    head_seen=1
                    start_s=$SECONDS
                    settle_deadline=$((SECONDS + PUSH_SETTLE_SECONDS))
                    retry_settle=0
                    ;;
                adopt-overwritten)
                    log "PR $n: pushed head ${head:0:8} superseded before appearing (remote is ${cur_head:0:8}); tracking remote head"
                    head=$cur_head
                    head_seen=1
                    start_s=$SECONDS
                    settle_deadline=$((SECONDS + PUSH_SETTLE_SECONDS))
                    retry_settle=0
                    ;;
            esac
        fi
        push_lag=0
        if [ "$settle_deadline" -gt 0 ] && [ "$SECONDS" -lt "$settle_deadline" ]; then
            push_lag=1
        fi
        ev=$(jq -c --arg head "$head" --arg qlabel "$QUEUE_LABEL" --argjson head_seen "$head_seen" --argjson push_lag "$push_lag" "$JQ_WAIT_EVAL" <<<"$j")
        act=$(jq -r .action <<<"$ev")
        mss=$(jq -r .mss <<<"$ev")
        mergeable=$(jq -r .mergeable <<<"$ev")
        pending=$(jq -r .pending <<<"$ev")
        # Once a retried build flips back to PENDING on GitHub, stop suppressing
        # failures so any genuine failure on the retried run is caught promptly.
        if [ "$retry_settle" = "1" ] && [ "${pending:-0}" -gt 0 ]; then
            settle_deadline=0
            retry_settle=0
        fi
        checks_done=$(jq -r '.checks_done // 0' <<<"$ev")
        checks_total=$(jq -r '.checks_total // 0' <<<"$ev")
        checks_kind=$(jq -r '.checks_kind // "checks"' <<<"$ev")
        bk_build=$(jq -r '.bk_build // ""' <<<"$ev")
        bk_running=$(jq -r '.bk_running // 0' <<<"$ev")
        bk_started_at=$(jq -r '.bk_started_at // ""' <<<"$ev")
        est_s=$(jq -r '.est // 0' <<<"$ev")
        rlen=$(jq -r '.rollup_len // 0' <<<"$ev")
        failed=$(jq -r .failed <<<"$ev")
        head_matches=$(jq -r .head_matches <<<"$ev")
        if [ -n "$head" ] && [ "$head_matches" = "true" ]; then
            head_seen=1
        fi
        local obs_s="" fallback_s=""
        [ -n "$head" ] && fallback_s=$((SECONDS - start_s))
        case "$act" in
            merged)
                obs_s=$(resolve_observed_ci_seconds "$j" "$fallback_s")
                [ -n "$obs_s" ] && record_ci_duration "$n" "$obs_s"
                log "PR $n: MERGED"
                jq -nc --argjson pr "$n" '{pr:$pr, result:"merged"}'
                return 0
                ;;
            closed)
                log "PR $n: closed without merging"
                jq -nc --argjson pr "$n" '{pr:$pr, result:"closed"}'
                return "$EXIT_NOT_READY"
                ;;
            auto-merge-off)
                log "PR $n: auto-merge was disabled while waiting"
                jq -nc --argjson pr "$n" '{pr:$pr, result:"auto-merge-off"}'
                return "$EXIT_AUTO_OFF"
                ;;
            ci-failed)
                # Do not overwrite ci-observed.json with a failed build's
                # duration: fast-fails (e.g. a 30s format/lint error on an 8m
                # compiler PR) would otherwise poison future estimates.
                log "PR $n: CI failed on head: $failed"
                jq -nc --argjson pr "$n" --arg failed "$failed" '{pr:$pr, result:"ci-failed", failed:$failed}'
                return "$EXIT_CI_FAILED"
                ;;
            ready-to-merge)
                if verify_queue_label_maintainer "$n"; then
                    obs_s=$(resolve_observed_ci_seconds "$j" "$fallback_s")
                    [ -n "$obs_s" ] && record_ci_duration "$n" "$obs_s"
                    if [ "$DRY_RUN" = "1" ]; then
                        log "DRY-RUN: would merge PR $n (up-to-date + green + '$QUEUE_LABEL')"
                        jq -nc --argjson pr "$n" '{pr:$pr, result:"merged"}'
                        return 0
                    fi
                    log "PR $n is up-to-date + green with '$QUEUE_LABEL': merging directly"
                    remote_lease_guard "merge PR #$n" || return $?
                    set_bot_action "merging PR #$n (queued via '$QUEUE_LABEL')"
                    if ghw pr merge "$n" --merge >>"$LOG_FILE" 2>&1; then
                        log "PR $n: MERGED (via '$QUEUE_LABEL')"
                        jq -nc --argjson pr "$n" '{pr:$pr, result:"merged"}'
                        return 0
                    fi
                    log "PR $n: direct merge failed (may have already merged or gone stale); continuing to poll"
                fi
                ;;
            stale)
                if [ "$pending" = "0" ] && [ -z "$failed" ]; then
                    obs_s=$(resolve_observed_ci_seconds "$j" "$fallback_s")
                    [ -n "$obs_s" ] && record_ci_duration "$n" "$obs_s"
                fi
                log "PR $n: staled/dirty while waiting (mergeStateStatus=$mss mergeable=$mergeable pending=$pending)"
                jq -nc --argjson pr "$n" '{pr:$pr, result:"stale"}'
                return "$EXIT_STALE"
                ;;
        esac
        if [ "$SECONDS" -ge "$deadline" ]; then
            log "PR $n: timed out after ${timeout}s waiting for merge (state=$mss)"
            jq -nc --argjson pr "$n" '{pr:$pr, result:"timeout"}'
            return "$EXIT_TIMEOUT"
        fi
        local s=$POLL_SECONDS
        if [ "$s" -gt 30 ]; then s=30; fi
        # Poll quickly while waiting for GitHub to pick up a just-pushed head
        if [ "$push_lag" = "1" ] && [ "$s" -gt 5 ]; then s=5; fi
        local state chk_str checked_at wait_sig
        state=$(jq -r .state <<<"$j")
        if [ "${rlen:-0}" -gt 0 ]; then
            chk_str=$(tui_fmt_ci_progress "$checks_kind" "$checks_done" "$checks_total" "$bk_build" "$bk_running" "$bk_started_at" "$est_s" "" 1)
            [ -n "$chk_str" ] || chk_str="waiting for CI"
        else
            chk_str="waiting for checks"
        fi
        checked_at=$(date +%H:%M:%S)
        if [ "${pending:-0}" -gt 0 ] || [ "${rlen:-0}" -eq 0 ] || [ "$checks_kind" = "queued" ]; then
            set_bot_action --keep-ts "waiting for CI on PR #$n ($chk_str · checked $checked_at)"
        else
            set_bot_action --keep-ts "waiting for merge on PR #$n ($chk_str · checked $checked_at)"
        fi
        wait_sig="$state|$mss|$checks_kind:$checks_done/$checks_total:$bk_build"
        if [ "$wait_sig" != "$last_wait_sig" ] || [ $((SECONDS - last_wait_log_s)) -ge 300 ]; then
            log "PR $n: waiting for merge (state=$state mss=$mss $chk_str, $(tui_fmt_dur $((deadline - SECONDS))) left)"
            last_wait_sig=$wait_sig
            last_wait_log_s=$SECONDS
        fi
        if [ "${IN_HEADLESS_RUN:-0}" = "1" ] && [ $((SECONDS - last_dedup_s)) -ge 60 ]; then
            last_dedup_s=$SECONDS
            dedup_midwait_racers "$n" || true
        fi
        sleep "$s"
    done
}

cmd_comment() {
    local n=$1 body=$2
    resolve_repo
    [ -f "$body" ] || die "comment body file not found: $body"
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would comment on PR $n:"
        sed 's/^/    /' "$body" >&2
        return 0
    fi
    remote_lease_guard "comment PR #$n" || return $?
    ghw pr comment "$n" --body-file "$body"
    log "PR $n: comment posted"
}

QUEUE_LABEL_DENIED_MARKER='<!-- merge-bot:non-maintainer-queue-label -->'

queue_label_actor() { # $1=pr -> echoes login of actor who most recently added $QUEUE_LABEL, or empty
    local n=$1
    [ -n "$QUEUE_LABEL" ] || return 0
    gha "repos/$REPO/issues/$n/events?per_page=100" --paginate \
        | jq -rs --arg ql "$QUEUE_LABEL" \
            '[ .[][] | select(.event == "labeled" and (.label.name // "") == $ql) | .actor.login // empty ] | last // empty'
}

is_repo_maintainer() { # $1=login; rc 0 iff admin/maintain/write collaborator on $REPO
    local user=$1 perm
    [ -n "$user" ] || return 1
    perm=$(gha "repos/$REPO/collaborators/$user/permission" --jq '.permission // ""' 2>/dev/null) || return 1
    case "$perm" in
        admin | maintain | write) return 0 ;;
        *) return 1 ;;
    esac
}

remove_queue_label() { # $1=pr — remove $QUEUE_LABEL if set; respects DRY_RUN
    local n=$1
    [ -n "$QUEUE_LABEL" ] || return 0
    if ! ghw pr view "$n" --json labels 2>/dev/null | jq -e --arg ql "$QUEUE_LABEL" '([.labels[]?.name // ""] | index($ql)) != null' >/dev/null 2>&1; then
        return 0
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would remove label '$QUEUE_LABEL' from PR $n"
        return 0
    fi
    if ghw pr edit "$n" --remove-label "$QUEUE_LABEL" >/dev/null 2>&1; then
        log "PR $n: removed label '$QUEUE_LABEL'"
    fi
}

has_non_maintainer_label_comment() { # $1=pr; rc 0 iff comment with marker already exists
    local n=$1
    [ "$(gha "repos/$REPO/issues/$n/comments?per_page=100" --paginate \
        | jq -rs --arg m "$QUEUE_LABEL_DENIED_MARKER" '[ .[][] | select((.body // "") | contains($m)) ] | length')" -gt 0 ]
}

verify_queue_label_maintainer() { # $1=pr; rc 0 iff $QUEUE_LABEL was added by a maintainer; else removes label + comments once
    local n=$1 actor body
    actor=$(queue_label_actor "$n" 2>>"$LOG_FILE" || true)
    if [ -n "$actor" ] && is_repo_maintainer "$actor"; then
        return 0
    fi
    log "PR $n: label '$QUEUE_LABEL' was added by non-maintainer '${actor:-<unknown>}'; removing label"
    remove_queue_label "$n"
    if ! has_non_maintainer_label_comment "$n" 2>>"$LOG_FILE"; then
        body=$(mktemp)
        cat >"$body" <<EOF
$QUEUE_LABEL_DENIED_MARKER
**merge-bot:** removed the \`$QUEUE_LABEL\` label — only repository maintainers can add PRs to the merge queue.
EOF
        cmd_comment "$n" "$body" || true
        rm -f "$body"
    fi
    return 1
}

cmd_enqueue() { # $1=pr — enable GitHub auto-merge, or fall back to $QUEUE_LABEL when already clean/up-to-date
    local n=$1
    [ -n "$n" ] || die "enqueue: PR number required"
    resolve_repo
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would enqueue PR $n (auto-merge or label '$QUEUE_LABEL')"
        return 0
    fi
    if enable_auto_merge "$n" 2>>"$LOG_FILE"; then
        return 0
    fi
    [ -n "$QUEUE_LABEL" ] || die "PR $n: auto-merge unavailable and MERGE_BOT_QUEUE_LABEL is empty"
    ghw pr edit "$n" --add-label "$QUEUE_LABEL" >/dev/null
    log "PR $n: auto-merge unavailable (likely clean/up-to-date); added label '$QUEUE_LABEL'"
}

cmd_unauto() {
    local n=$1
    resolve_repo
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would disable auto-merge and remove '$QUEUE_LABEL' on PR $n"
        return 0
    fi
    remote_lease_guard "unauto PR #$n" || return $?
    local id
    id=$(ghw pr view "$n" --json id --jq .id)
    # shellcheck disable=SC2016 # single quotes intentional: GraphQL query
    gha graphql \
        -f query='mutation($id:ID!){disablePullRequestAutoMerge(input:{pullRequestId:$id}){pullRequest{number}}}' \
        -F id="$id" >/dev/null 2>&1 || true
    remove_queue_label "$n"
    log "PR $n: auto-merge disabled"
}

demote_racing_pr() { # $1=pr $2=keeper_pr — move racing PR from auto-merge to $QUEUE_LABEL + comment
    local n=$1 keeper=$2 id body
    resolve_repo
    if [ -z "$QUEUE_LABEL" ]; then
        log "PR $n: QUEUE_LABEL is empty; cannot demote racing PR without dropping it from queue"
        return 1
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would demote racing PR $n (keeping #$keeper): add '$QUEUE_LABEL', disable auto-merge, comment"
        return 0
    fi
    remote_lease_guard "demote racing PR #$n" || return $?
    # Add the queue label BEFORE disabling auto-merge so the PR never drops out of the queue.
    if ! ghw pr edit "$n" --add-label "$QUEUE_LABEL" >/dev/null 2>>"$LOG_FILE"; then
        log "PR $n: failed to add '$QUEUE_LABEL' while demoting racing PR; leaving auto-merge intact"
        return 1
    fi
    id=$(ghw pr view "$n" --json id --jq .id 2>>"$LOG_FILE") || {
        log "PR $n: failed to look up node id while demoting racing PR"
        return 1
    }
    # shellcheck disable=SC2016 # single quotes intentional: GraphQL query
    gha graphql \
        -f query='mutation($id:ID!){disablePullRequestAutoMerge(input:{pullRequestId:$id}){pullRequest{number}}}' \
        -F id="$id" >/dev/null 2>>"$LOG_FILE" || {
        log "PR $n: failed to disable auto-merge while demoting racing PR"
        return 1
    }
    body=$(mktemp)
    cat >"$body" <<EOF
**merge-bot:** PR #$keeper is also up-to-date with CI running and has a longer expected CI. To avoid a rebase race, auto-merge has been disabled on this PR and the \`$QUEUE_LABEL\` label has been added so it stays in the merge queue and will be handled next.
EOF
    cmd_comment "$n" "$body" || log "PR $n: failed to post racing-demotion comment"
    rm -f "$body"
    log "PR $n: demoted racing PR (keeping #$keeper): disabled auto-merge, added '$QUEUE_LABEL', commented"
}

dedup_midwait_racers() { # $1=active_pr — demote any other auto-merge PRs that started racing while waiting on $1
    local active_pr=$1 inflight rpr
    inflight=$(scan_json "$JQ_INFLIGHT" 2>>"$LOG_FILE") || return 0
    while IFS= read -r rpr; do
        [ -n "$rpr" ] || continue
        [ "$rpr" = "$active_pr" ] && continue
        demote_racing_pr "$rpr" "$active_pr" || log "PR $rpr: failed to demote mid-wait racing PR (keeping #$active_pr)"
    done < <(jq -r '.[] | (.number | tostring)' <<<"$inflight")
}

# ---------------------------------------------------------------------------
# fixer sub-agents (conflicts / CI) and skip protocol
# ---------------------------------------------------------------------------

make_prompt() { # $1=template file name (references/*.md) $2=pr $3=info json; echoes prompt path
    local template=$1 n=$2 info=$3
    local tmpl bundled_refs
    bundled_refs="${MERGE_BOT_SOURCE_REPO:-$SCRIPT_DIR/..}/.vibe/skills/merge-bot/references"
    if [ -n "$REFERENCES_DIR" ] && [ -f "$REFERENCES_DIR/$template" ]; then
        tmpl="$REFERENCES_DIR/$template" # repo-specific override (MERGE_BOT_REFERENCES_DIR)
    else
        tmpl="$bundled_refs/$template"
    fi
    local out="$STATE_DIR/prompts/${template%.md}-pr-$n.md"
    local work branch base conflicted failed verdict url
    work=$(jq -r '.worktree // ""' <<<"$info")
    branch=$(jq -r '.branch // ""' <<<"$info")
    base=$(jq -r '.base // "main"' <<<"$info")
    conflicted=$(jq -r '.conflicted // [] | join("\n")' <<<"$info")
    failed=$(jq -r '.failed_checks_md // ""' <<<"$info")
    verdict=$(jq -r '.verdict_file // ""' <<<"$info")
    url="https://github.com/$REPO/pull/$n"
    mkdir -p "$STATE_DIR/prompts"
    if [ -f "$tmpl" ]; then
        # shellcheck disable=SC2016 # single quotes intentional: perl program
        env MB_PR="$n" MB_PR_URL="$url" MB_REPO="$REPO" MB_BRANCH="$branch" \
            MB_BASE="$base" MB_WORKTREE="$work" MB_VERDICT="$verdict" \
            MB_CONFLICTED="$conflicted" MB_FAILED="$failed" \
            perl -pe 's/__PR_URL__/$ENV{MB_PR_URL}/g; s/__PR__/$ENV{MB_PR}/g;
                      s/__REPO__/$ENV{MB_REPO}/g; s/__BRANCH__/$ENV{MB_BRANCH}/g;
                      s/__BASE__/$ENV{MB_BASE}/g; s/__WORKTREE__/$ENV{MB_WORKTREE}/g;
                      s/__VERDICT_FILE__/$ENV{MB_VERDICT}/g;
                      s/__CONFLICTED_FILES__/$ENV{MB_CONFLICTED}/g;
                      s/__FAILED_CHECKS__/$ENV{MB_FAILED}/g;' "$tmpl" >"$out"
    else
        cat >"$out" <<EOF
You are fixing PR #$n ($url) in the worktree $work (repo $REPO, branch
$branch, base $base). Read
.vibe/skills/merge-bot/references/$template in the repo and follow it.
Conflicted files:
$conflicted
Failed checks:
$failed
Write the verdict file $verdict whose first line is exactly "OK" or
"NONTRIVIAL: <reason>". Never push.
EOF
    fi
    echo "$out"
}

FIXER_OUTCOME=""
FIXER_REASON=""
FIXER_FIX_PR=""
FIXER_SCOPE="*"

fixer_reason_indicates_broken_main() { # $1=reason — rc 0 iff a NONTRIVIAL reason explicitly diagnoses pre-existing broken main unrelated to the PR
    local lc
    lc=$(printf '%s' "$1" | tr '[:upper:]' '[:lower:]')
    # Must explicitly declare BOTH: (1) unrelated to the PR, AND (2) pre-existing breakage/regression on main/$BASE_BRANCH.
    local re_unrel='unrelated to (pr|this pr)|not caused by (pr|this pr)|not introduced by (pr|this pr)|out of scope for (pr|this pr)'
    local base_lc
    base_lc=$(printf '%s' "${BASE_BRANCH:-main}" | tr '[:upper:]' '[:lower:]')
    local re_main="(pre-existing|preexisting|regression|broken|fails|failing)[^.]{0,80}(on|from|in) (origin/)?${base_lc}|(from|introduced by) (origin/)?${base_lc} commit|requires fixing ${base_lc}|fixing ${base_lc}'s"
    [[ "$lc" =~ $re_unrel ]] && [[ "$lc" =~ $re_main ]]
}

parse_fixer_verdict() { # $1=verdict_file [$2=fallback_reason]; sets FIXER_OUTCOME (ok|retried|retry|main-broken|nontrivial), FIXER_REASON, FIXER_FIX_PR, FIXER_SCOPE
    local vfile=$1 fallback=${2:-"no verdict"} line=""
    FIXER_OUTCOME="nontrivial"
    FIXER_REASON=$fallback
    FIXER_FIX_PR=""
    FIXER_SCOPE="*"
    if [ -f "$vfile" ]; then
        line=$(head -n 1 "$vfile" 2>/dev/null | tr -d '\r' || true)
    fi
    case "$line" in
        OK | OK[[:space:]:-]*)
            FIXER_OUTCOME="ok"
            FIXER_REASON=""
            return 0
            ;;
        RETRIED | RETRIED[[:space:]:-]*)
            FIXER_OUTCOME="retried"
            FIXER_REASON=${line#RETRIED}
            FIXER_REASON=${FIXER_REASON#*:}
            FIXER_REASON=${FIXER_REASON#"${FIXER_REASON%%[![:space:]]*}"}
            return 0
            ;;
        RETRY | RETRY[[:space:]:-]*)
            FIXER_OUTCOME="retry"
            FIXER_REASON=${line#RETRY}
            FIXER_REASON=${FIXER_REASON#*:}
            FIXER_REASON=${FIXER_REASON#"${FIXER_REASON%%[![:space:]]*}"}
            return 0
            ;;
        MAIN_BROKEN | MAIN_BROKEN[[:space:]:-]*)
            FIXER_OUTCOME="main-broken"
            FIXER_REASON=${line#MAIN_BROKEN}
            FIXER_REASON=${FIXER_REASON#*:}
            FIXER_REASON=${FIXER_REASON#"${FIXER_REASON%%[![:space:]]*}"}
            local re_pr='(^|[[:space:](])pr=#?([0-9]+)'
            local re_url='/pull/([0-9]+)'
            local re_scope='(^|[[:space:](])scope=([^[:space:])]+)'
            if [[ "$FIXER_REASON" =~ $re_pr ]]; then
                FIXER_FIX_PR="${BASH_REMATCH[2]}"
            elif [[ "$FIXER_REASON" =~ $re_url ]]; then
                FIXER_FIX_PR="${BASH_REMATCH[1]}"
            fi
            if [[ "$FIXER_REASON" =~ $re_scope ]]; then
                FIXER_SCOPE="${BASH_REMATCH[2]}"
            fi
            return 0
            ;;
        *)
            if [ -n "$line" ] && fixer_reason_indicates_broken_main "$line"; then
                FIXER_OUTCOME="main-broken"
                FIXER_REASON=${line#NONTRIVIAL}
                FIXER_REASON=${FIXER_REASON#*:}
                FIXER_REASON=${FIXER_REASON#"${FIXER_REASON%%[![:space:]]*}"}
                local re_pr='(^|[[:space:](])pr=#?([0-9]+)'
                local re_url='/pull/([0-9]+)'
                local re_scope='(^|[[:space:](])scope=([^[:space:])]+)'
                if [[ "$FIXER_REASON" =~ $re_pr ]]; then
                    FIXER_FIX_PR="${BASH_REMATCH[2]}"
                elif [[ "$FIXER_REASON" =~ $re_url ]]; then
                    FIXER_FIX_PR="${BASH_REMATCH[1]}"
                fi
                if [[ "$FIXER_REASON" =~ $re_scope ]]; then
                    FIXER_SCOPE="${BASH_REMATCH[2]}"
                fi
                return 0
            fi
            FIXER_OUTCOME="nontrivial"
            [ -n "$line" ] && FIXER_REASON=$line
            return 1
            ;;
    esac
}

run_fixer() { # $1=template $2=pr $3=info json; returns 0 on OK/RETRIED/RETRY (sets FIXER_OUTCOME & FIXER_REASON)
    local template=$1 n=$2 info=$3
    local work verdict prompt cmd arc
    work=$(jq -r .worktree <<<"$info")
    verdict=$(jq -r .verdict_file <<<"$info")
    prompt=$(make_prompt "$template" "$n" "$info")
    cmd="$AGENT_CMD"
    if [ -z "$cmd" ]; then
        command -v vibe >/dev/null 2>&1 || {
            FIXER_OUTCOME="nontrivial"
            FIXER_REASON="no fixer agent available (vibe not on PATH; set MERGE_BOT_AGENT_CMD)"
            return 1
        }
        cmd="$DEFAULT_AGENT_CMD"
    fi
    cmd=${cmd//__WORKTREE__/$work}
    cmd=${cmd//__PROMPT__/$prompt}
    cmd=${cmd//__PR__/$n}
    cmd=${cmd//__VERDICT__/$verdict}
    cmd=${cmd//__STATE_DIR__/$STATE_DIR}
    # Scratch cwd for the fixer session (see DEFAULT_AGENT_CMD): keeps fixer
    # sessions out of the repo's project group in the Vibe sessions list.
    mkdir -p "$STATE_DIR/fixer-home"
    cmd=${cmd//__FIXER_HOME__/$STATE_DIR/fixer-home}
    log "PR $n: spawning fixer ($template): $cmd"
    arc=0
    bash -c "$cmd" >>"$LOG_FILE" 2>&1 || arc=$?
    if parse_fixer_verdict "$verdict" "agent exit=$arc"; then
        if [ "$FIXER_OUTCOME" = "ok" ]; then
            log "PR $n: fixer verdict OK"
        else
            log "PR $n: fixer verdict ${FIXER_OUTCOME} (${FIXER_REASON:-transient CI failure})"
        fi
        return 0
    fi
    log "PR $n: fixer verdict NONTRIVIAL: $FIXER_REASON"
    return 1
}

md_blockquote() { # $1=text -> Markdown blockquote (each line prefixed with "> ")
    printf '%s\n' "$1" | sed 's/^/> /'
}

comment_nontrivial() { # $1=pr $2=files $3=reason  (markdown on stdout)
    local quoted_reason
    quoted_reason=$(md_blockquote "$3")
    cat <<EOF
🤖 **merge-bot**: I tried to rebase this PR onto \`$BASE_BRANCH\` to unblock
auto-merge, but the rebase conflicts in:

\`\`\`
$2
\`\`\`

The automated conflict resolution judged this **non-trivial** (needs a human
decision):

$quoted_reason

I've **disabled auto-merge** for now. Please rebase onto \`$BASE_BRANCH\`
locally, resolve the conflicts, push, and re-enable auto-merge — the bot will
pick it up again once its CI is green.
EOF
}

comment_ci_failed() { # $1=pr $2=head-sha $3=failed-contexts [$4=fixer-outcome]
    local fixer_outcome=${4:-}
    cat <<EOF
🤖 **merge-bot**: I rebased this PR onto \`$BASE_BRANCH\` (\`$2\`) and pushed
to unblock auto-merge, but the required CI failed on the new head:

\`\`\`
$3
\`\`\`
EOF
    if [ -n "$fixer_outcome" ]; then
        printf '\nFixer outcome:\n\n%s\n' "$(md_blockquote "$fixer_outcome")"
    fi
    cat <<EOF

The automated fix attempts did not resolve it. I've **disabled auto-merge**.
Please fix the failures, push, and re-enable auto-merge — the bot will pick it
up again once its CI is green.
EOF
}

comment_main_broken() { # $1=pr $2=head-sha $3=failed-contexts $4=reason [$5=fix-pr] [$6=scope]
    local n=$1 head=$2 failed=$3 reason=$4 fix_pr=${5:-} scope=${6:-*}
    cat <<EOF
🤖 **merge-bot**: CI failed on \`$head\`:

\`\`\`
$failed
\`\`\`

The CI fixer determined this failure is **pre-existing on \`$BASE_BRANCH\`** (unrelated to PR #$n):

$(md_blockquote "$reason")
EOF
    if [ -n "$fix_pr" ]; then
        # shellcheck disable=SC2016 # literal Markdown backticks
        printf '\nA fix PR for `%s` has been opened: **#%s**.\n' "$BASE_BRANCH" "$fix_pr"
    fi
    cat <<EOF

Auto-merge / queue state on this PR has **not** been disabled. Affected PRs (scope: \`$scope\`) are paused in the merge queue until the fix lands on \`$BASE_BRANCH\`, after which merge-bot will automatically re-rebase and retry this PR.
EOF
}

comment_push_failed() { # $1=pr $2=rc  (markdown on stdout)
    cat <<EOF
🤖 **merge-bot**: I rebased this PR onto \`$BASE_BRANCH\` but pushing to the
head branch failed (exit $2 — e.g. the fork does not allow maintainer edits or
blocks force-pushes). I've **disabled auto-merge**; please rebase locally,
push, and re-enable auto-merge — the bot will pick it up again once its CI is
green.
EOF
}

comment_timeout() { # $1=pr $2=head-sha
    cat <<EOF
🤖 **merge-bot**: this PR had auto-merge enabled and green CI, but it did not
merge within the bot's wait budget (last pushed head: \`$2\`). I've
**disabled auto-merge**; re-enable it once things look unblocked — the bot
will pick it up again.
EOF
}

notify_human() { # $1=title $2=message — best-effort opt-in alert (MERGE_BOT_NOTIFY=1|bell)
    local title=$1 msg=$2
    case "${NOTIFY:-0}" in
        0 | "" | false | off) return 0 ;;
        bell)
            printf '\a' >/dev/tty 2>/dev/null || true
            return 0
            ;;
    esac
    if [ -n "${MERGE_BOT_NOTIFY_CMD:-}" ]; then
        "$MERGE_BOT_NOTIFY_CMD" "$title" "$msg" >/dev/null 2>&1 || true
    elif command -v osascript >/dev/null 2>&1; then
        osascript -e 'on run argv' -e 'display notification (item 2 of argv) with title (item 1 of argv)' -e 'end run' "$title" "$msg" >/dev/null 2>&1 || true
    elif command -v notify-send >/dev/null 2>&1; then
        notify-send "$title" "$msg" >/dev/null 2>&1 || true
    else
        printf '\a' >/dev/tty 2>/dev/null || true
    fi
}

skip_nontrivial() { # $1=pr $2=prepare-info-json
    local n=$1 info=$2
    local body files
    files=$(jq -r '.conflicted | join("\n")' <<<"$info")
    body=$(mktemp)
    comment_nontrivial "$n" "$files" "${FIXER_REASON:-automated conflict resolution failed}" >"$body"
    cmd_abort "$n" >/dev/null 2>&1 || true
    cmd_comment "$n" "$body"
    cmd_unauto "$n"
    rm -f "$body"
    notify_human "merge-bot ($REPO)" "PR #$n needs manual conflict resolution (auto-merge disabled)"
    log "PR $n: skipped (non-trivial conflicts), auto-merge disabled"
}

ci_fixer_info() { # $1=pr ; echoes info json for the fix-ci fixer
    local n=$1 j work verdict failed_md
    j=$(ghw pr view "$n" --json headRefName,baseRefName,statusCheckRollup)
    work="$STATE_DIR/work/pr-$n"
    verdict="$STATE_DIR/verdicts/ci-pr-$n"
    mkdir -p "$STATE_DIR/verdicts"
    rm -f "$verdict"
    failed_md=$(jq -r '[.statusCheckRollup[]?
        | select((.__typename == "StatusContext" and (.state | IN("FAILURE", "ERROR")))
                 or (.__typename == "CheckRun" and ((.conclusion // "") | IN("FAILURE", "ERROR", "TIMED_OUT", "ACTION_REQUIRED", "CANCELLED", "STALE"))))
        | "- \(if .__typename == "StatusContext" then .context else .name end): \(if .__typename == "StatusContext" then (.targetUrl // "") else (.detailsUrl // "") end)"]
        | join("\n")' <<<"$j")
    jq -n --argjson pr "$n" --arg work "$work" \
        --arg branch "$(jq -r .headRefName <<<"$j")" \
        --arg base "$(jq -r .baseRefName <<<"$j")" \
        --arg verdict "$verdict" --arg failed "$failed_md" \
        '{pr: $pr, worktree: $work, branch: $branch, base: $base, verdict_file: $verdict, failed_checks_md: $failed}'
}

# ---------------------------------------------------------------------------
# process / run
# ---------------------------------------------------------------------------

PUSH_OUT=""
do_push() { # $1=pr [$2=comment_on_fail (default 1)]; on success sets PUSH_OUT to cmd_push's JSON
    local n=$1 comment_on_fail=${2:-1} prc body
    prc=0
    PUSH_OUT=$(cmd_push "$n") || prc=$?
    if [ "$prc" = "$EXIT_LEASE_LOST" ]; then
        cmd_abort "$n" >/dev/null 2>&1 || true
        return "$EXIT_LEASE_LOST"
    fi
    if [ "$prc" = "$EXIT_STALE" ]; then
        log "PR $n: remote branch moved before push (stale lease); keeping auto-merge intact"
        return "$EXIT_STALE"
    fi
    if [ "$prc" -ne 0 ]; then
        if [ "$comment_on_fail" = "1" ]; then
            log "PR $n: push failed rc=$prc; commenting + disabling auto-merge"
            body=$(mktemp)
            comment_push_failed "$n" "$prc" >"$body"
            cmd_abort "$n" >/dev/null 2>&1 || true
            cmd_comment "$n" "$body" || true
            cmd_unauto "$n" || true
            rm -f "$body"
            notify_human "merge-bot ($REPO)" "PR #$n push failed (auto-merge disabled)"
        else
            log "PR $n: push failed rc=$prc (will retry)"
        fi
        return 1
    fi
    return 0
}

wait_phase() { # $1=pr $2=pushed-info-json; rc: 0 merged, STALE, CI_FAILED, TIMEOUT, AUTO_OFF, NOT_READY
    local n=$1 out=$2
    local attempts=0 wout wrc body cinfo settle_override=""
    if [ "$(jq -r 'if .pushed == false then "false" else "true" end' <<<"$out")" = "false" ]; then
        settle_override=0
    fi
    while :; do
        wrc=0
        local head
        head=$(jq -r '.head // .new_head // ""' <<<"$out")
        set_bot_action "waiting for CI on PR #$n"
        wout=$(cmd_wait "$n" "" "$head" "$settle_override") || wrc=$?
        settle_override=""
        case $wrc in
            0)
                log "PR $n: merged"
                cmd_abort "$n" >/dev/null 2>&1 || true
                return 0
                ;;
            "$EXIT_STALE")
                return "$EXIT_STALE"
                ;;
            "$EXIT_CI_FAILED")
                attempts=$((attempts + 1))
                if [ "$attempts" -gt "$CI_FIX_ATTEMPTS" ]; then
                    body=$(mktemp)
                    comment_ci_failed "$n" "$(jq -r '.head // .new_head // "?"' <<<"$out")" \
                        "$(jq -r .failed <<<"$wout")" >"$body"
                    cmd_comment "$n" "$body"
                    cmd_unauto "$n"
                    rm -f "$body"
                    cmd_abort "$n" >/dev/null 2>&1 || true
                    notify_human "merge-bot ($REPO)" "PR #$n CI still red after $CI_FIX_ATTEMPTS fix attempt(s) (auto-merge disabled)"
                    log "PR $n: CI still red after $CI_FIX_ATTEMPTS fix attempt(s); commented + auto-merge disabled"
                    return "$EXIT_CI_FAILED"
                fi
                log "PR $n: CI red after our push (attempt $attempts/$CI_FIX_ATTEMPTS); spawning CI fixer"
                if ! remote_lease_guard "spawn CI fixer on PR #$n"; then
                    cmd_abort "$n" >/dev/null 2>&1 || true
                    return "$EXIT_LEASE_LOST"
                fi
                set_bot_action "fixing CI on PR #$n (fixer agent, attempt $attempts/$CI_FIX_ATTEMPTS)"
                cinfo=$(ci_fixer_info "$n")
                if run_fixer fix-ci.md "$n" "$cinfo"; then
                    if [ "$FIXER_OUTCOME" = "main-broken" ]; then
                        local mb_sha mb_body
                        mb_sha=$(git -C "$CLONE" rev-parse "origin/$BASE_BRANCH" 2>/dev/null || gha "repos/$REPO/git/ref/heads/$BASE_BRANCH" --jq .object.sha 2>>"$LOG_FILE" || true)
                        set_main_broken "$FIXER_FIX_PR" "$FIXER_SCOPE" "${FIXER_REASON:-main CI broken}" "$n" "$mb_sha" "pr-fixer"
                        # If the PR fixer diagnosed broken main without opening a fix PR,
                        # escalate once per main_sha to the dedicated main-CI fixer so a
                        # reviewable fix PR is opened automatically.
                        if [ -z "$FIXER_FIX_PR" ] && [ "${MAIN_CI_AUTO_FIX:-1}" = "1" ] && [ -n "$mb_sha" ] && ! main_fix_already_attempted "$mb_sha"; then
                            log "PR $n: main CI broken without fix PR; invoking main-CI fixer for $BASE_BRANCH@${mb_sha:0:9}"
                            if run_main_ci_fixer "$mb_sha" "Triggered via PR #$n ($(jq -r .failed <<<"$wout")): ${FIXER_REASON:-main CI broken}"; then
                                if [ -n "$MAIN_FIXER_PR" ]; then
                                    FIXER_FIX_PR=$MAIN_FIXER_PR
                                    FIXER_SCOPE=${MAIN_FIXER_SCOPE:-$FIXER_SCOPE}
                                fi
                            fi
                        fi
                        log "PR $n: CI failure is pre-existing on $BASE_BRANCH (fix_pr=${FIXER_FIX_PR:-none}, scope=$FIXER_SCOPE); holding affected PRs and keeping PR #$n queued"
                        mb_body=$(mktemp)
                        comment_main_broken "$n" "$(jq -r '.head // .new_head // "?"' <<<"$out")" \
                            "$(jq -r .failed <<<"$wout")" "${FIXER_REASON:-main CI broken}" "$FIXER_FIX_PR" "$FIXER_SCOPE" >"$mb_body"
                        cmd_comment "$n" "$mb_body" || log "PR $n: failed to post main-broken comment"
                        rm -f "$mb_body"
                        cmd_abort "$n" >/dev/null 2>&1 || true
                        notify_human "merge-bot ($REPO)" "main CI broken (${FIXER_FIX_PR:+fix PR #$FIXER_FIX_PR, }scope=$FIXER_SCOPE) — affected PRs held"
                        return "$EXIT_MAIN_BROKEN"
                    fi
                    if [ "$FIXER_OUTCOME" = "retried" ]; then
                        log "PR $n: transient failure retried by fixer (${FIXER_REASON:-no detail}); waiting for retried CI"
                        settle_override=$RETRY_SETTLE_SECONDS
                        continue
                    fi
                    if [ "$FIXER_OUTCOME" = "retry" ]; then
                        log "PR $n: fixer requested Buildkite job retry (${FIXER_REASON:-transient failure})"
                        if retry_buildkite_failed_jobs "$n"; then
                            settle_override=$RETRY_SETTLE_SECONDS
                            continue
                        fi
                        FIXER_REASON="transient failure (${FIXER_REASON:-retry requested}), but automatic Buildkite job retry failed (configure BUILDKITE_API_TOKEN with write_builds scope or Buildkite MCP)"
                    else
                        local drc=0
                        do_push "$n" 1 || drc=$?
                        if [ "$drc" = "$EXIT_LEASE_LOST" ]; then return "$EXIT_LEASE_LOST"; fi
                        if [ "$drc" = "$EXIT_STALE" ]; then
                            cmd_abort "$n" >/dev/null 2>&1 || true
                            return "$EXIT_STALE"
                        fi
                        if [ "$drc" -ne 0 ]; then return 1; fi
                        out=$PUSH_OUT
                        # If the fixer made no new commit (e.g. PR already merged or
                        # already green on the same head, or nothing left to fix),
                        # check if it merged/closed, otherwise re-evaluate wait.
                        if [ "$(jq -r '.state // ""' <<<"$out")" = "MERGED" ]; then
                            log "PR $n: merged while fixer ran"
                            cmd_abort "$n" >/dev/null 2>&1 || true
                            return 0
                        fi
                        if [ "$(jq -r '.state // ""' <<<"$out")" = "CLOSED" ]; then
                            log "PR $n: closed while fixer ran"
                            cmd_abort "$n" >/dev/null 2>&1 || true
                            return "$EXIT_NOT_READY"
                        fi
                        continue
                    fi
                fi
                body=$(mktemp)
                comment_ci_failed "$n" "$(jq -r '.head // .new_head // "?"' <<<"$out")" \
                    "$(jq -r .failed <<<"$wout")" "${FIXER_REASON:-non-trivial}" >"$body"
                cmd_comment "$n" "$body"
                cmd_unauto "$n"
                rm -f "$body"
                cmd_abort "$n" >/dev/null 2>&1 || true
                notify_human "merge-bot ($REPO)" "PR #$n CI failure needs manual fix (auto-merge disabled)"
                return "$EXIT_CI_FAILED"
                ;;
            "$EXIT_TIMEOUT")
                body=$(mktemp)
                comment_timeout "$n" "$(jq -r '.head // .new_head // "?"' <<<"$out")" >"$body"
                cmd_comment "$n" "$body"
                cmd_unauto "$n"
                rm -f "$body"
                cmd_abort "$n" >/dev/null 2>&1 || true
                notify_human "merge-bot ($REPO)" "PR #$n timed out waiting for CI/merge (auto-merge disabled)"
                return "$EXIT_TIMEOUT"
                ;;
            *)
                log "PR $n: wait ended rc=$wrc ($wout)"
                cmd_abort "$n" >/dev/null 2>&1 || true
                return "$wrc"
                ;;
        esac
    done
}

cmd_process() {
    local n=$1
    resolve_repo
    local rattempts=0 out rc wrc body
    while :; do
        rattempts=$((rattempts + 1))
        maybe_self_update # re-exec if a newer bot version was pushed meanwhile
        set_bot_action "rebasing PR #$n (attempt $rattempts/$REBASE_ATTEMPTS)"
        rc=0
        out=$(cmd_prepare "$n") || rc=$?
        case $rc in
            "$EXIT_NOT_READY")
                log "PR $n: not processable, skipping"
                cmd_abort "$n" >/dev/null 2>&1 || true
                return "$EXIT_NOT_READY"
                ;;
            "$EXIT_CONFLICT")
                if ! remote_lease_guard "spawn conflict fixer on PR #$n"; then
                    cmd_abort "$n" >/dev/null 2>&1 || true
                    return "$EXIT_LEASE_LOST"
                fi
                set_bot_action "resolving conflicts on PR #$n (fixer agent)"
                if run_fixer fix-conflicts.md "$n" "$out"; then
                    :
                else
                    if ! remote_lease_guard "skip non-trivial PR #$n"; then
                        cmd_abort "$n" >/dev/null 2>&1 || true
                        return "$EXIT_LEASE_LOST"
                    fi
                    skip_nontrivial "$n" "$out"
                    return "$EXIT_CONFLICT"
                fi
                ;;
            0) : ;;
            *)
                log "PR $n: prepare failed rc=$rc"
                cmd_abort "$n" >/dev/null 2>&1 || true
                return "$rc"
                ;;
        esac
        # Only comment + unauto on the final push attempt; earlier failures
        # (e.g. lease rejected because PR head moved) retry via re-prepare.
        local comment_on_fail=0 drc=0
        [ "$rattempts" -ge "$REBASE_ATTEMPTS" ] && comment_on_fail=1
        set_bot_action "pushing PR #$n"
        do_push "$n" "$comment_on_fail" || drc=$?
        if [ "$drc" = "$EXIT_LEASE_LOST" ]; then
            return "$EXIT_LEASE_LOST"
        fi
        if [ "$drc" = "$EXIT_STALE" ]; then
            if [ "$rattempts" -ge "$REBASE_ATTEMPTS" ]; then
                log "PR $n: remote branch kept moving before push; leaving queue state intact"
                cmd_abort "$n" >/dev/null 2>&1 || true
                return "$EXIT_STALE"
            fi
            log "PR $n: remote branch moved before push; re-preparing (attempt $rattempts/$REBASE_ATTEMPTS)"
            continue
        fi
        if [ "$drc" -ne 0 ]; then
            if [ "$rattempts" -ge "$REBASE_ATTEMPTS" ]; then
                log "PR $n: push kept failing after $rattempts attempt(s)"
                return 1
            fi
            log "PR $n: push failed; re-preparing (attempt $rattempts/$REBASE_ATTEMPTS)"
            continue
        fi
        out=$PUSH_OUT
        if [ "$(jq -r '.state // ""' <<<"$out")" = "MERGED" ]; then
            log "PR $n: merged before push"
            cmd_abort "$n" >/dev/null 2>&1 || true
            return 0
        fi
        if [ "$(jq -r '.state // ""' <<<"$out")" = "CLOSED" ]; then
            log "PR $n: closed before push"
            cmd_abort "$n" >/dev/null 2>&1 || true
            return "$EXIT_NOT_READY"
        fi
        wrc=0
        wait_phase "$n" "$out" || wrc=$?
        if [ "$wrc" = "$EXIT_STALE" ]; then
            # main moved while we waited and CI on our head is green: with
            # strict required checks GitHub won't merge a BEHIND PR, so
            # re-rebase onto the new main
            if [ "$rattempts" -ge "$REBASE_ATTEMPTS" ]; then
                log "PR $n: kept getting staled; giving up"
                body=$(mktemp)
                comment_timeout "$n" "$(jq -r '.head // "?"' <<<"$out")" >"$body"
                cmd_comment "$n" "$body" || log "PR $n: failed to post stale-timeout comment"
                cmd_unauto "$n" || log "PR $n: failed to disable auto-merge after stale timeout"
                rm -f "$body"
                cmd_abort "$n" >/dev/null 2>&1 || true
                notify_human "merge-bot ($REPO)" "PR #$n kept getting staled after $rattempts attempts (auto-merge disabled)"
                return "$EXIT_TIMEOUT"
            fi
            log "PR $n: staled while waiting (main moved); re-rebasing (attempt $rattempts/$REBASE_ATTEMPTS)"
            continue
        fi
        return "$wrc"
    done
}

cmd_run() {
    while [ $# -gt 0 ]; do
        case "$1" in
            --headless) shift ;;
            *) die "run: unknown argument: $1" ;;
        esac
    done
    IN_HEADLESS_RUN=1
    resolve_repo
    acquire_lock
    ensure_clone
    log "merge-bot run: repo=$REPO poll=${POLL_SECONDS}s ci-timeout=${CI_TIMEOUT}s ci-fix-attempts=$CI_FIX_ATTEMPTS dry-run=$DRY_RUN remote-lock=$REMOTE_LOCK agent=${AGENT_CMD:-<default vibe>}"
    local inflight_timed_out=""
    while :; do
        local dec action pr via_label rc inflight ipr ihead cand_pr cand_head irc
        rotate_log_if_large
        maybe_self_update # re-exec if a newer bot version was pushed to origin/$BASE_BRANCH
        # shellcheck disable=SC2119
        prune_orphaned_worktrees || true
        if is_paused; then
            # Release remote lease immediately while paused so another user's
            # standby instance can take over instead of stalling the queue.
            remote_lease_heartbeat_stop
            remote_lease_release
            set_bot_action "paused (press p to resume)"
            while is_paused; do
                sleep 5
                maybe_self_update
            done
            log "merge-bot resuming after pause"
        fi
        if ! remote_lease_ensure_leader; then
            local standby_s=$POLL_SECONDS
            [ "$standby_s" -gt 30 ] && standby_s=30
            sleep "$standby_s"
            continue
        fi
        maybe_clear_main_broken || true
        maybe_check_main_ci || true
        maybe_run_dependabot_watch || true
        set_bot_action "checking queue"
        # Before picking another PR, wait if any up-to-date auto-merge PR
        # already has non-red CI running (e.g. someone else merging something).
        if inflight=$(scan_json "$JQ_INFLIGHT"); then
            ipr=""
            ihead=""
            local -a racing_others=()
            while IFS=$'\t' read -r cand_pr cand_head; do
                [ -n "$cand_pr" ] || continue
                if [[ "$inflight_timed_out" != *" ${cand_pr}:${cand_head} "* ]]; then
                    if [ -z "$ipr" ]; then
                        ipr=$cand_pr
                        ihead=$cand_head
                    else
                        racing_others+=("$cand_pr")
                    fi
                fi
            done < <(jq -r '.[] | [(.number | tostring), (.headRefOid // "")] | @tsv' <<<"$inflight")
            if [ -n "$ipr" ]; then
                if [ "${#racing_others[@]}" -gt 0 ]; then
                    local rpr
                    for rpr in "${racing_others[@]}"; do
                        demote_racing_pr "$rpr" "$ipr" || log "PR $rpr: failed to demote racing PR (keeping #$ipr)"
                    done
                fi
                log "PR $ipr is auto-merge + up-to-date with non-red CI running; waiting up to ${CI_TIMEOUT}s before picking another PR"
                set_bot_action "waiting for CI on PR #$ipr"
                local istart=$SECONDS
                irc=0
                cmd_wait "$ipr" "$CI_TIMEOUT" || irc=$?
                log "finished waiting on in-flight PR $ipr (rc=$irc)"
                if [ "$irc" = "0" ]; then
                    remove_queue_label "$ipr"
                    record_history "$ipr" "merged" "in-flight" $((SECONDS - istart))
                elif [ "$irc" = "$EXIT_TIMEOUT" ]; then
                    inflight_timed_out="${inflight_timed_out} ${ipr}:${ihead} "
                fi
                continue
            fi
        fi
        dec=$(cmd_pick) || {
            log "pick failed (transient gh/network error?); sleeping ${POLL_SECONDS}s"
            set_bot_action "pick failed; sleeping ${POLL_SECONDS}s"
            sleep "$POLL_SECONDS"
            continue
        }
        action=$(jq -r .action <<<"$dec")
        via_label=$(jq -r '.viaLabel // false' <<<"$dec")
        local has_qlabel
        has_qlabel=$(jq -r '(.hasQueueLabel // .viaLabel // false)' <<<"$dec")
        case "$action" in
            idle)
                local mb_now mb_fpr
                mb_now=$(main_broken_json)
                if [ "$mb_now" != "null" ]; then
                    mb_fpr=$(jq -r '.fix_pr // ""' <<<"$mb_now" 2>/dev/null || true)
                    if [ -n "$mb_fpr" ]; then
                        log "main CI broken (waiting for fix PR #$mb_fpr to merge); sleeping ${POLL_SECONDS}s"
                        set_bot_action "holding queue: main CI broken (waiting for fix PR #$mb_fpr)"
                    else
                        log "main CI broken (waiting for $BASE_BRANCH to advance); sleeping ${POLL_SECONDS}s"
                        set_bot_action "holding queue: main CI broken (waiting for $BASE_BRANCH fix)"
                    fi
                else
                    log "nothing ready (no green+queued PRs); sleeping ${POLL_SECONDS}s"
                    set_bot_action "idle (sleeping ${POLL_SECONDS}s)"
                fi
                sleep "$POLL_SECONDS"
                ;;
            wait)
                pr=$(jq -r .pr <<<"$dec")
                if [ "$has_qlabel" = "true" ]; then
                    if ! verify_queue_label_maintainer "$pr"; then
                        continue
                    fi
                    if [ "$DRY_RUN" = "1" ]; then
                        log "DRY-RUN: would merge PR $pr (green+up-to-date, queued via '$QUEUE_LABEL')"
                        sleep "$POLL_SECONDS"
                        continue
                    fi
                    log "PR $pr is green+up-to-date with '$QUEUE_LABEL': merging directly"
                    remote_lease_guard "merge PR #$pr" || continue
                    set_bot_action "merging PR #$pr (queued via '$QUEUE_LABEL')"
                    if ghw pr merge "$pr" --merge >>"$LOG_FILE" 2>&1; then
                        remove_queue_label "$pr"
                        record_history "$pr" "merged" "label" 0
                        log "PR $pr: merged (queued via '$QUEUE_LABEL')"
                    else
                        log "PR $pr: direct merge failed (may have gone BEHIND or CI changed); will re-evaluate on next pick"
                    fi
                    continue
                fi
                # green+up-to-date PRs are merged by GitHub almost immediately,
                # so only wait briefly before scheduling any rebase
                log "PR $pr is green+auto-merge+up-to-date: waiting up to ${MERGE_WAIT}s for it to merge before scheduling any rebase"
                set_bot_action "waiting for merge on PR #$pr"
                local wstart=$SECONDS
                rc=0
                cmd_wait "$pr" "$MERGE_WAIT" || rc=$?
                case $rc in
                    0)
                        log "PR $pr merged"
                        remove_queue_label "$pr"
                        record_history "$pr" "merged" "auto-merge" $((SECONDS - wstart))
                        ;;
                    "$EXIT_STALE") log "PR $pr went BEHIND while waiting; it becomes a rebase candidate" ;;
                    "$EXIT_CI_FAILED") log "PR $pr: CI went red while waiting; not considering it anymore" ;;
                    "$EXIT_TIMEOUT")
                        local body head_oid
                        body=$(mktemp)
                        head_oid=$(ghw pr view "$pr" --json headRefOid --jq .headRefOid 2>>"$LOG_FILE" || echo "?")
                        comment_timeout "$pr" "$head_oid" >"$body"
                        cmd_comment "$pr" "$body" || log "PR $pr: failed to post timeout comment"
                        cmd_unauto "$pr" || log "PR $pr: failed to disable auto-merge after timeout"
                        rm -f "$body"
                        notify_human "merge-bot ($REPO)" "PR #$pr timed out waiting to merge (auto-merge disabled)"
                        record_history "$pr" "timeout" "wait-merge" $((SECONDS - wstart))
                        ;;
                    *) log "PR $pr: wait rc=$rc" ;;
                esac
                ;;
            rebase | fix-ci)
                pr=$(jq -r .pr <<<"$dec")
                local dec_ci
                dec_ci=$(jq -r '.ciState // ""' <<<"$dec")
                if [ "$via_label" = "true" ] || { [ "$dec_ci" = "red" ] && [ "$has_qlabel" = "true" ]; }; then
                    if ! verify_queue_label_maintainer "$pr"; then
                        continue
                    fi
                fi
                if [ "$via_label" = "true" ]; then
                    log "PR $pr is queued via '$QUEUE_LABEL': enabling auto-merge (keeping label until merged)"
                    remote_lease_guard "enable auto-merge on PR #$pr" || continue
                    if ! enable_auto_merge "$pr"; then
                        if [ "$action" = "rebase" ]; then
                            log "PR $pr: failed to enable auto-merge; skipping for now"
                            continue
                        fi
                        log "PR $pr: auto-merge could not be enabled; proceeding via '$QUEUE_LABEL' label"
                    fi
                fi
                if [ "$action" = "fix-ci" ]; then
                    log "picked PR $pr (red CI + '$QUEUE_LABEL', up-to-date; invoking CI fixer)"
                elif [ "$dec_ci" = "red" ]; then
                    log "picked PR $pr (red CI + '$QUEUE_LABEL', needs rebase; fastest expected CI)"
                else
                    log "picked PR $pr (green+queued but needs rebase; fastest expected CI)"
                fi
                local pstart=$SECONDS
                rc=0
                cmd_process "$pr" || rc=$?
                log "PR $pr: process rc=$rc"
                local pdur=$((SECONDS - pstart))
                case $rc in
                    0)
                        remove_queue_label "$pr"
                        record_history "$pr" "merged" "$action" "$pdur"
                        ;;
                    "$EXIT_LEASE_LOST")
                        log "PR $pr: yielded due to lost remote lease; returning to standby"
                        ;;
                    "$EXIT_CONFLICT") record_history "$pr" "conflict-skipped" "non-trivial" "$pdur" ;;
                    "$EXIT_CI_FAILED") record_history "$pr" "ci-failed" "red-after-fix" "$pdur" ;;
                    "$EXIT_MAIN_BROKEN") record_history "$pr" "main-broken" "${FIXER_FIX_PR:+fix=#$FIXER_FIX_PR}" "$pdur" ;;
                    "$EXIT_TIMEOUT") record_history "$pr" "timeout" "rebase/ci" "$pdur" ;;
                    "$EXIT_NOT_READY" | "$EXIT_AUTO_OFF") : ;;
                    *) record_history "$pr" "failed" "rc=$rc" "$pdur" ;;
                esac
                ;;
        esac
    done
}

bot_disabled_auto_merge() { # $1=pr; rc 0 iff the bot left a "disabled auto-merge" comment
    local n=$1
    [ "$(gha "repos/$REPO/issues/$n/comments?per_page=100"         --jq '[.[] | select((.body // "") | test("merge-bot") and test("disabled auto-merge"))] | length')" -gt 0 ]
}

enable_auto_merge() { # $1=pr — re-enable auto-merge (MERGE); respects DRY_RUN
    local n=$1 id
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would re-enable auto-merge on PR $n"
        return 0
    fi
    id=$(ghw pr view "$n" --json id --jq .id)
    # shellcheck disable=SC2016 # single quotes intentional: GraphQL query
    gha graphql \
        -f query='mutation($id:ID!){enablePullRequestAutoMerge(input:{pullRequestId:$id, mergeMethod:MERGE}){pullRequest{number}}}' \
        -F id="$id" >/dev/null
    log "PR $n: auto-merge re-enabled"
}

retry_red_enqueue_for_daemon() { # $1=daemon_pid $2=prs_json — add $QUEUE_LABEL so the running daemon picks them up
    local dpid=$1 prs=$2 n has_ql added="" already=""
    [ -n "$QUEUE_LABEL" ] || die "retry-red: daemon is running (pid $dpid) and MERGE_BOT_QUEUE_LABEL is empty; stop the bot first or set MERGE_BOT_QUEUE_LABEL"
    while IFS=$'\t' read -r n has_ql; do
        [ -n "$n" ] || continue
        if [ "$has_ql" = "true" ]; then
            already="$already #$n"
            continue
        fi
        if [ "$DRY_RUN" = "1" ]; then
            log "DRY-RUN: would add '$QUEUE_LABEL' to red PR $n for running daemon (pid $dpid)"
            added="$added #$n"
            continue
        fi
        if ghw pr edit "$n" --add-label "$QUEUE_LABEL" >/dev/null 2>>"$LOG_FILE"; then
            added="$added #$n"
        else
            log "retry-red: failed to add '$QUEUE_LABEL' to PR $n"
        fi
    done < <(jq -r '.[] | [(.number | tostring), ((.hasQueueLabel // false) | tostring)] | @tsv' <<<"$prs")
    if [ -n "$added" ]; then
        log "retry-red: daemon is running (pid $dpid); queued red PR(s) via '$QUEUE_LABEL':$added"
    fi
    if [ -n "$already" ]; then
        log "retry-red: red PR(s) already carrying '$QUEUE_LABEL' (daemon pid $dpid will process):$already"
    fi
}

cmd_retry_red() { # [--include-unautod] [pr]
    resolve_repo
    local include_unautod=${MERGE_BOT_INCLUDE_UNAUTOD:-0} target_pr=""
    while [ $# -gt 0 ]; do
        case "$1" in
            --include-unautod) include_unautod=1; shift ;;
            [0-9]*)
                [ -z "$target_pr" ] || die "retry-red: unexpected extra argument: $1"
                target_pr=$1; shift ;;
            *) die "retry-red: unknown argument: $1" ;;
        esac
    done
    local dpid
    dpid=$(bot_pid)
    if [ -z "$dpid" ]; then
        acquire_lock
        ensure_clone
    fi
    local prs noauto item n rc unautod=""
    prs=$(scan_json "$JQ_SCAN_RED")
    if [ -n "$target_pr" ]; then
        prs=$(jq --argjson n "$target_pr" '[.[] | select(.number == $n)]' <<<"$prs")
    fi
    if [ "$include_unautod" = "1" ]; then
        # also PRs whose auto-merge the bot itself disabled (it comments
        # "disabled auto-merge" when it does): re-enable, then retry
        noauto=$(scan_json "$JQ_SCAN_RED_NOAUTO")
        if [ -n "$target_pr" ]; then
            noauto=$(jq --argjson n "$target_pr" '[.[] | select(.number == $n)]' <<<"$noauto")
        fi
        while IFS= read -r item; do
            [ -n "$item" ] || continue
            n=$(jq -r .number <<<"$item")
            if bot_disabled_auto_merge "$n"; then
                log "PR $n: red CI and auto-merge was disabled by the bot; including in retry"
                unautod="$unautod $n"
                prs=$(jq --argjson it "$item" '. + [$it] | sort_by(.expectedCiSeconds, .number)' <<<"$prs")
            fi
        done < <(jq -c '.[]' <<<"$noauto")
    fi
    if [ "$(jq length <<<"$prs")" = "0" ]; then
        log "retry-red: nothing to retry (no matching red-CI PRs)"
        return 0
    fi
    if [ -n "$dpid" ]; then
        retry_red_enqueue_for_daemon "$dpid" "$prs"
        return 0
    fi
    log "retry-red: retrying $(jq length <<<"$prs") red-CI PR(s): $(jq -r '[.[].number] | join(",")' <<<"$prs")"
    for n in $(jq -r '.[].number' <<<"$prs"); do
        case " $unautod " in *" $n "*) enable_auto_merge "$n" || true ;; esac
        rc=0
        cmd_process "$n" || rc=$?
        log "PR $n: retry process rc=$rc"
    done
    return 0
}

# ---------------------------------------------------------------------------
# dependabot watch (repo-agnostic: works for mistralai/skip, mistralai/skjs, ...)
# ---------------------------------------------------------------------------

dependabot_scan_json() { # echoes {new:[...], retry:[...], other:[...]} JSON for $REPO
    resolve_repo
    local raw
    raw=$(ghw pr list --state open --limit 100 \
        --json number,title,author,isDraft,headRefName,headRefOid,mergeStateStatus,autoMergeRequest,statusCheckRollup,comments) || return 1
    if [ -z "$raw" ] || ! jq -e 'type == "array"' <<<"$raw" >/dev/null 2>&1; then
        return 1
    fi
    jq -c --arg marker "$DEPENDABOT_REVIEW_MARKER" "$JQ_DEPENDABOT" <<<"$raw"
}

dependabot_alerts_json() { # [$1=open_prs_json] -> echoes {total, uncovered_count, uncovered_groups, covered, unpatchable}
    resolve_repo
    local empty='{"total":0,"uncovered_count":0,"uncovered_groups":[],"covered":[],"unpatchable":[]}'
    local alerts_raw open_prs=${1:-}
    alerts_raw=$(gha "repos/$REPO/dependabot/alerts?state=open&per_page=100" --paginate 2>/dev/null | jq -cs 'add // []' 2>/dev/null || true)
    if [ -z "$alerts_raw" ] || ! jq -e 'type == "array"' <<<"$alerts_raw" >/dev/null 2>&1; then
        printf '%s\n' "$empty"
        return 0
    fi
    if [ "$(jq 'length' <<<"$alerts_raw")" = "0" ]; then
        printf '%s\n' "$empty"
        return 0
    fi
    if [ -z "$open_prs" ]; then
        open_prs=$(ghw pr list --state open --limit 100 \
            --json number,title,body,headRefName,author,files 2>>"$LOG_FILE" \
            | jq -c '[.[]? | {
                number,
                title: (.title // ""),
                body: (.body // ""),
                headRefName: (.headRefName // ""),
                is_dep: ((.author.login // "") | IN("app/dependabot", "dependabot[bot]")),
                files: [(.files // [])[]? | .path]
            }]' 2>/dev/null || echo '[]')
    fi
    jq -c --argjson open_prs "$open_prs" "$JQ_DEPENDABOT_ALERTS" <<<"$alerts_raw" 2>/dev/null || printf '%s\n' "$empty"
}

dependabot_alerts_count_cached() { # cached open Dependabot alert count (5m TTL) for TUI badge
    local cache="$STATE_DIR/dependabot-alerts-count" now_s mtime=0 cnt=0 raw
    now_s=$(date +%s)
    if [ -f "$cache" ]; then
        mtime=$(perl -e 'my $m=(stat($ARGV[0]))[9]; print(defined($m) ? $m : 0)' "$cache" 2>/dev/null || echo 0)
        if [[ "$mtime" =~ ^[0-9]+$ ]] && [ $((now_s - mtime)) -lt 300 ]; then
            cnt=$(cat "$cache" 2>/dev/null || echo 0)
            [[ "$cnt" =~ ^[0-9]+$ ]] && { printf '%s' "$cnt"; return 0; }
        fi
    fi
    raw=$(gha "repos/$REPO/dependabot/alerts?state=open&per_page=100" --paginate 2>/dev/null | jq -cs 'add // []' 2>/dev/null || true)
    if [ -n "$raw" ] && jq -e 'type == "array"' <<<"$raw" >/dev/null 2>&1; then
        cnt=$(jq 'length' <<<"$raw" 2>/dev/null || echo 0)
    else
        cnt=0
    fi
    [[ "$cnt" =~ ^[0-9]+$ ]] || cnt=0
    mkdir -p "$STATE_DIR" 2>/dev/null || true
    printf '%s\n' "$cnt" >"$cache" 2>/dev/null || true
    printf '%s' "$cnt"
}

dependabot_post_review() { # $1=pr $2=body-file-or-dash — backtick-safe JSON comment + signature
    local n=$1 src=${2:--} body
    resolve_repo
    if [ "$src" = "-" ]; then
        body=$(cat)
    else
        [ -f "$src" ] || die "dependabot review: body file not found: $src"
        body=$(cat "$src")
    fi
    # Append the standard AI review signature if missing
    if [[ "$body" != *"$DEPENDABOT_REVIEW_SIGNATURE"* ]]; then
        body="${body}"$'\n\n'"${DEPENDABOT_REVIEW_SIGNATURE}"
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would post Dependabot review comment on PR $n ($REPO)"
        return 0
    fi
    remote_lease_guard "post Dependabot review on PR #$n" || return $?
    local url
    url=$(jq -nc --arg body "$body" '{body:$body}' \
        | gha "repos/$REPO/issues/$n/comments" --input - --jq .html_url) || return 1
    log "dependabot: posted review comment on PR $n: $url"
}

dependabot_merge_method_from_rules() { # $1=rebase_allowed(true|false) $2=branch_rules_json -> echoes --rebase|--merge|--squash
    local rebase_ok=${1:-false} rules=${2:-'[]'} allowed=""
    if [ -n "$rules" ] && jq -e 'type == "array"' <<<"$rules" >/dev/null 2>&1; then
        allowed=$(jq -r '[.[] | select(.type == "pull_request") | .parameters.allowed_merge_methods[]?] | unique | join(",")' <<<"$rules" 2>/dev/null || true)
    fi
    if [ -n "$allowed" ]; then
        if [ "$rebase_ok" = "true" ] && [[ ",$allowed," == *",rebase,"* ]]; then
            printf '%s' "--rebase"
        elif [[ ",$allowed," == *",merge,"* ]]; then
            printf '%s' "--merge"
        elif [[ ",$allowed," == *",squash,"* ]]; then
            printf '%s' "--squash"
        else
            printf '%s' "--merge"
        fi
        return 0
    fi
    if [ "$rebase_ok" = "true" ]; then
        printf '%s' "--rebase"
    else
        printf '%s' "--merge"
    fi
}

dependabot_arm_auto_merge() { # $1=pr — arm auto-merge (respecting repo & branch ruleset merge methods; fallback $QUEUE_LABEL if clean)
    local n=$1 rebase_ok rules method errfile errtxt
    resolve_repo
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would arm auto-merge on Dependabot PR $n ($REPO)"
        return 0
    fi
    remote_lease_guard "arm auto-merge on Dependabot PR #$n" || return $?
    rebase_ok=$(gh_retry repo view "$REPO" --json rebaseMergeAllowed --jq .rebaseMergeAllowed 2>>"$LOG_FILE" || echo "false")
    rules=$(gha "repos/$REPO/rules/branches/$BASE_BRANCH" 2>/dev/null || echo '[]')
    method=$(dependabot_merge_method_from_rules "$rebase_ok" "$rules")
    errfile=$(mktemp)
    if ghw pr merge "$n" --auto "$method" >"$errfile" 2>&1; then
        rm -f "$errfile"
        log "dependabot: armed auto-merge ($method) on PR $n ($REPO)"
        return 0
    fi
    errtxt=$(cat "$errfile" 2>/dev/null || true)
    # If --rebase was rejected by a ruleset/setting we couldn't read, retry --merge.
    if [ "$method" = "--rebase" ] && ! grep -qiE 'clean status' <<<"$errtxt"; then
        if ghw pr merge "$n" --auto --merge >"$errfile" 2>&1; then
            rm -f "$errfile"
            log "dependabot: armed auto-merge (--merge fallback) on PR $n ($REPO)"
            return 0
        fi
        errtxt=$(cat "$errfile" 2>/dev/null || true)
    fi
    rm -f "$errfile"
    if [ -n "$QUEUE_LABEL" ] && grep -qiE 'clean status|auto-merge is not allowed|enableAutoMerge' <<<"$errtxt"; then
        if ghw pr edit "$n" --add-label "$QUEUE_LABEL" >/dev/null 2>>"$LOG_FILE"; then
            log "dependabot: PR $n is already clean; added '$QUEUE_LABEL' label instead of --auto"
            return 0
        fi
    fi
    log "dependabot: failed to arm auto-merge ($method) on PR $n: $errtxt"
    return 1
}

dependabot_has_nudge_marker() { # $1=comments_json_array $2=head_oid -> rc 0 iff marker for head_oid exists in comments
    local comments=$1 oid=$2
    [ -n "$oid" ] && [ -n "$comments" ] || return 1
    local marker="<!-- merge-bot:dependabot-nudge:${oid} -->"
    jq -e --arg m "$marker" '[.[]? | select((.body // "") | contains($m))] | length > 0' <<<"$comments" >/dev/null 2>&1
}

dependabot_already_nudged() { # $1=pr $2=head_oid — rc 0 iff we (or any peer bot) already nudged this pr:head_oid
    local n=$1 oid=$2 f="$STATE_DIR/dependabot-nudged" comments
    [ -n "$oid" ] || return 1
    if [ -f "$f" ] && grep -Fxq "${n}:${oid}" "$f" 2>/dev/null; then
        return 0
    fi
    # Check GitHub comments too so failover / multi-user bots never double-nudge
    # the same head SHA even without sharing local $STATE_DIR.
    if [ -n "${REPO:-}" ]; then
        comments=$(gha "repos/$REPO/issues/$n/comments?per_page=100" --paginate 2>/dev/null | jq -cs 'add // []' 2>/dev/null || true)
        if dependabot_has_nudge_marker "$comments" "$oid"; then
            dependabot_mark_nudged "$n" "$oid"
            return 0
        fi
    fi
    return 1
}

dependabot_mark_nudged() { # $1=pr $2=head_oid
    local n=$1 oid=$2 f="$STATE_DIR/dependabot-nudged"
    [ -n "$oid" ] || return 0
    mkdir -p "$STATE_DIR"
    printf '%s:%s\n' "$n" "$oid" >>"$f" 2>/dev/null || true
    local nlines
    nlines=$(wc -l <"$f" 2>/dev/null | tr -d ' ' || echo 0)
    if [ "${nlines:-0}" -gt 200 ]; then
        if tail -n 100 "$f" >"$f.tmp.$$" 2>/dev/null; then
            mv -f "$f.tmp.$$" "$f" 2>/dev/null || rm -f "$f.tmp.$$"
        else
            rm -f "$f.tmp.$$"
        fi
    fi
}

dependabot_nudge() { # $1=pr [$2=head_oid] — post `@dependabot rebase` (deduped locally + remotely per head_oid)
    local n=$1 oid=${2:-} body
    resolve_repo
    if [ -n "$oid" ] && dependabot_already_nudged "$n" "$oid"; then
        log "dependabot: PR $n already nudged for head ${oid:0:8}; skipping duplicate @dependabot rebase"
        return 0
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would post '@dependabot rebase' on PR $n ($REPO)"
        return 0
    fi
    remote_lease_guard "nudge Dependabot PR #$n" || return $?
    body="@dependabot rebase"
    if [ -n "$oid" ]; then
        body="@dependabot rebase"$'\n'"<!-- merge-bot:dependabot-nudge:${oid} -->"
    fi
    jq -nc --arg body "$body" '{body:$body}' \
        | gha "repos/$REPO/issues/$n/comments" --input - >/dev/null || return 1
    [ -n "$oid" ] && dependabot_mark_nudged "$n" "$oid"
    log "dependabot: posted '@dependabot rebase' on PR $n ($REPO)"
}

dependabot_run_review() { # $1=pr — run review sub-agent, post review comment, arm auto-merge if TRIVIAL_OK
    local n=$1
    resolve_repo
    ensure_clone
    remote_lease_guard "review Dependabot PR #$n" || return $?
    mkdir -p "$STATE_DIR/prompts" "$STATE_DIR/verdicts" "$STATE_DIR/agent-runs" "$STATE_DIR/dependabot"
    local ref_file=""
    if [ -n "$REFERENCES_DIR" ] && [ -f "$REFERENCES_DIR/review-dependabot.md" ]; then
        ref_file="$REFERENCES_DIR/review-dependabot.md"
    elif [ -f "$SCRIPT_DIR/../.vibe/skills/merge-bot/references/review-dependabot.md" ]; then
        ref_file="$SCRIPT_DIR/../.vibe/skills/merge-bot/references/review-dependabot.md"
    elif [ -n "${MERGE_BOT_SOURCE_REPO:-}" ] && [ -f "$MERGE_BOT_SOURCE_REPO/.vibe/skills/merge-bot/references/review-dependabot.md" ]; then
        ref_file="$MERGE_BOT_SOURCE_REPO/.vibe/skills/merge-bot/references/review-dependabot.md"
    else
        log "dependabot: review-dependabot.md reference not found; cannot review PR $n"
        return 1
    fi
    local ts stamp triage_file comment_file verdict_file prompt_file fixer_home cmd
    ts=$(date +%s)
    stamp="pr-${n}-${ts}"
    triage_file="$STATE_DIR/dependabot/triage-${stamp}.json"
    comment_file="$STATE_DIR/dependabot/review-${stamp}.md"
    verdict_file="$STATE_DIR/verdicts/dependabot-${stamp}.txt"
    prompt_file="$STATE_DIR/prompts/dependabot-${stamp}.md"
    fixer_home="$STATE_DIR/fixer-home"
    mkdir -p "$fixer_home"
    rm -f "$comment_file" "$verdict_file"
    # Pre-collect triage data if dependabot-review's triage.py is installed; else fall back to gh pr view
    if [ -f "$HOME/.vibe/skills/dependabot-review/scripts/triage.py" ]; then
        python3 "$HOME/.vibe/skills/dependabot-review/scripts/triage.py" "$REPO" "$n" --json >"$triage_file" 2>>"$LOG_FILE" || true
    fi
    if [ ! -s "$triage_file" ]; then
        ghw pr view "$n" --json number,title,body,author,baseRefName,headRefName,headRefOid,mergeStateStatus,files,statusCheckRollup >"$triage_file" 2>>"$LOG_FILE" || echo '{}' >"$triage_file"
    fi
    python3 - "$ref_file" "$prompt_file" "$REPO" "$n" "$BASE_BRANCH" "$CLONE" "$verdict_file" "$comment_file" "$triage_file" <<'PYEOF'
import sys
src, dst, repo, pr, base, wt, vf, cf, tf = sys.argv[1:]
text = open(src).read()
for k, v in [
    ("__REPO__", repo), ("__PR__", pr), ("__BASE__", base),
    ("__WORKTREE__", wt), ("__VERDICT_FILE__", vf),
    ("__COMMENT_FILE__", cf), ("__TRIAGE_FILE__", tf),
]:
    text = text.replace(k, v)
open(dst, "w").write(text)
PYEOF
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would run Dependabot review agent for PR $n ($REPO) with prompt $prompt_file"
        return 0
    fi
    cmd=${AGENT_CMD:-$DEFAULT_AGENT_CMD}
    cmd=${cmd//__FIXER_HOME__/$fixer_home}
    cmd=${cmd//__WORKTREE__/$CLONE}
    cmd=${cmd//__PROMPT__/$prompt_file}
    cmd=${cmd//__STATE_DIR__/$STATE_DIR}
    cmd=${cmd//__PR__/dependabot-$n}
    log "dependabot: spawning review agent for PR $n ($REPO)"
    set_bot_action "reviewing Dependabot PR #$n"
    local arc=0
    bash -c "$cmd" >>"$LOG_FILE" 2>&1 || arc=$?
    if [ "$arc" -ne 0 ] || [ ! -s "$comment_file" ]; then
        log "dependabot: review agent failed or produced no comment for PR $n (rc=$arc)"
        return 1
    fi
    dependabot_post_review "$n" "$comment_file" || return 1
    local verdict=""
    if [ -f "$verdict_file" ]; then
        verdict=$(head -n 1 "$verdict_file" 2>/dev/null | tr -d '\r' || true)
    fi
    log "dependabot: PR $n verdict: ${verdict:-<none>}"
    if [ "$verdict" = "TRIVIAL_OK" ]; then
        dependabot_arm_auto_merge "$n" || true
    fi
    return 0
}

dependabot_triage() { # [--json] [pr...] — triage Dependabot PRs (default: all NEW)
    local -a prs=() flags=()
    while [ $# -gt 0 ]; do
        case "$1" in
            --json) flags+=("--json"); shift ;;
            -*) die "dependabot triage: unknown option: $1" ;;
            *) prs+=("$1"); shift ;;
        esac
    done
    resolve_repo
    if [ "${#prs[@]}" -eq 0 ]; then
        local dj n
        dj=$(dependabot_scan_json) || die "dependabot triage: failed to query $REPO"
        while IFS= read -r n; do
            [ -n "$n" ] && prs+=("$n")
        done < <(jq -r '.new[].number' <<<"$dj")
    fi
    if [ "${#prs[@]}" -eq 0 ]; then
        if [ "${#flags[@]}" -gt 0 ]; then
            printf '[]\n'
        else
            echo "dependabot triage: no NEW Dependabot PRs on $REPO"
        fi
        return 0
    fi
    local triage_py="$HOME/.vibe/skills/dependabot-review/scripts/triage.py"
    if [ -f "$triage_py" ]; then
        python3 "$triage_py" "$REPO" "${prs[@]}" ${flags[@]+"${flags[@]}"}
        return $?
    fi
    # Fallback when user-global dependabot-review triage.py is not installed.
    local out='[]' n j
    for n in "${prs[@]}"; do
        j=$(ghw pr view "$n" --json number,title,body,author,baseRefName,headRefName,headRefOid,mergeStateStatus,files,statusCheckRollup) || return 1
        out=$(jq -c --argjson j "$j" '. + [$j]' <<<"$out")
    done
    jq . <<<"$out"
}

dependabot_check_locks() { # [--fix] [--expect-name NAME] [lockfile...] — verify/fix package-lock.json hygiene
    local checker="$SCRIPT_DIR/check_lockfile.py"
    if [ ! -f "$checker" ] && [ -n "${MERGE_BOT_SOURCE_REPO:-}" ]; then
        checker="$MERGE_BOT_SOURCE_REPO/bin/check_lockfile.py"
    fi
    [ -f "$checker" ] || die "dependabot locks: check_lockfile.py not found at $checker"
    local -a flags=() locks=()
    local expect_name=""
    while [ $# -gt 0 ]; do
        case "$1" in
            --fix) flags+=("--fix"); shift ;;
            --expect-name)
                [ $# -ge 2 ] || die "dependabot locks: --expect-name requires an argument"
                expect_name=$2
                shift 2
                ;;
            -*) die "dependabot locks: unknown option: $1" ;;
            *) locks+=("$1"); shift ;;
        esac
    done
    local top="" rc=0 lock root_name
    if [ "${#locks[@]}" -eq 0 ]; then
        top=$(git rev-parse --show-toplevel 2>/dev/null) || die "dependabot locks: run inside a git checkout or pass lockfile paths"
        while IFS= read -r lock; do
            [ -n "$lock" ] && locks+=("$lock")
        done < <(git -C "$top" ls-files '*package-lock.json')
        if [ "${#locks[@]}" -eq 0 ]; then
            echo "dependabot locks: no tracked package-lock.json files found"
            return 0
        fi
        root_name=${expect_name:-${REPO#*/}}
        [ -n "$root_name" ] || root_name=$(basename "$top")
        for lock in "${locks[@]}"; do
            if [ "$lock" = "package-lock.json" ]; then
                python3 "$checker" ${flags[@]+"${flags[@]}"} --expect-name "$root_name" "$top/$lock" || rc=1
            else
                python3 "$checker" ${flags[@]+"${flags[@]}"} "$top/$lock" || rc=1
            fi
        done
        return "$rc"
    fi
    if [ -n "$expect_name" ]; then
        python3 "$checker" ${flags[@]+"${flags[@]}"} --expect-name "$expect_name" "${locks[@]}"
    else
        python3 "$checker" ${flags[@]+"${flags[@]}"} "${locks[@]}"
    fi
}

dependabot_alert_slug() { # $1=manifest_path -> deterministic git-branch-safe slug (<=48 chars)
    local path=$1 slug hash
    slug=$(printf '%s' "$path" | tr '[:upper:]' '[:lower:]' | sed -E 's/[^a-z0-9]+/-/g; s/^-+//; s/-+$//')
    [ -n "$slug" ] || slug="root"
    if [ "${#slug}" -gt 48 ]; then
        hash=$(printf '%s' "$path" | shasum -a 256 2>/dev/null | cut -c1-8 || printf '%s' "$path" | cksum | awk '{print $1}')
        slug="${slug:0:39}-${hash}"
    fi
    printf '%s' "$slug"
}

dependabot_alert_already_attempted() { # $1=group_key — rc 0 iff key was already attempted in $STATE_DIR
    local key=$1 f="$STATE_DIR/dependabot-alerts-attempted"
    [ -n "$key" ] && [ -f "$f" ] && grep -Fxq "$key" "$f" 2>/dev/null
}

dependabot_mark_alert_attempted() { # $1=group_key — record key in rolling $STATE_DIR/dependabot-alerts-attempted
    local key=$1 f="$STATE_DIR/dependabot-alerts-attempted"
    [ -n "$key" ] || return 0
    mkdir -p "$STATE_DIR"
    printf '%s\n' "$key" >>"$f" 2>/dev/null || true
    local nlines
    nlines=$(wc -l <"$f" 2>/dev/null | tr -d ' ' || echo 0)
    if [ "${nlines:-0}" -gt 200 ]; then
        if tail -n 100 "$f" >"$f.tmp.$$" 2>/dev/null; then
            mv -f "$f.tmp.$$" "$f" 2>/dev/null || rm -f "$f.tmp.$$"
        else
            rm -f "$f.tmp.$$"
        fi
    fi
}

DEP_ALERT_VERDICT=""
DEP_ALERT_DETAIL=""
dependabot_parse_alert_verdict() { # $1=verdict_file -> sets DEP_ALERT_VERDICT (TRIVIAL_OK|NEEDS_REVIEW|HOLD) & DEP_ALERT_DETAIL
    local vf=$1 line=""
    DEP_ALERT_VERDICT="HOLD"
    DEP_ALERT_DETAIL="no verdict written by fixer agent"
    if [ ! -s "$vf" ]; then
        return 0
    fi
    line=$(head -n 1 "$vf" 2>/dev/null | tr -d '\r' | sed -E 's/^[[:space:]]+//; s/[[:space:]]+$//')
    case "$line" in
        TRIVIAL_OK)
            DEP_ALERT_VERDICT="TRIVIAL_OK"
            DEP_ALERT_DETAIL=""
            ;;
        TRIVIAL_OK:*)
            DEP_ALERT_VERDICT="TRIVIAL_OK"
            DEP_ALERT_DETAIL=$(printf '%s' "${line#TRIVIAL_OK:}" | sed -E 's/^[[:space:]]+//')
            ;;
        NEEDS_REVIEW)
            DEP_ALERT_VERDICT="NEEDS_REVIEW"
            DEP_ALERT_DETAIL=""
            ;;
        NEEDS_REVIEW:*)
            DEP_ALERT_VERDICT="NEEDS_REVIEW"
            DEP_ALERT_DETAIL=$(printf '%s' "${line#NEEDS_REVIEW:}" | sed -E 's/^[[:space:]]+//')
            ;;
        HOLD)
            DEP_ALERT_VERDICT="HOLD"
            DEP_ALERT_DETAIL="agent returned HOLD"
            ;;
        HOLD:*)
            DEP_ALERT_VERDICT="HOLD"
            DEP_ALERT_DETAIL=$(printf '%s' "${line#HOLD:}" | sed -E 's/^[[:space:]]+//')
            ;;
        *)
            DEP_ALERT_VERDICT="HOLD"
            DEP_ALERT_DETAIL="unrecognized verdict: $line"
            ;;
    esac
}

dependabot_fix_manifest_alerts() { # $1=group_json [$2=force(0|1)] — fix uncovered alerts for one manifest & open PR
    local group=$1 force=${2:-0}
    resolve_repo
    local manifest ecosystem key alert_cnt pkgs slug branch wt
    manifest=$(jq -r '.manifest // ""' <<<"$group")
    ecosystem=$(jq -r '.ecosystem // "unknown"' <<<"$group")
    key=$(jq -r '.key // ""' <<<"$group")
    alert_cnt=$(jq -r '.alert_count // 0' <<<"$group")
    pkgs=$(jq -r '(.packages // []) | join(", ")' <<<"$group")
    [ -n "$manifest" ] || return 0
    if [ "$force" != "1" ] && dependabot_alert_already_attempted "$key"; then
        log "dependabot alerts: skipping $manifest (already attempted key=$key; pass --force to retry)"
        return 0
    fi
    local ref_file=""
    if [ -n "$REFERENCES_DIR" ] && [ -f "$REFERENCES_DIR/fix-dependabot-alerts.md" ]; then
        ref_file="$REFERENCES_DIR/fix-dependabot-alerts.md"
    elif [ -f "$SCRIPT_DIR/../.vibe/skills/merge-bot/references/fix-dependabot-alerts.md" ]; then
        ref_file="$SCRIPT_DIR/../.vibe/skills/merge-bot/references/fix-dependabot-alerts.md"
    elif [ -n "${MERGE_BOT_SOURCE_REPO:-}" ] && [ -f "$MERGE_BOT_SOURCE_REPO/.vibe/skills/merge-bot/references/fix-dependabot-alerts.md" ]; then
        ref_file="$MERGE_BOT_SOURCE_REPO/.vibe/skills/merge-bot/references/fix-dependabot-alerts.md"
    else
        log "dependabot alerts: fix-dependabot-alerts.md reference not found; cannot fix $manifest"
        return 1
    fi
    ensure_clone
    remote_lease_guard "fix Dependabot alerts for $manifest" || return $?
    slug=$(dependabot_alert_slug "$manifest")
    branch="vibe/dependabot-${slug}"
    wt="$STATE_DIR/work/dep-alerts-${slug}"
    # If an open PR already exists for this branch, skip cleanly.
    local existing_pr
    existing_pr=$(ghw pr list --state open --head "$branch" --json number --jq '.[0].number // empty' 2>>"$LOG_FILE" || true)
    if [ -n "$existing_pr" ]; then
        log "dependabot alerts: open PR #$existing_pr already exists for branch $branch ($manifest); skipping"
        return 0
    fi
    mkdir -p "$STATE_DIR/prompts" "$STATE_DIR/verdicts" "$STATE_DIR/agent-runs" "$STATE_DIR/dependabot" "$STATE_DIR/work"
    local ts stamp alerts_file body_file verdict_file prompt_file fixer_home cmd
    ts=$(date +%s)
    stamp="alerts-${slug}-${ts}"
    alerts_file="$STATE_DIR/dependabot/${stamp}.json"
    body_file="$STATE_DIR/dependabot/${stamp}-pr-body.md"
    verdict_file="$STATE_DIR/verdicts/dependabot-${stamp}.txt"
    prompt_file="$STATE_DIR/prompts/dependabot-${stamp}.md"
    fixer_home="$STATE_DIR/fixer-home"
    mkdir -p "$fixer_home"
    rm -f "$body_file" "$verdict_file"
    printf '%s\n' "$group" >"$alerts_file"
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would fix $alert_cnt Dependabot alert(s) in $manifest ($pkgs) on branch $branch"
        return 0
    fi
    git -C "$CLONE" fetch --quiet origin "$BASE_BRANCH" 2>>"$LOG_FILE" || {
        log "dependabot alerts: git fetch origin $BASE_BRANCH failed"
        return 1
    }
    git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || true
    rm -rf "$wt"
    git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
    git -C "$CLONE" worktree add -q -b "$branch" "$wt" "origin/$BASE_BRANCH" 2>>"$LOG_FILE" || {
        log "dependabot alerts: failed to create worktree $wt on $branch"
        return 1
    }
    python3 - "$ref_file" "$prompt_file" "$REPO" "$BASE_BRANCH" "$wt" "$branch" "$manifest" "$ecosystem" "$alerts_file" "$body_file" "$verdict_file" <<'PYEOF'
import sys
src, dst, repo, base, wt, branch, manifest, eco, af, bf, vf = sys.argv[1:]
text = open(src).read()
for k, v in [
    ("__REPO__", repo), ("__BASE__", base), ("__WORKTREE__", wt),
    ("__BRANCH__", branch), ("__MANIFEST__", manifest), ("__ECOSYSTEM__", eco),
    ("__ALERTS_FILE__", af), ("__PR_BODY_FILE__", bf), ("__VERDICT_FILE__", vf),
]:
    text = text.replace(k, v)
open(dst, "w").write(text)
PYEOF
    cmd=${AGENT_CMD:-$DEFAULT_AGENT_CMD}
    cmd=${cmd//__FIXER_HOME__/$fixer_home}
    cmd=${cmd//__WORKTREE__/$wt}
    cmd=${cmd//__PROMPT__/$prompt_file}
    cmd=${cmd//__STATE_DIR__/$STATE_DIR}
    cmd=${cmd//__PR__/dependabot-alerts-$slug}
    log "dependabot alerts: spawning fixer agent for $manifest ($alert_cnt alert(s): $pkgs)"
    set_bot_action "fixing Dependabot alerts in $manifest"
    local arc=0
    bash -c "$cmd" >>"$LOG_FILE" 2>&1 || arc=$?
    dependabot_parse_alert_verdict "$verdict_file"
    log "dependabot alerts: $manifest agent rc=$arc verdict=${DEP_ALERT_VERDICT}${DEP_ALERT_DETAIL:+ ($DEP_ALERT_DETAIL)}"
    local rc=0
    if [ "$arc" -ne 0 ] || [ "$DEP_ALERT_VERDICT" = "HOLD" ]; then
        dependabot_mark_alert_attempted "$key"
        git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
        git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
        return 0
    fi
    clean_worktree_build_artifacts "$wt"
    local ahead
    ahead=$(git -C "$wt" rev-list --count "origin/$BASE_BRANCH..HEAD" 2>/dev/null || echo 0)
    if [ "${ahead:-0}" -le 0 ]; then
        log "dependabot alerts: $manifest agent left no commits ahead of origin/$BASE_BRANCH; holding"
        dependabot_mark_alert_attempted "$key"
        git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
        git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
        return 0
    fi
    # Hard lockfile-hygiene guardrail before pushing any changed package-lock.json
    local changed_lock root_name="${REPO#*/}"
    while IFS= read -r changed_lock; do
        [ -n "$changed_lock" ] || continue
        case "$changed_lock" in
            *package-lock.json)
                if [ "$changed_lock" = "package-lock.json" ]; then
                    if ! dependabot_check_locks --expect-name "$root_name" "$wt/$changed_lock" >>"$LOG_FILE" 2>&1; then
                        log "dependabot alerts: lockfile hygiene check failed for $changed_lock; aborting push"
                        dependabot_mark_alert_attempted "$key"
                        rc=1
                        break
                    fi
                else
                    if ! dependabot_check_locks "$wt/$changed_lock" >>"$LOG_FILE" 2>&1; then
                        log "dependabot alerts: lockfile hygiene check failed for $changed_lock; aborting push"
                        dependabot_mark_alert_attempted "$key"
                        rc=1
                        break
                    fi
                fi
                ;;
        esac
    done < <(git -C "$wt" diff --name-only "origin/$BASE_BRANCH..HEAD")
    if [ "$rc" -ne 0 ]; then
        git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
        git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
        return "$rc"
    fi
    if ! remote_lease_guard "push Dependabot alert fix for $manifest"; then
        rc=$?
        git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
        git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
        return "$rc"
    fi
    if ! git -C "$wt" push --force origin "HEAD:refs/heads/$branch" >>"$LOG_FILE" 2>&1; then
        log "dependabot alerts: git push failed for $branch"
        git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
        git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
        return 1
    fi
    local pr_title pr_body pr_body_tmp pr_url pr_num
    pr_title=${DEP_ALERT_DETAIL:-"chore(deps): fix Dependabot alerts in $manifest"}
    if [ -s "$body_file" ]; then
        pr_body=$(cat "$body_file")
    else
        pr_body="Automated security bump for \`$manifest\` ($pkgs)."
    fi
    local marker="<!-- merge-bot:dependabot-alerts:${manifest} -->"
    if [[ "$pr_body" != *"$marker"* ]]; then
        pr_body="${pr_body}"$'\n\n'"${marker}"
    fi
    if [[ "$pr_body" != *"$DEPENDABOT_REVIEW_SIGNATURE"* ]]; then
        pr_body="${pr_body}"$'\n\n'"${DEPENDABOT_REVIEW_SIGNATURE}"
    fi
    pr_body_tmp=$(mktemp)
    printf '%s\n' "$pr_body" >"$pr_body_tmp"
    pr_url=$(ghw pr create --base "$BASE_BRANCH" --head "$branch" --title "$pr_title" --body-file "$pr_body_tmp" 2>>"$LOG_FILE" || true)
    rm -f "$pr_body_tmp"
    git -C "$CLONE" worktree remove --force "$wt" >/dev/null 2>&1 || rm -rf "$wt"
    git -C "$CLONE" branch -D "$branch" >/dev/null 2>&1 || true
    if [ -z "$pr_url" ]; then
        log "dependabot alerts: gh pr create failed for $branch ($manifest)"
        dependabot_mark_alert_attempted "$key"
        return 1
    fi
    pr_num=$(printf '%s' "$pr_url" | sed -nE 's#.*/pull/([0-9]+).*#\1#p')
    log "dependabot alerts: opened PR #${pr_num:-?} for $manifest ($DEP_ALERT_VERDICT): $pr_url"
    rm -f "$STATE_DIR/dependabot-alerts-count" 2>/dev/null || true
    if [ "$DEP_ALERT_VERDICT" = "TRIVIAL_OK" ] && [ -n "$pr_num" ]; then
        dependabot_arm_auto_merge "$pr_num" || true
    fi
    return 0
}

dependabot_fix_alerts() { # [--manifest PATH] [--limit N] [--force] — open security-bump PRs for uncovered alerts
    local target_manifest="" limit=0 force=0
    while [ $# -gt 0 ]; do
        case "$1" in
            --manifest)
                [ $# -ge 2 ] || die "dependabot fix-alerts: --manifest requires a path"
                target_manifest=$2
                shift 2
                ;;
            --limit)
                [ $# -ge 2 ] || die "dependabot fix-alerts: --limit requires an integer"
                limit=$2
                shift 2
                ;;
            --force) force=1; shift ;;
            *) die "dependabot fix-alerts: unknown option: $1" ;;
        esac
    done
    [[ "$limit" =~ ^[0-9]+$ ]] || die "dependabot fix-alerts: --limit must be a non-negative integer"
    resolve_repo
    local aj count=0 group manifest
    aj=$(dependabot_alerts_json)
    while IFS= read -r group; do
        [ -n "$group" ] || continue
        manifest=$(jq -r '.manifest // ""' <<<"$group")
        if [ -n "$target_manifest" ] && [ "$manifest" != "$target_manifest" ]; then
            continue
        fi
        if [ "$limit" -gt 0 ] && [ "$count" -ge "$limit" ]; then
            break
        fi
        count=$((count + 1))
        dependabot_fix_manifest_alerts "$group" "$force" || log "dependabot alerts: failed fixing $manifest"
    done < <(jq -c '.uncovered_groups[]' <<<"$aj")
    if [ "$count" -eq 0 ]; then
        log "dependabot alerts: no matching uncovered patchable alerts on $REPO"
    fi
}

cmd_dependabot() { # [scan|new|retry|triage [pr...]|review <pr> [file]|auto-merge <pr>|nudge <pr>|locks [--fix]|run]
    local sub=${1:-scan}
    shift || true
    case "$sub" in
        locks)
            # Only resolve REPO if needed (avoid requiring gh auth for local lockfile checks).
            [ -n "${REPO:-}" ] || REPO=$(repo_from_remote 2>/dev/null || true)
            dependabot_check_locks "$@"
            return $?
            ;;
    esac
    resolve_repo
    case "$sub" in
        scan | new | retry)
            local as_json=0
            while [ $# -gt 0 ]; do
                case "$1" in
                    --json) as_json=1; shift ;;
                    *) die "dependabot $sub: unknown argument: $1" ;;
                esac
            done
            local dj
            dj=$(dependabot_scan_json) || die "dependabot $sub: failed to query $REPO"
            if [ "$as_json" = "1" ]; then
                case "$sub" in
                    scan) jq . <<<"$dj" ;;
                    new) jq '.new' <<<"$dj" ;;
                    retry) jq '.retry' <<<"$dj" ;;
                esac
                return 0
            fi
            if [ "$sub" = "scan" ] || [ "$sub" = "new" ]; then
                [ "$sub" = "scan" ] && echo "NEW (need review): $(jq '.new | length' <<<"$dj")"
                jq -r '.new[] | "  NEW   #\(.number) [\(.mergeStateStatus)] (\(.ci)) \(.title)"' <<<"$dj"
            fi
            if [ "$sub" = "scan" ] || [ "$sub" = "retry" ]; then
                [ "$sub" = "scan" ] && echo "RETRY (reviewed, auto-merge, BEHIND): $(jq '.retry | length' <<<"$dj")"
                jq -r '.retry[] | "  RETRY #\(.number) [\(.mergeStateStatus)] (\(.ci)) \(.title)"' <<<"$dj"
            fi
            if [ "$sub" = "scan" ]; then
                echo "OTHER (reviewed): $(jq '.other | length' <<<"$dj")"
                jq -r '.other[] | "  OTHER #\(.number) [\(.mergeStateStatus)] auto_merge=\(.auto_merge) (\(.ci)) \(.title)"' <<<"$dj"
                local aj
                aj=$(dependabot_alerts_json)
                echo "ALERTS (open): $(jq '.total' <<<"$aj") ($(jq '.uncovered_count' <<<"$aj") uncovered across $(jq '.uncovered_groups | length' <<<"$aj") manifest(s), $(jq '.covered | length' <<<"$aj") covered, $(jq '.unpatchable | length' <<<"$aj") unpatchable)"
                jq -r '.uncovered_groups[] | "  ALERT [\(.max_severity | ascii_upcase)] \(.alert_count) alert(s) in \(.manifest) (\(.packages | join(", ")))"' <<<"$aj"
            fi
            ;;
        alerts)
            local as_json=0
            while [ $# -gt 0 ]; do
                case "$1" in
                    --json) as_json=1; shift ;;
                    *) die "dependabot alerts: unknown argument: $1" ;;
                esac
            done
            local aj
            aj=$(dependabot_alerts_json)
            if [ "$as_json" = "1" ]; then
                jq . <<<"$aj"
                return 0
            fi
            echo "OPEN ALERTS ($REPO): $(jq '.total' <<<"$aj") total · $(jq '.uncovered_count' <<<"$aj") uncovered patchable · $(jq '.covered | length' <<<"$aj") covered · $(jq '.unpatchable | length' <<<"$aj") unpatchable"
            jq -r '.uncovered_groups[] |
                "  [\(.max_severity | ascii_upcase)] \(.manifest) (\(.alert_count) alert(s): \(.packages | join(", ")))",
                (.alerts[] | "    alert \(.number) [\(.severity)] \(.package) \(.ghsa) (patched: \(.patched_version)) — \(.summary)")' <<<"$aj"
            if [ "$(jq '.covered | length' <<<"$aj")" -gt 0 ]; then
                echo "COVERED BY OPEN PRs:"
                jq -r '.covered[] | "  alert \(.number) [\(.severity)] \(.package) in \(.manifest) -> PR #\(.covered_by)"' <<<"$aj"
            fi
            if [ "$(jq '.unpatchable | length' <<<"$aj")" -gt 0 ]; then
                echo "UNPATCHABLE (no patched version yet):"
                jq -r '.unpatchable[] | "  alert \(.number) [\(.severity)] \(.package) in \(.manifest) \(.ghsa)"' <<<"$aj"
            fi
            ;;
        fix-alerts)
            dependabot_fix_alerts "$@"
            ;;
        triage)
            dependabot_triage "$@"
            ;;
        review)
            [ $# -ge 1 ] || die "usage: dependabot review <pr> [body-file]"
            local n=$1
            shift
            if [ $# -ge 1 ]; then
                dependabot_post_review "$n" "$1"
            else
                dependabot_run_review "$n"
            fi
            ;;
        auto-merge)
            [ $# -eq 1 ] || die "usage: dependabot auto-merge <pr>"
            dependabot_arm_auto_merge "$1"
            ;;
        nudge)
            [ $# -eq 1 ] || die "usage: dependabot nudge <pr>"
            dependabot_nudge "$1"
            ;;
        run)
            local dj n oid
            dj=$(dependabot_scan_json) || {
                log "dependabot run: failed to scan $REPO (transient GitHub error?)"
                return 1
            }
            # Job A: review NEW Dependabot PRs
            while IFS= read -r n; do
                [ -n "$n" ] || continue
                dependabot_run_review "$n" || log "dependabot: review of PR $n failed; leaving open"
            done < <(jq -r '.new[].number' <<<"$dj")
            # Job B: nudge RETRY (reviewed + auto-merge + BEHIND) Dependabot PRs
            while IFS=$'\t' read -r n oid; do
                [ -n "$n" ] || continue
                dependabot_nudge "$n" "$oid" || log "dependabot: failed to nudge PR $n"
            done < <(jq -r '.retry[] | [(.number|tostring), (.headRefOid // "")] | @tsv' <<<"$dj")
            # Job C: open security-bump PRs for uncovered Dependabot alerts (capped per pass)
            if [ "${DEPENDABOT_FIX_ALERTS:-1}" = "1" ] && [ "${DEPENDABOT_ALERT_LIMIT:-1}" -gt 0 ]; then
                dependabot_fix_alerts --limit "$DEPENDABOT_ALERT_LIMIT" || log "dependabot: fix-alerts pass failed"
            fi
            ;;
        *)
            die "dependabot: unknown subcommand '$sub' (expected: scan|new|retry|alerts|fix-alerts|triage|review|auto-merge|nudge|locks|run)"
            ;;
    esac
}

maybe_run_dependabot_watch() { # throttled periodic Dependabot pass inside cmd_run
    [ "${DEPENDABOT_INTERVAL:-0}" -gt 0 ] || return 0
    local stamp_file="$STATE_DIR/dependabot-last-check" now_s last_s=0
    now_s=$(date +%s)
    if [ -f "$stamp_file" ]; then
        last_s=$(cat "$stamp_file" 2>/dev/null || echo 0)
        [[ "$last_s" =~ ^[0-9]+$ ]] || last_s=0
    fi
    if [ $((now_s - last_s)) -lt "$DEPENDABOT_INTERVAL" ]; then
        return 0
    fi
    mkdir -p "$STATE_DIR"
    printf '%s\n' "$now_s" >"$stamp_file" 2>/dev/null || true
    cmd_dependabot run || log "dependabot: periodic watch pass failed (will retry next interval)"
}

# ---------------------------------------------------------------------------
# selftest: delegated to bin/test-merge-bot.sh to keep this file lean for CI
# ---------------------------------------------------------------------------

cmd_selftest() {
    local test_script="$SCRIPT_DIR/test-merge-bot.sh"
    if [ ! -f "$test_script" ] && [ -n "${MERGE_BOT_SOURCE_REPO:-}" ]; then
        test_script="$MERGE_BOT_SOURCE_REPO/bin/test-merge-bot.sh"
    fi
    [ -f "$test_script" ] || die "selftest script not found: $test_script"
    bash "$test_script"
}

# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

main() {
    SELF_ARGS=("$@") # preserved across self-update re-exec
    SELF_GLOBAL_ARGS=() # global options before the subcommand, forwarded to child invocations
    while [ $# -gt 0 ]; do
        case "$1" in
            --repo) REPO=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --state-dir) STATE_DIR=$2; STATE_DIR_EXPLICIT=1; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --dry-run) DRY_RUN=1; SELF_GLOBAL_ARGS+=("$1"); shift ;;
            --poll-seconds) POLL_SECONDS=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --ci-timeout) CI_TIMEOUT=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --merge-wait) MERGE_WAIT=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --ci-fix-attempts) CI_FIX_ATTEMPTS=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --rebase-attempts) REBASE_ATTEMPTS=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --push-settle) PUSH_SETTLE_SECONDS=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --agent-cmd) AGENT_CMD=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --skip-labels) SKIP_LABELS=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --dependabot-interval) DEPENDABOT_INTERVAL=$2; SELF_GLOBAL_ARGS+=("$1" "$2"); shift 2 ;;
            --no-remote-lock) REMOTE_LOCK=0; SELF_GLOBAL_ARGS+=("$1"); shift ;;
            --selftest) cmd_selftest; return $? ;;
            -h | --help) usage; return 0 ;;
            *) break ;;
        esac
    done
    resolve_repo # resolves REPO and derives the default per-repo STATE_DIR
    mkdir -p "$STATE_DIR"
    LOG_FILE="$STATE_DIR/merge-bot.log"
    init_log_file
    local cmd=${1:-}
    if [ $# -gt 0 ]; then shift; fi
    case "$cmd" in
        scan) cmd_scan "$@" ;;
        pick) cmd_pick "$@" ;;
        status) cmd_status "$@" ;;
        board) cmd_board "$@" ;;
        ui | watch) cmd_ui "$@" ;;
        prepare) cmd_prepare "$@" ;;
        push) cmd_push "$@" ;;
        abort) cmd_abort "$@" ;;
        wait) cmd_wait "$@" ;;
        comment) cmd_comment "$@" ;;
        enqueue) cmd_enqueue "$@" ;;
        unauto) cmd_unauto "$@" ;;
        pause) cmd_pause "$@" ;;
        resume) cmd_resume "$@" ;;
        mark-main-broken) cmd_mark_main_broken "$@" ;;
        clear-main-broken) cmd_clear_main_broken "$@" ;;
        check-main) cmd_check_main "$@" ;;
        fix-main) cmd_fix_main "$@" ;;
        process) cmd_process "$@" ;;
        retry-red) cmd_retry_red "$@" ;;
        retry-ci) cmd_retry_ci "$@" ;;
        dependabot) cmd_dependabot "$@" ;;
        run)
            local headless=0 arg
            for arg in "$@"; do
                [ "$arg" = "--headless" ] && headless=1
            done
            if [ "$headless" = "1" ] || [ ! -t 1 ] || [ ! -t 0 ] || [ -n "${NO_COLOR:-}" ]; then
                cmd_run "$@"
            else
                cmd_ui --start "$@"
            fi
            ;;
        selftest) cmd_selftest ;;
        "")
            if [ -t 1 ] && [ -t 0 ] && [ -z "${NO_COLOR:-}" ]; then
                cmd_ui
            else
                usage
                return 1
            fi
            ;;
        *) die "unknown command: $cmd (try --help)" ;;
    esac
}

if [ "${MERGE_BOT_LIB_ONLY:-0}" != "1" ]; then
    main "$@"
fi

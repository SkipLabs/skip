#!/usr/bin/env bash
#
# merge-bot.sh — merge-queue bot for this repository (SkipLabs/skip)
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
#   dependabot [scan|new|retry|review <pr> [file]|auto-merge <pr>|nudge <pr>|run]
#                        Integrated Dependabot security-PR watch for this repo
#   pause | resume       Gracefully pause/resume the running daemon
#   --selftest           Run built-in jq, fast-path, and TUI unit tests and exit
#
# Options (also settable via env vars):
#   --repo OWNER/REPO    Target repo (default: parsed from origin; MERGE_BOT_REPO)
#   --state-dir DIR      Bot state (clone, worktrees, logs, lock)
#                        (default: $XDG_CACHE_HOME/<repo>-merge-bot, e.g.
#                        ~/.cache/skip-merge-bot for SkipLabs/skip;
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
#                            behind labeled PRs are promoted to auto-merge and
#                            unlabeled before rebasing.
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
#   -h, --help           Show this help
#
# Exit codes: 0 ok/merged, 1 usage error, 10 conflicts or non-trivial skip,
#   11 not processable/closed, 12 required CI failed, 13 wait timeout,
#   14 auto-merge off, 15 staled while waiting (re-rebase)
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
DEPENDABOT_REVIEW_MARKER='AI-generated review by Mistral Vibe'
DEPENDABOT_REVIEW_SIGNATURE='-- AI-generated review by Mistral Vibe; model version not pinned in this session.'
BASE_BRANCH=main
PUSH_SETTLE_SECONDS=${MERGE_BOT_PUSH_SETTLE_SECONDS:-15} # grace window for GitHub to recompute mergeability after a push
# Branch protection on main requires the `ci/circleci: setup` and
# `ci/circleci: ci/all-checks` contexts (see ci/spec.py and ci/render.py). Note the
# aggregate all-checks context is a no-op job and may be absent from the
# rollup, so red-CI detection looks at every `ci/circleci:*` context instead.

EXIT_CONFLICT=10
EXIT_NOT_READY=11
EXIT_CI_FAILED=12
EXIT_TIMEOUT=13
EXIT_AUTO_OFF=14
EXIT_STALE=15 # PR went BEHIND again while we waited (main moved) -> re-rebase

# Rebase rewrites commits; signing may need a keyring/agent that is
# unavailable headless, so never sign bot-created commits.
GIT_SIGN_OPTS=(-c commit.gpgsign=false -c tag.gpgsign=false)

# Default fixer: headless Vibe run with the skill's brief (tokens substituted
# by make_prompt/run_fixer). The session runs with cwd in FIXER_HOME (a
# non-git scratch dir) and the PR worktree added via --add-dir, so the fixer
# session is grouped under its own folder in the Vibe sessions list instead of
# the repo's project; the prompt tells the agent to `cd __WORKTREE__`.
DEFAULT_AGENT_CMD='vibe --workdir __FIXER_HOME__ --add-dir __WORKTREE__ --prompt-file __PROMPT__ --output-dir __STATE_DIR__/agent-runs/pr-__PR__ --max-turns 120 --time-limit 3600'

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
    # ~/.cache/skip-merge-bot for SkipLabs/skip, ~/.cache/skjs-merge-bot for
    # SkipLabs/skjs) unless --state-dir / MERGE_BOT_STATE_DIR said otherwise.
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
    trap 'rc=$?; if [ "${IN_HEADLESS_RUN:-0}" = "1" ] && [ "$rc" -ne 0 ]; then log "merge-bot daemon exiting (rc=$rc)"; fi; if [ "$(cat "'"$lockdir"'/pid" 2>/dev/null || true)" = "$$" ]; then rm -rf "'"$lockdir"'" "'"$STATE_DIR"'/current-action"; fi' EXIT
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
    # Calibrated from recent CircleCI wall-clock runs on SkipLabs/skip:
    # docs ~0-65s, bin/fast-checks ~92-109s, sql ~172-271s,
    # skipruntime-ts/examples ~242-384s, prelude ~707-924s,
    # compiler/skargo ~1066-1684s.
    # shellcheck disable=SC2016 # single quotes intentional: jq program, not shell
    printf '%s' 'if ($p | length) == 0 then 600
   elif ($p | all(test("\\.md$|^www/|^rfc/|^docs/|^\\.github/|^\\.circleci/|^CHANGELOG"))) then 60
   elif ($p | any(test("^skiplang/(compiler|skargo)/"))) then 1500
   elif ($p | any(test("^skiplang/|^Dockerfile|^docker-bake"))) then 900
   elif ($p | any(test("^skipruntime-ts/|^packages/|^examples/"))) then 360
   elif ($p | any(test("^sql/"))) then 240
   else 120 end'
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
def ci_state:
  if (failed_checks | length) > 0 then "red"
  elif (pending_checks | length) > 0 or (rollup | length) == 0 then "pending"
  else "green" end;
def needs_rebase:
  (.mergeStateStatus | IN("BEHIND", "DIRTY", "UNKNOWN")) or (.mergeable == "CONFLICTING");
def wall_rollup:
  # Exclude SKIPPED/NEUTRAL CheckRuns (e.g. docker-publish-on-label `dispatch`
  # fired minutes/hours later when adding the `merge-queue` label) so they do
  # not inflate pipeline_wall with label-delay wall time.
  [ rollup[]? | select(
      (.__typename != "CheckRun")
      or ((.conclusion // "") | IN("SKIPPED", "NEUTRAL") | not)
    ) ];
def pipeline_wall:
  (wall_rollup as $r |
   [$r[] | (.startedAt // .createdAt // empty)] as $s |
   [$r[] | (.completedAt // .createdAt // .startedAt // empty)] as $e |
   if (($s | length) > 0 and ($e | length) > 0)
   then (($e | max | fromdateiso8601) - ($s | min | fromdateiso8601))
   else null end);
def path_est:
  ([.files[]?.path // empty] as $p |
   '"$1"');
def ci_est:
  # Use pipeline_wall only once CI has finished (green or red); while pending,
  # partial timestamps would under-estimate a running pipeline. Fall back to
  # any previously observed completed CI duration for this PR, then path_est.
  (if ci_state != "pending" then pipeline_wall else null end) as $w |
  if ($w // 0) > 0 then (if $w < 60 then 60 else $w end)
  elif (.observedCiSeconds // 0) > 0 then (if .observedCiSeconds < 60 then 60 else .observedCiSeconds end)
  else path_est end;
def has_queue_label($ql):
  ($ql != "") and (([.labels[]?.name // ""] | index($ql)) != null);
def is_queued($ql):
  (.autoMergeRequest != null) or has_queue_label($ql);
def is_dependabot:
  ((.author.login // "") | IN("app/dependabot", "dependabot[bot]"));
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
# shellcheck disable=SC2016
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
# shellcheck disable=SC2016
JQ_EST="$JQ_DEFS"'ci_est'

# Input: array of PR objects; args: --arg owner, --arg base, --arg qlabel, --argjson skip.
# Output: ready PRs (auto-merge or queue label + green CI, not stacked on an
# unmerged parent), up-to-date first, then fastest expected CI first, ties by
# PR number.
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
  | . as $pr
  | ($pr | ci_state) as $cs
  | select($cs == "green")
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
] | sort_by(if .upToDate then [0, (if .viaLabel then 1 else 0 end), -(.expectedCiSeconds // 0), .number] else [1, 0, .expectedCiSeconds, .number] end)'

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
      needsRebase: $nr, upToDate: ($nr | not),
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
      checksDone: ((rollup | length) - (pending_checks | length)),
      checksTotal: (rollup | length)
    }
] | sort_by(-(.expectedCiSeconds // 0), .number)'

# Input: scan output array. Output: scheduling decision.
# shellcheck disable=SC2016
JQ_PICK="$JQ_DEFS"'
if ([.[] | select(.upToDate)] | length) > 0 then
  ([.[] | select(.upToDate)] | sort_by((if (.viaLabel // false) then 1 else 0 end), -(.expectedCiSeconds // 0), .number) | .[0]) as $p |
  (if ($p.viaLabel // false) then {action: "wait", pr: $p.number, viaLabel: true}
   elif ($p.hasQueueLabel // false) then {action: "wait", pr: $p.number, hasQueueLabel: true}
   else {action: "wait", pr: $p.number} end)
elif ([.[] | select(.needsRebase)] | length) > 0 then
  ([.[] | select(.needsRebase)] | sort_by(.expectedCiSeconds, .number) | .[0]) as $p |
  (if ($p.viaLabel // false) then {action: "rebase", pr: $p.number, est: $p.expectedCiSeconds, viaLabel: true}
   else {action: "rebase", pr: $p.number, est: $p.expectedCiSeconds} end)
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
              and ((.context // "") | startswith("ci/circleci:"))
              and (.state | IN("FAILURE", "ERROR")))
             or (.__typename == "CheckRun"
                 and ((.conclusion // "") | IN("FAILURE", "ERROR", "TIMED_OUT", "ACTION_REQUIRED", "CANCELLED", "STALE"))))
    | (if .__typename == "StatusContext" then .context else .name end) ];
(.state) as $st |
(.mergeStateStatus // "") as $mss |
(.mergeable // "") as $mbl |
(pending_checks | length) as $pend |
(rollup | length) as $rlen |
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
 elif ($pend == 0 and $mss == "BEHIND" and $rlen > 0 and $head_ok and ($push_lag == 0)) then "stale"
 elif ($pend == 0 and ($mss | IN("CLEAN", "HAS_HOOKS")) and $rlen > 0 and $head_ok and ($push_lag == 0) and has_queue_label($qlabel)) then "ready-to-merge"
 else "wait" end) as $act |
{
  action: $act,
  failed: $fail,
  mss: $mss,
  mergeable: $mbl,
  pending: $pend,
  checks_done: ($rlen - $pend),
  head_matches: $head_ok,
  rollup_len: $rlen
}'

# Input: array of PR objects (gh pr list); args: --arg base, --arg qlabel.
# Output: dashboard rows for all queued PRs (auto-merge or queue label):
# bucket = rebase | wait-merge | ci-running | stacked | ignored-red.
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
      checksDone: ((rollup | length) - (pending_checks | length)),
      checksTotal: (rollup | length),
      est: ci_est,
      hasAuto: (.autoMergeRequest != null),
      hasLabel: has_queue_label($qlabel),
      viaLabel: ((.autoMergeRequest == null) and has_queue_label($qlabel)),
      stackedOn: $st.parent,
      stackedReason: $st.reason,
      bucket: (if $st.stacked then "stacked"
               elif $cs == "red" then "ignored-red"
               elif $cs == "pending" then "ci-running"
               elif ($nr | not) then "wait-merge"
               else "rebase" end)
    }
] | sort_by((.bucket as $b | {"rebase": 0, "wait-merge": 1, "ci-running": 2, "stacked": 3, "ignored-red": 4}[$b]), .est, .number)'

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

record_ci_duration() { # $1 = pr, $2 = elapsed seconds
    local n=$1 sec=$2 f="$STATE_DIR/ci-observed.json" cur tmp
    [[ "$n" =~ ^[0-9]+$ && "$sec" =~ ^[0-9]+$ ]] || return 0
    [ "$sec" -ge 30 ] || return 0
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

attach_observed_ci() { # stdin = PR array JSON; attaches .observedCiSeconds from $STATE_DIR/ci-observed.json
    local obs
    obs=$(read_ci_observed)
    if [ "$obs" = '{}' ]; then
        cat
    else
        jq --argjson obs "$obs" '[.[] | . + {observedCiSeconds: ($obs[(.number | tostring)] // null)}]'
    fi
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
    prs=$(printf '%s' "$prs" | attach_observed_ci)
    printf '%s' "$prs" | jq --arg owner "$owner" --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --argjson skip "$skip_json" "$jqprog"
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
    # Dependabot review is a side pass, not an active merge-queue PR.
    [[ "$a" == *"Dependabot"* ]] && return 0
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
    prs=$(printf '%s' "$prs" | attach_observed_ci)
    inflight=$(printf '%s' "$prs" | jq --arg owner "$owner" --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --argjson skip "$skip_json" "$JQ_INFLIGHT" 2>/dev/null || echo '[]')
    scan=$(printf '%s' "$prs" | jq --arg owner "$owner" --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --argjson skip "$skip_json" "$JQ_SCAN" 2>/dev/null || echo '[]')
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
    dash=$(printf '%s' "$prs" | jq --arg base "$BASE_BRANCH" --arg qlabel "$QUEUE_LABEL" --arg act_pr "$act_pr" "$JQ_DASH"' | map(select(($act_pr == "") or ((.number | tostring) != $act_pr)))' 2>/dev/null || echo '[]')
    local dep_open=0
    dep_open=$(printf '%s' "$prs" | jq '[.[] | select((.isDraft // false | not) and ((.author.login // "") | IN("app/dependabot", "dependabot[bot]")))] | length' 2>/dev/null || echo 0)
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
    local paused_j=false
    is_paused && paused_j=true
    jq -n --arg now "$now" --arg now_local "$now_local" --arg repo "$REPO" --arg alive "$alive" --argjson paused "$paused_j" --arg cur "$cur_act" --argjson cur_el "$cur_elapsed_s" --arg sd "$STATE_DIR" \
        --argjson dec "$dec" --argjson racing "$inflight" --argjson dash "$dash" --argjson works "$works" --argjson log "$logj" --argjson log_age "$log_age_s" \
        --argjson history "$histj" --argjson today "$today_j" --argjson dep_open "${dep_open:-0}" \
        '{now:$now, now_local:$now_local, repo:$repo, alive:$alive, paused:$paused, current_action:$cur, current_action_elapsed_s:$cur_el, state_dir:$sd, decision:$dec, racing:$racing, dash:$dash, work:$works, log:$log, log_age_s:$log_age, history:$history, today_stats:$today, dependabot_open:$dep_open}'
}

cmd_board() {
    local d
    d=$(board_data)
    echo "merge-bot board — $(jq -r '.now // ""' <<<"$d")  repo=$(jq -r '.repo // "?"' <<<"$d")"
    echo "bot: $(jq -r '.alive // "?"' <<<"$d")   state-dir: $(jq -r .state_dir <<<"$d")"
    local cur
    cur=$(jq -r '.current_action // ""' <<<"$d")
    if [ -n "$cur" ]; then
        echo "current: $cur"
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
            (if .bucket == "ignored-red" then "failed: \(.failed | join(","))"
             elif .bucket == "stacked" then (.stackedReason // "stacked")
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
    local cur_act cur_el alive_str paused_str bot_badge="STOPPED" daemon_line
    local t_merged t_failed dep_open_cnt today_str=""
    cur_act=$(jq -r '.current_action // ""' <<<"$d")
    cur_el=$(jq -r '.current_action_elapsed_s // ""' <<<"$d")
    alive_str=$(jq -r '.alive // ""' <<<"$d")
    paused_str=$(jq -r '.paused // false' <<<"$d")
    t_merged=$(jq -r '.today_stats.merged // 0' <<<"$d")
    t_failed=$(jq -r '.today_stats.failed // 0' <<<"$d")
    dep_open_cnt=$(jq -r '.dependabot_open // 0' <<<"$d")
    if [ "${t_merged:-0}" -gt 0 ] || [ "${t_failed:-0}" -gt 0 ]; then
        today_str="  · today: ${t_merged} merged"
        [ "${t_failed:-0}" -gt 0 ] && today_str="${today_str}, ${t_failed} failed"
    fi
    if [ "${dep_open_cnt:-0}" -gt 0 ]; then
        today_str="${today_str}  · dependabot: ${dep_open_cnt} (D)"
    fi
    if [[ "$alive_str" == RUNNING* ]]; then
        if [ "$paused_str" = "true" ]; then
            bot_badge="PAUSED"
            tui_push_wrapped "${C_YELLOW}${C_BOLD}" "⏸ DAEMON PAUSED (${alive_str#RUNNING }) — press p to resume${today_str}" "$cw" "  "
        else
            bot_badge="RUNNING"
            tui_push_wrapped "${C_GREEN}${C_BOLD}" "● DAEMON $alive_str  (s:stop · p:pause)${today_str}" "$cw" "  "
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
            "    l            Enqueue any PR # (enables auto-merge, or adds '${QUEUE_LABEL}' if clean)"
            "    e            Inspect & re-enqueue PRs whose auto-merge the bot disabled"
            "    D            Inspect & review/nudge open Dependabot PRs"
            "    r            Refresh dashboard immediately"
            "    R            Run retry-red in background (stop bot first)"
            "    U            Run retry-red --include-unautod in background (stop bot first)"
            "  Selected PR:"
            "    i / Enter    Toggle inline detail view for selected PR"
            "    o            Open selected PR in browser"
            "    u            Remove selected PR from queue (disable auto-merge + '${QUEUE_LABEL}')"
            "    a            Abort rebase & clean up worktree for selected PR"
            "    f            Retry selected red-CI PR in background (stop bot first)"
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
            "    stacked      Deferred until parent PR merges (non-main base or Stacked on #N)"
            "    ignored-red  Red CI — skipped until fixed or retried with R / U"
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
            local d_title d_author d_branch d_head d_bkt d_mss d_ci d_est d_cdone d_ctot d_via d_sreason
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
            d_sreason=$(jq -r '.stackedReason // ""' <<<"$dj")
            d_via=$(jq -r 'if (.hasAuto // false) and (.hasLabel // false) then "auto+label" elif (.viaLabel // false) or (.hasLabel // false) then "label" else "auto" end' <<<"$dj")
            tui_push_wrapped "${C_BOLD}" "  #$UI_SEL_PR  $d_title" "$cw" "    "
            tui_push_wrapped "" "  Author: @$d_author   Branch: $d_branch   Head: $d_head" "$cw" "    "
            tui_push_wrapped "" "  Bucket: $d_bkt   Queue: $d_via   Merge: $d_mss" "$cw" "    "
            tui_push_wrapped "" "  CI: $d_ci (${d_cdone}/${d_ctot} checks)   Est: $(tui_fmt_dur "$d_est")" "$cw" "    "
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
        frame+=("$(tui_hline '├' ' DEPENDABOT PRs (Enter: review · n: nudge · o: open · D/Esc: close) ' '┤' "$W")")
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
    else
        local -a racing_rows=()
        while IFS= read -r line; do racing_rows+=("$line"); done < <(jq -r '(.racing // [])[] | [(.number|tostring), (.mergeStateStatus // ""), ((.checksDone // 0)|tostring), ((.checksTotal // 0)|tostring), .title] | @tsv' <<<"$d")
        if [ "${#racing_rows[@]}" -gt 1 ]; then
            frame+=("$(tui_hline '├' ' RACING (up-to-date + auto-merge + CI running) ' '┤' "$W")")
            local w_rpr=4 w_rmss=7 w_rchk=0 rnum rmss rdone rtot rchk rtitle rline rindent
            for line in "${racing_rows[@]}"; do
                IFS=$'\t' read -r rnum rmss rdone rtot rtitle <<<"$line"
                [ $((${#rnum} + 1)) -gt "$w_rpr" ] && w_rpr=$((${#rnum} + 1))
                [ "${#rmss}" -gt "$w_rmss" ] && w_rmss=${#rmss}
                if [ "${rtot:-0}" -gt 0 ]; then
                    rchk="${rdone}/${rtot} checks"
                    [ "${#rchk}" -gt "$w_rchk" ] && w_rchk=${#rchk}
                fi
            done
            if [ "$w_rchk" -gt 0 ]; then
                printf -v rindent '%*s' "$((2 + w_rpr + 2 + w_rchk + 2 + w_rmss + 2))" ""
            else
                printf -v rindent '%*s' "$((2 + w_rpr + 2 + w_rmss + 2))" ""
            fi
            for line in "${racing_rows[@]}"; do
                IFS=$'\t' read -r rnum rmss rdone rtot rtitle <<<"$line"
                if [ "$w_rchk" -gt 0 ]; then
                    rchk=""
                    [ "${rtot:-0}" -gt 0 ] && rchk="${rdone}/${rtot} checks"
                    printf -v rline '  %-*s  %-*s  %-*s  %s' "$w_rpr" "#$rnum" "$w_rchk" "$rchk" "$w_rmss" "$rmss" "$rtitle"
                else
                    printf -v rline '  %-*s  %-*s  %s' "$w_rpr" "#$rnum" "$w_rmss" "$rmss" "$rtitle"
                fi
                tui_push_wrapped "${C_BLUE}" "$rline" "$cw" "$rindent"
            done
        fi
        local -a rows=()
        local sreason cdone ctot failed_s via_s idx=0
        while IFS= read -r line; do rows+=("$line"); done < <(jq -r --arg act_pr "$act_pr" '(.dash // [])[] | select(($act_pr == "") or ((.number | tostring) != $act_pr)) | [
            .bucket,
            (.number|tostring),
            ((.est // 0)|tostring),
            .mss,
            (.stackedReason // "-"),
            ((.checksDone // 0)|tostring),
            ((.checksTotal // 0)|tostring),
            (if ((.failed // []) | length) > 0 then
                ((.failed[0] | sub("^ci/circleci: "; "")) + (if ((.failed | length) > 1) then " +\((.failed | length) - 1)" else "" end))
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
            q_est_sum=$(jq -r --arg act_pr "$act_pr" '[(.dash // [])[] | select((($act_pr == "") or ((.number | tostring) != $act_pr)) and (.bucket | IN("rebase","wait-merge","ci-running"))) | (.est // 0)] | add // 0' <<<"$d" 2>/dev/null || echo 0)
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
                IFS=$'\t' read -r bucket num est mss sreason cdone ctot failed_s via_s title <<<"$line"
                [ $((${#num} + 1)) -gt "$w_pr" ] && w_pr=$((${#num} + 1))
                [ "${#bucket}" -gt "$w_bkt" ] && w_bkt=${#bucket}
                [ "${#via_s}" -gt "$w_via" ] && w_via=${#via_s}
                if [ "$bucket" = "ignored-red" ]; then
                    if [ -n "$failed_s" ] && [ "$failed_s" != "-" ]; then
                        det="red: $failed_s"
                    else
                        det="red"
                    fi
                elif [ "$bucket" = "stacked" ]; then
                    det=$sreason
                    [ "$det" = "-" ] && det="stacked"
                elif [ "$bucket" = "ci-running" ] && [ "${ctot:-0}" -gt 0 ]; then
                    det="${cdone}/${ctot} checks"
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
                IFS=$'\t' read -r bucket num est mss sreason cdone ctot failed_s via_s title <<<"$line"
                local col="$C_RESET" prefix="  "
                case "$bucket" in
                    rebase) col="$C_YELLOW" ;;
                    wait-merge) col="$C_GREEN" ;;
                    ci-running) col="$C_BLUE" ;;
                    stacked) col="$C_CYAN" ;;
                    ignored-red) col="$C_RED" ;;
                esac
                if [ "$idx" -eq "$UI_SEL_IDX" ]; then
                    UI_SEL_PR=$num
                    prefix="▸ "
                    col="${col}${C_REV}"
                fi
                if [ "$bucket" = "ignored-red" ]; then
                    if [ -n "$failed_s" ] && [ "$failed_s" != "-" ]; then
                        det="red: $failed_s"
                    else
                        det="red"
                    fi
                elif [ "$bucket" = "stacked" ]; then
                    det=$sreason
                    [ "$det" = "-" ] && det="stacked"
                elif [ "$bucket" = "ci-running" ] && [ "${ctot:-0}" -gt 0 ]; then
                    det="${cdone}/${ctot} checks"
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

ui_run_bg() { # $1=label $2...=subcommand + args; runs in background when bot is stopped
    local label=$1; shift
    local pid
    pid=$(bot_pid)
    if [ -n "$pid" ]; then
        UI_MSG="⚠ Bot is running (pid $pid) — press s to stop it before running $label"
        return 1
    fi
    MERGE_BOT_STDERR_IS_LOG=1 nohup bash "$0" ${SELF_GLOBAL_ARGS[@]+"${SELF_GLOBAL_ARGS[@]}"} "$@" >>"$LOG_FILE" 2>&1 </dev/null &
    UI_MSG="✓ Started $label (pid $!) — watch LOG"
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
            if [ -z "$UI_SEL_PR" ]; then
                UI_MSG="No PR selected"
                return 3
            fi
            ui_run_bg "retry-red #$UI_SEL_PR" retry-red "$UI_SEL_PR" || true
            return 0
            ;;
        R)
            ui_run_bg "retry-red" retry-red || true
            return 0
            ;;
        U)
            ui_run_bg "retry-red --include-unautod" retry-red --include-unautod || true
            return 0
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
    git -C "$work" push --force-with-lease="refs/heads/$branch:$old" "$push_remote" "HEAD:refs/heads/$branch" >>"$LOG_FILE" 2>&1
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

cmd_wait() { # $1=pr [$2=timeout-seconds (default CI_TIMEOUT)] [$3=expected head sha]
    local n=$1
    local timeout=${2:-$CI_TIMEOUT}
    local head=${3:-}
    resolve_repo
    local start_s=$SECONDS
    local deadline=$((SECONDS + timeout))
    local head_seen=0
    local settle_deadline=0 last_wait_sig="" last_wait_log_s=-300 last_dedup_s=$SECONDS
    if [ -n "$head" ]; then
        settle_deadline=$((start_s + PUSH_SETTLE_SECONDS))
    fi
    while :; do
        local j ev act failed mss mergeable pending checks_done rlen head_matches push_lag
        if ! j=$(ghw pr view "$n" --json state,mergeStateStatus,mergeable,autoMergeRequest,statusCheckRollup,headRefOid,labels 2>>"$LOG_FILE"); then
            log "PR $n: gh pr view failed (transient network error?); retrying in 15s"
            sleep 15
            continue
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
        checks_done=$(jq -r '.checks_done // 0' <<<"$ev")
        rlen=$(jq -r '.rollup_len // 0' <<<"$ev")
        failed=$(jq -r .failed <<<"$ev")
        head_matches=$(jq -r .head_matches <<<"$ev")
        if [ -n "$head" ] && [ "$head_matches" = "true" ]; then
            head_seen=1
        fi
        local obs_s=""
        case "$act" in
            merged)
                if [ -n "$head" ]; then
                    obs_s=$((SECONDS - start_s))
                else
                    obs_s=$(jq -r "$JQ_DEFS"'pipeline_wall // empty | floor' <<<"$j" 2>/dev/null || true)
                fi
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
                if [ -n "$head" ]; then
                    obs_s=$((SECONDS - start_s))
                else
                    obs_s=$(jq -r "$JQ_DEFS"'pipeline_wall // empty | floor' <<<"$j" 2>/dev/null || true)
                fi
                [ -n "$obs_s" ] && record_ci_duration "$n" "$obs_s"
                log "PR $n: CI failed on head: $failed"
                jq -nc --argjson pr "$n" --arg failed "$failed" '{pr:$pr, result:"ci-failed", failed:$failed}'
                return "$EXIT_CI_FAILED"
                ;;
            ready-to-merge)
                if verify_queue_label_maintainer "$n"; then
                    if [ -n "$head" ]; then
                        obs_s=$((SECONDS - start_s))
                    else
                        obs_s=$(jq -r "$JQ_DEFS"'pipeline_wall // empty | floor' <<<"$j" 2>/dev/null || true)
                    fi
                    [ -n "$obs_s" ] && record_ci_duration "$n" "$obs_s"
                    if [ "$DRY_RUN" = "1" ]; then
                        log "DRY-RUN: would merge PR $n (up-to-date + green + '$QUEUE_LABEL')"
                        jq -nc --argjson pr "$n" '{pr:$pr, result:"merged"}'
                        return 0
                    fi
                    log "PR $n is up-to-date + green with '$QUEUE_LABEL': merging directly"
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
                if [ "$pending" = "0" ]; then
                    if [ -n "$head" ]; then
                        obs_s=$((SECONDS - start_s))
                    else
                        obs_s=$(jq -r "$JQ_DEFS"'pipeline_wall // empty | floor' <<<"$j" 2>/dev/null || true)
                    fi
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
            chk_str="${checks_done}/${rlen} checks"
        else
            chk_str="waiting for checks"
        fi
        checked_at=$(date +%H:%M:%S)
        if [ "${pending:-0}" -gt 0 ] || [ "${rlen:-0}" -eq 0 ]; then
            set_bot_action --keep-ts "waiting for CI on PR #$n ($chk_str · checked $checked_at)"
        else
            set_bot_action --keep-ts "waiting for merge on PR #$n ($chk_str · checked $checked_at)"
        fi
        wait_sig="$state|$mss|$checks_done/$rlen"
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

FIXER_REASON=""
run_fixer() { # $1=template $2=pr $3=info json; returns 0 when verdict OK
    local template=$1 n=$2 info=$3
    local work verdict prompt cmd arc
    work=$(jq -r .worktree <<<"$info")
    verdict=$(jq -r .verdict_file <<<"$info")
    prompt=$(make_prompt "$template" "$n" "$info")
    cmd="$AGENT_CMD"
    if [ -z "$cmd" ]; then
        command -v vibe >/dev/null 2>&1 || {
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
    if [ -f "$verdict" ] && head -n 1 "$verdict" | grep -q '^OK'; then
        log "PR $n: fixer verdict OK"
        return 0
    fi
    FIXER_REASON="agent exit=$arc"
    if [ -f "$verdict" ]; then FIXER_REASON=$(head -n 1 "$verdict"); fi
    log "PR $n: fixer verdict NONTRIVIAL: $FIXER_REASON"
    return 1
}

comment_nontrivial() { # $1=pr $2=files $3=reason  (markdown on stdout)
    cat <<EOF
🤖 **merge-bot**: I tried to rebase this PR onto \`$BASE_BRANCH\` to unblock
auto-merge, but the rebase conflicts in:

\`\`\`
$2
\`\`\`

The automated conflict resolution judged this **non-trivial** (needs a human
decision): $3

I've **disabled auto-merge** for now. Please rebase onto \`$BASE_BRANCH\`
locally, resolve the conflicts, push, and re-enable auto-merge — the bot will
pick it up again once its CI is green.
EOF
}

comment_ci_failed() { # $1=pr $2=head-sha $3=failed-contexts
    cat <<EOF
🤖 **merge-bot**: I rebased this PR onto \`$BASE_BRANCH\` (\`$2\`) and pushed
to unblock auto-merge, but the required CI failed on the new head:

\`\`\`
$3
\`\`\`

The automated fix attempts did not resolve it. I've **disabled auto-merge**.
Please fix the failures, push, and re-enable auto-merge — the bot will pick it
up again once its CI is green.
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
    if [ "$prc" -ne 0 ]; then
        if [ "$comment_on_fail" = "1" ]; then
            log "PR $n: push failed rc=$prc; commenting + disabling auto-merge"
            body=$(mktemp)
            comment_push_failed "$n" "$prc" >"$body"
            cmd_abort "$n" >/dev/null 2>&1 || true
            cmd_comment "$n" "$body"
            cmd_unauto "$n"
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
    local attempts=0 wout wrc body cinfo
    while :; do
        wrc=0
        local head
        head=$(jq -r '.head // .new_head // ""' <<<"$out")
        set_bot_action "waiting for CI on PR #$n"
        wout=$(cmd_wait "$n" "" "$head") || wrc=$?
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
                set_bot_action "fixing CI on PR #$n (fixer agent, attempt $attempts/$CI_FIX_ATTEMPTS)"
                cinfo=$(ci_fixer_info "$n")
                if run_fixer fix-ci.md "$n" "$cinfo"; then
                    do_push "$n" 1 || return 1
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
                body=$(mktemp)
                comment_ci_failed "$n" "$(jq -r '.head // .new_head // "?"' <<<"$out")" \
                    "$(jq -r .failed <<<"$wout") (fixer outcome: ${FIXER_REASON:-non-trivial})" >"$body"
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
                set_bot_action "resolving conflicts on PR #$n (fixer agent)"
                if run_fixer fix-conflicts.md "$n" "$out"; then
                    :
                else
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
        local comment_on_fail=0
        [ "$rattempts" -ge "$REBASE_ATTEMPTS" ] && comment_on_fail=1
        set_bot_action "pushing PR #$n"
        if ! do_push "$n" "$comment_on_fail"; then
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
    log "merge-bot run: repo=$REPO poll=${POLL_SECONDS}s ci-timeout=${CI_TIMEOUT}s ci-fix-attempts=$CI_FIX_ATTEMPTS dry-run=$DRY_RUN agent=${AGENT_CMD:-<default vibe>}"
    local inflight_timed_out=""
    while :; do
        local dec action pr via_label rc inflight ipr ihead cand_pr cand_head irc
        rotate_log_if_large
        maybe_self_update # re-exec if a newer bot version was pushed to origin/$BASE_BRANCH
        prune_orphaned_worktrees || true
        if is_paused; then
            set_bot_action "paused (press p to resume)"
            while is_paused; do
                sleep 5
                maybe_self_update
            done
            log "merge-bot resuming after pause"
        fi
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
                log "nothing ready (no green+queued PRs); sleeping ${POLL_SECONDS}s"
                set_bot_action "idle (sleeping ${POLL_SECONDS}s)"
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
            rebase)
                pr=$(jq -r .pr <<<"$dec")
                if [ "$via_label" = "true" ]; then
                    if ! verify_queue_label_maintainer "$pr"; then
                        continue
                    fi
                    log "PR $pr is behind and queued via '$QUEUE_LABEL': enabling auto-merge (keeping label until merged)"
                    if ! enable_auto_merge "$pr"; then
                        log "PR $pr: failed to enable auto-merge; skipping for now"
                        continue
                    fi
                fi
                log "picked PR $pr (green+queued but needs rebase; fastest expected CI)"
                local pstart=$SECONDS
                rc=0
                cmd_process "$pr" || rc=$?
                log "PR $pr: process rc=$rc"
                local pdur=$((SECONDS - pstart))
                case $rc in
                    0)
                        remove_queue_label "$pr"
                        record_history "$pr" "merged" "rebase" "$pdur"
                        ;;
                    "$EXIT_CONFLICT") record_history "$pr" "conflict-skipped" "non-trivial" "$pdur" ;;
                    "$EXIT_CI_FAILED") record_history "$pr" "ci-failed" "red-after-fix" "$pdur" ;;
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

cmd_retry_red() { # [--include-unautod] [pr]
    resolve_repo
    acquire_lock
    ensure_clone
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
    local prs noauto item n rc unautod="" to_retry up_to_date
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
    up_to_date=$(jq '[.[] | select(.upToDate)]' <<<"$prs")
    if [ "$(jq length <<<"$up_to_date")" != "0" ]; then
        log "retry-red: already up-to-date red-CI PR(s) need manual CI re-run (skipping): $(jq -r '[.[].number] | join(",")' <<<"$up_to_date")"
    fi
    to_retry=$(jq '[.[] | select(.needsRebase)]' <<<"$prs")
    if [ "$(jq length <<<"$to_retry")" = "0" ]; then
        log "retry-red: nothing to retry (no behind red-CI PRs)"
        return 0
    fi
    log "retry-red: retrying $(jq length <<<"$to_retry") red-CI PR(s): $(jq -r '[.[].number] | join(",")' <<<"$to_retry") — each rebase+push re-triggers CI on the new head"
    for n in $(jq -r '.[].number' <<<"$to_retry"); do
        case " $unautod " in *" $n "*) enable_auto_merge "$n" ;; esac
        rc=0
        cmd_process "$n" || rc=$?
        log "PR $n: retry process rc=$rc"
    done
    return 0
}

# ---------------------------------------------------------------------------
# dependabot watch (repo-agnostic: works for SkipLabs/skip, SkipLabs/skjs, ...)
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
    local url
    url=$(jq -nc --arg body "$body" '{body:$body}' \
        | gha "repos/$REPO/issues/$n/comments" --input - --jq .html_url) || return 1
    log "dependabot: posted review comment on PR $n: $url"
}

dependabot_arm_auto_merge() { # $1=pr — arm auto-merge (--rebase if allowed by repo, else --merge; fallback $QUEUE_LABEL if clean)
    local n=$1 rebase_ok method errfile errtxt
    resolve_repo
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would arm auto-merge on Dependabot PR $n ($REPO)"
        return 0
    fi
    rebase_ok=$(gh_retry repo view "$REPO" --json rebaseMergeAllowed --jq .rebaseMergeAllowed 2>>"$LOG_FILE" || echo "false")
    if [ "$rebase_ok" = "true" ]; then
        method="--rebase"
    else
        method="--merge"
    fi
    errfile=$(mktemp)
    if ghw pr merge "$n" --auto "$method" >"$errfile" 2>&1; then
        rm -f "$errfile"
        log "dependabot: armed auto-merge ($method) on PR $n ($REPO)"
        return 0
    fi
    errtxt=$(cat "$errfile" 2>/dev/null || true)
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

dependabot_already_nudged() { # $1=pr $2=head_oid — rc 0 iff we already nudged this pr:head_oid
    local n=$1 oid=$2 f="$STATE_DIR/dependabot-nudged"
    [ -n "$oid" ] && [ -f "$f" ] || return 1
    grep -Fxq "${n}:${oid}" "$f" 2>/dev/null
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

dependabot_nudge() { # $1=pr [$2=head_oid] — post `@dependabot rebase` (deduped per head_oid)
    local n=$1 oid=${2:-}
    resolve_repo
    if [ -n "$oid" ] && dependabot_already_nudged "$n" "$oid"; then
        log "dependabot: PR $n already nudged for head ${oid:0:8}; skipping duplicate @dependabot rebase"
        return 0
    fi
    if [ "$DRY_RUN" = "1" ]; then
        log "DRY-RUN: would post '@dependabot rebase' on PR $n ($REPO)"
        return 0
    fi
    jq -nc '{body:"@dependabot rebase"}' \
        | gha "repos/$REPO/issues/$n/comments" --input - >/dev/null || return 1
    [ -n "$oid" ] && dependabot_mark_nudged "$n" "$oid"
    log "dependabot: posted '@dependabot rebase' on PR $n ($REPO)"
}

dependabot_run_review() { # $1=pr — run review sub-agent, post review comment, arm auto-merge if TRIVIAL_OK
    local n=$1
    resolve_repo
    ensure_clone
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

cmd_dependabot() { # [scan|new|retry|review <pr> [file]|auto-merge <pr>|nudge <pr>|run]
    local sub=${1:-scan}
    shift || true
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
            fi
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
            ;;
        *)
            die "dependabot: unknown subcommand '$sub' (expected: scan|new|retry|review|auto-merge|nudge|run)"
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
# selftest: exercise the jq classification/estimate/scan/pick logic on fixtures
# ---------------------------------------------------------------------------

cmd_selftest() {
    local fails=0
    check() { # name expected actual
        if [ "$2" = "$3" ]; then
            echo "ok - $1"
        else
            echo "FAIL - $1: expected [$2] got [$3]"
            fails=$((fails + 1))
        fi
    }

    # Fixtures use the skip layout: run them against the DEFAULT heuristic,
    # regardless of any MERGE_BOT_PATH_EST override in the environment.
    local saved_body=$PATH_EST_BODY
    PATH_EST_BODY=$(default_path_est_body)
    build_jq_defs "$PATH_EST_BODY"
    build_jq_programs

    local fx
    fx=$(jq -n '[
      # 0: green + auto-merge + up-to-date (wall 120s) -> ready, wait bucket
      {number: 1, title: "green up-to-date", headRefName: "a", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "CLEAN", mergeable: "MERGEABLE", headRefOid: "aaa",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:02:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:02:00Z"}],
       files: [{path: "skiplang/compiler/src/x.sk"}]},
      # 1: green + auto-merge + BEHIND (wall 600s) -> ready, rebase bucket
      {number: 2, title: "green behind", headRefName: "b", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "bbb",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:10:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:10:00Z"}],
       files: [{path: "README.md"}]},
      # 2: RED CI + auto-merge + BLOCKED -> never considered
      {number: 3, title: "red CI", headRefName: "c", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE", headRefOid: "ccc",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: compiler", state: "FAILURE", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"},
         {__typename: "CheckRun", name: "actionlint", conclusion: "FAILURE", status: "COMPLETED", startedAt: "2026-11-20T10:00:00Z", completedAt: "2026-11-20T10:01:00Z"}],
       files: [{path: ".github/workflows/x.yml"}]},
      # 3: no auto-merge -> never considered
      {number: 4, title: "no auto-merge", headRefName: "d", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: null,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "ddd", statusCheckRollup: [], files: []},
      # 4: draft -> never considered
      {number: 5, title: "draft", headRefName: "e", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: true, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "CLEAN", mergeable: "MERGEABLE", headRefOid: "eee",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}],
       files: []},
      # 5: green + BEHIND, doc-only, wall 300s -> rebase bucket, est 300
      {number: 6, title: "green behind doc-only", headRefName: "f", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "fff",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"}],
       files: [{path: "HACKING.md"}, {path: "www/docs_site/x.md"}]},
      # 6: green + CONFLICTING, compiler paths, wall 1500s -> rebase bucket, est 1500
      {number: 7, title: "green conflicting compiler", headRefName: "g", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BLOCKED", mergeable: "CONFLICTING", headRefOid: "ggg",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:25:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:25:00Z"}],
       files: [{path: "skiplang/compiler/src/pass.sk"}]},
      # 7: fork head WITH "allow edits from maintainers" (maintainerCanModify) -> considered (wall 900s)
      {number: 8, title: "fork with maintainer edits", headRefName: "h", author: {login: "x"},
       headRepositoryOwner: {login: "someone-else"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "hhh",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:15:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:15:00Z"}],
       files: []},
      # 8: skip label -> never considered
      {number: 9, title: "labelled", headRefName: "i", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [{name: "do-not-merge"}], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "iii",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []},
      # 9: pending CI -> not ready yet
      {number: 10, title: "pending CI", headRefName: "j", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "jjj",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "PENDING"}], files: []},
      # 10: est-only fixture, no rollup, doc-only paths -> path heuristic 120
      {number: 11, title: "est doc-only", headRefName: "k", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "kkk", statusCheckRollup: [],
       files: [{path: "HACKING.md"}]},
      # 11: est-only fixture, no rollup, compiler path -> 1500
      {number: 12, title: "est compiler", headRefName: "l", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "lll", statusCheckRollup: [],
       files: [{path: "skiplang/compiler/src/pass.sk"}]},
      # 12: fork head WITHOUT maintainer edits -> never considered
      {number: 13, title: "fork no maintainer edits", headRefName: "m", author: {login: "x"},
       headRepositoryOwner: {login: "someone-else"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: false,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "mmm",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"}],
       files: []}
    ]')

    check "green+auto+up-to-date is considered" \
        "true" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[0]' <<<"$fx")" | jq -r .considered)"
    check "its ciState is green and it is up-to-date" \
        "green/true" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[0]' <<<"$fx")" | jq -r '.ciState + "/" + (.upToDate|tostring)')"
    check "green+auto+BEHIND is considered and needs rebase" \
        "true/true" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[1]' <<<"$fx")" | jq -r '(.considered|tostring) + "/" + (.needsRebase|tostring)')"
    check "red CI is not considered (even with auto-merge)" \
        "red/false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[2]' <<<"$fx")" | jq -r '.ciState + "/" + (.considered|tostring)')"
    check "red CI names failed checks" \
        '["ci/circleci: compiler","actionlint"]' "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[2]' <<<"$fx")" | jq -c .failed_checks)"
    check "no auto-merge is not considered" \
        "false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[3]' <<<"$fx")" | jq -r .considered)"
    check "draft is not considered" \
        "false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[4]' <<<"$fx")" | jq -r .considered)"
    check "pending CI is not ready yet" \
        "pending/false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[9]' <<<"$fx")" | jq -r '.ciState + "/" + (.considered|tostring)')"

    check "est: last pipeline wall (120s)" \
        "120" "$(jq "$JQ_EST" <<<"$(jq '.[0]' <<<"$fx")")"
    check "est: last pipeline wall (600s)" \
        "600" "$(jq "$JQ_EST" <<<"$(jq '.[1]' <<<"$fx")")"
    check "est: doc-only heuristic" \
        "60" "$(jq "$JQ_EST" <<<"$(jq '.[10]' <<<"$fx")")"
    check "est: compiler heuristic" \
        "1500" "$(jq "$JQ_EST" <<<"$(jq '.[11]' <<<"$fx")")"
    check "est: skargo / sql / skipruntime-ts / bin heuristics" \
        "1500/240/360/120" "$(
            printf '%s/%s/%s/%s' \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/skargo/src/main.sk"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"sql/Makefile"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skipruntime-ts/Makefile"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"bin/merge-bot.sh"}]}')"
        )"
    check "est: multi-StatusContext CircleCI wall time (startedAt span)" \
        "104" "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-10T10:00:00Z"},{"__typename":"StatusContext","context":"ci/circleci: ci/all-checks","state":"SUCCESS","startedAt":"2026-12-10T10:01:44Z"}],"files":[{"path":"bin/merge-bot.sh"}]}')"
    check "est: ignores SKIPPED CheckRun fired later on label (e.g. docker-publish dispatch)" \
        "112" "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-11T11:11:05Z"},{"__typename":"StatusContext","context":"ci/circleci: ci/all-checks","state":"SUCCESS","startedAt":"2026-12-11T11:12:57Z"},{"__typename":"CheckRun","name":"dispatch","conclusion":"SKIPPED","startedAt":"2026-12-11T11:35:10Z","completedAt":"2026-12-11T11:35:09Z"}],"files":[{"path":"bin/merge-bot.sh"}]}')"
    check "est: ignores partial pipeline_wall while CI is pending (falls back to observedCiSeconds then path_est)" \
        "840/1500" "$(
            printf '%s/%s' \
                "$(jq "$JQ_EST" <<<'{"observedCiSeconds":840,"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-11T11:00:00Z"},{"__typename":"StatusContext","context":"ci/circleci: compiler","state":"PENDING","startedAt":"2026-12-11T11:00:10Z"}],"files":[{"path":"skiplang/compiler/src/foo.sk"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-11T11:00:00Z"},{"__typename":"StatusContext","context":"ci/circleci: compiler","state":"PENDING","startedAt":"2026-12-11T11:00:10Z"}],"files":[{"path":"skiplang/compiler/src/foo.sk"}]}')"
        )"
    check "est: uses observedCiSeconds when pipeline_wall is 0 (single-StatusContext repo like skjs)" \
        "275" "$(jq "$JQ_EST" <<<'{"observedCiSeconds":275,"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS","startedAt":"2026-12-11T11:00:00Z"}],"files":[{"path":"src/index.ts"}]}')"
    local obs_td obs_saved_state
    obs_td=$(mktemp -d)
    obs_saved_state=$STATE_DIR
    STATE_DIR=$obs_td
    record_ci_duration 42 15
    record_ci_duration 43 245
    check "observed-ci: records >=30s durations and attaches observedCiSeconds" \
        "null/245" "$(printf '[{"number":42},{"number":43}]' | attach_observed_ci | jq -r '(.[0].observedCiSeconds|tostring) + "/" + (.[1].observedCiSeconds|tostring)')"
    STATE_DIR=$obs_saved_state
    rm -rf "$obs_td"

    local scan
    scan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_SCAN" <<<"$fx")
    check "scan keeps green+auto-merge PRs incl. forks with maintainer edits (red/no-auto/draft/labelled/pending/fork-no-mcm dropped)" \
        "[1,6,2,8,7]" "$(jq -c '[.[].number]' <<<"$scan")"
    check "scan sorts up-to-date first, then fastest expected CI (300s #6, 600s #2, 900s fork #8, 1500s #7)" \
        "[1,6,2,8,7]" "$(jq -c '[.[].number]' <<<"$scan")"
    check "scan marks the wait vs rebase buckets" \
        "[true,false,false,false,false]" "$(jq -c '[.[].upToDate]' <<<"$scan")"
    check "scan flags the fork PR and its head repo url" \
        "true|https://github.com/someone-else/skip.git" \
        "$(jq -r '[.[] | select(.number == 8) | (.fork|tostring) + "|" + .headRepoUrl] | .[0]' <<<"$scan")"
    check "fork PR without maintainer edits is never considered" \
        "[]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$(jq '[.[12]]' <<<"$fx")" | jq -c .)"

    # stacked PR detection: non-main base or "Stacked on #N" where #N is open -> deferred;
    # "Stacked on #999" where #999 is not open (already merged) -> eligible
    local fx_stacked
    fx_stacked=$(jq '. + [
      {number: 20, title: "stacked by base", baseRefName: "b", headRefName: "s1", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "CLEAN", mergeable: "MERGEABLE", headRefOid: "s20",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []},
      {number: 21, title: "stacked on open #2", baseRefName: "main", headRefName: "s2", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "s21",
       body: "Stacked on #2 (parent still open).",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []},
      {number: 22, title: "stacked on merged #999", baseRefName: "main", headRefName: "s3", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "s22",
       body: "Stacked on #999 (already merged).",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []}
    ]' <<<"$fx")
    check "scan defers stacked PRs (non-main base #20 and open parent #21) but keeps #22 whose parent #999 merged" \
        "[1,6,2,22,8,7]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_SCAN" <<<"$fx_stacked" | jq -c '[.[].number]')"

    # merge-queue label: PRs without autoMergeRequest but with merge-queue label are considered
    local fx_qlabel qscan
    fx_qlabel='[
      {"number": 40, "title": "label clean", "baseRefName": "main", "headRefName": "q40",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q40",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []},
      {"number": 41, "title": "label behind", "baseRefName": "main", "headRefName": "q41",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "BEHIND", "mergeable": "MERGEABLE", "headRefOid": "q41",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []},
      {"number": 42, "title": "label stacked on #40", "baseRefName": "q40", "headRefName": "q42",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q42",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []}
    ]'
    qscan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_qlabel")
    check "queue label: scan includes clean #40 and behind #41, defers stacked #42" \
        "[40,41]" "$(jq -c '[.[].number]' <<<"$qscan")"
    check "queue label: pick flags viaLabel on up-to-date PR (#40)" \
        '{"action":"wait","pr":40,"viaLabel":true}' "$(jq -c "$JQ_PICK" <<<"$qscan")"
    local fx_qmulti qmulti_scan
    fx_qmulti=$(jq '. + [
      {"number": 43, "title": "clean compiler label (1500s)", "baseRefName": "main", "headRefName": "q43", "body": "",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q43",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}],
       "files": [{"path": "skiplang/compiler/src/foo.sk"}]},
      {"number": 44, "title": "clean docs label (60s)", "baseRefName": "main", "headRefName": "q44", "body": "",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q44",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}],
       "files": [{"path": "README.md"}]}
    ]' <<<"$fx_qlabel")
    qmulti_scan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_qmulti")
    check "queue label: pick prefers longest expected CI among up-to-date green PRs (#43 1500s over #40 600s and #44 60s)" \
        '{"action":"wait","pr":43,"viaLabel":true}' "$(jq -c "$JQ_PICK" <<<"$qmulti_scan")"
    check "queue label: pick flags viaLabel on behind PR (#41)" \
        '{"action":"rebase","pr":41,"est":600,"viaLabel":true}' "$(jq -c "$JQ_PICK" <<<"$(jq 'map(select(.number != 40))' <<<"$qscan")")"
    check "queue label: board shows clean #40, behind #41, and stacked #42" \
        "40:wait-merge,41:rebase,42:stacked" "$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx_qlabel" | jq -r '[.[] | "\(.number):\(.bucket)"] | sort | join(",")')"

    check "pick: up-to-date green PR wins (wait for merge before any rebase)" \
        '{"action":"wait","pr":1}' "$(jq -c "$JQ_PICK" <<<"$scan")"
    check "pick: without up-to-date PRs, fastest expected CI rebase first" \
        '{"action":"rebase","pr":6,"est":300}' "$(jq -c "$JQ_PICK" <<<"$(jq 'map(select(.number != 1))' <<<"$scan")")"
    check "pick: nothing ready -> idle" \
        '{"action":"idle"}' "$(jq -c "$JQ_PICK" <<<"[]")"

    # startup in-flight guard: only auto-merge + up-to-date + pending CI PRs
    local fx_inflight
    fx_inflight=$(jq '. + [
      {number: 30, title: "in-flight up-to-date pending", baseRefName: "main", headRefName: "f30",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}], files: []},
      {number: 31, title: "pending without auto-merge", baseRefName: "main", headRefName: "f31",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: null, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}], files: []},
      {number: 32, title: "pending on non-main base", baseRefName: "feat/other", headRefName: "f32",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}], files: []},
      {number: 33, title: "red and still running", baseRefName: "main", headRefName: "f33",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: lint", state: "FAILURE"},
         {__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}
       ], files: []}
    ]' <<<"$fx")
    check "inflight: selects only auto-merge + up-to-date + non-red pending CI PR (#30, ignoring BEHIND #10 / no-auto #31 / non-main #32 / red+running #33)" \
        "[30]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_INFLIGHT" <<<"$fx_inflight" | jq -c '[.[].number]')"
    local fx_racing
    fx_racing=$(jq '. + [
      {number: 34, title: "racing compiler (1500s)", baseRefName: "main", headRefName: "f34",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}],
       files: [{path: "skiplang/compiler/src/foo.sk"}]},
      {number: 35, title: "racing docs (60s)", baseRefName: "main", headRefName: "f35",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}],
       files: [{path: "README.md"}]}
    ]' <<<"$fx_inflight")
    check "inflight: sorts multiple racing PRs by longest expected CI first (#34 1500s, #30 600s, #35 60s)" \
        "[34,30,35]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_INFLIGHT" <<<"$fx_racing" | jq -c '[.[].number]')"

    # wait evaluation: post-push lag guards against stale DIRTY / stale CI failure
    local w_old_dirty w_new_dirty w_old_fail w_new_fail w_new_behind w_merged
    w_old_dirty='{"state":"OPEN","mergeStateStatus":"DIRTY","mergeable":"CONFLICTING","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"oldsha","statusCheckRollup":[]}'
    w_new_dirty='{"state":"OPEN","mergeStateStatus":"DIRTY","mergeable":"CONFLICTING","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"newsha","statusCheckRollup":[]}'
    w_old_fail='{"state":"OPEN","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"oldsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"FAILURE"}]}'
    w_new_fail='{"state":"OPEN","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"FAILURE"}]}'
    w_new_behind='{"state":"OPEN","mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}]}'
    w_merged='{"state":"MERGED","mergeStateStatus":"UNKNOWN","mergeable":"UNKNOWN","autoMergeRequest":null,"headRefOid":"newsha","statusCheckRollup":[]}'
    check "wait-eval: ignores old head DIRTY before new headRefOid appears" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_old_dirty")"
    check "wait-eval: ignores old head CI failure before new headRefOid appears" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_old_fail")"
    check "wait-eval: suppresses DIRTY during post-push settle window" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_new_dirty")"
    check "wait-eval: reports stale on DIRTY once settle window expires" \
        "stale" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_new_dirty")"
    check "wait-eval: suppresses CI failure during post-push settle window" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_new_fail")"
    check "wait-eval: reports ci-failed once settle window expires" \
        "ci-failed" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_new_fail")"
    check "wait-eval: reports stale on BEHIND with completed rollup after settle" \
        "stale" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_new_behind")"
    check "wait-eval: reports merged immediately even during settle window" \
        "merged" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_merged")"
    check "wait-eval: if head was already seen and later force-pushed dirty, reports stale" \
        "stale" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_old_dirty")"
    local w_qlabel w_qclean w_auto_clean
    w_qlabel='{"state":"OPEN","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":null,"labels":[{"name":"merge-queue"}],"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"PENDING"}]}'
    w_qclean='{"state":"OPEN","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","autoMergeRequest":null,"labels":[{"name":"merge-queue"}],"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}]}'
    w_auto_clean='{"state":"OPEN","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"labels":[],"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}]}'
    check "wait-eval: PR queued via merge-queue label (no autoMergeRequest) stays in wait while CI pending" \
        "wait" "$(jq -r --arg head "" --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_qlabel")"
    check "wait-eval: up-to-date CLEAN green PR with merge-queue label triggers ready-to-merge after settle" \
        "ready-to-merge/wait/wait" "$(
            printf '%s/%s/%s' \
                "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_qclean")" \
                "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_qclean")" \
                "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_auto_clean")"
        )"
    check "pick: up-to-date green PR with both auto-merge and merge-queue label flags hasQueueLabel for direct merge" \
        '{"action":"wait","pr":50,"hasQueueLabel":true}' \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<'[{"number":50,"title":"both auto and label","baseRefName":"main","headRefName":"b50","author":{"login":"x"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[{"name":"merge-queue"}],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","headRefOid":"h50","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}],"files":[]}]' | jq -c "$JQ_PICK")"

    check "scan-red keeps only red-CI auto-merge PRs (fixture #3)" \
        "[3]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_SCAN_RED" <<<"$fx" | jq -c '[.[].number]')"
    check "scan-red marks the failing checks" \
        '["ci/circleci: compiler","actionlint"]' "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN_RED" <<<"$fx" | jq -c '.[0].failed_checks')"
    check "scan-red-noauto also selects red PRs without auto-merge" \
        "[99]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN_RED_NOAUTO" <<<"$(jq '. + [{number: 99, title: "red no-auto", headRefName: "x", headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: null, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE", statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "FAILURE"}], files: []}]' <<<"$fx")" | jq -c '[.[].number]')"

    check "board: buckets (rebase first by est, then wait-merge, ci-running, ignored-red)" \
        "6,13,2,9,8,7,1,11,10,12,3|rebase,rebase,rebase,rebase,rebase,rebase,wait-merge,ci-running,ci-running,ci-running,ignored-red" \
        "$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx" | jq -r '[.[] | {n: .number, b: .bucket}] | ([.[].n] | join(",")) + "|" + ([.[].b] | join(","))')"
    check "board: stacked PRs land in dedicated stacked bucket with parent reason" \
        "20:stacked:base=#2,21:stacked:stacked-on=#2,22:rebase:" \
        "$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx_stacked" | jq -r '[.[] | select(.number >= 20) | "\(.number):\(.bucket):\(.stackedReason // "")"] | sort | join(",")')"

    # MERGE_BOT_PATH_EST override: rebuild with a custom path_est body, check
    # it is honored, then restore the environment-derived defs.
    # shellcheck disable=SC2016 # single quotes intentional: jq program, not shell
    build_jq_defs 'if ($p | all(test("\\.md$"))) then 111 else 222 end'
    build_jq_programs
    check "est: MERGE_BOT_PATH_EST override honored (doc-only -> 111)" \
        "111" "$(jq "$JQ_EST" <<<"$(jq '.[10]' <<<"$fx")")"
    check "est: MERGE_BOT_PATH_EST override honored (non-doc -> 222)" \
        "222" "$(jq "$JQ_EST" <<<"$(jq '.[11]' <<<"$fx")")"
    PATH_EST_BODY=$saved_body
    build_jq_defs "$PATH_EST_BODY"
    build_jq_programs

    # Skargo.toml version fast-path: unit tests on synthetic conflicted files
    local tdir g
    tdir=$(mktemp -d)
    LOG_FILE="$tdir/selftest.log"
    # the e2e rebases below continue rebases (new commits): CI containers have
    # no git identity configured, so provide one for the selftest
    export GIT_AUTHOR_NAME=selftest GIT_AUTHOR_EMAIL=selftest@t
    export GIT_COMMITTER_NAME=selftest GIT_COMMITTER_EMAIL=selftest@t
    cat >"$tdir/Skargo.toml" <<'EOF'
[package]
name = "foo"
<<<<<<< HEAD
version = "1.2.0"
=======
version = "1.10.0"
>>>>>>> feat
EOF
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: version-only conflict resolved to higher semver (numeric, not lexical)" \
            "1.10.0" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/Skargo.toml")"
    else
        check "fastpath: version-only conflict resolved to higher semver (numeric, not lexical)" "resolved" "rejected"
    fi
    cat >"$tdir/Skargo.toml" <<'EOF'
[package]
<<<<<<< HEAD
name = "a"
=======
name = "b"
>>>>>>> feat
EOF
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: non-version conflict is rejected" "rejected" "resolved"
    else
        check "fastpath: non-version conflict is rejected" "rejected" "rejected"
    fi
    check "fastpath: rejected file left untouched" "1" "$(grep -c '^<<<<<<<' "$tdir/Skargo.toml")"

    # diff3/zdiff3 conflict markers (with ||||||| base section)
    cat >"$tdir/Skargo.toml" <<'EOF'
[package]
name = "foo"
<<<<<<< HEAD
version = "1.2.0"
||||||| parent of feat
version = "1.1.0"
=======
version = "1.3.0"
>>>>>>> feat
EOF
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: diff3 conflict markers resolved cleanly" \
            "1.3.0" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/Skargo.toml")"
    else
        check "fastpath: diff3 conflict markers resolved cleanly" "resolved" "rejected"
    fi

    # file without conflict markers (e.g. modify/delete) must be rejected
    printf '[package]\nname = "foo"\nversion = "1.0.0"\n' >"$tdir/Skargo.toml"
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: file with no conflict markers is rejected" "rejected" "resolved"
    else
        check "fastpath: file with no conflict markers is rejected" "rejected" "rejected"
    fi

    # end-to-end: rebase conflicting only on Skargo.toml version -> completes
    g="git -c user.email=t@t -c user.name=t -c commit.gpgsign=false"
    mkdir -p "$tdir/repo"
    git -C "$tdir/repo" init -q -b main
    printf '[package]\nname = "x"\nversion = "1.0.0"\n' >"$tdir/repo/Skargo.toml"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm base
    $g -C "$tdir/repo" checkout -qb feat
    printf '[package]\nname = "x"\nversion = "1.2.0"\n' >"$tdir/repo/Skargo.toml"
    $g -C "$tdir/repo" commit -qam bump-feat
    $g -C "$tdir/repo" checkout -q main
    printf '[package]\nname = "x"\nversion = "1.1.0"\n' >"$tdir/repo/Skargo.toml"
    $g -C "$tdir/repo" commit -qam bump-main
    $g -C "$tdir/repo" checkout -q feat
    $g -C "$tdir/repo" rebase main >/dev/null 2>&1 || true # stops on the version conflict
    if try_skargo_version_fastpath "$tdir/repo"; then
        check "fastpath: e2e rebase completed with higher version" \
            "1.2.0" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/repo/Skargo.toml")"
    else
        check "fastpath: e2e rebase completed with higher version" "completed" "failed"
    fi
    # end-to-end bump-kind: base 1.0.0, main bumps minor (1.1.0), PR bumps patch
    # (1.0.1) -> the PR's patch bump is applied on top of main's version (1.1.1),
    # not dropped by a plain "higher wins" (which would give 1.1.0)
    mkdir -p "$tdir/repo2"
    git -C "$tdir/repo2" init -q -b main
    printf '[package]\nname = "x"\nversion = "1.0.0"\n' >"$tdir/repo2/Skargo.toml"
    $g -C "$tdir/repo2" add . && $g -C "$tdir/repo2" commit -qm base
    $g -C "$tdir/repo2" checkout -qb feat
    printf '[package]\nname = "x"\nversion = "1.0.1"\n' >"$tdir/repo2/Skargo.toml"
    $g -C "$tdir/repo2" commit -qam bump-feat-patch
    $g -C "$tdir/repo2" checkout -q main
    printf '[package]\nname = "x"\nversion = "1.1.0"\n' >"$tdir/repo2/Skargo.toml"
    $g -C "$tdir/repo2" commit -qam bump-main-minor
    $g -C "$tdir/repo2" checkout -q feat
    $g -C "$tdir/repo2" rebase main >/dev/null 2>&1 || true
    if try_skargo_version_fastpath "$tdir/repo2"; then
        check "fastpath: PR's bump kind applied on top of main's version (patch over minor -> 1.1.1)" \
            "1.1.1" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/repo2/Skargo.toml")"
        check "fastpath: version-bump-only commit is preserved (not skipped)" \
            "1" "$(git -C "$tdir/repo2" rev-list --count main..HEAD)"
    else
        check "fastpath: PR's bump kind applied on top of main's version (patch over minor -> 1.1.1)" "completed" "failed"
    fi
    # end-to-end stacked PR after parent merged with bumped Skargo.toml (#1911 scenario):
    # parent added a.sk + bumped 1.0.0->1.0.1; child stacked on parent added b.sk + 1.0.1->1.0.2;
    # main moved to 1.0.1, then parent was rebased onto main (a.sk + 1.0.1->1.0.2) and merged;
    # rebasing child onto main must skip parent's already-landed commit instead of creating a
    # phantom 1-line Skargo.toml bump commit, leaving 1 commit and version 1.0.3 (not 1.0.4).
    mkdir -p "$tdir/repo3"
    git -C "$tdir/repo3" init -q -b main
    printf '[package]\nname = "x"\nversion = "1.0.0"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm base
    $g -C "$tdir/repo3" checkout -qb parent
    printf 'a\n' >"$tdir/repo3/a.sk"
    printf '[package]\nname = "x"\nversion = "1.0.1"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm parent-commit
    $g -C "$tdir/repo3" checkout -qb child
    printf 'b\n' >"$tdir/repo3/b.sk"
    printf '[package]\nname = "x"\nversion = "1.0.2"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm child-commit
    # main advances to 1.0.2, and parent is rebased onto main (1.0.2->1.0.3) + merged
    $g -C "$tdir/repo3" checkout -q main
    printf 'other\n' >"$tdir/repo3/other.sk"
    printf '[package]\nname = "x"\nversion = "1.0.2"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm other-pr
    printf 'a\n' >"$tdir/repo3/a.sk"
    printf '[package]\nname = "x"\nversion = "1.0.3"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm parent-commit-rebased
    # now rebase child onto main
    $g -C "$tdir/repo3" checkout -q child
    $g -C "$tdir/repo3" rebase main >/dev/null 2>&1 || true
    if try_skargo_version_fastpath "$tdir/repo3"; then
        check "fastpath: stacked PR skips already-landed parent commit (1 commit, not 2)" \
            "1" "$(git -C "$tdir/repo3" rev-list --count main..HEAD)"
        check "fastpath: stacked PR bumps Skargo.toml once (1.0.4, not 1.0.5)" \
            "1.0.4" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/repo3/Skargo.toml")"
        check "fastpath: stacked PR keeps parent+child files intact" \
            "a/b" "$(cat "$tdir/repo3/a.sk")/$(cat "$tdir/repo3/b.sk")"
    else
        check "fastpath: stacked PR skips already-landed parent commit (1 commit, not 2)" "completed" "failed"
    fi
    # end-to-end negative: conflict on a non-Skargo.toml file -> not touched
    git -C "$tdir/repo" rebase --abort 2>/dev/null || true
    $g -C "$tdir/repo" checkout -q main
    printf 'base\n' >"$tdir/repo/README.md"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm readme-base
    $g -C "$tdir/repo" checkout -q feat
    printf 'feat\n' >"$tdir/repo/README.md"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm readme-feat
    $g -C "$tdir/repo" checkout -q main
    printf 'main\n' >"$tdir/repo/README.md"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm readme-main
    $g -C "$tdir/repo" checkout -q feat
    $g -C "$tdir/repo" rebase main >/dev/null 2>&1 || true
    if try_skargo_version_fastpath "$tdir/repo"; then
        check "fastpath: non-Skargo conflict left for the fixer" "left" "resolved"
    else
        check "fastpath: non-Skargo conflict left for the fixer" "left" "left"
    fi
    git -C "$tdir/repo" rebase --abort 2>/dev/null || true
    rm -rf "$tdir"

    # TUI helpers (ASCII dash char: locale-independent — in the C locale bash
    # counts string length in bytes and multibyte box chars would break)
    check "tui_fmt_dur formats seconds/minutes/hours" "45s/2m/1m44s/1h05m" \
        "$(tui_fmt_dur 45)/$(tui_fmt_dur 120)/$(tui_fmt_dur 104)/$(tui_fmt_dur 3900)"
    check "tui_fit truncates" "hel" "$(tui_fit "hello" 3)"
    check "tui_fit pads" "hi  " "$(tui_fit "hi" 4)"
    check "tui_fit exact" "abc" "$(tui_fit "abc" 3)"
    check "tui_fit expands tabs so lines never wrap" "a  b  " "$(tui_fit $'a\tb' 6)"
    check "tui_fit strips CR and flattens LF" "ab c  " "$(tui_fit $'a\rb\nc' 6)"
    check "tui_hline width (chars)" "20" "$(tui_hline '+' ' Q ' '+' 20 '-' | wc -m | tr -d ' ')"
    check "tui_hline corners" "+- Q  -------+" "$(tui_hline '+' ' Q ' '+' 14 '-')"
    local ell_exp="hello w…" ell_probe="…"
    [ "${#ell_probe}" -gt 1 ] && ell_exp="hello..."
    check "tui_ellipsize: keeps short strings and adds ellipsis when truncated" "hi/${ell_exp}" \
        "$(tui_ellipsize "hi" 8)/$(tui_ellipsize "hello world" 8)"
    tui_wrap "alpha beta gamma delta" 12 "  "
    check "tui_wrap: word-breaks with continuation indent" "alpha beta|  gamma|  delta" \
        "$(IFS='|'; printf '%s' "${TUI_WRAPPED[*]}")"
    tui_wrap "    superlongunbrokentoken" 10 "  "
    check "tui_wrap: hard-breaks indented unbroken token without looping" "    superl|  ongunbro|  kentoken" \
        "$(IFS='|'; printf '%s' "${TUI_WRAPPED[*]}")"
    local td_wrap_out
    td_wrap_out=$(COLUMNS=60 LINES=20 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["[2026-12-11T12:54:06Z] very long log message that definitely exceeds fifty six columns and ends with SENTINEL_TAIL"]}' 5 </dev/null)
    check "tui_fmt_log_line: shortens ISO UTC timestamps to [HH:MM:SS]" "[12:54:06] hi|plain" \
        "$(tui_fmt_log_line "[2026-12-11T12:54:06Z] hi")|$(tui_fmt_log_line "plain")"
    check "tui_draw: wraps long LOG lines and shortens timestamps instead of truncating" "1/1/1" \
        "$(grep -c '\[12:54:06\] very long log' <<<"$td_wrap_out")/$(grep -c 'SENTINEL_TAIL' <<<"$td_wrap_out")/$(grep -vc '2026-12-11T12:54:06Z' <<<"$td_wrap_out" | awk '{print ($1 > 0) ? 1 : 0}')"
    local td_narrow_json td_narrow_80 td_narrow_68
    td_narrow_json='{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[{"number":99,"bucket":"ignored-red","est":120,"mss":"BEHIND","hasAuto":true,"hasLabel":true,"failed":["ci/circleci: super-long-failing-check-name-that-would-starve-titles"],"title":"very long pull request title ending with TITLE_TAIL_OK"}],"work":[],"log":[]}'
    td_narrow_80=$(COLUMNS=80 LINES=24 tui_draw "$td_narrow_json" 5 </dev/null)
    td_narrow_68=$(COLUMNS=68 LINES=24 tui_draw "$td_narrow_json" 5 </dev/null)
    check "tui_draw: hides VIA at 80 cols, hides VIA+STATUS at 68 cols, and wraps full PR title" "0/1/0/1" \
        "$(grep -c '  VIA  ' <<<"$td_narrow_80")/$(grep -c 'STATUS' <<<"$td_narrow_80")/$(grep -c 'STATUS' <<<"$td_narrow_68")/$(grep -c 'TITLE_TAIL_OK' <<<"$td_narrow_68")"
    local tf140 tf80 tf45
    tf140=$(tui_footer 5 140)
    tf80=$(tui_footer 5 80)
    tf45=$(tui_footer 5 45)
    check "tui_footer: adapts cleanly to terminal width without overflowing" "1/1/1/1" \
        "$(( ${#tf140} <= 136 ))/$(( ${#tf80} <= 76 ))/$(( ${#tf45} <= 41 ))/$(grep -c 'q:quit' <<<"$tf45")"

    # tui_size: returns 0 under set -e for normal sizes and clamps tiny sizes
    local ts_rc=0
    COLUMNS=100 LINES=24 tui_size </dev/null || ts_rc=$?
    check "tui_size: normal terminal succeeds under set -e" "0/100/24" "$ts_rc/$TUI_W/$TUI_H"
    ts_rc=0
    COLUMNS=20 LINES=5 tui_size </dev/null || ts_rc=$?
    check "tui_size: clamps tiny terminal to 40x10" "0/40/10" "$ts_rc/$TUI_W/$TUI_H"

    # tui_draw + tui_dispatch_key: selection, status bar, and help overlay
    local td_json td_out td_rc
    td_json='{"now":"2026-12-09T00:00:00Z","repo":"SkipLabs/skip","alive":"not running","state_dir":"/tmp","decision":{"action":"rebase","pr":10,"est":120},"dash":[{"number":10,"bucket":"rebase","est":120,"mss":"BEHIND","hasAuto":true,"hasLabel":false,"title":"first"},{"number":11,"bucket":"wait-merge","est":60,"mss":"CLEAN","hasAuto":false,"hasLabel":true,"viaLabel":true,"title":"second"},{"number":12,"bucket":"ignored-red","est":900,"mss":"DIRTY","hasAuto":true,"hasLabel":true,"failed":["ci/circleci: compiler-tests","actionlint"],"title":"broken"}],"work":[],"log":[]}'
    UI_SEL_IDX=0 UI_HELP=0 UI_MSG="hello"
    td_out=$(COLUMNS=120 LINES=24 tui_draw "$td_json" 5 </dev/null)
    check "tui_draw: renders selected marker on first row" "1" "$(grep -c '▸ #10' <<<"$td_out")"
    check "tui_draw: renders PR title when stackedReason is empty" "1" "$(grep -c 'first' <<<"$td_out")"
    check "tui_draw: aligns queue columns with header (incl. VIA)" "1" "$(grep -c 'PR.*BUCKET.*VIA.*DETAIL.*STATUS.*TITLE' <<<"$td_out")"
    check "tui_draw: shows queue source (auto/label/auto+lbl) and failing check name" "1/1/1" \
        "$(grep -c '#10.*auto.*est=2m' <<<"$td_out")/$(grep -c '#11.*label.*est=1m' <<<"$td_out")/$(grep -c '#12.*auto+lbl.*red: compiler-tests +1' <<<"$td_out")"
    check "tui_draw: shows queue PR count and active est total in header" "1" \
        "$(grep -c 'QUEUE (3 PRs · ~3m est)' <<<"$td_out")"
    check "tui_draw: renders status message" "1" "$(grep -c 'hello' <<<"$td_out")"
    check "tui_draw: hides IN-FLIGHT WORKTREES when empty" "0" "$(grep -c 'IN-FLIGHT WORKTREES' <<<"$td_out")"
    local td_wt_out
    td_wt_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","now_local":"14:32:05","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[{"name":"pr-42","head":"abc1234","branch":"feat","dirty":"no"}],"log":[]}' 5 </dev/null)
    check "tui_draw: shows local clock in header and IN-FLIGHT WORKTREES when non-empty" "1/1/1" \
        "$(grep -c '14:32:05' <<<"$td_wt_out")/$(grep -c 'IN-FLIGHT WORKTREES' <<<"$td_wt_out")/$(grep -c 'pr-42  head=abc1234' <<<"$td_wt_out")"
    local td_inf td_inf_out
    td_inf='{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","current_action":"waiting for CI on PR #2066","current_action_elapsed_s":372,"state_dir":"/tmp","decision":{"action":"wait-inflight","pr":2066,"count":2,"next":{"action":"rebase","pr":2055,"est":120}},"racing":[{"number":2066,"mergeStateStatus":"BLOCKED","checksDone":14,"checksTotal":22,"title":"first racer"},{"number":2068,"mergeStateStatus":"BLOCKED","checksDone":3,"checksTotal":5,"title":"second racer"}],"dash":[{"number":2066,"bucket":"ci-running","est":900,"mss":"BLOCKED","checksDone":14,"checksTotal":22,"title":"first racer"},{"number":2055,"bucket":"rebase","est":120,"mss":"BEHIND","title":"queued next"}],"work":[],"log":[]}'
    td_inf_out=$(COLUMNS=120 LINES=24 tui_draw "$td_inf" 5 </dev/null)
    check "tui_draw: renders current action with elapsed time" "1" "$(grep -c '▶ current: waiting for CI on PR #2066 (6m12s)' <<<"$td_inf_out")"
    check "tui_draw: waiting for CI shows next=waiting for merge then queued PR, and excludes active PR from QUEUE" "1/0/1" \
        "$(grep -c 'next:    waiting for merge on PR #2066 · then REBASE #2055 (est 2m)' <<<"$td_inf_out")/$(grep -c '#2066.*ci-running' <<<"$td_inf_out")/$(grep -c 'QUEUE (1 PR · ~2m est)' <<<"$td_inf_out")"
    check "tui_draw: renders RACING with check progress for both racers" "1/1/1" "$(grep -c 'RACING (up-to-date' <<<"$td_inf_out")/$(grep -c '#2066.*14/22 checks.*first racer' <<<"$td_inf_out")/$(grep -c '#2068.*3/5 checks.*second racer' <<<"$td_inf_out")"
    local td_fix_out td_mrg_out td_idle_inf_out
    td_fix_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","current_action":"fixing CI on PR #2126 (fixer agent, attempt 1/2)","current_action_elapsed_s":45,"decision":{"action":"idle"},"dash":[{"number":2126,"bucket":"ignored-red","est":120,"mss":"BLOCKED","title":"being fixed"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: fixing CI shows next=waiting for CI and excludes active PR from QUEUE" "1/0" \
        "$(grep -c 'next:    waiting for CI on PR #2126' <<<"$td_fix_out")/$(grep -c '#2126.*ignored-red' <<<"$td_fix_out")"
    td_mrg_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","current_action":"waiting for merge on PR #2126","decision":{"action":"rebase","pr":2055,"est":120},"dash":[{"number":2126,"bucket":"wait-merge","est":60,"mss":"CLEAN","title":"merging now"},{"number":2055,"bucket":"rebase","est":120,"mss":"BEHIND","title":"next pr"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: waiting for merge shows next queued PR and excludes active PR from QUEUE" "1/0/1" \
        "$(grep -c 'next:    REBASE #2055 (est 2m)' <<<"$td_mrg_out")/$(grep -c '#2126.*wait-merge' <<<"$td_mrg_out")/$(grep -c '#2055.*rebase' <<<"$td_mrg_out")"
    td_idle_inf_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"not running","decision":{"action":"wait-inflight","pr":2066,"count":2,"next":{"action":"rebase","pr":2055,"est":120}},"racing":[{"number":2066,"mergeStateStatus":"BLOCKED","checksDone":14,"checksTotal":22,"title":"first racer"},{"number":2068,"mergeStateStatus":"BLOCKED","checksDone":3,"checksTotal":5,"title":"second racer"}],"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: when stopped, wait-inflight shows racing count and next est" "1" \
        "$(grep -c 'next:    wait on 2 racing PRs (up-to-date + CI running) · then REBASE #2055 (est 2m)' <<<"$td_idle_inf_out")"
    local td_one_racer_out
    td_one_racer_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"wait-inflight","pr":2066,"count":1,"next":{"action":"idle"}},"racing":[{"number":2066,"mergeStateStatus":"BLOCKED","checksDone":14,"checksTotal":22,"title":"only racer"}],"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: hides RACING section when only 1 PR is in-flight" "0" "$(grep -c 'RACING (up-to-date' <<<"$td_one_racer_out")"
    check "tui_draw: renders prominent DAEMON RUNNING banner and header badge" "1/1" \
        "$(grep -c '● DAEMON RUNNING (pid 1)' <<<"$td_inf_out")/$(grep -c '\[RUNNING\]' <<<"$td_inf_out")"
    local td_stale td_stale_out td_err_out
    td_stale='{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skjs","alive":"not running (stale lock, pid 25289)","state_dir":"/tmp","decision":{"action":"rebase","pr":1341,"est":900},"dash":[],"work":[],"log":[]}'
    td_stale_out=$(COLUMNS=100 LINES=24 tui_draw "$td_stale" 5 </dev/null)
    check "tui_draw: renders prominent DAEMON STOPPED banner with stale lock info" "1/1" \
        "$(grep -c '○ DAEMON STOPPED — press s to start  (stale lock, pid 25289)' <<<"$td_stale_out")/$(grep -c '\[STOPPED\]' <<<"$td_stale_out")"
    td_err_out=$(COLUMNS=100 LINES=24 tui_draw '{"error":"board_data failed (gh/jq?)"}' 5 </dev/null)
    check "tui_draw: renders error JSON cleanly without failing" "1" \
        "$(grep -c 'board_data failed (gh/jq?)' <<<"$td_err_out")"
    UI_ROW_COUNT=2 UI_SEL_IDX=0 UI_HELP=0
    td_rc=0; tui_dispatch_key "DOWN" || td_rc=$?
    check "tui_dispatch_key DOWN: moves selection to index 1 (rc=3 local redraw)" "1/3" "$UI_SEL_IDX/$td_rc"
    td_rc=0; tui_dispatch_key "?" || td_rc=$?
    check "tui_dispatch_key ?: toggles help overlay (rc=3)" "1/3" "$UI_HELP/$td_rc"
    td_out=$(COLUMNS=100 LINES=24 tui_draw "$td_json" 5)
    check "tui_draw: help overlay shows keybindings" "1" "$(grep -c 'KEYBINDINGS' <<<"$td_out")"
    td_rc=0; tui_dispatch_key "q" || td_rc=$?
    check "tui_dispatch_key q: signals quit (rc=1)" "1" "$td_rc"
    td_rc=0; tui_dispatch_key "d" || td_rc=$?
    check "tui_dispatch_key d: signals detach (rc=2)" "2" "$td_rc"
    td_rc=0; tui_dispatch_key "L" || td_rc=$?
    check "tui_dispatch_key L: toggles full-screen LOG (rc=3)" "1/3" "$UI_LOG_FULL/$td_rc"
    local td_log_out
    td_log_out=$(COLUMNS=100 LINES=10 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["line-1","line-2","line-3","line-4","line-5","line-6","line-7","line-8","line-9","line-10"],"log_age_s":12}' 5 </dev/null)
    check "tui_draw: full-screen LOG shows freshness and tail, hides QUEUE" "1/0/1" \
        "$(grep -c 'LOG (last: 12s ago' <<<"$td_log_out")/$(grep -c 'QUEUE (' <<<"$td_log_out")/$(grep -c 'line-10' <<<"$td_log_out")"
    td_rc=0; tui_dispatch_key "g" || td_rc=$?
    td_log_out=$(COLUMNS=100 LINES=10 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["line-1","line-2","line-3","line-4","line-5","line-6","line-7","line-8","line-9","line-10"],"log_age_s":12}' 5 </dev/null)
    check "tui_draw: scrolling to top (g) shows oldest line-1 and hides line-10" "1/0" \
        "$(grep -c 'line-1 ' <<<"$td_log_out")/$(grep -c 'line-10' <<<"$td_log_out")"
    td_rc=0; tui_dispatch_key "G" || td_rc=$?
    check "tui_dispatch_key G: jumps back to tail (UI_LOG_SCROLL=0)" "0/3" "$UI_LOG_SCROLL/$td_rc"
    td_rc=0; tui_dispatch_key "ESC" || td_rc=$?
    check "tui_dispatch_key ESC: closes full-screen LOG (rc=3)" "0/3" "$UI_LOG_FULL/$td_rc"
    UI_SEL_PR="12"
    td_rc=0; tui_dispatch_key "ENTER" || td_rc=$?
    check "tui_dispatch_key ENTER: toggles PR detail view (rc=3)" "1/3" "$UI_DETAIL/$td_rc"
    local td_det_out
    td_det_out=$(COLUMNS=100 LINES=24 tui_draw "$td_json" 5 </dev/null)
    check "tui_draw: inline PR detail shows failing checks" "1/1/1" \
        "$(grep -c 'PR #12 DETAIL' <<<"$td_det_out")/$(grep -c 'ci/circleci: compiler-tests' <<<"$td_det_out")/$(grep -c 'actionlint' <<<"$td_det_out")"
    td_rc=0; tui_dispatch_key "ESC" || td_rc=$?
    check "tui_dispatch_key ESC: closes PR detail view (rc=3)" "0/3" "$UI_DETAIL/$td_rc"
    td_rc=0; tui_dispatch_key "!" || td_rc=$?
    check "tui_dispatch_key !: signals reload (rc=4)" "4" "$td_rc"
    UI_UPDATE_BLOB="deadbeef"
    td_log_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","now_local":"14:32:05","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows update badge in header when UI_UPDATE_BLOB is set" "1" "$(grep -c '\[update: !\]' <<<"$td_log_out")"
    local lead_exp="‹567890" lead_probe="‹"
    [ "${#lead_probe}" -gt 1 ] && lead_exp="<567890"
    check "tui_slice_pan: shifts right with leading indicator and ellipsizes" "$lead_exp" \
        "$(tui_slice_pan "01234567890" 10 5)"
    td_rc=0; tui_dispatch_key "w" || td_rc=$?
    check "tui_dispatch_key w: toggles wrap off (rc=3)" "0/0/3" "$UI_WRAP/$UI_PAN/$td_rc"
    td_rc=0; tui_dispatch_key "RIGHT" || td_rc=$?
    check "tui_dispatch_key RIGHT: pans +12 in nowrap mode (rc=3)" "0/12/3" "$UI_WRAP/$UI_PAN/$td_rc"
    local td_pan_out
    td_pan_out=$(COLUMNS=60 LINES=20 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["01234567890123456789012345678901234567890123456789012345PAN_VISIBLE"]}' 5 </dev/null)
    check "tui_draw: shows [pan +12] badge and reveals panned tail" "1/1" \
        "$(grep -c '\[pan +12\]' <<<"$td_pan_out")/$(grep -c 'PAN_VISIBLE' <<<"$td_pan_out")"
    td_rc=0; tui_dispatch_key "LEFT" || td_rc=$?
    check "tui_dispatch_key LEFT: pans back to 0 (rc=3)" "0/3" "$UI_PAN/$td_rc"
    td_rc=0; tui_dispatch_key "w" || td_rc=$?
    check "tui_dispatch_key w: toggles wrap back on (rc=3)" "1/0/3" "$UI_WRAP/$UI_PAN/$td_rc"
    UI_SEL_IDX=0 UI_SEL_PR="" UI_ROW_COUNT=0 UI_MSG="" UI_HELP=0 UI_LOG_FULL=0 UI_WRAP=1 UI_PAN=0 UI_UPDATE_BLOB=""

    # bot_pid: empty with no lock, empty with stale lock, returns pid when alive
    local bpdir saved_bp_sd
    bpdir=$(mktemp -d)
    saved_bp_sd=$STATE_DIR
    STATE_DIR=$bpdir
    check "bot_pid: empty when no lock dir" "" "$(bot_pid)"
    mkdir -p "$bpdir/lock.d"
    echo "99999999" >"$bpdir/lock.d/pid"
    check "bot_pid: empty when lock pid is stale" "" "$(bot_pid)"
    echo "$$" >"$bpdir/lock.d/pid"
    check "bot_pid: returns live pid" "$$" "$(bot_pid)"
    STATE_DIR=$saved_bp_sd
    rm -rf "$bpdir"

    # log deduplication: when stderr is redirected to LOG_FILE, log() writes once (not twice)
    local lfile saved_lf saved_lsif
    lfile=$(mktemp)
    saved_lf=$LOG_FILE saved_lsif=$LOG_STDERR_IS_FILE
    (
        LOG_FILE=$lfile
        init_log_file
        log "dedup-check"
    ) 2>>"$lfile"
    check "log: writes once when stderr is redirected to LOG_FILE" "1" "$(grep -c 'dedup-check' "$lfile")"
    LOG_FILE=$lfile LOG_STDERR_IS_FILE=0
    log "separate-check" 2>/dev/null
    check "log: writes to LOG_FILE when stderr is separate" "1" "$(grep -c 'separate-check' "$lfile")"
    LOG_FILE=$saved_lf LOG_STDERR_IS_FILE=$saved_lsif
    rm -f "$lfile"

    # self-update plan: origin has a newer script than the running one
    local su saved_sd saved_clone saved_state
    su=$(mktemp -d)
    git -C "$su" init -q -b main work
    mkdir -p "$su/work/bin"
    printf '#!/bin/sh\necho v1\n' >"$su/work/bin/merge-bot.sh"
    $g -C "$su/work" add . && $g -C "$su/work" commit -qm v1
    git -C "$su" clone -q --bare work bare.git
    git -C "$su" clone -q bare.git clone
    git -C "$su" clone -q bare.git run
    # push v2 to the bare origin
    printf '#!/bin/sh\necho v2\n' >"$su/work/bin/merge-bot.sh"
    $g -C "$su/work" commit -qam v2
    git -C "$su/work" push -q "$su/bare.git" main
    saved_sd=$SCRIPT_DIR saved_clone=$CLONE saved_state=$STATE_DIR
    SCRIPT_DIR="$su/run/bin" CLONE="$su/clone" STATE_DIR="$su/state" LOG_FILE="$su/state.log"
    mkdir -p "$STATE_DIR"
    local plan
    plan=$(self_update_plan)
    check "self-update: detects newer script on origin/main" \
        "$(git -C "$su/bare.git" rev-parse main:bin/merge-bot.sh)" "$plan"
    # local uncommitted modifications -> no auto-update
    printf '#!/bin/sh\necho local\n' >"$su/run/bin/merge-bot.sh"
    check "self-update: skipped when running file has local modifications" "" "$(self_update_plan)"
    # running exactly origin/main's version -> no update
    git -C "$su/run" fetch -q origin main
    git -C "$su/run" reset -q --hard origin/main
    check "self-update: empty when running version matches origin/main" "" "$(self_update_plan)"
    # wrapper scenario (skjs): the script lives in repo A, but cwd/$CLONE is
    # repo B whose origin/main has a DIFFERENT bin/merge-bot.sh (the wrapper).
    # The plan must compare against the script's own repo (A), not $CLONE (B).
    git -C "$su" init -q -b main other
    mkdir -p "$su/other/bin"
    printf '#!/bin/sh\nexec ../skip/bin/merge-bot.sh "$@"\n' >"$su/other/bin/merge-bot.sh"
    $g -C "$su/other" add . && $g -C "$su/other" commit -qm wrapper
    git -C "$su" clone -q --bare other other.git
    git -C "$su/other" remote add origin "$su/other.git"
    CLONE="$su/other"
    check "self-update: ignores \$CLONE repo when script lives elsewhere (wrapper loop)" "" "$(self_update_plan)"
    # loop breaker: downloaded copy in state dir skips when MERGE_BOT_UPDATED_BLOB matches
    cp "$su/work/bin/merge-bot.sh" "$su/state/merge-bot.sh"
    SCRIPT_DIR="$su/state" CLONE="$su/other"
    MERGE_BOT_SOURCE_REPO="$su/run" MERGE_BOT_SOURCE_REL="bin/merge-bot.sh" \
        MERGE_BOT_UPDATED_BLOB="$(git -C "$su/bare.git" rev-parse main:bin/merge-bot.sh)"
    check "self-update: downloaded copy matching origin/main does not re-update" "" "$(self_update_plan)"
    # push v3 to bare origin -> downloaded copy in state dir CAN update again!
    printf '#!/bin/sh\necho v3\n' >"$su/work/bin/merge-bot.sh"
    $g -C "$su/work" commit -qam v3
    git -C "$su/work" push -q "$su/bare.git" main
    check "self-update: downloaded copy updates again when v3 lands on origin/main" \
        "$(git -C "$su/bare.git" rev-parse main:bin/merge-bot.sh)" "$(self_update_plan)"
    # without MERGE_BOT_SOURCE_REPO (e.g. legacy state dir copy), stays safe
    unset MERGE_BOT_SOURCE_REPO MERGE_BOT_SOURCE_REL MERGE_BOT_UPDATED_BLOB
    check "self-update: loop breaker when state dir has no source repo" "" "$(self_update_plan)"
    # self_update_exec_args: daemon always re-execs with run --headless
    local -a saved_sa=("${SELF_ARGS[@]+"${SELF_ARGS[@]}"}")
    local -a saved_sga=("${SELF_GLOBAL_ARGS[@]+"${SELF_GLOBAL_ARGS[@]}"}")
    local saved_ihr=$IN_HEADLESS_RUN
    SELF_GLOBAL_ARGS=(--dry-run --poll-seconds 30)
    SELF_ARGS=(--dry-run --poll-seconds 30 run)
    IN_HEADLESS_RUN=1
    self_update_exec_args
    check "self-update: daemon re-exec forces --headless" \
        "--dry-run --poll-seconds 30 run --headless" "${SELF_UPDATE_ARGS[*]}"
    IN_HEADLESS_RUN=0
    SELF_ARGS=(--dry-run process 42)
    self_update_exec_args
    check "self-update: non-daemon re-exec preserves SELF_ARGS" \
        "--dry-run process 42" "${SELF_UPDATE_ARGS[*]}"
    SELF_ARGS=("${saved_sa[@]+"${saved_sa[@]}"}")
    SELF_GLOBAL_ARGS=("${saved_sga[@]+"${saved_sga[@]}"}")
    IN_HEADLESS_RUN=$saved_ihr
    CLONE="$su/clone"
    SCRIPT_DIR=$saved_sd CLONE=$saved_clone STATE_DIR=$saved_state LOG_FILE="$tdir/selftest.log"
    rm -rf "$su"
    # clean_worktree_build_artifacts: removes untracked *.d/*.o and ignored files, keeps source files
    local cw_dir="$tdir/cw-test"
    git init -q -b main "$cw_dir"
    printf 'ignored.tmp\n' >"$cw_dir/.gitignore"
    printf 'int main(){}\n' >"$cw_dir/main.c"
    $g -C "$cw_dir" add .gitignore main.c && $g -C "$cw_dir" commit -qm init
    touch "$cw_dir/gc_heap.d" "$cw_dir/gc_heap.o" "$cw_dir/ignored.tmp" "$cw_dir/keep.sk"
    clean_worktree_build_artifacts "$cw_dir"
    check "clean_worktree_build_artifacts: removes .d/.o/ignored and keeps untracked .sk" \
        "?? keep.sk" "$(git -C "$cw_dir" status --porcelain)"
    rm -rf "$cw_dir"
    # gh_retry: retries transient HTTP 504 and succeeds; does not retry HTTP 404
    local gr_dir="$tdir/gh-retry-test" gr_out gr_rc
    mkdir -p "$gr_dir"
    cat >"$gr_dir/fake-gh" <<'FAKEGH'
#!/usr/bin/env bash
cfile=$1; mode=$2
n=$(cat "$cfile" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" >"$cfile"
if [ "$mode" = "504" ] && [ "$n" -lt 3 ]; then
    echo "HTTP 504: 504 Gateway Timeout (https://api.github.com/graphql)" >&2
    exit 1
elif [ "$mode" = "404" ]; then
    echo "HTTP 404: Not Found" >&2
    exit 1
fi
echo '{"ok":true}'
FAKEGH
    chmod +x "$gr_dir/fake-gh"
    local saved_gh=$GH_BIN saved_gr=$GH_RETRIES saved_gs=$GH_RETRY_BASE_SLEEP
    GH_BIN="$gr_dir/fake-gh" GH_RETRIES=3 GH_RETRY_BASE_SLEEP=0
    gr_out=$(gh_retry "$gr_dir/c504" 504 2>/dev/null)
    check "gh_retry: retries HTTP 504 and succeeds on 3rd attempt" '{"ok":true}/3' "$gr_out/$(cat "$gr_dir/c504")"
    gr_rc=0
    gh_retry "$gr_dir/c404" 404 >/dev/null 2>&1 || gr_rc=$?
    check "gh_retry: does not retry HTTP 404" "1/1" "$gr_rc/$(cat "$gr_dir/c404")"
    GH_BIN=$saved_gh GH_RETRIES=$saved_gr GH_RETRY_BASE_SLEEP=$saved_gs
    rm -rf "$gr_dir"
    local pg_rc=0
    (REPO="SkipLabs/skip" pr_guard "" 99 >/dev/null 2>&1) || pg_rc=$?
    check "pr_guard: rejects empty JSON with rc 1 (not EXIT_NOT_READY)" "1" "$pg_rc"
    check "tui_effective_interval: active/idle/backoff/cap" "5/15/10/20/60" \
        "$(tui_effective_interval 5 0 0)/$(tui_effective_interval 5 0 1)/$(tui_effective_interval 5 1 0)/$(tui_effective_interval 5 2 0)/$(tui_effective_interval 5 5 0)"
    # prune_orphaned_worktrees: removes merged PR 102 worktree+ref, keeps open PR 101
    local po_dir="$tdir/prune-test"
    mkdir -p "$po_dir/state/work"
    git init -q -b main "$po_dir/repo"
    printf 'x\n' >"$po_dir/repo/f"
    $g -C "$po_dir/repo" add f && $g -C "$po_dir/repo" commit -qm init
    local po_sha
    po_sha=$(git -C "$po_dir/repo" rev-parse HEAD)
    git -C "$po_dir/repo" update-ref refs/remotes/mergebot/pr-101-head "$po_sha"
    git -C "$po_dir/repo" update-ref refs/remotes/mergebot/pr-102-head "$po_sha"
    git -C "$po_dir/repo" worktree add --quiet --detach "$po_dir/state/work/pr-101" "$po_sha"
    git -C "$po_dir/repo" worktree add --quiet --detach "$po_dir/state/work/pr-102" "$po_sha"
    cat >"$po_dir/fake-gh" <<'FAKEPO'
#!/usr/bin/env bash
case "$*" in
    *"pr list"*) echo "101" ;;
    *"pr view 102"*) echo "MERGED" ;;
    *"pr view 101"*) echo "OPEN" ;;
esac
FAKEPO
    chmod +x "$po_dir/fake-gh"
    local saved_cl=$CLONE saved_st=$STATE_DIR saved_gh2=$GH_BIN saved_repo=$REPO
    CLONE="$po_dir/repo" STATE_DIR="$po_dir/state" GH_BIN="$po_dir/fake-gh" REPO="SkipLabs/skip"
    prune_orphaned_worktrees --force
    check "prune_orphaned_worktrees: keeps open PR 101, removes merged PR 102" \
        "1/0/1/0" "$([ -d "$po_dir/state/work/pr-101" ] && echo 1 || echo 0)/$([ -d "$po_dir/state/work/pr-102" ] && echo 1 || echo 0)/$(git -C "$po_dir/repo" show-ref --verify --quiet refs/remotes/mergebot/pr-101-head && echo 1 || echo 0)/$(git -C "$po_dir/repo" show-ref --verify --quiet refs/remotes/mergebot/pr-102-head && echo 1 || echo 0)"
    CLONE=$saved_cl STATE_DIR=$saved_st GH_BIN=$saved_gh2 REPO=$saved_repo
    rm -rf "$po_dir"
    # notify_human: no-op when disabled, invokes custom command when enabled
    local nh_out="$tdir/notify.out" nh_cmd="$tdir/fake-notify.sh" saved_notify=$NOTIFY
    cat >"$nh_cmd" <<FAKENH
#!/usr/bin/env bash
printf '%s|%s\n' "\$1" "\$2" >"$nh_out"
FAKENH
    chmod +x "$nh_cmd"
    NOTIFY=0 MERGE_BOT_NOTIFY_CMD="$nh_cmd" notify_human "t" "m"
    check "notify_human: no-op when NOTIFY=0" "0" "$([ -f "$nh_out" ] && echo 1 || echo 0)"
    NOTIFY=1 MERGE_BOT_NOTIFY_CMD="$nh_cmd" notify_human "merge-bot" "PR #99 failed"
    check "notify_human: invokes MERGE_BOT_NOTIFY_CMD when NOTIFY=1" "merge-bot|PR #99 failed" "$(cat "$nh_out" 2>/dev/null || true)"
    NOTIFY=$saved_notify
    unset MERGE_BOT_NOTIFY_CMD
    rm -f "$nh_out" "$nh_cmd"
    # set_bot_action --keep-ts: preserves original epoch while updating text
    local sba_dir="$tdir/sba" saved_sd_sba=$STATE_DIR
    mkdir -p "$sba_dir"
    STATE_DIR="$sba_dir"
    printf '1700000000\tinitial action\n' >"$sba_dir/current-action"
    set_bot_action --keep-ts "waiting on PR #42 (3/5 checks · checked 12:34:56)"
    check "set_bot_action --keep-ts preserves start timestamp" \
        $'1700000000\twaiting on PR #42 (3/5 checks · checked 12:34:56)' "$(cat "$sba_dir/current-action")"
    # pause/resume: TUI key p toggles $STATE_DIR/paused and banner shows PAUSED
    local td_pause_out p_rc=0
    td_pause_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","paused":true,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders DAEMON PAUSED banner and [PAUSED] badge" "1/1" \
        "$(grep -c '⏸ DAEMON PAUSED' <<<"$td_pause_out")/$(grep -c '\[PAUSED\]' <<<"$td_pause_out")"
    tui_dispatch_key "p" || p_rc=$?
    check "tui_dispatch_key p: creates paused marker" "0/1" "$p_rc/$([ -f "$sba_dir/paused" ] && echo 1 || echo 0)"
    p_rc=0; tui_dispatch_key "p" || p_rc=$?
    check "tui_dispatch_key p: removes paused marker on second press" "0/0" "$p_rc/$([ -f "$sba_dir/paused" ] && echo 1 || echo 0)"
    # record_history + H history overlay + today_stats banner
    record_history 2116 "merged" "rebase" 185
    record_history 2055 "ci-failed" "red-after-fix" 420
    check "record_history: appends valid JSONL entries" "2/2116/ci-failed" \
        "$(wc -l <"$sba_dir/history.jsonl" | tr -d ' ')/$(head -n 1 "$sba_dir/history.jsonl" | jq -r .pr)/$(tail -n 1 "$sba_dir/history.jsonl" | jq -r .outcome)"
    local h_rc=0 td_hist_out
    tui_dispatch_key "H" || h_rc=$?
    td_hist_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","today_stats":{"merged":4,"failed":1},"history":[{"date":"2026-12-11","time":"11:05:00","pr":2116,"outcome":"merged","dur_s":185,"detail":"rebase"}],"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows today_stats on daemon banner and H history overlay" "3/1/1/1" \
        "$h_rc/$(grep -c 'today: 4 merged, 1 failed' <<<"$td_hist_out")/$(grep -c 'RECENT MERGE HISTORY' <<<"$td_hist_out")/$(grep -c '#2116.*merged.*3m5s' <<<"$td_hist_out")"
    h_rc=0; tui_dispatch_key "ESC" || h_rc=$?
    check "tui_dispatch_key ESC: closes history overlay" "0/3" "$UI_HISTORY/$h_rc"
    # JQ_BOT_DISABLED + UI_SKIPPED overlay
    local fx_bd bd_out td_sk_out
    fx_bd='[
      {"number": 71, "title": "bot disabled me", "isDraft": false, "autoMergeRequest": null, "labels": [], "mergeStateStatus": "BEHIND", "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: build", "state": "SUCCESS"}], "comments": [{"body": "**merge-bot:** disabled auto-merge due to conflict"}]},
      {"number": 72, "title": "still auto-merged", "isDraft": false, "autoMergeRequest": {"mergeMethod": "MERGE"}, "labels": [], "mergeStateStatus": "BEHIND", "statusCheckRollup": [], "comments": [{"body": "**merge-bot:** disabled auto-merge"}]},
      {"number": 73, "title": "no bot comment", "isDraft": false, "autoMergeRequest": null, "labels": [], "mergeStateStatus": "CLEAN", "statusCheckRollup": [], "comments": [{"body": "looks good"}]}
    ]'
    bd_out=$(jq -c --arg qlabel merge-queue "$JQ_BOT_DISABLED" <<<"$fx_bd")
    check "JQ_BOT_DISABLED: selects only open un-queued PRs with merge-bot disabled comment" "[71]" "$(jq -c '[.[].number]' <<<"$bd_out")"
    UI_SKIPPED=1 UI_SKIPPED_JSON="$bd_out" UI_SKIPPED_IDX=0
    td_sk_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders BOT-DISABLED PRs overlay" "1/1" \
        "$(grep -c 'BOT-DISABLED PRs' <<<"$td_sk_out")/$(grep -c '▸ #71.*green.*BEHIND.*bot disabled me' <<<"$td_sk_out")"
    h_rc=0; tui_dispatch_key "ESC" || h_rc=$?
    check "tui_dispatch_key ESC: closes bot-disabled overlay" "0/3" "$UI_SKIPPED/$h_rc"
    UI_SKIPPED_JSON='[]'
    # JQ_DEPENDABOT + dependabot_already_nudged
    local fx_dep dep_out
    fx_dep='[
      {"number": 81, "title": "bump foo", "author": {"login": "app/dependabot"}, "isDraft": false, "headRefName": "dependabot/npm/foo", "headRefOid": "aaa111", "mergeStateStatus": "BEHIND", "autoMergeRequest": null, "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: build", "state": "SUCCESS"}], "comments": []},
      {"number": 82, "title": "bump bar", "author": {"login": "dependabot[bot]"}, "isDraft": false, "headRefName": "dependabot/npm/bar", "headRefOid": "bbb222", "mergeStateStatus": "BEHIND", "autoMergeRequest": {"mergeMethod": "REBASE"}, "statusCheckRollup": [], "comments": [{"body": "looks safe\n\n-- AI-generated review by Mistral Vibe; model version not pinned in this session."}]},
      {"number": 83, "title": "bump baz", "author": {"login": "app/dependabot"}, "isDraft": false, "headRefName": "dependabot/npm/baz", "headRefOid": "ccc333", "mergeStateStatus": "CLEAN", "autoMergeRequest": null, "statusCheckRollup": [], "comments": [{"body": "hold\n\n-- AI-generated review by Mistral Vibe"}]},
      {"number": 84, "title": "human pr", "author": {"login": "mbouaziz"}, "isDraft": false, "headRefName": "feat/x", "headRefOid": "ddd444", "mergeStateStatus": "BEHIND", "autoMergeRequest": null, "statusCheckRollup": [], "comments": []}
    ]'
    dep_out=$(jq -c --arg marker "$DEPENDABOT_REVIEW_MARKER" "$JQ_DEPENDABOT" <<<"$fx_dep")
    check "JQ_DEPENDABOT: classifies new/retry/other and ignores human PRs" "[81]/[82]/[83]" \
        "$(jq -c '[.new[].number]' <<<"$dep_out")/$(jq -c '[.retry[].number]' <<<"$dep_out")/$(jq -c '[.other[].number]' <<<"$dep_out")"
    dependabot_mark_nudged 82 "bbb222"
    check "dependabot_already_nudged: dedupes same pr:head_oid and allows new head" "0/1" \
        "$(dependabot_already_nudged 82 bbb222 && echo 0 || echo 1)/$(dependabot_already_nudged 82 bbb333 && echo 0 || echo 1)"
    local fx_depscan
    fx_depscan='[
      {"number": 91, "title": "dep behind", "baseRefName": "main", "headRefName": "dep/1", "body": "",
       "author": {"login": "app/dependabot"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [], "isDraft": false, "autoMergeRequest": {"mergeMethod": "REBASE"}, "maintainerCanModify": true,
       "mergeStateStatus": "BEHIND", "mergeable": "MERGEABLE", "headRefOid": "d91",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []},
      {"number": 92, "title": "dep clean", "baseRefName": "main", "headRefName": "dep/2", "body": "",
       "author": {"login": "app/dependabot"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [], "isDraft": false, "autoMergeRequest": {"mergeMethod": "REBASE"}, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "d92",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []}
    ]'
    check "JQ_SCAN: never hand-rebases behind Dependabot PRs (#91 skipped, clean #92 kept)" "[92]" \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_depscan" | jq -c '[.[].number]')"
    # UI_DEPENDABOT overlay + dependabot_open badge
    UI_DEPENDABOT=1 UI_DEP_JSON="$dep_out" UI_DEP_IDX=0
    local td_dep_out
    td_dep_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"SkipLabs/skjs","alive":"RUNNING (pid 1)","dependabot_open":3,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows dependabot_open badge and DEPENDABOT PRs overlay" "1/1/1/1" \
        "$(grep -c 'dependabot: 3 (D)' <<<"$td_dep_out")/$(grep -c 'DEPENDABOT PRs' <<<"$td_dep_out")/$(grep -c '▸ NEW.*#81.*bump foo' <<<"$td_dep_out")/$(grep -c 'RETRY.*#82.*bump bar' <<<"$td_dep_out")"
    h_rc=0; tui_dispatch_key "ESC" || h_rc=$?
    check "tui_dispatch_key ESC: closes Dependabot overlay" "0/3" "$UI_DEPENDABOT/$h_rc"
    UI_DEP_JSON='{"new":[],"retry":[],"other":[]}'
    STATE_DIR=$saved_sd_sba
    rm -rf "$sba_dir"
    unset GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL

    if [ "$fails" -gt 0 ]; then
        echo "selftest: $fails failure(s)"
        return 1
    fi
    echo "selftest: all passed"
    return 0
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
        process) cmd_process "$@" ;;
        retry-red) cmd_retry_red "$@" ;;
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

main "$@"

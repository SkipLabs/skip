#!/usr/bin/env bash
# Start or resume a Vibe session in a dedicated Skip worktree. New sessions
# receive bin/skip-session-prompt.md as their first message. Long commands in
# that session use bin/safe-run.py with these environment defaults.
set -euo pipefail

REPO=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$REPO"

usage() {
  echo "usage: bin/skip-session.sh [-p PROMPT [VIBE_ARGS...]]" >&2
  echo "       bin/skip-session.sh --resume SESSION_ID [VIBE_ARGS...]" >&2
}

reject_session_flags() {
  for argument in "$@"; do
    case "$argument" in
      --resume | --resume=* | --session-id | --session-id=*)
        echo "skip-session: $argument is managed by the launcher" >&2
        exit 2
        ;;
    esac
  done
}

if [ ! -f "$REPO/.git" ]; then
  echo "skip-session: run from a linked git worktree, not the main checkout" >&2
  exit 2
fi
branch=${SKIP_SESSION_BRANCH:-$(git branch --show-current)}
if [ -z "$branch" ] || [ "$branch" = "main" ] || [ "$branch" = "master" ]; then
  echo "skip-session: use a dedicated worktree and branch (or set SKIP_SESSION_BRANCH)" >&2
  exit 2
fi
case "$branch" in
  */*)
    echo "skip-session: branch must be one portable path segment for vibe --worktree" >&2
    exit 2
    ;;
esac
case "${1:-}" in
  -p | --prompt | --resume) ;;
  "")
    if [ "$#" -ne 0 ]; then
      usage
      exit 2
    fi
    ;;
  *)
    usage
    exit 2
    ;;
esac

export SKIP_SAFE_TIMEOUT="${SKIP_SAFE_TIMEOUT:-1800}"
export SKIP_SAFE_IDLE_TIMEOUT="${SKIP_SAFE_IDLE_TIMEOUT:-300}"
export SKIP_SAFE_LOCK="${SKIP_SAFE_LOCK:-1}"
export SKIP_SAFE_LOCK_ROOT="${SKIP_SAFE_LOCK_ROOT:-$REPO}"

if [ "${1:-}" = "--resume" ]; then
  if [ "$#" -lt 2 ] || [ -z "$2" ]; then
    usage
    exit 2
  fi
  session_id=$2
  shift 2
  reject_session_flags "$@"
  export SKIP_SESSION_ID="$session_id"
  printf 'Resuming Skip safe session ID: %s\n' "$session_id" >&2
  exec vibe --worktree "$branch" --resume "$session_id" "$@"
fi

if [ "${1:-}" = "-p" ] || [ "${1:-}" = "--prompt" ]; then
  if [ "$#" -lt 2 ] || [ -z "$2" ]; then
    echo "skip-session: $1 requires non-empty prompt text" >&2
    exit 2
  fi
  reject_session_flags "${@:3}"
fi

session_id=$(python3 -c 'import uuid; print(uuid.uuid4())')
export SKIP_SESSION_ID="$session_id"
printf 'Skip safe session ID: %s\nResume with: bin/skip-session.sh --resume %s\n' \
  "$session_id" "$session_id" >&2
prompt=$(cat "$REPO/bin/skip-session-prompt.md")

if [ "${1:-}" = "-p" ] || [ "${1:-}" = "--prompt" ]; then
  mode=$1
  user_prompt=$2
  shift 2
  printf -v prompt '%s\n\n%s' "$prompt" "$user_prompt"
  exec vibe --worktree "$branch" --session-id "$session_id" \
    "$mode" "$prompt" "$@"
fi

reject_session_flags "$@"
exec vibe --worktree "$branch" --session-id "$session_id" "$prompt" "$@"

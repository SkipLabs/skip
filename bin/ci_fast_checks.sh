#!/bin/bash
#
# ci_fast_checks.sh — run the CI `fast-checks` suite: formatting verification
# (`make check-fmt`) followed by the two independent read-only static-analysis
# suites (`make check-sh` and `make check-c`) in parallel with deterministic
# per-suite output framing.

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."
cd "$REPO"

echo "=== fast-checks: make check-fmt ==="
make check-fmt

logdir=$(mktemp -d)
pid_sh=""
pid_c=""
cleanup() {
  local p
  for p in "$pid_sh" "$pid_c"; do
    if [ -n "$p" ]; then
      kill "$p" 2>/dev/null || true
    fi
  done
  rm -rf "$logdir"
}
trap cleanup EXIT

make check-sh >"$logdir/check-sh.log" 2>&1 &
pid_sh=$!
make check-c >"$logdir/check-c.log" 2>&1 &
pid_c=$!

rc_sh=0
wait "$pid_sh" || rc_sh=$?
pid_sh=""

rc_c=0
wait "$pid_c" || rc_c=$?
pid_c=""

echo "=== fast-checks: make check-sh (exit $rc_sh) ==="
cat "$logdir/check-sh.log"

echo "=== fast-checks: make check-c (exit $rc_c) ==="
cat "$logdir/check-c.log"

if [ "$rc_sh" -ne 0 ] || [ "$rc_c" -ne 0 ]; then
  exit 1
fi

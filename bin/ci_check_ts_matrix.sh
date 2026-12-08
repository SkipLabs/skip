#!/bin/bash
#
# ci_check_ts_matrix.sh — typecheck, lint, verify TScert probes, and typecheck
# across the supported TypeScript version matrix.
# Shared by CircleCI and Buildkite.

set -euo pipefail

make check-ts
SKIP_TS_BUILD=1 bin/check-tscert.sh

ts_version=$(npx tsc --version | awk '{print $2}')
if [[ ! "$ts_version" =~ ^5\.7\. ]]; then
  echo "ERROR: Locked TypeScript version is $ts_version, expected 5.7.x" >&2
  echo "Update the additional typecheck steps in bin/ci_check_ts_matrix.sh." >&2
  exit 1
fi

for range in '~5.8.0' '~6.0.0' '~7.0.0'; do
  echo "=== Typecheck with TypeScript $range ==="
  npm install --save-dev "typescript@$range" --ignore-scripts
  SKIP_LINT=1 bin/check-ts.sh
done

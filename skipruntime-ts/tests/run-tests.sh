#!/bin/bash
# Run the skipruntime node:test unit-test suite.
set -euo pipefail

cd "$(dirname "$0")" || exit 1

reporter_args=(--test-reporter=spec --test-reporter-destination=stdout)
junit_out="${JUNIT_FILE:-${MOCHA_FILE:-}}"
if [ -n "$junit_out" ]; then
    mkdir -p "$(dirname "$junit_out")"
    reporter_args+=(--test-reporter=junit --test-reporter-destination="$junit_out")
fi

if [ "$#" -eq 0 ]; then
    exec node --test --test-concurrency=1 --test-timeout=600000 "${reporter_args[@]}" 'dist/**/*.spec.js'
else
    exec node --test --test-concurrency=1 --test-timeout=600000 "${reporter_args[@]}" "$@"
fi

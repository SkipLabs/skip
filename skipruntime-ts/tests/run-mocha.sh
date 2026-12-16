#!/bin/bash
# Run the skipruntime mocha unit-test suite.
#
# NB: .mocharc.json must NOT set `spec`. mocha 11 *merges* positional spec files
# with a configured `spec`, so the default spec glob lives here instead.
set -euo pipefail

cd "$(dirname "$0")" || exit 1
specs="dist/**/*.spec.js"

# junit-spec-reporter.cjs also prints mocha's normal spec output, so use it
# whenever a JUnit report is requested via MOCHA_FILE; plain spec otherwise.
reporter="spec"
[ -n "${MOCHA_FILE:-}" ] && reporter="./junit-spec-reporter.cjs"
if [ "$#" -eq 0 ]; then
    exec npx mocha --reporter "$reporter" "$specs"
else
    exec npx mocha --reporter "$reporter" "$@"
fi

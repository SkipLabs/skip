#!/bin/bash
# Run the skdb wasm playwright test suite.
set -euo pipefail

cd "$(dirname "$0")" || exit 1

reporter="line"
[ -n "${PLAYWRIGHT_JUNIT_OUTPUT_NAME:-}" ] && reporter="line,junit"
exec npx playwright test --reporter="$reporter" "$@"

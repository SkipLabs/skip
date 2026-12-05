#!/usr/bin/env bash
# Report the two watch queues (read-only scan). The review itself — changelog
# reading, breaking-change check, verdict — is LLM work; the mechanical actions
# are the other scripts in this directory.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
python3 "$here/scan.py" "$@"

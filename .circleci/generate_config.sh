#!/bin/bash
#
# generate_config.sh — render the dynamic CircleCI workflow from the shared
# abstract CI specification (ci/spec.py) and change-impact selector
# (bin/ci_select_jobs.sh).

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)

exec python3 "$repo_root/ci/render.py" --target circleci "$@"

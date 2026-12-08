#!/bin/bash
#
# generate_pipeline.sh — render the dynamic Buildkite pipeline from the shared
# abstract CI specification (ci/spec.py) and change-impact selector
# (bin/ci_select_jobs.sh).

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)

exec python3 "$repo_root/ci/render.py" --target buildkite "$@"

#!/bin/bash
#
# generate_pipeline.sh — render the dynamic Buildkite pipeline from
# .buildkite/generate_pipeline.py and bin/ci_select_jobs.sh.

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)

exec python3 "$script_dir/generate_pipeline.py" "$@"

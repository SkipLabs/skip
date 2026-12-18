#!/bin/bash
#
# ci_backend_regressions.sh — run one shard of the compiler backend regression
# suite under incremental_profile.py on Buildkite.
#
# Automatically detects the shard index/total from Buildkite
# (BUILDKITE_PARALLEL_JOB/BUILDKITE_PARALLEL_JOB_COUNT), defaulting to 0/1.

set -euo pipefail

node_index="${BUILDKITE_PARALLEL_JOB:-0}"
node_total="${BUILDKITE_PARALLEL_JOB_COUNT:-1}"

cd skiplang/compiler
rc=0
python3 tools/incremental_profile.py run \
  --root /tmp/skc-backend-checks \
  --label "regressions-${node_index}" \
  --disk-gib 40 --reserve-gib 8 --rss-gib 20 --timeout 2400 \
  -- python3 tools/run_backend_tests.py --jobs 16 \
  --shard "${node_index}/${node_total}" \
  --compiler stage1/bin/skc \
  --sysroot stage1/target/host/release/deps \
  --legacy-compiler stage0/bin/skc \
  --scratch /tmp/skc-backend-checks/tmp || rc=$?

log="/tmp/skc-backend-checks/runs/regressions-${node_index}/command.log"
if [ -f "$log" ]; then
  awk '/^Modules by elapsed time /{show=1} show' "$log"
fi
exit "$rc"

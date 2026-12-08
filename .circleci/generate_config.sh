#!/bin/bash

# Render the dynamic CircleCI workflow from the shared change-impact selector
# (bin/ci_select_jobs.sh).

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)

candidate=false

# Emit the parameters that make an image-toolchain job use the candidate
# toolchain, when there is one.
candidate_params() {
  if $candidate; then
    echo "          candidate_toolchain: true"
    echo "          requires:"
    echo "            - compiler"
  fi
}

selection=$("$repo_root/bin/ci_select_jobs.sh" --ci circleci)

cat .circleci/base.yml

JOBS=$(mktemp)
trap 'rm -f "$JOBS"' EXIT

# Names of every job scheduled below, so the `all-checks` gate can require them.
NAMES=()

{
  while IFS=' ' read -r kind a b c; do
    case "$kind" in
      CANDIDATE=true)  candidate=true ;;
      CANDIDATE=false) candidate=false ;;
      JOB)
        case "$a" in
          fast-checks | check-ts | compiler | native-addon-unreleased | check-examples)
            echo "      - $a"
            NAMES+=("$a")
            ;;
          compiler-tests | backend-regressions)
            echo "      - $a:"
            echo "          requires:"
            echo "            - compiler"
            NAMES+=("$a")
            ;;
          skdb | skdb-wasm | skipruntime | skipruntime-bun)
            if $candidate; then
              echo "      - $a:"
              candidate_params
            else
              echo "      - $a"
            fi
            NAMES+=("$a")
            ;;
          *)
            echo "error: unknown job from ci_select_jobs.sh: $a" >&2
            exit 1
            ;;
        esac
        ;;
      PKG)
        dir="$a"
        name="$b"
        mode="$c"
        if [ "$dir" = "skiplang/skargo" ]; then
          echo "      - skip-package-tests:"
          echo "          dir: $dir"
          echo "          name: $name"
          echo "          candidate_compiler: true"
          # Its 13 integration tests each compile sample packages with the
          # candidate compiler (37-150s each; 874s sum) and sit directly on the
          # CI critical path behind `compiler`. Run 8 at once on xlarge.gen2 so
          # static round-robin skew no longer stretches the job past 7 minutes
          # (#1955).
          echo "          resource_class: xlarge.gen2"
          echo "          test_jobs: 8"
          echo "          requires:"
          echo "            - compiler"
        else
          if [ "$mode" = "tests" ]; then
            echo "      - skip-package-tests:"
          else
            echo "      - skip-package-build:"
          fi
          echo "          dir: $dir"
          echo "          name: $name"
          candidate_params
        fi
        NAMES+=("$name")
        ;;
      EXTRA_JOB | "")
        # Extra jobs (e.g. tree-sitter-skip, docker-publish) run in GitHub
        # Actions alongside CircleCI, or directly in Buildkite.
        ;;
    esac
  done <<< "$selection"
} > "$JOBS"

# Schedule every triggered job in a single `ci` workflow, gated by `all-checks`.
# The gate depends on all of them, so its status context (`ci/circleci:
# ci/all-checks` -- see the note on the job in base.yml) only turns green once
# every triggered job has passed. It is always emitted -- even when no jobs are
# triggered -- so it is a stable required check that branch protection /
# auto-merge can wait on regardless of the diff.
echo "workflows:"
echo "  ci:"
echo "    jobs:"
cat "$JOBS"
if [ "${#NAMES[@]}" -gt 0 ]; then
  echo "      - all-checks:"
  echo "          requires:"
  for name in "${NAMES[@]}"; do
    echo "            - $name"
  done
else
  echo "      - all-checks"
fi

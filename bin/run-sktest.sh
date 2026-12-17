#!/bin/bash
# Run `skargo test` for the current package (cwd). Invoke from the package
# directory. Reads from the env:
#   SKTEST_JUNIT      optional JUnit output path (forwarded as --junitxml)
#   SKTEST_JOBS       optional parallelism    (forwarded as --jobs)
#   SKTEST_BUILD_JOBS optional build parallelism (forwarded as --build-jobs if supported)
#   SKTEST_PROFILE    optional build profile (forwarded as --profile)
#   SKTEST_SKCOPT     optional compiler option (forwarded as --skcopt)
#   SKTEST_ONE_SHOT   when set to 1, forwards --one-shot if `skargo test` supports it
#   SKTEST_SHARD      optional container shard <index>/<total> (0-based); set
#                     automatically from BUILDKITE_PARALLEL_JOB/COUNT when >1
set -euo pipefail
# Arrays expand as ${a[@]+"${a[@]}"}: macOS's bash 3.2 treats an empty
# "${a[@]}" as unbound under set -u.

args=()
build_args=()
[ -n "${SKTEST_PROFILE:-}" ] && build_args+=(--profile "$SKTEST_PROFILE")
[ -n "${SKTEST_SKCOPT:-}" ] && build_args+=(--skcopt "$SKTEST_SKCOPT")
help_out=""
if [ "${SKTEST_ONE_SHOT:-}" = "1" ] || [ -n "${SKTEST_BUILD_JOBS:-}" ]; then
    # Capture --help instead of piping to `grep -q` under `set -o pipefail`:
    # an early reader close can SIGPIPE skargo (exit 141) and silently drop
    # optional flags.
    help_out=$(skargo test --help 2>&1 || true)
fi
if [ "${SKTEST_ONE_SHOT:-}" = "1" ]; then
    case "$help_out" in
        *--one-shot*) build_args+=(--one-shot) ;;
    esac
fi
if [ -n "${SKTEST_BUILD_JOBS:-}" ]; then
    case "$help_out" in
        *--build-jobs*) build_args+=(--build-jobs "$SKTEST_BUILD_JOBS") ;;
    esac
fi
args+=(${build_args[@]+"${build_args[@]}"})
[ -n "${SKTEST_JOBS:-}" ] && args+=(--jobs "$SKTEST_JOBS")
if [ -n "${SKTEST_JUNIT:-}" ]; then
    args+=(--junitxml "$SKTEST_JUNIT")
    mkdir -p "$(dirname "$SKTEST_JUNIT")"
    # The JUnit reporter appends; drop any stale report so a re-run rewrites it
    # cleanly instead of concatenating documents.
    rm -f "$SKTEST_JUNIT"
fi

if [ -z "${SKTEST_SHARD:-}" ] \
    && [ "${BUILDKITE_PARALLEL_JOB_COUNT:-1}" -gt 1 ]; then
    export SKTEST_SHARD="${BUILDKITE_PARALLEL_JOB:-0}/${BUILDKITE_PARALLEL_JOB_COUNT}"
fi
exec skargo test ${args[@]+"${args[@]}"}

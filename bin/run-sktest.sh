#!/bin/bash
# Run `skargo test` for the current package (cwd), wrapped in `circleci tests
# run` under CircleCI so the "Rerun failed tests" button reruns only the test
# suites that failed. Invoke from the package directory. Reads from the env:
#   SKTEST_JUNIT   optional JUnit output path (forwarded as --junitxml)
#   SKTEST_JOBS    optional parallelism    (forwarded as --jobs)
#   SKTEST_PROFILE optional build profile (forwarded as --profile)
#   SKTEST_SKCOPT  optional compiler option (forwarded as --skcopt)
#   SKTEST_ONE_SHOT when set to 1, forwards --one-shot if `skargo test` supports it
#   SKTEST_SHARD   optional container shard <index>/<total> (0-based); set
#                  automatically from BUILDKITE_PARALLEL_JOB/COUNT when >1
#
# The failed suite names reach the unchanged `skargo test` via SKTEST_FILTERS
# (newline-separated), which the sktest harness reads; `skargo test --list`
# enumerates the suites -- the JUnit `classname` CircleCI keys reruns on, since
# sktest has no usable per-test source file.
set -euo pipefail
# Arrays expand as ${a[@]+"${a[@]}"}: macOS's bash 3.2 treats an empty
# "${a[@]}" as unbound under set -u.

self="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"

args=()
build_args=()
[ -n "${SKTEST_PROFILE:-}" ] && build_args+=(--profile "$SKTEST_PROFILE")
[ -n "${SKTEST_SKCOPT:-}" ] && build_args+=(--skcopt "$SKTEST_SKCOPT")
if [ "${SKTEST_ONE_SHOT:-}" = "1" ]; then
    # Capture --help instead of piping to `grep -q` under `set -o pipefail`:
    # an early reader close can SIGPIPE skargo (exit 141) and silently drop
    # --one-shot.
    help_out=$(skargo test --help 2>&1 || true)
    case "$help_out" in
        *--one-shot*) build_args+=(--one-shot) ;;
    esac
fi
args+=(${build_args[@]+"${build_args[@]}"})
[ -n "${SKTEST_JOBS:-}" ] && args+=(--jobs "$SKTEST_JOBS")
if [ -n "${SKTEST_JUNIT:-}" ]; then
    args+=(--junitxml "$SKTEST_JUNIT")
    mkdir -p "$(dirname "$SKTEST_JUNIT")"
    # The JUnit reporter appends; drop any stale report so a re-run (or a
    # multi-batch xargs) rewrites it cleanly instead of concatenating documents.
    rm -f "$SKTEST_JUNIT"
fi

if [ -z "${CIRCLECI:-}" ] || [ -n "${SKTEST_SHARD:-}" ]; then
    # Local, Buildkite, or explicit SKTEST_SHARD: run skargo test directly
    # (never double-shard through `circleci tests run`).
    if [ -z "${SKTEST_SHARD:-}" ] \
        && [ "${BUILDKITE_PARALLEL_JOB_COUNT:-1}" -gt 1 ]; then
        export SKTEST_SHARD="${BUILDKITE_PARALLEL_JOB:-0}/${BUILDKITE_PARALLEL_JOB_COUNT}"
    fi
    exec skargo test ${args[@]+"${args[@]}"}
fi

if [ "$#" -eq 0 ]; then
    # Orchestrator: enumerate suites (this also builds the test target once);
    # `circleci tests run` picks which to run -- all of them normally, only the
    # previously-failed ones on a rerun, split by JUnit classname timings when
    # parallelism > 1 -- and re-invokes us with them as args.
    suites=$(skargo test ${build_args[@]+"${build_args[@]}"} --list | LC_ALL=C sort)
    [ -n "$suites" ] || { echo "run-sktest.sh: no test suites found" >&2; exit 1; }
    # -r: an empty rerun set is a no-op. -d '\n': split only on newlines (suite
    # names are safe today, but this stops xargs word-splitting/quote-processing
    # them). Single-quote $self so it survives the shell re-parse inside
    # `circleci tests run`.
    cc_args=(--command="xargs -r -d '\n' '$self'" --verbose)
    if [ "${CIRCLE_NODE_TOTAL:-1}" -gt 1 ]; then
        cc_args+=(--split-by=timings --timings-type=classname)
    fi
    printf '%s\n' "$suites" | circleci tests run "${cc_args[@]}"
else
    # Inner: run only the given suites, passed to the harness via SKTEST_FILTERS.
    SKTEST_FILTERS=$(printf '%s\n' "$@")
    export SKTEST_FILTERS
    exec skargo test ${args[@]+"${args[@]}"}
fi

#!/bin/bash
# run_examples.sh
# Start testing examples on Bun, the same way it does for Node, but in src ts directly
#
# Usage:
#   ./run_examples.sh              # Start all examples
#   ./run_examples.sh sum          # Start `sum` example only
#   ./run_examples.sh sum remote   # Start `sum` and `remote`
#
# For each example, the script
#   - Starts principal service <name>.ts
#   - Starts the additional server service <name>-server.ts if it exists
#   - Starts potential additionnal hardocded service (like for remote) (cf EXTRA_SERVICES)
#   - Starts client <name>-client.ts and redirect its stderr/stdout
#   - Compare reference files .exp.out / .exp.err with actual example outputs
#   - Show the diff if fails, but continue to try the other examples

# Hardcoded extra services
declare -A EXTRA_SERVICES
EXTRA_SERVICES[remote]="sum"

# Directories
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
EXAMPLES_DIR="$SCRIPT_DIR/../../../examples"
REF_DIR="$SCRIPT_DIR/.."

# Auto-discover examples from the reference outputs in REF_DIR, mirroring the Node side
ALL_EXAMPLES=()
for exp in "$REF_DIR"/*.exp.out; do
    [ -e "$exp" ] || continue
    base="$(basename "$exp" .exp.out)"
    ALL_EXAMPLES+=("$base")
done

# Run the example processes from EXAMPLES_DIR so files created relative to the
# cwd (e.g. db.sqlite) land where the examples' .gitignore
# covers them, matching the Node scripts that cd into examples/ first.
cd "$EXAMPLES_DIR" || exit 1

# List of background PID's to clean later
BG_PIDS=()

cleanup() {
    if [ ${#BG_PIDS[@]} -gt 0 ]; then
        kill "${BG_PIDS[@]}" 2>/dev/null || true
        wait "${BG_PIDS[@]}" 2>/dev/null || true
    fi
    BG_PIDS=()
}

# Poll a local TCP port until it accepts a connection, returns 1 if the port is not up within the timeout.
wait_for_port() {
    local port="$1"
    local i=0
    while [ "$i" -lt 10 ]; do
        if (exec 3<>"/dev/tcp/localhost/${port}") 2>/dev/null; then
            exec 3>&- 3<&-
            return 0
        fi
        sleep 1
        i=$((i + 1))
    done
    return 1
}

run_one_example() {
    local name="$1"
    local out_file="/tmp/${name}-bun.out"
    local err_file="/tmp/${name}-bun.err"
    local exp_out="$REF_DIR/${name}.exp.out"
    local exp_err="$REF_DIR/${name}.exp.err"

    echo "Running '${name}' example on @skipruntime/native (bun, src mode)"

    local extras="${EXTRA_SERVICES[$name]:-}"
    for extra in $extras; do
        SKIP_PLATFORM="native" bun run "$EXAMPLES_DIR/${extra}.ts" >/dev/null &
        BG_PIDS+=($!)
    done

    SKIP_PLATFORM="native" bun run "$EXAMPLES_DIR/${name}.ts" >/dev/null &
    BG_PIDS+=($!)

    if [ -f "$EXAMPLES_DIR/${name}-server.ts" ]; then
        bun run "$EXAMPLES_DIR/${name}-server.ts" >/dev/null &
        BG_PIDS+=($!)
        # Client talks to the REST server; wait until it listens instead of
        # racing it.
        if ! wait_for_port 8082; then
            echo "  [FAIL] timed out waiting for server port 8082"
            cleanup
            return 1
        fi
    else
        sleep 3
    fi

    bun run "$EXAMPLES_DIR/${name}-client.ts" >"$out_file" 2>"$err_file"
    local client_status=$?

    cleanup

    # Compare outputs (with .exp.out.alt fallback if present)
    local fail=0
    if [ "$client_status" -ne 0 ]; then
        echo "  [FAIL] client exited with status $client_status"
        fail=1
    fi
    echo "diff $out_file $exp_out"
    if ! diff "$out_file" "$exp_out" >/dev/null 2>&1; then
        # Main diff failed, try the .alt fallback
        if [ -e "${exp_out}.alt" ] && diff "$out_file" "${exp_out}.alt" >/dev/null 2>&1; then
            : # match with alt version
        else
            diff "$out_file" "$exp_out"
            echo "  [FAIL] stdout differs from $exp_out"
            fail=1
        fi
    fi

    echo "diff $err_file $exp_err"
    if ! diff "$err_file" "$exp_err"; then
        echo "  [FAIL] stderr differs from $exp_err"
        fail=1
    fi
    return $fail
}

# Run one example inside an isolated subshell so concurrent lanes keep
# separate BG_PIDS arrays and EXIT traps, buffering logs for clean output.
run_example_isolated() {
    local name="$1"
    local log_file="$LOG_DIR/${name}.log"
    (
        BG_PIDS=()
        trap cleanup EXIT INT TERM
        run_one_example "$name"
    ) >"$log_file" 2>&1
}

has_example() {
    local target="$1"
    local ex
    for ex in "${EXAMPLES[@]}"; do
        if [ "$ex" = "$target" ]; then
            return 0
        fi
    done
    return 1
}

if [ $# -eq 0 ]; then
    EXAMPLES=("${ALL_EXAMPLES[@]}")
else
    EXAMPLES=("$@")
fi

LOG_DIR="$(mktemp -d)"
LANE_PIDS=()

# shellcheck disable=SC2317,SC2329 # invoked via trap
cleanup_lanes() {
    if [ ${#LANE_PIDS[@]} -gt 0 ]; then
        kill "${LANE_PIDS[@]}" 2>/dev/null || true
        wait "${LANE_PIDS[@]}" 2>/dev/null || true
    fi
    rm -rf "$LOG_DIR"
}

trap cleanup_lanes EXIT INT TERM

# Partition known examples into three disjoint port/resource lanes:
#   Lane 8080 (ports 8080-8082, ./db.sqlite): database -> groups (serialized)
#   Lane 3587 (ports 3587-3591):              departures (3590-3591) & sum (3587-3588)
#                                             in parallel -> remote (3587-3590)
#   Lane 9998 (ports 9998-9999):              sheet
# Any other example runs serially afterwards so it is never skipped and never
# races on an undocumented port.
(
    trap - EXIT INT TERM
    lane_fail=0
    if has_example database; then
        run_example_isolated database || lane_fail=1
    fi
    if has_example groups; then
        run_example_isolated groups || lane_fail=1
    fi
    exit "$lane_fail"
) &
LANE_PIDS+=($!)

(
    trap - EXIT INT TERM
    lane_fail=0
    sub_pids=()
    # shellcheck disable=SC2317,SC2329 # invoked via trap
    cleanup_lane2() {
        if [ ${#sub_pids[@]} -gt 0 ]; then
            kill "${sub_pids[@]}" 2>/dev/null || true
            wait "${sub_pids[@]}" 2>/dev/null || true
        fi
    }
    trap cleanup_lane2 INT TERM
    if has_example departures; then
        run_example_isolated departures &
        sub_pids+=($!)
    fi
    if has_example sum; then
        run_example_isolated sum &
        sub_pids+=($!)
    fi
    for pid in "${sub_pids[@]}"; do
        wait "$pid" || lane_fail=1
    done
    sub_pids=()
    if has_example remote; then
        run_example_isolated remote || lane_fail=1
    fi
    exit "$lane_fail"
) &
LANE_PIDS+=($!)

(
    trap - EXIT INT TERM
    lane_fail=0
    if has_example sheet; then
        run_example_isolated sheet || lane_fail=1
    fi
    exit "$lane_fail"
) &
LANE_PIDS+=($!)

GLOBAL_FAIL=0
for pid in "${LANE_PIDS[@]}"; do
    wait "$pid" || GLOBAL_FAIL=1
done
LANE_PIDS=()

for example in "${EXAMPLES[@]}"; do
    case "$example" in
        database|departures|groups|remote|sheet|sum) ;;
        *)
            run_example_isolated "$example" || GLOBAL_FAIL=1
            ;;
    esac
done

for example in "${EXAMPLES[@]}"; do
    if [ -f "$LOG_DIR/${example}.log" ]; then
        cat "$LOG_DIR/${example}.log"
    fi
done

exit $GLOBAL_FAIL

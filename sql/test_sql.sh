#!/bin/bash

if [ -z "$SKDB_BIN" ]; then
    if [ -z "$SKARGO_PROFILE" ]; then
        SKARGO_PROFILE=dev
    fi
    SKDB_BIN="skargo run -q --profile $SKARGO_PROFILE -- "
fi

export SKDB_BIN
export SKDB=$SKDB_BIN

run_one_test () {
  printf "%-40s " "$2:"
  out1=$(mktemp)
  err1=$(mktemp)
  out2=$(mktemp)
  err2=$(mktemp)
  # a parameterized test foo.sql expects arguments in foo_args.json and
  # checks skdb on foo_args.json and foo.sql vs sqlite
  args_file="${2%.*}"_args.json
  if test -f "$args_file"; then
    # shellcheck disable=SC2086 # $SKDB intentionally not quoted
    cat "$args_file" "$2" | $1 $SKDB --always-allow-joins --expect-query-params 2> "$err1" | sort > "$out1"
    stat1=${PIPESTATUS[1]}
    cat <(test/params/json_args_to_sqlite_params.sh "$args_file") "$2" | $1 sqlite3 2> "$err2" | sort > "$out2"
    stat2=${PIPESTATUS[1]}
  else
    # shellcheck disable=SC2086 # $SKDB intentionally not quoted
    cat "$2" | $1 $SKDB --always-allow-joins 2> "$err1" | sort > "$out1"
    stat1=${PIPESTATUS[1]}
    cat "$2" | $1 sqlite3 2> "$err2" | sort > "$out2"
    stat2=${PIPESTATUS[1]}
  fi
  if [ "$stat1" -eq 0 ]; then
      if [ "$stat2" -eq 0 ]; then
          diff "$out1" "$out2" > /dev/null
          if [ $? -eq 0 ]; then
              echo "OK"
          else
              echo "FAILED"
          fi
      else
          echo "FAILED (only sqlite exited $stat2)"
          diff "$err1" "$err2"
      fi
  else
      if [ "$stat2" -eq 0 ]; then
          echo "FAILED (only skdb exited $stat1)"
          diff "$err1" "$err2"
      else
          echo "OK (both exited non-zero)"
      fi
  fi
  rm -f "$out1" "$err1" "$out2" "$err2"
}
export -f run_one_test

run_test () {
  run_one_test "" "$1"
}
export -f run_test

if [ -n "$1" ]; then
    if test -f "$1"; then
        echo "RUNNING TEST: $1"
        run_one_test time "$1"
    else
        echo "File does not exist: $1"
    fi
    exit 0
fi

RUN_TMP=$(mktemp -d)
pid_tail=""
pid_privacy=""
pid_json=""
pid_diff=""
cleanup() {
    local p
    for p in "$pid_tail" "$pid_privacy" "$pid_json" "$pid_diff"; do
        if [ -n "$p" ]; then
            kill "$p" 2>/dev/null || true
        fi
    done
    rm -rf "$RUN_TMP"
}
trap cleanup EXIT

finish_bg() {
    local pid="$1"
    local name="$2"
    local status=0
    wait "$pid" || status=$?
    cat "$RUN_TMP/$name.out"
    cat "$RUN_TMP/$name.err" >&2
    if [ "$status" -ne 0 ] && ! grep -q 'FAIL' "$RUN_TMP/$name.out"; then
        echo "FAILED ($name exited $status)"
    fi
}

detect_cpus() {
    local cpus quota period cg
    cpus=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
    # In containerised CI pods `nproc` reports the host node's CPU count rather
    # than the container's cgroup quota; cap to the cgroup v2/v1 limit when set.
    if [ -r /sys/fs/cgroup/cpu.max ]; then
        read -r quota period < /sys/fs/cgroup/cpu.max
        if [ "$quota" != "max" ] && [ -n "$period" ] && [ "$period" -gt 0 ] 2>/dev/null; then
            cg=$(( (quota + period - 1) / period ))
            if [ "$cg" -ge 1 ] && [ "$cg" -lt "$cpus" ]; then
                cpus="$cg"
            fi
        fi
    elif [ -r /sys/fs/cgroup/cpu/cpu.cfs_quota_us ] && [ -r /sys/fs/cgroup/cpu/cpu.cfs_period_us ]; then
        quota=$(cat /sys/fs/cgroup/cpu/cpu.cfs_quota_us)
        period=$(cat /sys/fs/cgroup/cpu/cpu.cfs_period_us)
        if [ "$quota" -gt 0 ] && [ "$period" -gt 0 ] 2>/dev/null; then
            cg=$(( (quota + period - 1) / period ))
            if [ "$cg" -ge 1 ] && [ "$cg" -lt "$cpus" ]; then
                cpus="$cg"
            fi
        fi
    fi
    if [ -n "${SKDB_DIFF_JOBS:-}" ] && [ "$SKDB_DIFF_JOBS" -ge 1 ] 2>/dev/null && [ "$SKDB_DIFF_JOBS" -lt "$cpus" ]; then
        cpus="$SKDB_DIFF_JOBS"
    fi
    echo "$cpus"
}

NPROC=$(detect_cpus)
FG_JOBS="$NPROC"

# Start low-CPU / sleep-bound sections in the background with per-section
# buffered stdout/stderr so their wall time overlaps with the CPU-heavy suites
# while preserving deterministic section order and clean stdout framing.
./test_tail_filter_param.sh > "$RUN_TMP/tail.out" 2> "$RUN_TMP/tail.err" &
pid_tail=$!
./test_privacy.sh > "$RUN_TMP/privacy.out" 2> "$RUN_TMP/privacy.err" &
pid_privacy=$!
./test_json.sh > "$RUN_TMP/json.out" 2> "$RUN_TMP/json.err" &
pid_json=$!

# Overlap the long-tail diff suite (its heaviest job alone takes ~36s on 1
# core) with the foreground suites while splitting NPROC 50/50 so the two
# parallel pools balance total CPU without oversubscribing the container's
# CPU quota.
if [ "$NPROC" -ge 2 ]; then
    DIFF_JOBS=$(( NPROC / 2 ))
    FG_JOBS=$(( NPROC - DIFF_JOBS ))
    SKDB_DIFF_JOBS="$DIFF_JOBS" ./test_diff.sh > "$RUN_TMP/diff.out" 2> "$RUN_TMP/diff.err" &
    pid_diff=$!
fi

echo ""
echo "*******************************************************************************"
echo "* UNIT TESTS *"
echo "*******************************************************************************"
echo ""

./unit_tests.sh

echo ""
echo "*******************************************************************************"
echo "* SKDB TESTS *"
echo "*******************************************************************************"
echo ""

# Sort largest-first (LPT) so the heaviest SQL files start first.
# shellcheck disable=SC2012
ls -S \
    test/*.sql \
    test/random/expr/*.sql \
    test/random/select/*.sql \
    test/random/groupby/*.sql \
    test/random/aggregates/*.sql | parallel --jobs "$FG_JOBS" run_test

echo ""
echo "*******************************************************************************"
echo "* SKDB TAIL TESTS *"
echo "*******************************************************************************"
echo ""

finish_bg "$pid_tail" tail
pid_tail=""

echo ""
echo "*******************************************************************************"
echo "* DATES *"
echo "*******************************************************************************"
echo ""

SKDB_DATE_JOBS="$FG_JOBS" ./test_date.sh

echo ""
echo "*******************************************************************************"
echo "* SKDB REPLICATION TESTS *"
echo "*******************************************************************************"
echo ""

SKDB_REPL_JOBS="$FG_JOBS" ./test_replication.sh

echo ""
echo "*******************************************************************************"
echo "* SKDB CONCURRENCY TESTS *"
echo "*******************************************************************************"
echo ""

HEAVY_CONC_JOBS=$(( FG_JOBS < 5 ? FG_JOBS : 5 ))

# inserts (4 procs/run) and sum (10 procs/run) are lightweight; run all 20
# iterations in one GNU parallel pool.
{
    for _ in {1..10}; do echo "cd ./test/concurrent/inserts/ && ./run.sh"; done
    for _ in {1..10}; do echo "cd ./test/concurrent/sum/ && ./run.sh"; done
} | parallel --jobs "$FG_JOBS"

# test_concurrent_sync.sh (101 procs/run) and sum_transaction/run.sh (100
# procs/run) each spawn ~100 concurrent skdb processes against their own DB;
# bound concurrent iterations to avoid process-count / memory thrashing while
# still overlapping per-DB lock contention across independent DBs.
{
    for _ in {1..10}; do echo "./test_concurrent_sync.sh"; done
    for _ in {1..10}; do echo "cd ./test/concurrent/sum_transaction/ && ./run.sh"; done
} | parallel --jobs "$HEAVY_CONC_JOBS"

echo ""
echo "*******************************************************************************"
echo "* PRIVACY *"
echo "*******************************************************************************"
echo ""

finish_bg "$pid_privacy" privacy
pid_privacy=""

echo ""
echo "*******************************************************************************"
echo "* JSON *"
echo "*******************************************************************************"
echo ""

finish_bg "$pid_json" json
pid_json=""

echo ""
echo "*******************************************************************************"
echo "* SKDB DIFF TESTS *"
echo "*******************************************************************************"
echo ""

if [ -n "$pid_diff" ]; then
    finish_bg "$pid_diff" diff
    pid_diff=""
else
    ./test_diff.sh
fi

echo ""
echo "*******************************************************************************"
echo "* MEMORY *"
echo "*******************************************************************************"
echo ""

(cd ./test/memory/ && ./run.sh)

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
cleanup() {
    local p
    for p in "$pid_tail" "$pid_privacy" "$pid_json"; do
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

# Start low-CPU / sleep-bound sections in the background with per-section
# buffered stdout/stderr so their wall time overlaps with the CPU-heavy suites
# while preserving deterministic section order and clean stdout framing.
./test_tail_filter_param.sh > "$RUN_TMP/tail.out" 2> "$RUN_TMP/tail.err" &
pid_tail=$!
./test_privacy.sh > "$RUN_TMP/privacy.out" 2> "$RUN_TMP/privacy.err" &
pid_privacy=$!
./test_json.sh > "$RUN_TMP/json.out" 2> "$RUN_TMP/json.err" &
pid_json=$!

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
    test/random/aggregates/*.sql | parallel run_test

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

./test_date.sh

echo ""
echo "*******************************************************************************"
echo "* SKDB REPLICATION TESTS *"
echo "*******************************************************************************"
echo ""

./test_replication.sh

echo ""
echo "*******************************************************************************"
echo "* SKDB CONCURRENCY TESTS *"
echo "*******************************************************************************"
echo ""

NPROC=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
HEAVY_CONC_JOBS=$(( NPROC < 5 ? NPROC : 5 ))

# inserts (4 procs/run) and sum (10 procs/run) are lightweight; run all 20
# iterations in one GNU parallel pool.
{
    for _ in {1..10}; do echo "cd ./test/concurrent/inserts/ && ./run.sh"; done
    for _ in {1..10}; do echo "cd ./test/concurrent/sum/ && ./run.sh"; done
} | parallel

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

./test_diff.sh

echo ""
echo "*******************************************************************************"
echo "* MEMORY *"
echo "*******************************************************************************"
echo ""

(cd ./test/memory/ && ./run.sh)

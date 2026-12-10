#!/bin/bash

pass() { printf "%-20s OK\n" "$1:"; }
fail() { printf "%-20s FAILED\n" "$1:"; }

if [ -z "$SKDB_BIN" ]; then
    if [ -z "$SKARGO_PROFILE" ]; then
        SKARGO_PROFILE=dev
    fi
    SKDB_BIN="skargo run -q --manifest-path ./sql/Skargo.toml --profile $SKARGO_PROFILE -- "
fi

SKDB=$SKDB_BIN

# Test that launches a bunch of unix process that insert numbers in a table
# concurrently. We check at the end that the sum of the numbers is correct.

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT
DBFILE="$TMP_DIR/test_data"
RESULT="$TMP_DIR/test_result"

$SKDB --init "$DBFILE"

echo 'create table t1(a INTEGER);' | $SKDB --data "$DBFILE"

for i in {0..100}
do
    command="$TMP_DIR/cmd$i.sql"
    seq $((i * 100)) $(((i+1) * 100)) | awk '{ printf "INSERT INTO t1 VALUES(%d);\n", $1 }' > "$command"
#    UNCOMMENT THIS IF YOU WANT A CORE DUMP
#    ulimit -c unlimited
    cat "$command" | $SKDB --data "$DBFILE" &
#    if [[ $? -eq 139 ]]; then
#       gdb -q $SKDB core -x /tmp/backtrace
#    fi
done
wait

echo "SELECT * FROM t1;" | $SKDB --data "$DBFILE" > "$RESULT"
sum=$(cat "$RESULT" | grep -E '^[0-9]+$' | awk '{x += $1} END {print x}')

if [[ sum -eq 51515050 ]]
then
  pass "CONCURRENT SYNC"
else
  fail "CONCURRENT SYNC"
fi

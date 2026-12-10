#!/bin/bash

pass() { printf "%-20s OK\n" "$1:"; }
fail() { printf "%-20s FAILED\n" "$1:"; }

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT
DBFILE="$TMP_DIR/test.db"
RESULT="$TMP_DIR/test_result"

if [ -z "$SKDB_BIN" ]; then
    if [ -z "$SKARGO_PROFILE" ]; then
        SKARGO_PROFILE=dev
    fi
    SKDB_BIN="skargo run -q --profile $SKARGO_PROFILE -- "
fi

SKDB=$SKDB_BIN

$SKDB --init "$DBFILE"

cat create.sql | $SKDB --data "$DBFILE"

for _ in {1..10}
do
    cat inserts.sql | $SKDB --data "$DBFILE" &
done
wait

echo "SELECT * FROM t1;" | $SKDB --data "$DBFILE" > "$RESULT"
sum=$(cat "$RESULT" | grep -E '^[0-9]+$' | awk '{x += $1} END { print (x == 1099511627776) }')

if [[ sum -eq 1 ]]
then
  pass "CONCURRENT SUM"
else
  fail "CONCURRENT SUM"
fi

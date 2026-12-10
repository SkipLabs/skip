#!/bin/bash

pass() { printf "%-40s OK\n" "$1:"; }
fail() { printf "%-40s FAILED\n" "$1:"; }

TMP_DIR=$(mktemp -d)
tailerID=""
cleanup() {
    if [ -n "$tailerID" ]; then
        kill "$tailerID" 2>/dev/null || true
        wait "$tailerID" 2>/dev/null || true
    fi
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

db="$TMP_DIR/db"
db_copy="$TMP_DIR/db_copy"
tailfile="$TMP_DIR/tailfile"
out1="$TMP_DIR/out1"
out2="$TMP_DIR/out2"

if [ -z "$SKDB_BIN" ]; then
    if [ -z "$SKARGO_PROFILE" ]; then
        SKARGO_PROFILE=dev
    fi
    SKDB_BIN="skargo run -q --profile $SKARGO_PROFILE -- "
fi

$SKDB_BIN --init "$db"
$SKDB_BIN --init "$db_copy"
skdb="$SKDB_BIN --data $db"
skdb_copy="$SKDB_BIN --data $db_copy"

echo "create table t1 (a INTEGER);" | $skdb
echo "create table t1 (a INTEGER);" | $skdb_copy

sessionID=$($skdb subscribe t1 --connect)

$skdb tail "$sessionID" --follow --read-spec > "$tailfile" \
    <<< '{"t1": {"filterExpr": "a > @bound", "filterParams": { "bound": 500 }, "expectedSchema": "(a INTEGER)"}}' &
tailerID=$!

for i in {1..1000}; do
    echo "insert into t1 values($i);"
done | $skdb

sleep 1

kill "$tailerID" 2>/dev/null || true
wait "$tailerID" 2>/dev/null || true
tailerID=""

cat "$tailfile" | $skdb_copy write-csv > /dev/null

echo "select * from t1 where a > 500;" | $skdb > "$out1"
echo "select * from t1;" | $skdb_copy > "$out2"

diff -q "$out1" "$out2"
if [ $? -eq 0 ]; then
    pass "TAIL FILTER PARAM TEST"
else
    fail "TAIL FILTER PARAM TEST"
fi

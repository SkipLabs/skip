#!/bin/bash

pass() { printf "%-76s OK\n" "TEST $1:"; }
fail() { printf "%-76s FAILED\n" "TEST $1:"; }

if [ -z "$SKDB_BIN" ]; then
    if [ -z "$SKARGO_PROFILE" ]; then
        SKARGO_PROFILE=dev
    fi
    SKDB_BIN="skargo run -q --profile $SKARGO_PROFILE -- "
fi

SKDB=$SKDB_BIN

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT
DBFILE="$TMP_DIR/test.db"
NOTIFY_FILE="$TMP_DIR/nn"

$SKDB --init "$DBFILE"

echo "create table t1 (a INTEGER);" | $SKDB --data "$DBFILE"

echo "create reactive view v1 as select * from t1;" | $SKDB --data "$DBFILE"

$SKDB subscribe v1 --connect --notify "$NOTIFY_FILE" --data "$DBFILE" > /dev/null

n1=$(cat "$NOTIFY_FILE")

echo "insert into t1 values(22);" | $SKDB --data "$DBFILE"

n2=$(cat "$NOTIFY_FILE")

echo "insert into t1 values(23);" | $SKDB --data "$DBFILE"

n3=$(cat "$NOTIFY_FILE")

if (( n1 < n2 ))
then
    pass "NOTIFY1"
else
    fail "NOTIFY1"
fi

if (( n2 < n3 ))
then
    pass "NOTIFY2"
else
    fail "NOTIFY2"
fi

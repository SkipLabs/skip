#!/bin/bash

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

$SKDB --init "$DBFILE"

echo "create table t1 (a INTEGER);" | $SKDB --data "$DBFILE"

(echo "begin transaction;"; for i in {1..2000}; do echo "insert into t1 values ($i);"; done; echo "commit;") | $SKDB --data "$DBFILE"

size1=$($SKDB size --data "$DBFILE")

$SKDB compact --data "$DBFILE"

size2=$($SKDB size --data "$DBFILE")

echo "delete from t1 where a > 0;" | $SKDB --data "$DBFILE"

$SKDB compact --data "$DBFILE"

size3=$($SKDB size --data "$DBFILE")

if (( size2 > size1 ));
then
    echo "TEST CHECKING IF SIZE WENT DOWN AFTER COMPACTION FAILED ($size2 > $size1)"
else
    echo "Compaction: OK ($size2 <= $size1)"
fi


if (( size3 > size2 ));
then
    echo "TEST CHECKING IF SIZE WENT DOWN AFTER DELETE FAILED ($size3 > $size2)"
else
    echo "Delete:     OK ($size3 <= $size2)"
fi

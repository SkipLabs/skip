#!/bin/bash
set -e
cd ../../examples

cleanup() {
    local pids
    pids=$(jobs -p)
    if [ -n "$pids" ]; then
        # shellcheck disable=SC2086 # word-split PID list
        kill $pids 2>/dev/null || true
        # shellcheck disable=SC2086 # word-split PID list
        wait $pids 2>/dev/null || true
    fi
}

trap cleanup EXIT

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 <stdout target> <stderr target> <platform>"
fi

if [ "$3" = "native" ]; then
    echo "Running 'groups' example on @skipruntime/native"
    SKIP_PLATFORM="native" node dist/groups.js >/dev/null &
else
    echo "Running 'groups' example on @skipruntime/wasm"
    node dist/groups.js >/dev/null &
fi

node dist/groups-server.js >/dev/null &

sleep 1 # give a moment for service to spin up
node dist/groups-client.js >"$1" 2>"$2"

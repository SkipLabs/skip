#!/bin/bash
#
# start the server and behave chaotically to test end-to-end resilience

SCRIPT_DIR=$( cd -- "$( dirname -- "${BASH_SOURCE[0]}" )" &> /dev/null && pwd )

if [ -n "${SKDB_SERVER:-}" ]; then
    if [ ! -x "$SKDB_SERVER" ]; then
        echo "SKDB_SERVER is not executable: $SKDB_SERVER" >&2
        exit 1
    fi
else
    for candidate in \
        "$SCRIPT_DIR/../../ts/tests/build/skdb-server" \
        "$SCRIPT_DIR/../../server-sk/target/host/release/skdb-server" \
        "$SCRIPT_DIR/../../server-sk/target/host/dev/skdb-server"
    do
        if [ -x "$candidate" ]; then
            SKDB_SERVER="$candidate"
            break
        fi
    done
    if [ -z "${SKDB_SERVER:-}" ]; then
        SKDB_SERVER=$(command -v skdb-server || true)
    fi
fi
if [ -z "${SKDB_SERVER:-}" ] || [ ! -x "$SKDB_SERVER" ]; then
    echo "skdb-server binary not found (run 'make -C sql build-server' or set SKDB_SERVER)" >&2
    exit 1
fi

################################################################################
# start server in background
################################################################################

SERVER_PID_FILE=$(mktemp)
PAUSED_PROCS_FILE=/tmp/chaos_paused_pids
rm -f $PAUSED_PROCS_FILE
SERVER_LOG=/tmp/server.log

SERVER_ARGS=(--mode forked)
if [ -f ~/.skdb/config.prop ]; then
    file=$(realpath ~/.skdb/config.prop)
    SERVER_ARGS+=(--config "$file")
fi

function start_server {
    "$SKDB_SERVER" "${SERVER_ARGS[@]}" > "$SERVER_LOG" 2>&1 &
    pid=$!
    echo "$pid" > "$SERVER_PID_FILE"
    echo "started server: $pid"
}

start_server

if [[ -z "$(cat "$SERVER_PID_FILE")" ]]
then
    echo "couldn't start server"
    exit 1
fi

handle_term() {
    # resume any paused processes so they can go down with the ship.
    # CONT should be idempotent
    cat $PAUSED_PROCS_FILE|xargs kill -CONT >/dev/null 2>&1
    kill "$(cat "$SERVER_PID_FILE")"
    rm -f "$SERVER_PID_FILE"
    rm -f $PAUSED_PROCS_FILE
}
trap 'handle_term' EXIT

monitor() {
    # currently don't do anything in response
    echo "Received SIGUSR1"
}
trap 'monitor' SIGUSR1


################################################################################
# behave chaotically
################################################################################

function kill_random_skdb_pid {
    # TODO: figure out how to only target processes that were recursively
    # spawned by the server_pid
    proc_type=$1
    signal=$2
    pid=$(pgrep -f "skdb.*$proc_type" | shuf -n 1)
    if [[ -n "$pid" ]]
    then
        if [[ "$signal" == "-STOP" ]]
        then
            echo "$pid" >> $PAUSED_PROCS_FILE
        fi
        kill "$signal" "$pid"
        echo "kill_random_skdb_pid: $proc_type, $signal, $pid, $?"
    fi
}

function restart_server {
    wait_to_restart=$1
    pid=$(cat "$SERVER_PID_FILE")
    kill -TERM "$pid"
    echo "restart_server: $pid, $?, $wait_to_restart"
    wait "$pid"
    sleep "$wait_to_restart"
    start_server
}

delay_secs=10
if [[ -n $1 ]]
then
    delay_secs=$1
fi
echo "Will do something chaotic every $delay_secs seconds"

targets=(
    "restart_server 0"
    "restart_server 1"
    "restart_server 60"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"
    "restart_server 120"

    "kill_random_skdb_pid tail -TERM"
    "kill_random_skdb_pid tail -KILL"
    "kill_random_skdb_pid tail -ABRT"

    "kill_random_skdb_pid write-csv -TERM"
    "kill_random_skdb_pid write-csv -KILL"
    "kill_random_skdb_pid write-csv -ABRT"

    # simulates a hung process
    "kill_random_skdb_pid tail -STOP"
    "kill_random_skdb_pid write-csv -STOP"
    # that can recover
    "kill_random_skdb_pid tail -CONT"
    "kill_random_skdb_pid write-csv -CONT"
)

while true
do
    sleep "$delay_secs" &
    wait $!
    rand=$(( RANDOM % ${#targets[@]} ))
    cmd=${targets[$rand]}
    # shellcheck disable=SC2086 # Not sure what is intended here
    eval $cmd
done

wait "$SERVER_PID"

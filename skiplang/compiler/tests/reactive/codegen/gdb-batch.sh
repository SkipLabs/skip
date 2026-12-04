#!/usr/bin/env bash
# Usage: gdb-batch.sh GDB COMMAND_FILE BINARY
# Runs each line of COMMAND_FILE as its own -ex: in a -x script gdb stops at
# the first failing command (for instance a variable optimized away at -O2)
# and the following commands never run.
gdb=$1; cmds=$2; bin=$3
args=()
while IFS= read -r line; do
  [[ -z ${line//[[:space:]]/} ]] || args+=(-ex "$line")
done < "$cmds"
exec "$gdb" -nx -batch "${args[@]}" "$bin"

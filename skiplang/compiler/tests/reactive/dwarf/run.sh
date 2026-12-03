#!/usr/bin/env bash
# Rebuild the DWARF prototypes and print what gdb and lldb show for each.
# See ../../../src/reactive/DWARF.md, sections 4, 5 and 9.
#
# Usage: ./run.sh [OUT_DIR] [gdb|lldb|both]   (default: /tmp/skc-dwarf both)
# Binaries are named <case>_O<level>, so -O0 and -O2 builds never overwrite
# each other. gdb is always run with -batch.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-/tmp/skc-dwarf}
WHICH=${2:-both}
LLVM=${LLVM_BIN:-/usr/lib/llvm-20/bin}
LLDB=${LLDB:-lldb-20}
GDB=${GDB:-gdb}

mkdir -p "$OUT"
cd "$OUT" || exit 1
: >t.sk # source file named by the prototypes; silences "No such file"

"$LLVM/clang" -g -O0 -c "$HERE/harness.c" -o harness.o || exit 1

# case : variables to print
CASES=(
  "valid_array_object:*arr arrh->length *obj obj->x+1"
  "valid_array_object_fake_use:*arr arrh->length *obj obj->x+1"
  "valid_fragments_only:p"
  "valid_fragments_string_object:p s *obj"
  "forbidden_dynamic_count_in_memory:arr s"
  "forbidden_dynamic_count_in_register:arr p s *obj"
  "forbidden_string_type_and_dynamic_count:arr p s *obj"
)

for entry in "${CASES[@]}"; do
  name=${entry%%:*}
  read -r -a vars <<<"${entry#*:}"
  for O in 0 2; do
    bin=${name}_O$O
    "$LLVM/llc" -O$O -filetype=obj "$HERE/$name.ll" -o "$bin.o" || continue
    "$LLVM/llvm-dwarfdump" --verify "$bin.o" >/dev/null ||
      echo "!! $bin: llvm-dwarfdump --verify failed"
    "$LLVM/clang" harness.o "$bin.o" -o "$bin" || continue

    if [[ $WHICH == both || $WHICH == lldb ]]; then
      echo "== lldb $bin"
      args=(-b -o "settings set target.disable-aslr false" -o "b f" -o run)
      # `frame variable` uses the DWARF types as is (incomplete arrays
      # included); `expr` is only needed for arithmetic.
      for v in "${vars[@]}"; do
        if [[ $v == *+* ]]; then args+=(-o "expr $v"); else args+=(-o "frame variable $v"); fi
      done
      timeout 60 "$LLDB" "${args[@]}" "./$bin" 2>&1 |
        grep -aE '^\(|error|crash|unhandled' | grep -av '^(lldb)'
    fi
    if [[ $WHICH == both || $WHICH == gdb ]]; then
      echo "== gdb $bin"
      args=(-batch -ex "b f" -ex run)
      for v in "${vars[@]}"; do args+=(-ex "p $v"); done
      timeout 60 "$GDB" "${args[@]}" "./$bin" 2>&1 |
        grep -aE '^\$|error|Cannot|Recursive|optimized out|No symbol'
    fi
  done
done

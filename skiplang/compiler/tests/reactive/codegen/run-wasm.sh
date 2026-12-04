#!/bin/bash
# Wasm32 codegen tests for `skc --target=wasm32-unknown-unknown` (reactive backend).
#
# Requires a wasm32 stdlib sysroot (`skargo build --target wasm32-unknown-unknown`
# in skiplang/prelude). Runs LLVM verification on every emitted unit, links with
# wasm-ld at -O0 and -O2 (ThinLTO), checks incremental edits (--init/--data),
# and executes the resulting .wasm modules under Node.js when available.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../../.." && pwd)
SKC=${SKC:-"$repo/skiplang/compiler/target/host/release/skc"}
WASM_SYSROOT=${WASM_SYSROOT:-"$repo/skiplang/prelude/target/wasm32-unknown-unknown/dev/deps"}
if [ -n "${LLVM:-}" ]; then
  LLVM_DIR=$LLVM
elif [ -n "${LLVM_BIN:-}" ]; then
  LLVM_DIR=$LLVM_BIN
elif [ -x /usr/lib/llvm-20/bin/opt ]; then
  LLVM_DIR=/usr/lib/llvm-20/bin
else
  opt_bin=$(command -v opt || true)
  LLVM_DIR=${opt_bin:+$(dirname "$opt_bin")}
  LLVM_DIR=${LLVM_DIR:-/usr/lib/llvm-20/bin}
fi
NODE=${NODE:-$(command -v node || true)}
out=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/skc-codegen-wasm.XXXXXX")}
cleanup_out=false
if [ -z "${OUT_DIR:-}" ]; then
  cleanup_out=true
  trap 'rm -rf "$out"' EXIT
fi

export PATH="$LLVM_DIR:$PATH"
unset LD_LIBRARY_PATH

if [ ! -d "$WASM_SYSROOT" ] || ! ls "$WASM_SYSROOT"/libstd-*.sklib >/dev/null 2>&1; then
  echo "SKIP wasm tests: no wasm32 libstd in $WASM_SYSROOT"
  exit 0
fi

mkdir -p "$out"
fail=0

# Expected output for run_smoke(5):
#   areaSum = 3*25 + 5*6 = 105
#   kindSum = 5 + 11 = 16
#   mpOk*1000 = 1000
#   sw = 10 + 20 + 99 = 129
#   bs = 5, b0 = 97, strOk = 1
#   vSum = (0+1+2+3+4) + 2*10 + 5*1 = 35
#   withVal = 5 + 10 = 15
#   caught*10 = 5 * 10 = 50
#   gSum = 0 + 4 + 16 + 36 = 56
#   peq = 1, fok = 1
#   storeSum = 2 * (50 + 6 + 7 + 8 + 9 + 10) = 180
# Total = 1691
expected_initial=1691
# After editing `vs.first.value * 2` -> `vs.first.value * 3`:
#   storeSum = 3 * 90 = 270 (+90) -> Total = 1781
expected_edited=1781

for opt in O0 O2; do
  cp "$here/wasm/smoke.sk.in" "$out/smoke-$opt.sk"
  wasm="$out/smoke-$opt.wasm"
  db="$out/smoke-$opt.db"
  if ! "$SKC" "-$opt" --init "$db" \
      --target=wasm32-unknown-unknown --sysroot "$WASM_SYSROOT" \
      -o "$wasm" "$out/smoke-$opt.sk" > "$out/smoke-$opt.log" 2>&1; then
    echo "FAIL wasm smoke -$opt: compilation (see $out/smoke-$opt.log)"
    fail=1; continue
  fi
  for ll in "$wasm.objs"/*.ll; do
    if ! "$LLVM_DIR/opt" -passes=verify -disable-output "$ll" > "$out/smoke-$opt.verify" 2>&1 ||
       [ -s "$out/smoke-$opt.verify" ]; then
      echo "FAIL wasm smoke -$opt: LLVM verifier on $ll"
      fail=1; continue 2
    fi
  done
  if [ -n "$NODE" ]; then
    if ! got=$("$NODE" "$here/wasm/run-wasm.mjs" "$wasm" 5); then
      echo "FAIL wasm smoke -$opt: node execution failed"
      fail=1; continue
    fi
    if [ "$got" != "$expected_initial" ]; then
      echo "FAIL wasm smoke -$opt: got $got, expected $expected_initial"
      fail=1; continue
    fi
  fi
  echo "ok   wasm smoke -$opt"

  # Incremental edit: change multiplier 2 -> 3 and rebuild with --data.
  sleep 1
  sed 's/vs\.first\.value \* 2/vs.first.value * 3/' "$out/smoke-$opt.sk" > "$out/smoke-$opt.sk.tmp"
  mv "$out/smoke-$opt.sk.tmp" "$out/smoke-$opt.sk"
  if ! "$SKC" "-$opt" --data "$db" \
      --target=wasm32-unknown-unknown --sysroot "$WASM_SYSROOT" \
      -o "$wasm" "$out/smoke-$opt.sk" > "$out/smoke-$opt-edit.log" 2>&1; then
    echo "FAIL wasm smoke -$opt edit: compilation (see $out/smoke-$opt-edit.log)"
    fail=1; continue
  fi
  if [ -n "$NODE" ]; then
    if ! got=$("$NODE" "$here/wasm/run-wasm.mjs" "$wasm" 5); then
      echo "FAIL wasm smoke -$opt edit: node execution failed"
      fail=1; continue
    fi
    if [ "$got" != "$expected_edited" ]; then
      echo "FAIL wasm smoke -$opt edit: got $got, expected $expected_edited"
      fail=1; continue
    fi
  fi
  echo "ok   wasm smoke -$opt (incremental edit)"
done

if [ "$fail" -ne 0 ] && [ "$cleanup_out" = true ]; then
  trap - EXIT
  echo "Kept failing wasm test artifacts in $out" >&2
fi

exit $fail

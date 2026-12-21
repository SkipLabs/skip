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
NODE_TS=()
if [ -n "$NODE" ]; then
  NODE_TS=("$NODE" --experimental-strip-types --disable-warning=ExperimentalWarning)
fi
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
    if ! got=$("${NODE_TS[@]}" "$here/wasm/run-wasm.mts" "$wasm" 5); then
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
    if ! got=$("${NODE_TS[@]}" "$here/wasm/run-wasm.mts" "$wasm" 5); then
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

# Wasm32 `@gc` region-scope test: verifies void O(1) reclaim, single/multi-ptr
# return with DAG sharing, direct throw, transitive unwind through Wasm EH
# `cleanuppad`, write-barrier escape fallback, and nested `@gc` scopes.
cat > "$out/gc_region_wasm.sk" <<'EOF'
class WNode(val: Int, next: ?WNode)
mutable class WMBox(mutable ptr: ?WNode)
class WRegionExn(code: Int) extends Exception {
  fun getMessage(): String {
    `WRegionExn(${this.code})`
  }
}

@gc
fun wVoidScratch(n: Int): Int {
  acc = 0;
  for (i in Range(0, n)) {
    node = WNode(i, None());
    !acc = acc + node.val
  };
  acc
}

@gc
fun wSingleReturn(n: Int): WNode {
  last = WNode(0, None());
  for (i in Range(1, n)) {
    !last = WNode(i, None())
  };
  last
}

@gc
fun wMultiReturn(n: Int): (WNode, WNode) {
  shared = WNode(777, None());
  last = WNode(0, None());
  for (i in Range(1, n)) {
    !last = WNode(i, None())
  };
  (WNode(1, Some(shared)), WNode(last.val, Some(shared)))
}

@gc
fun wDirectThrow(n: Int): Int {
  s = 0;
  for (i in Range(0, n)) {
    node = WNode(i, None());
    !s = s + node.val
  };
  throw WRegionExn(s)
}

@no_inline
fun wThrowHelper(c: Int): Int {
  throw WRegionExn(c)
}

@gc
fun wTransitiveUnwind(n: Int): Int {
  s = 0;
  for (i in Range(0, n)) {
    node = WNode(i, None());
    !s = s + node.val
  };
  wThrowHelper(s + 1)
}

@gc
fun wEscaping(box: mutable WMBox, n: Int): void {
  for (i in Range(0, n)) {
    node = WNode(i, None());
    if (i == n - 1) box.!ptr = Some(node)
  }
}

@gc
fun wNestedOuter(n: Int): Int {
  a = wSingleReturn(n);
  b = wSingleReturn(n + 1);
  a.val + b.val
}

@export("run_smoke")
fun run_smoke(arg: Int): Int {
  v = wVoidScratch(arg * 100);
  s = wSingleReturn(arg * 100);
  (m1, m2) = wMultiReturn(arg * 100);
  dt = try {
    wDirectThrow(arg * 10)
  } catch {
  | WRegionExn(c) -> c
  | _ -> -1
  };
  uw = try {
    wTransitiveUnwind(arg * 10)
  } catch {
  | WRegionExn(c) -> c
  | _ -> -1
  };
  box = mutable WMBox(None());
  wEscaping(box, arg * 100);
  esc = box.ptr match {
  | Some(nd) -> nd.val
  | None() -> -1
  };
  nest = wNestedOuter(arg * 100);
  sh1 = m1.next.fromSome().val;
  sh2 = m2.next.fromSome().val;
  // For arg=5:
  // v = sum(0..499) = 124750, s = 499, sh1 = 777, sh2 = 777, m2 = 499
  // dt = sum(0..49) = 1225, uw = 1226, esc = 499, nest = 499 + 500 = 999
  // Total = 131251
  v + s.val + sh1 + sh2 + m2.val + dt + uw + esc + nest
}
EOF

for opt in O0 O2; do
  wasm_gc="$out/gc_region_wasm-$opt.wasm"
  if ! "$SKC" "-$opt" \
      --target=wasm32-unknown-unknown --sysroot "$WASM_SYSROOT" \
      -o "$wasm_gc" "$out/gc_region_wasm.sk" > "$out/gc_region_wasm-$opt.log" 2>&1; then
    echo "FAIL wasm @gc region scope -$opt: compilation (see $out/gc_region_wasm-$opt.log)"
    fail=1; continue
  fi
  for ll in "$wasm_gc.objs"/*.ll; do
    if ! "$LLVM_DIR/opt" -passes=verify -disable-output "$ll" > "$out/gc_region_wasm-$opt.verify" 2>&1 ||
       [ -s "$out/gc_region_wasm-$opt.verify" ]; then
      echo "FAIL wasm @gc region scope -$opt: LLVM verifier on $ll"
      fail=1; continue 2
    fi
  done
  if ! grep -q "@SKIP_gc_region_enter" "$wasm_gc.objs"/*.ll ||
     ! grep -q "@SKIP_gc_region_unwind" "$wasm_gc.objs"/*.ll; then
    echo "FAIL wasm @gc region scope -$opt: missing SKIP_gc_region_* IR calls"
    fail=1; continue
  fi
  if [ -n "$NODE" ]; then
    if ! got=$("${NODE_TS[@]}" "$here/wasm/run-wasm.mts" "$wasm_gc" 5); then
      echo "FAIL wasm @gc region scope -$opt: node execution failed"
      fail=1; continue
    fi
    if [ "$got" != "131251" ]; then
      echo "FAIL wasm @gc region scope -$opt: got $got, expected 131251"
      fail=1; continue
    fi
  fi
  echo "ok   wasm @gc region scope -$opt"
done

# Wasm32 Skip-level GC edge-case test (#2057): exercises exception payload
# survival across @gc unwind (N2), OLD large-object region exit (N4), >64
# nested @gc throws without region_depth leak (N9), live locals rooted across
# @may_alloc try/catch Invoke (C1), and single-field mutable stack-box updated
# across GC / try-catch (C2).
cat > "$out/gc_edge_cases_wasm.sk" <<'EOF'
class WPayload(tag: String, items: Array<Int>) uses Equality
class WPayloadExn(payload: WPayload) extends Exception {
  fun getMessage(): String {
    `${this.payload.tag}:${this.payload.items.size()}`
  }
}
mutable class WSingleRefBox(mutable value: String)

@no_inline
fun wAllocScratch(fill: Int): Int {
  chunks = Array::fillBy(64, i -> Array::fill(1024, fill + i));
  chunks.size()
}

@no_inline
@gc
fun wGcThrowPayload(tag: String, count: Int): Int {
  n = wAllocScratch(5);
  items = Array::fillBy(count, i -> i * 2 + n);
  throw WPayloadExn(WPayload(`${tag}-${n}`, items))
}

@no_inline
@gc
fun wGcNestedThrow(depth: Int, tag: String): void {
  _ = Array::fillBy(4, i -> `${tag}-${i}`);
  if (depth <= 0) {
    throw WPayloadExn(WPayload(tag, Array[depth, 1]))
  };
  wGcNestedThrow(depth - 1, tag)
}

@no_inline
@gc
fun wGcOldLargeExit(round: Int): Int {
  // > 16 KiB large array promoted to OLD gen via localGC() before region exit.
  big = Array::fill(4096, round);
  _ = Array::fillBy(16, i -> Array::fill(1024, i));
  localGC();
  big.size()
}

@no_inline
fun wAllocatingCallee(round: Int, shouldThrow: Bool): String {
  _ = Array::fillBy(24, i -> Array::fill(1024, round + i));
  localGC();
  if (shouldThrow) {
    throw WPayloadExn(WPayload(`err-${round}`, Array[round]))
  };
  `ok-${round}`
}

@export("run_smoke")
fun run_smoke(arg: Int): Int {
  // N2: exception carrying heap fields survives @gc unwind + overwrite
  caught: ?WPayloadExn = None();
  try {
    _ = wGcThrowPayload("n2", arg + 3)
  } catch {
  | e @ WPayloadExn _ -> !caught = Some(e)
  | exn -> throw exn
  };
  _ = wAllocScratch(99);
  e = caught.fromSome();
  n2Ok = if (
    e.getMessage() == `n2-64:${arg + 3}` &&
    e.payload.items[arg + 2] == (arg + 2) * 2 + 64
  ) 1 else 0;

  // N4: OLD large object freed on @gc exit
  largeSum = 0;
  for (r in Range(0, 6)) !largeSum = largeSum + wGcOldLargeExit(r);
  n4Ok = if (largeSum == 6 * 4096) 1 else 0;

  // N9: > 64 nested @gc throws must not leak region_depth
  throws = 0;
  for (i in Range(0, 72)) {
    try {
      wGcNestedThrow(2, `t-${i}`)
    } catch {
    | WPayloadExn _ -> !throws = throws + 1
    | exn -> throw exn
    }
  };
  n9Ok = if (throws == 72) 1 else 0;

  // C1: live locals rooted across try/catch Invoke calling allocating helper
  c1Ok = 1;
  for (r in Range(0, 6)) {
    liveStr = `keep-${r}-` + "x".repeat(32);
    liveArr = Array::fillBy(4, i -> r * 10 + i);
    out = try {
      wAllocatingCallee(r, r % 2 == 1)
    } catch {
    | ex @ WPayloadExn _ -> ex.getMessage()
    | exn -> throw exn
    };
    expected = if (r % 2 == 1) `err-${r}:1` else `ok-${r}`;
    if (
      liveStr != `keep-${r}-` + "x".repeat(32) ||
      liveArr[3] != r * 10 + 3 ||
      out != expected
    ) {
      !c1Ok = 0
    }
  };

  // C2: single-field mutable stack-box updated across GC + try/catch
  box = mutable WSingleRefBox("init-" + "a".repeat(16));
  c2Ok = 1;
  for (r in Range(0, 8)) {
    _ = Array::fillBy(16, i -> Array::fill(1024, i));
    localGC();
    next = `box-${r}-` + "b".repeat(32);
    box.!value = next;
    _ = try {
      wAllocatingCallee(r, r % 3 == 0)
    } catch {
    | WPayloadExn _ -> "caught"
    | exn -> throw exn
    };
    if (box.value != `box-${r}-` + "b".repeat(32)) {
      !c2Ok = 0
    }
  };

  n2Ok * 10000 + n4Ok * 1000 + n9Ok * 100 + c1Ok * 10 + c2Ok
}
EOF

for opt in O0 O2; do
  wasm_edge="$out/gc_edge_cases_wasm-$opt.wasm"
  if ! "$SKC" "-$opt" \
      --target=wasm32-unknown-unknown --sysroot "$WASM_SYSROOT" \
      -o "$wasm_edge" "$out/gc_edge_cases_wasm.sk" > "$out/gc_edge_cases_wasm-$opt.log" 2>&1; then
    echo "FAIL wasm GC edge cases -$opt: compilation (see $out/gc_edge_cases_wasm-$opt.log)"
    fail=1; continue
  fi
  for ll in "$wasm_edge.objs"/*.ll; do
    if ! "$LLVM_DIR/opt" -passes=verify -disable-output "$ll" > "$out/gc_edge_cases_wasm-$opt.verify" 2>&1 ||
       [ -s "$out/gc_edge_cases_wasm-$opt.verify" ]; then
      echo "FAIL wasm GC edge cases -$opt: LLVM verifier on $ll"
      fail=1; continue 2
    fi
  done
  if [ -n "$NODE" ]; then
    if ! got=$("${NODE_TS[@]}" "$here/wasm/run-wasm.mts" "$wasm_edge" 5); then
      echo "FAIL wasm GC edge cases -$opt: node execution failed"
      fail=1; continue
    fi
    if [ "$got" != "11111" ]; then
      echo "FAIL wasm GC edge cases -$opt: got $got, expected 11111"
      fail=1; continue
    fi
  fi
  echo "ok   wasm GC edge cases -$opt"
done

# Stack-first layout check (issue #90 §6): the wasm link must place the 64 KiB
# shadow stack at the START of linear memory so a stack overflow traps instead
# of growing down into the data segment. Force the classic wasm-ld path
# (SKC_LINKER=lld) so this pins wasm-ld's layout; filin's in-memory linker
# already lays out stack-first natively and is pinned by its own tests.
cp "$here/wasm/smoke.sk.in" "$out/stack_first.sk"
wasm_sf="$out/stack_first.wasm"
if ! SKC_LINKER=lld "$SKC" -O0 \
    --target=wasm32-unknown-unknown --sysroot "$WASM_SYSROOT" \
    -o "$wasm_sf" "$out/stack_first.sk" > "$out/stack_first.log" 2>&1; then
  echo "FAIL wasm stack-first: compilation (see $out/stack_first.log)"
  fail=1
elif [ -n "$NODE" ]; then
  if ! "${NODE_TS[@]}" "$here/wasm/check-stack-first.mts" "$wasm_sf"; then
    echo "FAIL wasm stack-first: layout check (SKC_LINKER=lld)"
    fail=1
  else
    echo "ok   wasm stack-first layout (SKC_LINKER=lld)"
  fi
  # Smoke: the stack-first module must still run correctly under Node.
  if ! got=$("${NODE_TS[@]}" "$here/wasm/run-wasm.mts" "$wasm_sf" 5); then
    echo "FAIL wasm stack-first: node execution failed"
    fail=1
  elif [ "$got" != "$expected_initial" ]; then
    echo "FAIL wasm stack-first: got $got, expected $expected_initial"
    fail=1
  else
    echo "ok   wasm stack-first smoke (SKC_LINKER=lld)"
  fi
  # The -O2 smoke artifact also links through wasm-ld (ThinLTO disables the
  # filin fast path); pin its layout too when it was built above.
  if [ -f "$out/smoke-O2.wasm" ]; then
    if ! "${NODE_TS[@]}" "$here/wasm/check-stack-first.mts" "$out/smoke-O2.wasm"; then
      echo "FAIL wasm stack-first: -O2 (ThinLTO) layout check"
      fail=1
    else
      echo "ok   wasm stack-first layout (-O2 ThinLTO)"
    fi
  fi
fi

if [ "$fail" -ne 0 ] && [ "$cleanup_out" = true ]; then
  trap - EXIT
  echo "Kept failing wasm test artifacts in $out" >&2
fi

exit $fail

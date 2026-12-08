#!/usr/bin/env bash
# Compile each *.sk.in with `skc` (reactive backend, default), run it, and compare its
# output with the matching .expected file (the output of the existing
# backend). Checks each LLVM module with the verifier and the DWARF of its
# object with llvm-dwarfdump --verify. Then again at -O2 (inlining), output
# and verifier only. PROGRAM.ll-must and PROGRAM-O2.ll-must list extended
# regexps that the LLVM of the program must match (at -O0 and -O2); at -O2
# a line prefixed with "! " must match no LLVM line, and one prefixed with
# "= N " exactly N lines; "in SYMBOL: " restricts a line to the LLVM definition of SYMBOL.
#
# Usage: ./run.sh [SKC_DIR] [OUT_DIR]
#   SKC_DIR: directory holding skc and deps/ (default: target/host/release)
set -u
here=$(cd "$(dirname "$0")" && pwd)
skc_dir=${1:-$here/../../../target/host/release}
skc_dir=$(cd "$skc_dir" && pwd)
out=${2:-/tmp/skc-codegen}
mkdir -p "$out"
out=$(cd "$out" && pwd)
mode=${REACTIVE_MODE:-all}
if [ -n "${LLVM_BIN:-}" ]; then
  LLVM=$LLVM_BIN
elif [ -x /usr/lib/llvm-20/bin/opt ]; then
  LLVM=/usr/lib/llvm-20/bin
else
  opt_bin=$(command -v opt || true)
  LLVM=${opt_bin:+$(dirname "$opt_bin")}
  LLVM=${LLVM:-/usr/lib/llvm-20/bin}
fi
TIMEOUT_BIN=$(command -v timeout || command -v gtimeout || true)
run_timeout() {
  local secs=$1
  shift
  if [ -n "$TIMEOUT_BIN" ]; then
    "$TIMEOUT_BIN" "$secs" "$@"
  else
    "$@"
  fi
}
unset LD_LIBRARY_PATH
fail=0
for src in "$here"/*.sk.in; do
  name=$(basename "$src" .sk.in)
  cp "$src" "$out/$name.sk"
  if [ "$mode" != "o2" ]; then
    if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
        -g --export-function-as main=skip_main -O0 \
        -o "$name.bin" "$name.sk" > "$name.log" 2>&1); then
      echo "FAIL $name: compilation (see $out/$name.log)"; fail=1; continue
    fi
    if ! "$out/$name.bin" > "$out/$name.out" 2>&1; then
      echo "FAIL $name: runtime exit status $? (see $out/$name.out)"; fail=1; continue
    fi
    if ! diff -u "$here/$name.expected" "$out/$name.out"; then
      echo "FAIL $name: output"; fail=1; continue
    fi
    # One LLVM module per unit (src/reactive/Link.sk). The LLVM verifier drops
    # invalid debug info with only a warning: fail on it. Compiled at -O0, as
    # the verification always was: at -O2 and above, LLVM adds base types for
    # DW_OP_convert (DW_ATE_unsigned_N) that it leaves out of .debug_names,
    # which llvm-dwarfdump --verify reports (one module or several alike).
    bad=0
    for ll in "$out/$name.bin.objs"/*.ll; do
      if ! "$LLVM/opt" -passes=verify -disable-output "$ll" > "$out/$name.verify" 2>&1 ||
          [ -s "$out/$name.verify" ]; then
        cat "$out/$name.verify"
        echo "FAIL $name: LLVM verifier on $ll (see $out/$name.verify)"; bad=1; break
      fi
      "$LLVM/llvm-dwarfdump" --verify "${ll%.ll}.o" > "$out/$name.dwarf" 2>&1 ||
        { echo "FAIL $name: DWARF of ${ll%.ll}.o (see $out/$name.dwarf)"; bad=1; break; }
    done
    # Attributes of the emitted LLVM (PROGRAM.ll-must, one regexp per line).
    if [ $bad = 0 ] && [ -f "$here/$name.ll-must" ]; then
      while IFS= read -r re; do
        case "$re" in "#"*|"") continue;; esac
        cat "$out/$name.bin.objs"/*.ll | grep -Eq -- "$re" ||
          { echo "FAIL $name: no LLVM line matches $re"; bad=1; break; }
      done < "$here/$name.ll-must"
    fi
    [ $bad = 0 ] || { fail=1; continue; }
    echo "ok   $name"
  fi
  [ "$mode" != "o0" ] || continue
  # Again at -O2, where the inliner runs (src/reactive/Inline.sk): same
  # output, every module valid. Not the DWARF (see above).
  if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
      --export-function-as main=skip_main -O2 \
      -o "$name-O2.bin" "$name.sk" > "$name-O2.log" 2>&1); then
    echo "FAIL $name -O2: compilation (see $out/$name-O2.log)"; fail=1; continue
  fi
  if ! "$out/$name-O2.bin" > "$out/$name-O2.out" 2>&1; then
    echo "FAIL $name -O2: runtime exit status $? (see $out/$name-O2.out)"; fail=1; continue
  fi
  if ! diff -u "$here/$name.expected" "$out/$name-O2.out"; then
    echo "FAIL $name -O2: output"; fail=1; continue
  fi
  for ll in "$out/$name-O2.bin.objs"/*.ll; do
    if ! "$LLVM/opt" -passes=verify -disable-output "$ll" > "$out/$name-O2.verify" 2>&1 ||
        [ -s "$out/$name-O2.verify" ]; then
      cat "$out/$name-O2.verify"
      echo "FAIL $name -O2: LLVM verifier on $ll (see $out/$name-O2.verify)"
      fail=1; continue 2
    fi
  done
  if [ -f "$here/$name-O2.ll-must" ]; then
    while IFS= read -r re; do
      case "$re" in "#"*|"") continue;; esac
      scope=
      case "$re" in "in "*) scope=${re#in }; scope=${scope%%: *}; re=${re#in "$scope": };; esac
      case "$re" in
        "= "*) want=${re#= }; want=${want%% *}; re=${re#= "$want" };;
        "! "*) want=0; re=${re#! };;
        *) want=any;;
      esac
      if [ -n "$scope" ]; then
        body=$(cat "$out/$name-O2.bin.objs"/*.ll |
          awk -v s="@\"$scope\"(" '/^define / { p = index($0, s) > 0 } p; /^}/ { p = 0 }')
        if [ -z "$body" ]; then
          echo "FAIL $name -O2: symbol $scope not found in LLVM IR"
          fail=1; continue 2
        fi
        count=$(printf '%s\n' "$body" | grep -Ec -- "$re")
      else
        count=$(cat "$out/$name-O2.bin.objs"/*.ll | grep -Ec -- "$re")
      fi
      if [ "$want" = any ] && [ "$count" -gt 0 ] || [ "$want" = "$count" ]; then continue; fi
      echo "FAIL $name -O2: $count LLVM lines match $re (expected $want)"
      fail=1; continue 2
    done < "$here/$name-O2.ll-must"
  fi
  echo "ok   $name -O2"
done
if [ "$mode" = "o2" ]; then
  exit $fail
fi
# Debug info is off by default and enabled explicitly with -g / --debug-info
# (independent of --release and -O).
for mode in "default:-O0" "release:--release -O2" "O3:-O3"; do
  tag=${mode%%:*}; read -r -a flags <<< "${mode#*:}"
  if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
      --export-function-as main=skip_main "${flags[@]}" \
      -o "min-$tag.bin" min.sk > "min-$tag.log" 2>&1); then
    echo "FAIL min -$tag: compilation (see $out/min-$tag.log)"; fail=1; continue
  fi
  if ! "$out/min-$tag.bin" > "$out/min-$tag.out" 2>&1; then
    echo "FAIL min -$tag: runtime exit status $?"; fail=1; continue
  fi
  if ! diff -u "$here/min.expected" "$out/min-$tag.out"; then
    echo "FAIL min -$tag: output"; fail=1; continue
  fi
  if grep -qE '!dbg|!llvm\.dbg\.cu' "$out/min-$tag.bin.objs"/*.ll; then
    echo "FAIL min -$tag: debug info emitted without -g"; fail=1; continue
  fi
  if [ "$tag" = release ] && grep -qE 'call void @SKIP_unreachableWithExplanation\(.*Unreachable:' "$out/min-$tag.bin.objs"/*.ll; then
    echo "FAIL min -$tag: Unreachable explanation emitted in release"; fail=1; continue
  fi
  echo "ok   min -$tag"
done
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    -g --release -O2 --export-function-as main=skip_main \
    -o "min-release-g.bin" min.sk > "min-release-g.log" 2>&1); then
  echo "FAIL min -release -g: compilation (see $out/min-release-g.log)"; fail=1
elif ! grep -qE '!llvm\.dbg\.cu' "$out/min-release-g.bin.objs"/*.ll; then
  echo "FAIL min -release -g: no debug info emitted with -g"; fail=1
else
  echo "ok   min -release -g"
fi
# --no-link prints link arguments without running the linker.
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --no-link --export-function-as main=skip_main \
    -O0 -o "min-nolink.bin" min.sk > "min-nolink.out" 2>&1); then
  echo "FAIL min --no-link: compilation (see $out/min-nolink.out)"; fail=1
elif ! grep -q '^---LINK_ARGS_BEGIN---$' "$out/min-nolink.out" ||
     ! grep -q '^---LINK_ARGS_END---$' "$out/min-nolink.out" ||
     [ -e "$out/min-nolink.bin" ]; then
  echo "FAIL min --no-link: unexpected output or binary written"; fail=1
else
  echo "ok   min --no-link"
fi
# --emit=sklib builds a Skip library archive consumable by a dependent binary.
cat > "$out/libfoo.sk" <<'EOF'
module Foo;
fun answer(): Int {
  42
}
module end;
EOF
cat > "$out/use_foo.sk" <<'EOF'
fun main(): void {
  print_raw(Foo.answer().toString() + "\n")
}
EOF
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --emit=sklib --sklib-name=foo \
    -o "libfoo.sklib" libfoo.sk > "libfoo.log" 2>&1); then
  echo "FAIL --emit=sklib: compilation (see $out/libfoo.log)"; fail=1
elif ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    -L "$out" -l foo \
    --export-function-as main=skip_main -O0 -o "use_foo.bin" use_foo.sk \
    > "use_foo.log" 2>&1); then
  echo "FAIL --emit=sklib consumer: compilation (see $out/use_foo.log)"; fail=1
elif [ "$("$out/use_foo.bin")" != "42" ]; then
  echo "FAIL --emit=sklib consumer: wrong output"; fail=1
else
  echo "ok   --emit=sklib"
fi
# --emit=cdylib compiles PIC unit objects and prepares a -shared link.
cat > "$out/cdylib.sk" <<'EOF'
@cpp_export("sk_test_add")
fun test_add(a: Int, b: Int): Int {
  a + b
}
EOF
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --emit=cdylib --no-link -O0 \
    -o "libcdylib.so" cdylib.sk > "cdylib.out" 2>&1); then
  echo "FAIL --emit=cdylib: compilation (see $out/cdylib.out)"; fail=1
elif ! grep -q '^-shared$' "$out/cdylib.out" ||
     ! grep -q '^-fPIC$' "$out/cdylib.out"; then
  echo "FAIL --emit=cdylib: missing -fPIC or -shared in link args"; fail=1
else
  echo "ok   --emit=cdylib"
fi
# Frontend errors must report clean diagnostics (never backend invariant crashes).
cat > "$out/bad_type.sk" <<'EOF'
fun main(): void {
  x: Int = "not an int";
  print_raw(x.toString())
}
EOF
if (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --export-function-as main=skip_main -O0 \
    -o "bad_type.bin" bad_type.sk > "bad_type.out" 2>&1); then
  echo "FAIL frontend-error: bad_type unexpectedly succeeded"; fail=1
elif ! grep -q "Invalid annotation" "$out/bad_type.out" ||
     grep -q "Invariant violation" "$out/bad_type.out"; then
  echo "FAIL frontend-error: unexpected diagnostic (see $out/bad_type.out)"; fail=1
else
  echo "ok   frontend-error"
fi
# --batch compiles multiple units sharing stdlib typing, isolating failures.
cat > "$out/batch_ok1.sk" <<'EOF'
fun main(): void {
  print_raw("batch1\n")
}
EOF
cat > "$out/batch_ok2.sk" <<'EOF'
fun main(): void {
  print_raw("batch2\n")
}
EOF
cat > "$out/batch_mixed.manifest" <<EOF
$out/batch_ok1.bin main $out/batch_ok1.sk
$out/batch_bad.bin main $out/bad_type.sk
$out/batch_ok2.bin main $out/batch_ok2.sk
EOF
rm -f "$out/batch_ok1.bin" "$out/batch_ok2.bin" "$out/batch_bad.bin" "$out/batch_bad.bin.err"
if (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    -O0 --batch "$out/batch_mixed.manifest" \
    > "batch_mixed.log" 2>&1); then
  echo "FAIL --batch mixed: unexpectedly succeeded"; fail=1
elif [ "$("$out/batch_ok1.bin")" != "batch1" ] ||
     [ "$("$out/batch_ok2.bin")" != "batch2" ] ||
     [ -e "$out/batch_bad.bin" ] ||
     ! grep -q "Invalid annotation" "$out/batch_bad.bin.err"; then
  echo "FAIL --batch mixed: unexpected outputs (see $out/batch_mixed.log)"; fail=1
else
  echo "ok   --batch (mixed)"
fi
cat > "$out/batch_ok.manifest" <<EOF
$out/batch_ok1b.bin main $out/batch_ok1.sk
$out/batch_ok2b.bin main $out/batch_ok2.sk
EOF
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    -O0 --batch "$out/batch_ok.manifest" \
    > "batch_ok.log" 2>&1); then
  echo "FAIL --batch ok: compilation (see $out/batch_ok.log)"; fail=1
elif [ "$("$out/batch_ok1b.bin")" != "batch1" ] ||
     [ "$("$out/batch_ok2b.bin")" != "batch2" ]; then
  echo "FAIL --batch ok: wrong outputs"; fail=1
else
  echo "ok   --batch (ok)"
fi
# --emit=llvm-ir produces a single valid LLVM IR file without compiling .o files.
rm -rf "$out/min.ll" "$out/min.ll.objs"
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --emit=llvm-ir --export-function-as main=skip_main \
    -O0 -o "min.ll" min.sk > "min-ll.log" 2>&1); then
  echo "FAIL --emit=llvm-ir: compilation (see $out/min-ll.log)"; fail=1
elif ! "$LLVM/opt" -passes=verify -disable-output "$out/min.ll" > "$out/min-ll.verify" 2>&1 ||
     [ -s "$out/min-ll.verify" ] ||
     ls "$out/min.ll.objs"/*.o >/dev/null 2>&1; then
  echo "FAIL --emit=llvm-ir: invalid IR or unexpected .o files"; fail=1
else
  echo "ok   --emit=llvm-ir"
fi
# --disasm-function emits @disasm_function / @disasm_symbol markers (including
# under --emit=llvm-ir after llvm-link -S).
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --disasm-function main --emit=llvm-ir \
    --export-function-as main=skip_main -O0 -o "min-disasm.ll" min.sk \
    > "min-disasm.log" 2>&1); then
  echo "FAIL --disasm-function: compilation (see $out/min-disasm.log)"; fail=1
elif ! grep -q ';;; @disasm_function:' "$out/min-disasm.ll" ||
     ! grep -q ';;; @disasm_symbol:' "$out/min-disasm.ll"; then
  echo "FAIL --disasm-function: missing disasm markers in --emit=llvm-ir"; fail=1
else
  echo "ok   --disasm-function"
fi
# Unsupported --asan flag is rejected cleanly instead of silently ignored.
if (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --asan --export-function-as main=skip_main -O0 -o "min-asan.bin" min.sk \
    > "min-asan.log" 2>&1); then
  echo "FAIL --asan: unexpectedly succeeded"; fail=1
elif ! grep -q -- "--no-incremental-backend" "$out/min-asan.log"; then
  echo "FAIL --asan: missing guidance in diagnostic"; fail=1
else
  echo "ok   --asan rejected"
fi
# Incremental edit renaming a captured local in a closure must refresh its
# LiteralLazyGClass layout (regression test for SpecNodeKey contentHash).
cat > "$out/closure_edit.sk" <<'EOF'
fun runClosure(n: Int): Int {
  xs = mutable Vector[n];
  f = () -> { xs.push(1); xs.size() };
  f()
}
fun main(): void {
  print_raw(runClosure(10).toString() + "\n")
}
EOF
rm -rf "$out/closure_edit.db" "$out/closure_edit.bin" "$out/closure_edit.bin.objs"
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --init "$out/closure_edit.db" --export-function-as main=skip_main \
    -O0 -o "closure_edit.bin" closure_edit.sk > "closure_edit1.log" 2>&1); then
  echo "FAIL incremental-closure-capture (init): see $out/closure_edit1.log"; fail=1
else
  cat > "$out/closure_edit.sk" <<'EOF'
fun runClosure(n: Int): Int {
  extra = n + 1;
  xs = mutable Vector[extra];
  f = () -> { xs.push(extra); xs.size() };
  f()
}
fun main(): void {
  print_raw(runClosure(10).toString() + "\n")
}
EOF
  touch -t 200001010000.05 "$out/closure_edit.sk"
  if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
      --data "$out/closure_edit.db" --export-function-as main=skip_main \
      -O0 -o "closure_edit.bin" closure_edit.sk > "closure_edit2.log" 2>&1); then
    echo "FAIL incremental-closure-capture (edit): see $out/closure_edit2.log"; fail=1
  elif [ "$("$out/closure_edit.bin")" != "2" ]; then
    echo "FAIL incremental-closure-capture: wrong output"; fail=1
  else
    echo "ok   incremental-closure-capture"
  fi
fi
# Debug info with file/directory paths containing `!L0`, `!S{`, and `}`
# (regression test for ReactiveText.metaPieces and sharedRef escaping).
special_dir="$out/dir-!L0-!S{x}"
mkdir -p "$special_dir"
cp "$here/min.sk.in" "$special_dir/min.sk"
if ! (cd "$special_dir" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    -g --export-function-as main=skip_main \
    -O0 -o "min-special.bin" "$special_dir/min.sk" > "min-special.log" 2>&1); then
  echo "FAIL debug-special-path: compilation (see $special_dir/min-special.log)"; fail=1
elif ! diff -u "$here/min.expected" <("$special_dir/min-special.bin"); then
  echo "FAIL debug-special-path: output"; fail=1
else
  echo "ok   debug-special-path"
fi
# --verify runs ReactiveVerify (dominance, parallel block arrays, GC slot bounds).
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --verify --export-function-as main=skip_main \
    -O2 -o "generators-verify.bin" generators.sk > "generators-verify.log" 2>&1); then
  echo "FAIL --verify: compilation (see $out/generators-verify.log)"; fail=1
elif ! diff -u "$here/generators.expected" <("$out/generators-verify.bin"); then
  echo "FAIL --verify: output"; fail=1
else
  echo "ok   --verify"
fi
# --disasm-all skips forcing parametric functions as 0-targ roots.
cat > "$out/disasm_generic.sk" <<'EOF'
fun identityFn<T>(x: T): T {
  x
}
fun main(): void {
  print_raw(identityFn("disasm_ok") + "\n")
}
EOF
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --disasm-all --export-function-as main=skip_main \
    -O0 -o "disasm_generic.bin" disasm_generic.sk > "disasm_generic.log" 2>&1); then
  echo "FAIL --disasm-all generic: compilation (see $out/disasm_generic.log)"; fail=1
elif [ "$("$out/disasm_generic.bin")" != "disasm_ok" ]; then
  echo "FAIL --disasm-all generic: wrong output"; fail=1
else
  echo "ok   --disasm-all (generic)"
fi
# --stop-after-specialization stops before codegen/linking.
rm -rf "$out/stopped.bin" "$out/stopped.bin.objs"
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --stop-after-specialization --export-function-as main=skip_main \
    -O0 -o "stopped.bin" min.sk > "stopped.log" 2>&1); then
  echo "FAIL --stop-after-specialization: compilation (see $out/stopped.log)"; fail=1
elif [ -e "$out/stopped.bin" ] || [ -d "$out/stopped.bin.objs" ]; then
  echo "FAIL --stop-after-specialization: unexpected output emitted"; fail=1
else
  echo "ok   --stop-after-specialization"
fi
# --local-gc `@gc` region scope: void O(1) reclaim, single/multi-pointer return
# evacuation, direct throw + unwind safety, write-barrier escape fallback, and
# nested `@gc` scopes (verified with SK_GC_VERIFY_WB=1).
cat > "$out/gc_region_scope.sk" <<'EOF'
class RegionExn(msg: String) extends Exception {
  fun getMessage(): String {
    this.msg
  }
}

@gc
fun voidScratch(): void {
  xs = mutable Vector<String>[];
  for (i in Range(0, 80000)) {
    xs.push("scratch_" + i.toString())
  };
  void
}

@gc
fun singleReturn(tag: String): String {
  xs = mutable Vector<String>[];
  for (i in Range(0, 40000)) {
    xs.push(tag + "_" + i.toString())
  };
  xs[xs.size() - 1]
}

@gc
fun multiReturn(tag: String): (String, Array<String>) {
  shared = tag + "_shared";
  xs = mutable Vector<String>[];
  for (i in Range(0, 40000)) {
    xs.push("dead_" + i.toString())
  };
  (shared, Array[shared, tag + "_end"])
}

@gc
fun directThrow(tag: String): String {
  xs = mutable Vector<String>[];
  for (i in Range(0, 20000)) {
    xs.push("tmp_" + i.toString())
  };
  throw RegionExn(tag + "_thrown")
}

fun throwingHelper(tag: String): String {
  throw RegionExn(tag + "_unwound")
}

@gc
fun unwindThrough(tag: String): String {
  xs = mutable Vector<String>[];
  for (i in Range(0, 10000)) {
    xs.push("u_" + i.toString())
  };
  throwingHelper(tag)
}

@gc
fun mutateOuter(out: mutable Vector<String>): void {
  s = "escaped_" + out.size().toString();
  out.push(s)
}

@gc
fun nestedOuter(): String {
  a = singleReturn("in1");
  b = singleReturn("in2");
  a + "|" + b
}

fun main(): void {
  localGC();
  before = SKStore.obstackAllocatedBytes();
  voidScratch();
  after = SKStore.obstackAllocatedBytes();
  if (after > before + 2 * 1024 * 1024) {
    print_raw(`LEAK before=${before} after=${after}\n`);
    skipExit(1)
  };
  print_raw(singleReturn("s") + "\n");
  (m0, m1) = multiReturn("m");
  print_raw(`${m0},${m1[0]},${m1[1]}\n`);
  try {
    _ = directThrow("dt")
  } catch {
  | e -> print_raw(e.getMessage() + "\n")
  };
  try {
    _ = unwindThrough("uw")
  } catch {
  | e -> print_raw(e.getMessage() + "\n")
  };
  outer = mutable Vector<String>[];
  localGC();
  mutateOuter(outer);
  localGC();
  print_raw(outer[0] + "\n");
  print_raw(nestedOuter() + "\n")
}
EOF
rm -rf "$out/gc_region_scope.bin" "$out/gc_region_scope.bin.objs"
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --sysroot "$skc_dir/deps" \
    --export-function-as main=skip_main \
    -O0 -o "gc_region_scope.bin" gc_region_scope.sk > "gc_region_scope.log" 2>&1); then
  echo "FAIL default @gc region scope: compilation (see $out/gc_region_scope.log)"; fail=1
else
  gc_reg_out="$(SK_GC_VERIFY_WB=1 "$out/gc_region_scope.bin")"
  gc_reg_exp="$(printf 's_39999\nm_shared,m_shared,m_end\ndt_thrown\nuw_unwound\nescaped_0\nin1_39999|in2_39999')"
  if [ "$gc_reg_out" != "$gc_reg_exp" ]; then
    echo "FAIL default @gc region scope: output mismatch:"
    echo "got: $gc_reg_out"
    fail=1
  else
    echo "ok   default @gc region scope"
  fi
fi
# --no-gc falls back to classic obstack (coalesced SKIP_Obstack_alloc +
# SKIP_Obstack_collect without mixed null roots).
if ! (cd "$out" && run_timeout 300 "$skc_dir/skc" --no-gc --sysroot "$skc_dir/deps" \
    --export-function-as main=skip_main \
    -O2 -o "escape-nogc.bin" escape.sk > "escape-nogc.log" 2>&1); then
  echo "FAIL --no-gc escape: compilation (see $out/escape-nogc.log)"; fail=1
elif ! diff -u "$here/escape.expected" <("$out/escape-nogc.bin"); then
  echo "FAIL --no-gc escape: output"; fail=1
elif [ "$(cat "$out/escape-nogc.bin.objs"/*.ll | awk '/^define / { p = index($0, "@\"sk.twoPairs\"(") > 0 } p; /^}/ { p = 0 }' | grep -Ec -- '@SKIP_Obstack_alloc\(')" != "1" ]; then
  echo "FAIL --no-gc escape: expected 1 coalesced SKIP_Obstack_alloc in sk.twoPairs"; fail=1
else
  echo "ok   --no-gc obstack fallback"
fi
exit $fail

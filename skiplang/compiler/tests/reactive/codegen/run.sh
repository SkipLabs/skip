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
#        ./run.sh --list
#        ./run.sh --help
#   SKC_DIR: directory holding skc and deps/ (default: target/host/release)
#   REACTIVE_MODE: all (default), o0, or o2
#   REACTIVE_TESTS: optional whitespace- or comma-separated subset of case names
#     printed by `--list` (bare fixture or CLI names are also accepted)
set -u
here=$(cd "$(dirname "$0")" && pwd)
mode=${REACTIVE_MODE:-all}

usage() {
  cat <<'EOF'
Usage: ./run.sh [SKC_DIR] [OUT_DIR]
       ./run.sh --list
       ./run.sh --help

Environment variables:
  REACTIVE_MODE   all (default), o0, or o2
  REACTIVE_TESTS  whitespace- or comma-separated case names from `--list`
                  (bare fixture or CLI names are also accepted)
  LLVM_BIN        directory containing opt and llvm-dwarfdump
EOF
}

case "${1:-}" in
  -h|--help)
    usage
    exit 0
    ;;
esac

case "$mode" in
  all|o0|o2) ;;
  *)
    echo "Unknown REACTIVE_MODE: $mode (expected all, o0, or o2)" >&2
    exit 2
    ;;
esac

CLI_CASES=(
  debug-info
  no-link
  emit-sklib
  emit-cdylib
  frontend-error
  batch
  emit-llvm-ir
  disasm-function
  asan-rejected
  incremental-closure-capture
  debug-special-path
  verify
  disasm-all-generic
  stop-after-specialization
  gc-region-scope
)

list_fixtures() {
  local src
  for src in "$here"/*.sk.in; do
    [ -e "$src" ] || continue
    basename "$src" .sk.in
  done | LC_ALL=C sort
}

ALL_FIXTURES=()
while IFS= read -r fixture_name; do
  [ -n "$fixture_name" ] && ALL_FIXTURES+=("$fixture_name")
done < <(list_fixtures)

list_cases() {
  local name
  if [ "${#ALL_FIXTURES[@]}" -gt 0 ]; then
    for name in "${ALL_FIXTURES[@]}"; do
      printf 'fixture:%s\n' "$name"
    done
  fi
  if [ "$mode" != "o2" ]; then
    for name in "${CLI_CASES[@]}"; do
      printf 'cli:%s\n' "$name"
    done
  fi
}

if [ "${1:-}" = "--list" ]; then
  if [ "$#" -gt 1 ]; then
    echo "Unexpected argument after --list: $2" >&2
    exit 2
  fi
  list_cases
  exit 0
fi

case "${1:-}" in
  -*)
    echo "Unknown option: $1 (try --help)" >&2
    exit 2
    ;;
esac

is_known_fixture() {
  local needle=$1 item
  [ "${#ALL_FIXTURES[@]}" -gt 0 ] || return 1
  for item in "${ALL_FIXTURES[@]}"; do
    [ "$item" = "$needle" ] && return 0
  done
  return 1
}

is_known_cli() {
  local needle=$1 item
  for item in "${CLI_CASES[@]}"; do
    [ "$item" = "$needle" ] && return 0
  done
  return 1
}

SELECTED_FIXTURES=()
SELECTED_CLI=()

add_selected_fixture() {
  local name=$1 item
  if [ "${#SELECTED_FIXTURES[@]}" -gt 0 ]; then
    for item in "${SELECTED_FIXTURES[@]}"; do
      [ "$item" = "$name" ] && return 0
    done
  fi
  SELECTED_FIXTURES+=("$name")
}

add_selected_cli() {
  local name=$1 item
  if [ "${#SELECTED_CLI[@]}" -gt 0 ]; then
    for item in "${SELECTED_CLI[@]}"; do
      [ "$item" = "$name" ] && return 0
    done
  fi
  SELECTED_CLI+=("$name")
}

if [ "${REACTIVE_TESTS+set}" = set ]; then
  raw_tests=$(printf '%s' "$REACTIVE_TESTS" | tr ',\t\r\n' '    ')
  requested_tests=()
  read -r -a requested_tests <<< "$raw_tests" || true
  if [ "${#requested_tests[@]}" -eq 0 ]; then
    echo "REACTIVE_TESTS is set but contains no test names" >&2
    exit 2
  fi
  for token in "${requested_tests[@]}"; do
    case "$token" in
      fixture:*)
        fname=${token#fixture:}
        if ! is_known_fixture "$fname"; then
          echo "Unknown reactive fixture in REACTIVE_TESTS: $token" >&2
          exit 2
        fi
        add_selected_fixture "$fname"
        ;;
      cli:*)
        cname=${token#cli:}
        if [ "$mode" = "o2" ]; then
          echo "CLI test $token is not applicable in REACTIVE_MODE=o2" >&2
          exit 2
        fi
        if ! is_known_cli "$cname"; then
          echo "Unknown reactive CLI test in REACTIVE_TESTS: $token" >&2
          exit 2
        fi
        add_selected_cli "$cname"
        ;;
      *)
        if is_known_fixture "$token"; then
          add_selected_fixture "$token"
        elif is_known_cli "$token"; then
          if [ "$mode" = "o2" ]; then
            echo "CLI test $token is not applicable in REACTIVE_MODE=o2" >&2
            exit 2
          fi
          add_selected_cli "$token"
        else
          echo "Unknown test case in REACTIVE_TESTS: $token" >&2
          exit 2
        fi
        ;;
    esac
  done
else
  if [ "${#ALL_FIXTURES[@]}" -gt 0 ]; then
    SELECTED_FIXTURES=("${ALL_FIXTURES[@]}")
  fi
  if [ "$mode" != "o2" ]; then
    SELECTED_CLI=("${CLI_CASES[@]}")
  fi
fi

skc_dir=${1:-$here/../../../target/host/release}
if [ ! -d "$skc_dir" ]; then
  echo "SKC_DIR not found: $skc_dir" >&2
  exit 2
fi
skc_dir=$(cd "$skc_dir" && pwd) || exit 2
if [ -x "$skc_dir/skc" ] && [ -d "$skc_dir/deps" ]; then
  skc_bin="$skc_dir/skc"
  skc_sysroot="$skc_dir/deps"
elif [ -x "$skc_dir/bin/skc" ] && [ -d "$skc_dir/lib" ]; then
  skc_bin="$skc_dir/bin/skc"
  skc_sysroot="$skc_dir/lib"
else
  echo "SKC_DIR must contain skc+deps/ or bin/skc+lib/: $skc_dir" >&2
  exit 2
fi
out=${2:-/tmp/skc-codegen}
mkdir -p "$out" || exit 2
out=$(cd "$out" && pwd) || exit 2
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

ensure_fixture() {
  local name=$1
  cp "$here/$name.sk.in" "$out/$name.sk"
}

write_bad_type_sk() {
  cat > "$out/bad_type.sk" <<'EOF'
fun main(): void {
  x: Int = "not an int";
  print_raw(x.toString())
}
EOF
}

run_fixture() {
  local name=$1
  local bad ll re scope want body count
  ensure_fixture "$name"
  if [ "$mode" != "o2" ]; then
    if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
        -g --export-function-as main=skip_main -O0 \
        -o "$name.bin" "$name.sk" > "$name.log" 2>&1); then
      echo "FAIL $name: compilation (see $out/$name.log)"; return 1
    fi
    if ! "$out/$name.bin" > "$out/$name.out" 2>&1; then
      echo "FAIL $name: runtime exit status $? (see $out/$name.out)"; return 1
    fi
    if ! diff -u "$here/$name.expected" "$out/$name.out"; then
      echo "FAIL $name: output"; return 1
    fi
    # One LLVM module per unit (src/backend/Link.sk). The LLVM verifier drops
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
    if [ "$bad" = 0 ] && [ -f "$here/$name.ll-must" ]; then
      while IFS= read -r re; do
        case "$re" in "#"*|"") continue;; esac
        cat "$out/$name.bin.objs"/*.ll | grep -Eq -- "$re" ||
          { echo "FAIL $name: no LLVM line matches $re"; bad=1; break; }
      done < "$here/$name.ll-must"
    fi
    [ "$bad" = 0 ] || return 1
    echo "ok   $name"
  fi
  [ "$mode" != "o0" ] || return 0
  # Again at -O2, where the inliner runs (src/backend/Inline.sk): same
  # output, every module valid. Not the DWARF (see above).
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --export-function-as main=skip_main -O2 \
      -o "$name-O2.bin" "$name.sk" > "$name-O2.log" 2>&1); then
    echo "FAIL $name -O2: compilation (see $out/$name-O2.log)"; return 1
  fi
  if ! "$out/$name-O2.bin" > "$out/$name-O2.out" 2>&1; then
    echo "FAIL $name -O2: runtime exit status $? (see $out/$name-O2.out)"; return 1
  fi
  if ! diff -u "$here/$name.expected" "$out/$name-O2.out"; then
    echo "FAIL $name -O2: output"; return 1
  fi
  for ll in "$out/$name-O2.bin.objs"/*.ll; do
    if ! "$LLVM/opt" -passes=verify -disable-output "$ll" > "$out/$name-O2.verify" 2>&1 ||
        [ -s "$out/$name-O2.verify" ]; then
      cat "$out/$name-O2.verify"
      echo "FAIL $name -O2: LLVM verifier on $ll (see $out/$name-O2.verify)"
      return 1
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
          return 1
        fi
        count=$(printf '%s\n' "$body" | grep -Ec -- "$re")
      else
        count=$(cat "$out/$name-O2.bin.objs"/*.ll | grep -Ec -- "$re")
      fi
      if [ "$want" = any ] && [ "$count" -gt 0 ] || [ "$want" = "$count" ]; then continue; fi
      echo "FAIL $name -O2: $count LLVM lines match $re (expected $want)"
      return 1
    done < "$here/$name-O2.ll-must"
  fi
  echo "ok   $name -O2"
}

run_cli_debug_info() {
  local rc=0 dbg_mode tag flags
  ensure_fixture min
  # Debug info is off by default and enabled explicitly with -g / --debug-info
  # (independent of --release and -O).
  for dbg_mode in "default:-O0" "release:--release -O2" "O3:-O3"; do
    tag=${dbg_mode%%:*}; read -r -a flags <<< "${dbg_mode#*:}"
    if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
        --export-function-as main=skip_main "${flags[@]}" \
        -o "min-$tag.bin" min.sk > "min-$tag.log" 2>&1); then
      echo "FAIL min -$tag: compilation (see $out/min-$tag.log)"; rc=1; continue
    fi
    if ! "$out/min-$tag.bin" > "$out/min-$tag.out" 2>&1; then
      echo "FAIL min -$tag: runtime exit status $?"; rc=1; continue
    fi
    if ! diff -u "$here/min.expected" "$out/min-$tag.out"; then
      echo "FAIL min -$tag: output"; rc=1; continue
    fi
    if grep -qE '!dbg|!llvm\.dbg\.cu' "$out/min-$tag.bin.objs"/*.ll; then
      echo "FAIL min -$tag: debug info emitted without -g"; rc=1; continue
    fi
    if [ "$tag" = release ] && grep -qE 'call void @SKIP_unreachableWithExplanation\(.*Unreachable:' "$out/min-$tag.bin.objs"/*.ll; then
      echo "FAIL min -$tag: Unreachable explanation emitted in release"; rc=1; continue
    fi
    echo "ok   min -$tag"
  done
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      -g --release -O2 --export-function-as main=skip_main \
      -o "min-release-g.bin" min.sk > "min-release-g.log" 2>&1); then
    echo "FAIL min -release -g: compilation (see $out/min-release-g.log)"; rc=1
  elif ! grep -qE '!llvm\.dbg\.cu' "$out/min-release-g.bin.objs"/*.ll; then
    echo "FAIL min -release -g: no debug info emitted with -g"; rc=1
  else
    echo "ok   min -release -g"
  fi
  return "$rc"
}

run_cli_no_link() {
  local want_cpu_flag
  ensure_fixture min
  # --no-link prints link arguments without running the linker.
  rm -f "$out/min-nolink.bin"
  if ! (cd "$out" && unset SKC_MCPU && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --no-link --export-function-as main=skip_main \
      -O0 -o "min-nolink.bin" min.sk > "min-nolink.out" 2>&1); then
    echo "FAIL min --no-link: compilation (see $out/min-nolink.out)"; return 1
  elif ! grep -q '^---LINK_ARGS_BEGIN---$' "$out/min-nolink.out" ||
       ! grep -q '^---LINK_ARGS_END---$' "$out/min-nolink.out" ||
       grep -qE '^-(mcpu|march)=' "$out/min-nolink.out" ||
       [ -e "$out/min-nolink.bin" ]; then
    echo "FAIL min --no-link: unexpected output or binary written"; return 1
  fi
  case "$(uname -m)" in
    x86_64|amd64|i386|i686) want_cpu_flag="-march=native" ;;
    *) want_cpu_flag="-mcpu=native" ;;
  esac
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --no-link --mcpu native --export-function-as main=skip_main \
      -O0 -o "min-mcpu.bin" min.sk > "min-mcpu.out" 2>&1); then
    echo "FAIL min --mcpu: compilation (see $out/min-mcpu.out)"; return 1
  elif ! grep -Fxq -- "$want_cpu_flag" "$out/min-mcpu.out"; then
    echo "FAIL min --mcpu: expected $want_cpu_flag in link args (see $out/min-mcpu.out)"; return 1
  elif ! (cd "$out" && SKC_MCPU=native run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --no-link --export-function-as main=skip_main \
      -O0 -o "min-skc-mcpu.bin" min.sk > "min-skc-mcpu.out" 2>&1); then
    echo "FAIL min SKC_MCPU: compilation (see $out/min-skc-mcpu.out)"; return 1
  elif ! grep -Fxq -- "$want_cpu_flag" "$out/min-skc-mcpu.out"; then
    echo "FAIL min SKC_MCPU: expected $want_cpu_flag in link args (see $out/min-skc-mcpu.out)"; return 1
  elif ! (cd "$out" && SKC_MCPU=native run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --no-link --mcpu "" --export-function-as main=skip_main \
      -O0 -o "min-mcpu-clear.bin" min.sk > "min-mcpu-clear.out" 2>&1); then
    echo "FAIL min --mcpu clear: compilation (see $out/min-mcpu-clear.out)"; return 1
  elif grep -qE '^-(mcpu|march)=' "$out/min-mcpu-clear.out"; then
    echo "FAIL min --mcpu clear: expected --mcpu \"\" to override SKC_MCPU (see $out/min-mcpu-clear.out)"; return 1
  fi
  echo "ok   min --no-link (+ --mcpu / SKC_MCPU)"
}

run_cli_emit_sklib() {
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
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --emit=sklib --sklib-name=foo \
      -o "libfoo.sklib" libfoo.sk > "libfoo.log" 2>&1); then
    echo "FAIL --emit=sklib: compilation (see $out/libfoo.log)"; return 1
  elif ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      -L "$out" -l foo \
      --export-function-as main=skip_main -O0 -o "use_foo.bin" use_foo.sk \
      > "use_foo.log" 2>&1); then
    echo "FAIL --emit=sklib consumer: compilation (see $out/use_foo.log)"; return 1
  elif [ "$("$out/use_foo.bin")" != "42" ]; then
    echo "FAIL --emit=sklib consumer: wrong output"; return 1
  else
    echo "ok   --emit=sklib"
  fi
}

run_cli_emit_cdylib() {
  # --emit=cdylib compiles PIC unit objects and prepares a -shared link.
  cat > "$out/cdylib.sk" <<'EOF'
@cpp_export("sk_test_add")
fun test_add(a: Int, b: Int): Int {
  a + b
}
EOF
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --emit=cdylib --no-link -O0 \
      -o "libcdylib.so" cdylib.sk > "cdylib.out" 2>&1); then
    echo "FAIL --emit=cdylib: compilation (see $out/cdylib.out)"; return 1
  elif ! grep -q '^-shared$' "$out/cdylib.out" ||
       ! grep -q '^-fPIC$' "$out/cdylib.out"; then
    echo "FAIL --emit=cdylib: missing -fPIC or -shared in link args"; return 1
  elif grep -q 'thread_local(localexec)' "$out/libcdylib.so.objs"/*.ll; then
    echo "FAIL --emit=cdylib: unexpected thread_local(localexec) in shared library IR"; return 1
  else
    echo "ok   --emit=cdylib"
  fi
}

run_cli_frontend_error() {
  # Frontend errors must report clean diagnostics (never backend invariant crashes).
  write_bad_type_sk
  if (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --export-function-as main=skip_main -O0 \
      -o "bad_type.bin" bad_type.sk > "bad_type.out" 2>&1); then
    echo "FAIL frontend-error: bad_type unexpectedly succeeded"; return 1
  elif ! grep -q "Invalid annotation" "$out/bad_type.out" ||
       grep -q "Invariant violation" "$out/bad_type.out"; then
    echo "FAIL frontend-error: unexpected diagnostic (see $out/bad_type.out)"; return 1
  else
    echo "ok   frontend-error"
  fi
}

run_cli_batch() {
  local rc=0
  # --batch compiles multiple units sharing stdlib typing, isolating failures.
  write_bad_type_sk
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
  if (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      -O0 --batch "$out/batch_mixed.manifest" \
      > "batch_mixed.log" 2>&1); then
    echo "FAIL --batch mixed: unexpectedly succeeded"; rc=1
  elif [ "$("$out/batch_ok1.bin")" != "batch1" ] ||
       [ "$("$out/batch_ok2.bin")" != "batch2" ] ||
       [ -e "$out/batch_bad.bin" ] ||
       ! grep -q "Invalid annotation" "$out/batch_bad.bin.err"; then
    echo "FAIL --batch mixed: unexpected outputs (see $out/batch_mixed.log)"; rc=1
  else
    echo "ok   --batch (mixed)"
  fi
  cat > "$out/batch_ok.manifest" <<EOF
$out/batch_ok1b.bin main $out/batch_ok1.sk
$out/batch_ok2b.bin main $out/batch_ok2.sk
EOF
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      -O0 --batch "$out/batch_ok.manifest" \
      > "batch_ok.log" 2>&1); then
    echo "FAIL --batch ok: compilation (see $out/batch_ok.log)"; rc=1
  elif [ "$("$out/batch_ok1b.bin")" != "batch1" ] ||
       [ "$("$out/batch_ok2b.bin")" != "batch2" ]; then
    echo "FAIL --batch ok: wrong outputs"; rc=1
  else
    echo "ok   --batch (ok)"
  fi
  return "$rc"
}

run_cli_emit_llvm_ir() {
  ensure_fixture min
  # --emit=llvm-ir produces a single valid LLVM IR file without compiling .o files.
  rm -rf "$out/min.ll" "$out/min.ll.objs"
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --emit=llvm-ir --export-function-as main=skip_main \
      -O0 -o "min.ll" min.sk > "min-ll.log" 2>&1); then
    echo "FAIL --emit=llvm-ir: compilation (see $out/min-ll.log)"; return 1
  elif ! "$LLVM/opt" -passes=verify -disable-output "$out/min.ll" > "$out/min-ll.verify" 2>&1 ||
       [ -s "$out/min-ll.verify" ] ||
       ls "$out/min.ll.objs"/*.o >/dev/null 2>&1; then
    echo "FAIL --emit=llvm-ir: invalid IR or unexpected .o files"; return 1
  fi
  # Verify host TLS model in emitted IR: Linux ELF non-PIE uses localexec;
  # macOS Mach-O must not.
  case "$(uname -s)" in
    Linux)
      if ! grep -q 'external thread_local(localexec) global' "$out/min.ll"; then
        echo "FAIL --emit=llvm-ir: expected thread_local(localexec) in Linux ELF non-PIE IR"; return 1
      fi
      ;;
    Darwin)
      if grep -q 'thread_local(localexec)' "$out/min.ll"; then
        echo "FAIL --emit=llvm-ir: unexpected thread_local(localexec) on Mach-O target"; return 1
      fi
      ;;
  esac
  echo "ok   --emit=llvm-ir"
}

run_cli_disasm_function() {
  ensure_fixture min
  # --disasm-function emits !skip.disasm named LLVM metadata without IR
  # comments (surviving llvm-link -S and llvm-as/llvm-dis round-trip).
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --disasm-function main --emit=llvm-ir \
      --export-function-as main=skip_main -O0 -o "min-disasm.ll" min.sk \
      > "min-disasm.log" 2>&1); then
    echo "FAIL --disasm-function: compilation (see $out/min-disasm.log)"; return 1
  elif ! "$LLVM/opt" -passes=verify -disable-output "$out/min-disasm.ll" \
      > "$out/min-disasm.verify" 2>&1 || [ -s "$out/min-disasm.verify" ]; then
    cat "$out/min-disasm.verify"
    echo "FAIL --disasm-function: LLVM verifier failed"; return 1
  elif grep -q ';;; @disasm_' "$out/min-disasm.ll"; then
    echo "FAIL --disasm-function: unexpected legacy disasm comment in --emit=llvm-ir"; return 1
  elif ! grep -q '!skip\.disasm = !{' "$out/min-disasm.ll" ||
       ! grep -Eq '!\{!"main", !"skip_main", !"[^"]*min\.sk", i32 [0-9]+, i32 [0-9]+\}' "$out/min-disasm.ll"; then
    echo "FAIL --disasm-function: missing !skip.disasm metadata in --emit=llvm-ir"; return 1
  elif ! "$LLVM/llvm-as" "$out/min-disasm.ll" -o "$out/min-disasm.bc" ||
       ! "$LLVM/llvm-dis" "$out/min-disasm.bc" -o "$out/min-disasm.rt.ll" ||
       ! grep -q '!skip\.disasm = !{' "$out/min-disasm.rt.ll" ||
       ! grep -Eq '!\{!"main", !"skip_main", !"[^"]*min\.sk", i32 [0-9]+, i32 [0-9]+\}' "$out/min-disasm.rt.ll"; then
    echo "FAIL --disasm-function: !skip.disasm metadata lost across bitcode round-trip"; return 1
  fi
  # Multi-file --disasm-annotated + --disasm-file with -g and --emit=llvm-ir
  # (links multiple units with llvm-link -S alongside DWARF metadata).
  cat > "$out/disasm_ann.sk" <<'EOF'
@disasm
fun annotatedFn(): Int {
  42
}
EOF
  cat > "$out/disasm_file.sk" <<'EOF'
fun fileHelper(): Int {
  7
}
fun main(): void {
  print_raw(fileHelper().toString() + "\n")
}
EOF
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      -g --disasm-annotated --disasm-file "$(pwd -P)/disasm_file.sk" --emit=llvm-ir \
      --export-function-as main=skip_main -O0 -o "multi-disasm.ll" \
      disasm_ann.sk disasm_file.sk > "multi-disasm.log" 2>&1); then
    echo "FAIL --disasm-function (multi): compilation (see $out/multi-disasm.log)"; return 1
  elif ! "$LLVM/opt" -passes=verify -disable-output "$out/multi-disasm.ll" \
      > "$out/multi-disasm.verify" 2>&1 || [ -s "$out/multi-disasm.verify" ]; then
    cat "$out/multi-disasm.verify"
    echo "FAIL --disasm-function (multi): LLVM verifier failed"; return 1
  elif grep -q ';;; @disasm_' "$out/multi-disasm.ll"; then
    echo "FAIL --disasm-function (multi): unexpected legacy disasm comment in --emit=llvm-ir"; return 1
  elif ! grep -q '!skip\.disasm = !{' "$out/multi-disasm.ll" ||
       ! grep -Eq '!\{!"annotatedFn", !"sk\.annotatedFn", !"[^"]*disasm_ann\.sk", i32 2, i32 5\}' "$out/multi-disasm.ll" ||
       ! grep -Eq '!\{!"fileHelper", !"sk\.fileHelper", !"[^"]*disasm_file\.sk", i32 1, i32 5\}' "$out/multi-disasm.ll"; then
    echo "FAIL --disasm-function (multi): missing !skip.disasm metadata in --emit=llvm-ir"; return 1
  else
    echo "ok   --disasm-function"
  fi
}

run_cli_asan_rejected() {
  ensure_fixture min
  # Unsupported --asan flag is rejected cleanly instead of silently ignored.
  if (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --asan --export-function-as main=skip_main -O0 -o "min-asan.bin" min.sk \
      > "min-asan.log" 2>&1); then
    echo "FAIL --asan: unexpectedly succeeded"; return 1
  elif ! grep -q -- "--asan is not supported" "$out/min-asan.log"; then
    echo "FAIL --asan: missing guidance in diagnostic"; return 1
  else
    echo "ok   --asan rejected"
  fi
}

run_cli_incremental_closure_capture() {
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
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --init "$out/closure_edit.db" --export-function-as main=skip_main \
      -O0 -o "closure_edit.bin" closure_edit.sk > "closure_edit1.log" 2>&1); then
    echo "FAIL incremental-closure-capture (init): see $out/closure_edit1.log"; return 1
  fi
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
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --data "$out/closure_edit.db" --export-function-as main=skip_main \
      -O0 -o "closure_edit.bin" closure_edit.sk > "closure_edit2.log" 2>&1); then
    echo "FAIL incremental-closure-capture (edit): see $out/closure_edit2.log"; return 1
  elif [ "$("$out/closure_edit.bin")" != "2" ]; then
    echo "FAIL incremental-closure-capture: wrong output"; return 1
  else
    echo "ok   incremental-closure-capture"
  fi
}

run_cli_debug_special_path() {
  local special_dir
  # Debug info with file/directory paths containing `!L0`, `!S{`, and `}`
  # (regression test for ReactiveText.metaPieces and sharedRef escaping).
  special_dir="$out/dir-!L0-!S{x}"
  mkdir -p "$special_dir"
  cp "$here/min.sk.in" "$special_dir/min.sk"
  if ! (cd "$special_dir" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      -g --export-function-as main=skip_main \
      -O0 -o "min-special.bin" "$special_dir/min.sk" > "min-special.log" 2>&1); then
    echo "FAIL debug-special-path: compilation (see $special_dir/min-special.log)"; return 1
  elif ! "$special_dir/min-special.bin" > "$special_dir/min-special.out" 2>&1; then
    echo "FAIL debug-special-path: runtime exit status $? (see $special_dir/min-special.out)"; return 1
  elif ! diff -u "$here/min.expected" "$special_dir/min-special.out"; then
    echo "FAIL debug-special-path: output"; return 1
  else
    echo "ok   debug-special-path"
  fi
}

run_cli_verify() {
  ensure_fixture generators
  # --verify runs ReactiveVerify (dominance, parallel block arrays, GC slot bounds).
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --verify --export-function-as main=skip_main \
      -O2 -o "generators-verify.bin" generators.sk > "generators-verify.log" 2>&1); then
    echo "FAIL --verify: compilation (see $out/generators-verify.log)"; return 1
  elif ! "$out/generators-verify.bin" > "$out/generators-verify.out" 2>&1; then
    echo "FAIL --verify: runtime exit status $? (see $out/generators-verify.out)"; return 1
  elif ! diff -u "$here/generators.expected" "$out/generators-verify.out"; then
    echo "FAIL --verify: output"; return 1
  else
    echo "ok   --verify"
  fi
}

run_cli_disasm_all_generic() {
  local ll found_disasm=0
  # --disasm-all skips forcing parametric functions as 0-targ roots and emits
  # valid !skip.disasm metadata without legacy comments.
  cat > "$out/disasm_generic.sk" <<'EOF'
fun identityFn<T>(x: T): T {
  x
}
fun main(): void {
  print_raw(identityFn("disasm_ok") + "\n")
}
EOF
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --disasm-all --export-function-as main=skip_main \
      -O0 -o "disasm_generic.bin" disasm_generic.sk > "disasm_generic.log" 2>&1); then
    echo "FAIL --disasm-all generic: compilation (see $out/disasm_generic.log)"; return 1
  elif [ "$("$out/disasm_generic.bin")" != "disasm_ok" ]; then
    echo "FAIL --disasm-all generic: wrong output"; return 1
  fi
  for ll in "$out/disasm_generic.bin.objs"/*.ll; do
    if grep -q ';;; @disasm_' "$ll"; then
      echo "FAIL --disasm-all generic: unexpected legacy disasm comment in $ll"; return 1
    fi
    if ! "$LLVM/opt" -passes=verify -disable-output "$ll" \
        > "$out/disasm_generic.verify" 2>&1 || [ -s "$out/disasm_generic.verify" ]; then
      cat "$out/disasm_generic.verify"
      echo "FAIL --disasm-all generic: LLVM verifier failed on $ll"; return 1
    fi
    if grep -q '!skip\.disasm = !{' "$ll"; then
      found_disasm=1
    fi
  done
  if [ "$found_disasm" != 1 ]; then
    echo "FAIL --disasm-all generic: missing !skip.disasm metadata in unit IR"; return 1
  fi
  echo "ok   --disasm-all (generic)"
}

run_cli_stop_after_specialization() {
  ensure_fixture min
  # --stop-after-specialization stops before codegen/linking.
  rm -rf "$out/stopped.bin" "$out/stopped.bin.objs"
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --stop-after-specialization --export-function-as main=skip_main \
      -O0 -o "stopped.bin" min.sk > "stopped.log" 2>&1); then
    echo "FAIL --stop-after-specialization: compilation (see $out/stopped.log)"; return 1
  elif [ -e "$out/stopped.bin" ] || [ -d "$out/stopped.bin.objs" ]; then
    echo "FAIL --stop-after-specialization: unexpected output emitted"; return 1
  else
    echo "ok   --stop-after-specialization"
  fi
}

run_cli_gc_region_scope() {
  local gc_reg_out gc_reg_exp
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
  if ! (cd "$out" && run_timeout 300 "$skc_bin" --sysroot "$skc_sysroot" \
      --export-function-as main=skip_main \
      -O0 -o "gc_region_scope.bin" gc_region_scope.sk > "gc_region_scope.log" 2>&1); then
    echo "FAIL default @gc region scope: compilation (see $out/gc_region_scope.log)"; return 1
  fi
  if ! gc_reg_out="$(SK_GC_VERIFY_WB=1 "$out/gc_region_scope.bin")"; then
    echo "FAIL default @gc region scope: runtime exit status $?"
    return 1
  fi
  gc_reg_exp="$(printf 's_39999\nm_shared,m_shared,m_end\ndt_thrown\nuw_unwound\nescaped_0\nin1_39999|in2_39999')"
  if [ "$gc_reg_out" != "$gc_reg_exp" ]; then
    echo "FAIL default @gc region scope: output mismatch:"
    echo "got: $gc_reg_out"
    return 1
  fi
  echo "ok   default @gc region scope"
}

run_cli_case() {
  case "$1" in
    debug-info) run_cli_debug_info ;;
    no-link) run_cli_no_link ;;
    emit-sklib) run_cli_emit_sklib ;;
    emit-cdylib) run_cli_emit_cdylib ;;
    frontend-error) run_cli_frontend_error ;;
    batch) run_cli_batch ;;
    emit-llvm-ir) run_cli_emit_llvm_ir ;;
    disasm-function) run_cli_disasm_function ;;
    asan-rejected) run_cli_asan_rejected ;;
    incremental-closure-capture) run_cli_incremental_closure_capture ;;
    debug-special-path) run_cli_debug_special_path ;;
    verify) run_cli_verify ;;
    disasm-all-generic) run_cli_disasm_all_generic ;;
    stop-after-specialization) run_cli_stop_after_specialization ;;
    gc-region-scope) run_cli_gc_region_scope ;;
    *)
      echo "Unhandled CLI test case: $1" >&2
      return 2
      ;;
  esac
}

unset LD_LIBRARY_PATH
fail=0
if [ "${#SELECTED_FIXTURES[@]}" -gt 0 ]; then
  for name in "${SELECTED_FIXTURES[@]}"; do
    run_fixture "$name" || fail=1
  done
fi
if [ "$mode" != "o2" ] && [ "${#SELECTED_CLI[@]}" -gt 0 ]; then
  for cli_case in "${SELECTED_CLI[@]}"; do
    run_cli_case "$cli_case" || fail=1
  done
fi
exit "$fail"

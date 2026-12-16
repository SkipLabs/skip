#!/usr/bin/env bash
# End-to-end test for declarative incremental builds directly inside `skc`
# (single state.db, zero per-module .sklib, C/C++ header traversal, LLVM IR
# binary resources, atomic external.info and compile_commands.json).
set -euo pipefail

SKC="${1:-./target/host/release/skc}"
SYSROOT="${2:-./target/host/release/deps}"
if [ ! -x "$SKC" ]; then
  echo "Usage: $0 <path/to/skc> [sysroot]" >&2
  exit 2
fi
SKC="$(realpath "$SKC")"
SYSROOT="$(realpath "$SYSROOT")"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/skc-declbuild.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

mkdir -p "$TMP/dep/src" "$TMP/dep/inc" "$TMP/app/src" "$TMP/app/csrc" "$TMP/app/res" "$TMP/out"

cat > "$TMP/dep/inc/helper.h" << 'EOF'
#define HELPER_BASE 41
EOF

cat > "$TMP/dep/src/Dep.sk" << 'EOF'
module Dep;

fun prefix(): String {
  "val="
}

module end;
EOF

cat > "$TMP/dep/build.toml" << 'EOF'
[module]
name = "dep"
sources = ["src/**/*.sk"]

[[c]]
name = "dep_hdrs"
target = "native"
export-include = ["inc"]
EOF

cat > "$TMP/app/csrc/bridge.c" << 'EOF'
#include <stdint.h>
#include "helper.h"

extern const unsigned char res_msg_bin[];
extern const uint32_t res_msg_bin_len;

int64_t app_calc(void) {
  return (int64_t)(HELPER_BASE + 1);
}

int64_t app_res_len(void) {
  return (int64_t)res_msg_bin_len;
}

int64_t app_res_byte(int64_t idx) {
  return (int64_t)res_msg_bin[idx];
}
EOF

printf 'HELLO' > "$TMP/app/res/msg.bin"

cat > "$TMP/app/src/Main.sk" << 'EOF'
@cpp_extern("app_calc")
@no_alloc
native fun appCalc(): Int;

@cpp_extern("app_res_len")
@no_alloc
native fun appResLen(): Int;

@cpp_extern("app_res_byte")
@no_alloc
native fun appResByte(idx: Int): Int;

fun readResource(): String {
  n = appResLen();
  String::fromChars(Array::fillBy(n, i -> Char::fromCode(appResByte(i))))
}

fun main(): void {
  skcVer = #env ("SKC_VERSION");
  invariant(!skcVer.isEmpty());
  print_string(`${Dep.prefix()}${appCalc()}:${readResource()}`)
}
EOF

cat > "$TMP/app/build.toml" << 'EOF'
[module]
name = "app"
deps = ["dep"]
sources = ["src/**/*.sk"]

[[c]]
name = "app_c"
target = "native"
sources = ["csrc/**/*.c"]
flags = ["recommended-c", "pic"]

[[resource]]
target = "native"
files = ["res/msg.bin"]
EOF

run_skc() {
  local mode="$1"
  "$SKC" \
    "$mode" "$TMP/out/state.db" \
    --sysroot "$SYSROOT" \
    --module "$TMP/dep/build.toml" \
    --module "$TMP/app/build.toml" \
    --root app \
    --manifest "$TMP/out/external.info" \
    --compile-commands "$TMP/out/compile_commands.json" \
    -O0 --no-inline \
    -o "$TMP/out/app"
}

check_output() {
  local expected="$1"
  local actual
  actual="$("$TMP/out/app")"
  if [ "$actual" != "$expected" ]; then
    echo "FAIL: expected '$expected', got '$actual'" >&2
    exit 1
  fi
}

echo "1) Cold declarative build (single state.db, zero .sklib)..."
run_skc --init
check_output "val=42:HELLO"
test -s "$TMP/out/external.info"
test -s "$TMP/out/compile_commands.json"
grep -q '"dep"' "$TMP/out/external.info"
grep -q '"app"' "$TMP/out/external.info"
grep -q 'helper.h' "$TMP/out/external.info"
grep -q 'bridge.c' "$TMP/out/compile_commands.json"

echo "2) Incremental no-op rebuild..."
run_skc --data
check_output "val=42:HELLO"

echo "3) Incremental rebuild after editing exported C header in dep..."
cat > "$TMP/dep/inc/helper.h" << 'EOF'
#define HELPER_BASE 99
EOF
run_skc --data
check_output "val=100:HELLO"

echo "4) Incremental rebuild after editing Skip source in dep..."
cat > "$TMP/dep/src/Dep.sk" << 'EOF'
module Dep;

fun prefix(): String {
  "new="
}

module end;
EOF
run_skc --data
check_output "new=100:HELLO"

echo "5) Incremental rebuild after editing binary resource in app..."
printf 'WORLD!' > "$TMP/app/res/msg.bin"
run_skc --data
check_output "new=100:WORLD!"

echo "6) Negative test: raw compiler flag in build.toml is rejected..."
cat > "$TMP/bad.toml" << 'EOF'
[module]
name = "bad"

[[c]]
name = "bad_c"
flags = ["-O3"]
EOF
if "$SKC" --sysroot "$SYSROOT" --module "$TMP/bad.toml" -o "$TMP/out/bad" 2>"$TMP/out/bad.err"; then
  echo "FAIL: expected raw flag in build.toml to fail" >&2
  exit 1
fi
grep -q "raw compiler flag '-O3'" "$TMP/out/bad.err"

echo "7) End-to-end --plan plan.toml with [[extern]] shared library (.so) + depfile..."
mkdir -p "$TMP/ext/src" "$TMP/ext/out" "$TMP/papp/src"
cat > "$TMP/ext/src/val.txt" << 'EOF'
77
EOF
cat > "$TMP/ext/build_so.sh" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
val=$(head -n 1 src/val.txt)
cat > out/extlib.c <<CEOF
#include <stdint.h>
int64_t ext_so_value(void) { return ${val}; }
CEOF
if [ "$(uname -s)" = "Darwin" ]; then
  clang -shared -fPIC -Wl,-install_name,@rpath/libextdemo.so out/extlib.c -o out/libextdemo.so
else
  clang -shared -fPIC out/extlib.c -o out/libextdemo.so
fi
printf 'out/libextdemo.so: src/val.txt\n' > out/libextdemo.d
EOF
chmod +x "$TMP/ext/build_so.sh"

cat > "$TMP/papp/src/Main.sk" << 'EOF'
@cpp_extern("ext_so_value")
@no_alloc
native fun extSoValue(): Int;

fun main(): void {
  print_string(`so=${extSoValue()}`)
}
EOF

cat > "$TMP/plan.toml" << EOF
[[module]]
name = "papp"
base-dir = "$TMP/papp"
skip-sources = ["$TMP/papp/src/Main.sk"]

[[extern]]
name = "ext-so"
module = "papp"
cwd = "$TMP/ext"
command = ["bash", "$TMP/ext/build_so.sh"]
inputs = ["$TMP/ext/build_so.sh"]
outputs = ["$TMP/ext/out/libextdemo.so"]
depfile = "$TMP/ext/out/libextdemo.d"
link-libs = ["$TMP/ext/out/libextdemo.so"]
link-args = ["-Wl,-rpath,$TMP/ext/out"]
EOF

"$SKC" --init "$TMP/out/plan.db" --sysroot "$SYSROOT" --plan "$TMP/plan.toml" -O0 --no-inline -o "$TMP/out/papp"
test "$("$TMP/out/papp")" = "so=77"

# Edit depfile-only input src/val.txt -> extern reruns, .so updates, binary relinks!
printf '88\n' > "$TMP/ext/src/val.txt"
"$SKC" --data "$TMP/out/plan.db" --sysroot "$SYSROOT" --plan "$TMP/plan.toml" -O0 --no-inline -o "$TMP/out/papp"
test "$("$TMP/out/papp")" = "so=88"

echo "8) --one-shot also works with --plan..."
"$SKC" --one-shot --sysroot "$SYSROOT" --plan "$TMP/plan.toml" -O0 --no-inline -o "$TMP/out/papp_oneshot"
test "$("$TMP/out/papp_oneshot")" = "so=88"

echo "9) End-to-end --plan with [[llvm]] + inline-skip-helpers..."
mkdir -p "$TMP/lapp/src" "$TMP/lapp/ir"
cat > "$TMP/lapp/src/Helper.sk" << 'EOF'
@cpp_export("skip_helper_mul")
fun skipHelperMul(x: Int): Int {
  x * 3
}
EOF

cat > "$TMP/lapp/src/Main.sk" << 'EOF'
@cpp_extern("llvm_compute")
@no_alloc
native fun llvmCompute(x: Int): Int;

fun main(): void {
  print_string(`llvm=${llvmCompute(7)}`)
}
EOF

cat > "$TMP/lapp/ir/compute.ll" << 'EOF'
declare i64 @skip_helper_mul(i64)

define i64 @llvm_compute(i64 %x) {
entry:
  %m = call i64 @skip_helper_mul(i64 %x)
  %r = add i64 %m, 1
  ret i64 %r
}
EOF

cat > "$TMP/llvm_plan.toml" << EOF
[[module]]
name = "lapp"
base-dir = "$TMP/lapp"
skip-sources = ["$TMP/lapp/src/Helper.sk", "$TMP/lapp/src/Main.sk"]

[[llvm]]
module = "lapp"
name = "ir_direct"
base-dir = "$TMP/lapp"
sources = ["ir/*.ll"]
inline-skip-helpers = ["Helper.sk"]
opt-flags = ["-O2"]
cpu = "generic"
EOF

"$SKC" --init "$TMP/out/llvm.db" --sysroot "$SYSROOT" --plan "$TMP/llvm_plan.toml" -O0 --no-inline -o "$TMP/out/lapp"
test "$("$TMP/out/lapp")" = "llvm=22"

# Edit Skip helper -> helper IR hash changes -> [[llvm]] recompiles and binary updates.
cat > "$TMP/lapp/src/Helper.sk" << 'EOF'
@cpp_export("skip_helper_mul")
fun skipHelperMul(x: Int): Int {
  x * 4
}
EOF
"$SKC" --data "$TMP/out/llvm.db" --sysroot "$SYSROOT" --plan "$TMP/llvm_plan.toml" -O0 --no-inline -o "$TMP/out/lapp"
test "$("$TMP/out/lapp")" = "llvm=29"

# Edit external .ll -> deferred [[llvm]] invalidates and relinks.
cat > "$TMP/lapp/ir/compute.ll" << 'EOF'
declare i64 @skip_helper_mul(i64)

define i64 @llvm_compute(i64 %x) {
entry:
  %m = call i64 @skip_helper_mul(i64 %x)
  %r = add i64 %m, 2
  ret i64 %r
}
EOF
"$SKC" --data "$TMP/out/llvm.db" --sysroot "$SYSROOT" --plan "$TMP/llvm_plan.toml" -O0 --no-inline -o "$TMP/out/lapp"
test "$("$TMP/out/lapp")" = "llvm=30"

echo "ALL 9 DECLBUILD E2E CHECKS PASSED"

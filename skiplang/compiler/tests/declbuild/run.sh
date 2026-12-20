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
@debug
@cpp_extern("app_calc")
@no_alloc
native fun appCalc(): Int;

@debug
@cpp_extern("app_res_len")
@no_alloc
native fun appResLen(): Int;

@debug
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
@debug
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
@debug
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

# 10. --emit-abi: post-typing FFI ABI metadata JSON, scoping, validation & content-stable inode
mkdir -p "$TMP/abi"
cat > "$TMP/abi/sample.sk" << 'EOF'
native value class Void
native value class Bool
native value class Int
native value class Float
native value class String

trait Printable

base class BaseTag
base class NamedTag extends BaseTag uses Printable
class LeafTag(label: String) extends NamedTag

value class Point(x: Float, y: Float)

base class Shape {
  children =
  | Circle(center: Point, radius: Float)
  | Rect{width: Float, height: Float = 1.0}
}

class Box<T: BaseTag>(item: T)

@debug
@cpp_extern("host_notify")
@ffi_mode("callback_async")
@no_alloc
native fun hostNotify(msg: String): Void;

@debug
@cpp_extern("shared_ext")
@no_alloc
native fun sharedExt1(): Int;

@debug
@cpp_extern("shared_ext")
@no_alloc
native fun sharedExt2(): Int;

@export("compute_area")
@ffi_mode("async_worker")
fun computeArea(_shape: Shape, _cb: (x: Int) ~> Float): Float {
  0.0
}

@cpp_export("make_point")
@wasm_export("make_point_wasm")
fun makePoint(x: Float, y: Float): Point {
  Point(x, y)
}

@wasm_export("wasm_only_fn")
@ffi_mode("sync_reentrant")
fun wasmOnlyFn(): Int {
  1
}

@wasm_import("wasm_host_log")
@no_alloc
native fun wasmHostLog(code: Int): Void;

module ModA;
@export
fun init(): Int {
  1
}
module end;

module ModB;
@export
fun init(): Int {
  2
}
module end;

@bind
fun greet{name: String, excited: Bool}: String {
  if (excited) name else name
}

@export("inspect_leaf")
fun inspectLeaf(b: Box<LeafTag>): LeafTag {
  b.item
}

fun internalHelper(x: Int): Int { x }
EOF

"$SKC" --no-std --check --emit-abi "$TMP/abi/abi.json" "$TMP/abi/sample.sk"
test -f "$TMP/abi/abi.json"
python3 - "$TMP/abi/abi.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert abi["version"] == 1
assert [e["symbol"] for e in abi["exports"]] == [
    "compute_area",
    "greet",
    "inspect_leaf",
    "make_point",
    "sk.ModA.init",
    "sk.ModB.init",
], abi["exports"]
compute_area = abi["exports"][0]
greet = abi["exports"][1]
make_point = abi["exports"][3]
assert compute_area["execution_mode"] == "async_worker"
cb_ty = compute_area["params"][1]["type"]
assert cb_ty["kind"] == "fun"
assert cb_ty["purity"] == "pure"
assert cb_ty["tracking"] == "tracked"
assert cb_ty["params"][0]["named"] is False
assert greet["annotations"] == ["bind"]
# Named FFI parameters are emitted in alphabetical Convert.flattenParams order
assert [p["name"] for p in greet["params"]] == ["excited", "name"], greet["params"]
assert greet["params"][0]["named"] is True
assert greet["params"][0]["has_default"] is False
assert greet["params"][1]["named"] is True
assert greet["params"][1]["has_default"] is False
assert make_point["annotations"] == ["cpp_export"]
assert make_point["params"][0]["named"] is False
assert make_point["params"][0]["has_default"] is False
assert make_point["params"][1]["named"] is False
assert make_point["params"][1]["has_default"] is False
assert [i["symbol"] for i in abi["imports"]] == [
    "host_notify",
    "shared_ext",
], abi["imports"]
assert abi["imports"][0]["execution_mode"] == "callback_async"
assert sorted(abi["types"].keys()) == [
    "BaseTag",
    "Box",
    "Circle",
    "LeafTag",
    "NamedTag",
    "Point",
    "Printable",
    "Rect",
    "Shape",
]
assert abi["types"]["Point"]["is_value"] is True
assert abi["types"]["Shape"]["children"] == ["Circle", "Rect"]
assert abi["types"]["Rect"]["fields"][0]["named"] is True
assert abi["types"]["Rect"]["fields"][1]["has_default"] is True
assert [p["name"] for p in abi["types"]["LeafTag"]["extends"]] == [
    "BaseTag",
    "NamedTag",
]
assert [u["name"] for u in abi["types"]["NamedTag"]["uses"]] == ["Printable"]
assert abi["types"]["Box"]["tparam_constraints"]["T"][0]["name"] == "BaseTag"
PY

# Multi-target check: --target=wasm32-unknown-unknown selects @wasm_export + @wasm_import AND keeps @cpp_extern imports
"$SKC" --target=wasm32-unknown-unknown --no-std --check --emit-abi "$TMP/abi/abi_wasm.json" "$TMP/abi/sample.sk"
python3 - "$TMP/abi/abi_wasm.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == [
    "compute_area",
    "greet",
    "inspect_leaf",
    "make_point_wasm",
    "sk.ModA.init",
    "sk.ModB.init",
    "wasm_only_fn",
], abi["exports"]
assert abi["exports"][3]["annotations"] == ["wasm_export"]
assert abi["exports"][6]["execution_mode"] == "sync_reentrant"
assert [i["symbol"] for i in abi["imports"]] == [
    "host_notify",
    "shared_ext",
    "wasm_host_log",
], abi["imports"]
PY

# Content-stability check: set a past mtime and verify BOTH inode AND mtime_ns stay unchanged.
python3 - "$TMP/abi/abi.json" << 'PY'
import os, sys
os.utime(sys.argv[1], (1700000000, 1700000000))
PY
stat1=$(python3 -c 'import os,sys; st=os.stat(sys.argv[1]); print(st.st_ino, st.st_mtime_ns)' "$TMP/abi/abi.json")
"$SKC" --no-std --check --emit-abi "$TMP/abi/abi.json" "$TMP/abi/sample.sk"
stat2=$(python3 -c 'import os,sys; st=os.stat(sys.argv[1]); print(st.st_ino, st.st_mtime_ns)' "$TMP/abi/abi.json")
test "$stat1" = "$stat2"
"$SKC" --no-std --check --emit-abi "$TMP/abi/abi2.json" "$TMP/abi/sample.sk"
cmp -s "$TMP/abi/abi.json" "$TMP/abi/abi2.json"

# 10b. --emit-abi WITH stdlib (no --no-std): must not leak stdlib/runtime internals or prelude type closure
cat > "$TMP/abi/with_std.sk" << 'EOF'
class UserItem(label: String) uses Show {
  fun toString(): String {
    this.label
  }
}

class UnrelatedSeq() extends Sequence<Int> {
  fun size(): Int {
    0
  }
  fun values(): mutable Iterator<Int> {
    yield break
  }
}

@export("user_add")
fun userAdd(a: Int, b: Int): Int {
  a + b
}

@export("process_items")
fun processItems(xs: Array<Int>, opt: ?String, item: UserItem): Int {
  xs.size() + opt.maybe(0, s -> s.length()) + item.toString().length()
}

fun main(): void {
  _ = UnrelatedSeq();
  print_string(userAdd(1, 2).toString())
}
EOF
"$SKC" --sysroot "$SYSROOT" --check --emit-abi "$TMP/abi/with_std.json" "$TMP/abi/with_std.sk"
python3 - "$TMP/abi/with_std.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == [
    "process_items",
    "user_add",
], abi["exports"]
assert abi["imports"] == [], abi["imports"]
assert sorted(abi["types"].keys()) == ["UserItem"], abi["types"]
for forbidden in ("Array", "ArrayBytes", "Option", "Queue", "Sequence", "Show", "UnrelatedSeq", "Vector"):
    assert forbidden not in abi["types"], f"prelude/non-FFI type leaked: {forbidden}"
PY

# 10e. Positive deferred-write test: full --one-shot backend + link produces both binary and abi.json
"$SKC" --sysroot "$SYSROOT" --one-shot --emit-abi "$TMP/abi/full_link.json" -o "$TMP/abi/full_link_bin" "$TMP/abi/with_std.sk"
test -f "$TMP/abi/full_link.json"
test "$("$TMP/abi/full_link_bin")" = "3"
cmp -s "$TMP/abi/with_std.json" "$TMP/abi/full_link.json"

# 10f. Positive --plan --emit-abi scoping test: only root package functions are emitted,
#      while user-defined types from dependency packages referenced by root exports ARE included
mkdir -p "$TMP/abi_plan/dep/src" "$TMP/abi_plan/app/src"
cat > "$TMP/abi_plan/dep/src/Dep.sk" << 'EOF'
class DepPoint(x: Int, y: Int)

@export("dep_only_fn")
fun depOnlyFn(): Int {
  40
}
EOF
cat > "$TMP/abi_plan/app/src/App.sk" << 'EOF'
@export("app_root_fn")
fun appRootFn(): Int {
  depOnlyFn() + 2
}

@export("make_point")
fun makePoint(x: Int, y: Int): DepPoint {
  DepPoint(x, y)
}

fun main(): void {
  p = makePoint(appRootFn(), 0);
  print_string(p.x.toString())
}
EOF
cat > "$TMP/abi_plan/plan.toml" << EOF
[[module]]
name = "abi_dep"
base-dir = "$TMP/abi_plan/dep"
skip-sources = ["src/Dep.sk"]

[[module]]
name = "abi_app"
base-dir = "$TMP/abi_plan/app"
deps = ["abi_dep"]
skip-sources = ["src/App.sk"]
EOF
"$SKC" --sysroot "$SYSROOT" --one-shot --plan "$TMP/abi_plan/plan.toml" --emit-abi "$TMP/abi/plan_abi.json" -o "$TMP/abi/plan_bin"
test -f "$TMP/abi/plan_abi.json"
test "$("$TMP/abi/plan_bin")" = "42"
python3 - "$TMP/abi/plan_abi.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["app_root_fn", "make_point"], abi["exports"]
assert abi["imports"] == [], abi["imports"]
assert sorted(abi["types"].keys()) == ["DepPoint"], abi["types"]
assert [f["name"] for f in abi["types"]["DepPoint"]["fields"]] == ["x", "y"], abi["types"]["DepPoint"]
PY

# 10c. --emit-abi negative checks: empty path, directory path, trailing slash, invalid annotations, conflicts & duplicates
if "$SKC" --no-std --check --emit-abi "" "$TMP/abi/sample.sk" >"$TMP/abi/err_empty.log" 2>&1; then
  echo "FAIL: expected --emit-abi '' to fail" >&2
  exit 1
fi
grep -F -q "non-empty" "$TMP/abi/err_empty.log"

if "$SKC" --no-std --check --emit-abi "$TMP/abi" "$TMP/abi/sample.sk" >"$TMP/abi/err_dir.log" 2>&1; then
  echo "FAIL: expected --emit-abi <dir> to fail" >&2
  exit 1
fi
grep -F -q "is a directory" "$TMP/abi/err_dir.log"

if "$SKC" --no-std --check --emit-abi "$TMP/abi/missing_dir/" "$TMP/abi/sample.sk" >"$TMP/abi/err_slash.log" 2>&1; then
  echo "FAIL: expected --emit-abi <path/> to fail" >&2
  exit 1
fi
grep -F -q "is a directory" "$TMP/abi/err_slash.log"

if (cd "$TMP/abi" && "$SKC" --no-std --check --emit-abi - "$TMP/abi/sample.sk") >"$TMP/abi/err_dash.log" 2>&1; then
  echo "FAIL: expected --emit-abi - to fail" >&2
  exit 1
fi
grep -F -q "does not support stdout" "$TMP/abi/err_dash.log"
test ! -e "$TMP/abi/-"

run_abi_neg() {
  local name="$1"
  local body="$2"
  local expected_pat="$3"
  shift 3
  local src="$TMP/abi/neg_${name}.sk"
  local out="$TMP/abi/neg_${name}.json"
  local err="$TMP/abi/neg_${name}.err"
  cat > "$src" << EOF
native value class Void
native value class Int
$body
EOF
  if "$SKC" --no-std --check "$@" --emit-abi "$out" "$src" >"$err" 2>&1; then
    echo "FAIL: expected --emit-abi to reject case '$name'" >&2
    exit 1
  fi
  if ! grep -F -q "$expected_pat" "$err"; then
    echo "FAIL: case '$name' did not match expected diagnostic '$expected_pat'; got:" >&2
    cat "$err" >&2
    exit 1
  fi
  test ! -f "$out"
}

run_abi_neg empty_mode '@export("f") @ffi_mode("") fun f(): Int { 0 }' 'Argument 1 of @ffi_mode must be'
run_abi_neg bad_mode '@export("f") @ffi_mode("bogus") fun f(): Int { 0 }' 'Argument 1 of @ffi_mode must be'
run_abi_neg orphan_mode '@ffi_mode("sync") fun f(): Int { 0 }' 'requires an FFI annotation'
run_abi_neg export_native '@export("f") @cpp_runtime @pure @no_alloc native fun f(): Int;' 'cannot be used on native function'
run_abi_neg import_non_native '@debug @cpp_extern("f") @no_alloc fun f(): Int { 0 }' 'can only be used on a native function'
run_abi_neg dir_conflict '@export("f") @cpp_extern("f") @pure @no_alloc native fun f(): Int;' 'Conflicting FFI directions'
run_abi_neg bind_dir_conflict '@bind @cpp_export("f") @cpp_runtime @pure @no_alloc native fun f(): Int;' 'Conflicting FFI directions'
run_abi_neg dup_sym '@export("dup") fun dup1(): Int { 1 } @export("dup") fun dup2(): Int { 2 }' 'Duplicate FFI export symbol'
run_abi_neg exp_imp_collision '@export("shared_sym") fun expFn(): Int { 1 } @cpp_extern("shared_sym") @pure @no_alloc native fun impFn(): Int;' 'collides with FFI export'
run_abi_neg generic_export '@export("gen_fn") fun genFn<T>(x: T): T { x }' 'Cannot export generic function'
run_abi_neg empty_sym '@export("") fun emptySym(): Int { 0 }' 'requires a non-empty symbol name'
run_abi_neg whitespace_sym '@export("   ") fun wsSym(): Int { 0 }' 'requires a non-empty symbol name'
run_abi_neg dup_bare_param '@export @export("foo") fun dupAnn(): Int { 0 }' 'Annotation @export is specified more than once'
run_abi_neg dup_param_twice '@export("a") @export("b") fun dupParamTwice(): Int { 0 }' 'Annotation @export is specified more than once'
if grep -F -q "InternalError" "$TMP/abi/neg_dup_param_twice.err"; then
  echo "FAIL: duplicate parameterized annotation raised InternalError instead of SkipError" >&2
  cat "$TMP/abi/neg_dup_param_twice.err" >&2
  exit 1
fi
run_abi_neg dup_bind_bare_param '@bind @bind("foo") fun dupBind(): Int { 0 }' 'Annotation @bind is specified more than once'
run_abi_neg async_worker_import '@debug @cpp_extern("imp") @ffi_mode("async_worker") @no_alloc native fun impAsync(): Int;' 'is only valid for FFI exports'
run_abi_neg callback_async_export '@export("exp") @ffi_mode("callback_async") fun expCb(): void { void }' 'is only valid for FFI imports'
run_abi_neg callback_async_nonvoid '@debug @cpp_extern("cb") @ffi_mode("callback_async") @no_alloc native fun cbNonVoid(): Int;' 'requires Void return type'
run_abi_neg intrinsic_ffi_mode '@intrinsic @cpp_extern("my_intr") @pure @ffi_mode("sync") native fun intrMode(): Int;' '@ffi_mode cannot be used on @intrinsic'
run_abi_neg wasm_import_no_alloc '@wasm_import("f") native fun f(): Int;' 'must declare its allocation contract' --target=wasm32-unknown-unknown
run_abi_neg wasm_import_named_vc 'value class Named{a: Int} @wasm_import("f") @no_alloc native fun f(x: Named): Int;' 'with named fields' --target=wasm32-unknown-unknown
run_abi_neg wasm_import_default '@wasm_import("f") @no_alloc native fun f(x: Int = 0): Int;' 'cannot have default parameter values' --target=wasm32-unknown-unknown

# 10c2. Precedence symmetry across native and wasm32 for @cpp_extern + @bind and @export + @bind
cat > "$TMP/abi/tier_prec.sk" << 'EOF'
native value class Void
native value class Int

@intrinsic
@debug
@cpp_extern("intr_should_not_appear")
native fun intrIgnored(): Int;

@debug
@cpp_extern("c_imp_sym")
@bind("js_imp_sym")
@no_alloc
native fun tierImp(): Int;

@export("c_exp_sym")
@bind("js_exp_sym")
fun tierExp(): Int {
  0
}
EOF
"$SKC" --no-std --check --emit-abi "$TMP/abi/tier_native.json" "$TMP/abi/tier_prec.sk"
"$SKC" --no-std --check --target=wasm32-unknown-unknown --emit-abi "$TMP/abi/tier_wasm.json" "$TMP/abi/tier_prec.sk"
python3 - "$TMP/abi/tier_native.json" "$TMP/abi/tier_wasm.json" << 'PY'
import json, sys
for path in sys.argv[1:]:
    abi = json.load(open(path))
    assert [e["symbol"] for e in abi["exports"]] == ["c_exp_sym"], (path, abi["exports"])
    assert [i["symbol"] for i in abi["imports"]] == ["c_imp_sym"], (path, abi["imports"])
PY

# 10c3. Backend codegen of @wasm_import-only function:
#       - succeeds on wasm32 (--plan with std + --no-link object emission + --emit-abi)
#       - fails with explicit diagnostic on native target when called
PRELUDE_DIR="$(realpath "$(dirname "$0")/../../../prelude")"
cat > "$TMP/abi/wasm_call.sk" << 'EOF'
@wasm_import("host_add")
@no_alloc
native fun hostAdd(a: Int, b: Int): Int;

@wasm_export("run_add")
@cpp_export("run_add")
fun runAdd(x: Int): Int {
  hostAdd(x, x)
}

fun main(): void {
  _ = runAdd(21)
}
EOF
python3 - "$PRELUDE_DIR" "$TMP/abi" << 'PY'
import glob, json, os, sys
prelude_dir, out_dir = sys.argv[1], sys.argv[2]
srcs = sorted(
    os.path.relpath(p, prelude_dir)
    for p in glob.glob(os.path.join(prelude_dir, "src", "**", "*.sk"), recursive=True)
)
with open(os.path.join(out_dir, "wasm_plan.toml"), "w") as f:
    f.write("[[module]]\n")
    f.write('name = "std"\n')
    f.write(f"base-dir = {json.dumps(prelude_dir)}\n")
    f.write('preambles = ["preamble/preamble32.ll"]\n')
    f.write(f"skip-sources = {json.dumps(srcs)}\n\n")
    f.write("[[module]]\n")
    f.write('name = "wasm_app"\n')
    f.write(f"base-dir = {json.dumps(out_dir)}\n")
    f.write('deps = ["std"]\n')
    f.write('skip-sources = ["wasm_call.sk"]\n')
PY
"$SKC" --one-shot --target=wasm32-unknown-unknown -O0 --no-inline --no-ipa --no-link --plan "$TMP/abi/wasm_plan.toml" --emit-abi "$TMP/abi/wasm_call.json" -o "$TMP/abi/wasm_call.wasm" >"$TMP/abi/wasm_call.link"
test -f "$TMP/abi/wasm_call.json"
grep -F -q -- "-export=run_add" "$TMP/abi/wasm_call.link"
grep -F -q "host_add" "$TMP/abi/wasm_call.wasm.objs"/wasm_call-*.ll
python3 - "$TMP/abi/wasm_call.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["run_add"], abi["exports"]
assert [i["symbol"] for i in abi["imports"]] == ["host_add"], abi["imports"]
PY
if "$SKC" --sysroot "$SYSROOT" --one-shot --no-link -o "$TMP/abi/wasm_call_native.o" "$TMP/abi/wasm_call.sk" >"$TMP/abi/wasm_call_native.err" 2>&1; then
  echo "FAIL: expected @wasm_import-only call on native target to fail" >&2
  exit 1
fi
grep -F -q "cannot be called on non-wasm target" "$TMP/abi/wasm_call_native.err"

# 10c4. --batch rejection and output path collisions
touch "$TMP/abi/batch.manifest"
if "$SKC" --no-std --batch "$TMP/abi/batch.manifest" --emit-abi "$TMP/abi/batch.json" >"$TMP/abi/err_batch.log" 2>&1; then
  echo "FAIL: expected --batch --emit-abi to fail" >&2
  exit 1
fi
grep -F -q -- "--emit-abi cannot be combined with --batch" "$TMP/abi/err_batch.log"

if "$SKC" --no-std --emit-abi "$TMP/abi/collide.out" -o "$TMP/abi/collide.out" "$TMP/abi/sample.sk" >"$TMP/abi/err_col_out.log" 2>&1; then
  echo "FAIL: expected --emit-abi colliding with -o to fail" >&2
  exit 1
fi
grep -F -q "collides with --output" "$TMP/abi/err_col_out.log"

if "$SKC" --no-std --check --state-db "$TMP/abi/col.db" --emit-abi "$TMP/abi/col.db" "$TMP/abi/sample.sk" >"$TMP/abi/err_col_db.log" 2>&1; then
  echo "FAIL: expected --emit-abi colliding with --state-db to fail" >&2
  exit 1
fi
grep -F -q "collides with --state-db" "$TMP/abi/err_col_db.log"

if "$SKC" --no-std --check --manifest "$TMP/abi/col.info" --emit-abi "$TMP/abi/col.info" "$TMP/abi/sample.sk" >"$TMP/abi/err_col_man.log" 2>&1; then
  echo "FAIL: expected --emit-abi colliding with --manifest to fail" >&2
  exit 1
fi
grep -F -q "collides with --manifest" "$TMP/abi/err_col_man.log"

# 10d. Deferred write on backend/link failure: abi.json must not be created (and pre-existing abi.json must remain intact)
cat > "$TMP/abi/link_fail.sk" << 'EOF'
@debug
@cpp_extern("nonexistent_abi_test_symbol_xyz")
@no_alloc
native fun missingSym(): Int;

fun main(): void {
  print_string(missingSym().toString())
}
EOF
"$SKC" --sysroot "$SYSROOT" --check "$TMP/abi/link_fail.sk"
printf '{"sentinel":true}\n' > "$TMP/abi/link_fail_existing.json"
if "$SKC" --sysroot "$SYSROOT" --one-shot --emit-abi "$TMP/abi/link_fail.json" -o "$TMP/abi/link_fail_bin" "$TMP/abi/link_fail.sk" >"$TMP/abi/link_fail.err" 2>&1; then
  echo "FAIL: expected link_fail.sk to fail linking" >&2
  exit 1
fi
grep -F -q "nonexistent_abi_test_symbol_xyz" "$TMP/abi/link_fail.err"
test ! -f "$TMP/abi/link_fail.json"
if "$SKC" --sysroot "$SYSROOT" --one-shot --emit-abi "$TMP/abi/link_fail_existing.json" -o "$TMP/abi/link_fail_bin2" "$TMP/abi/link_fail.sk" >"$TMP/abi/link_fail2.err" 2>&1; then
  echo "FAIL: expected link_fail.sk to fail linking (existing abi)" >&2
  exit 1
fi
test "$(cat "$TMP/abi/link_fail_existing.json")" = '{"sentinel":true}'

# 10g. --emit sklib --emit-abi
cat > "$TMP/abi/lib_mod.sk" << 'EOF'
@export("lib_add")
fun libAdd(a: Int, b: Int): Int {
  a + b
}
EOF
"$SKC" --sysroot "$SYSROOT" --one-shot --sklib-name abilib --emit sklib --emit-abi "$TMP/abi/lib_abi.json" -o "$TMP/abi/libabilib.sklib" "$TMP/abi/lib_mod.sk"
test -s "$TMP/abi/libabilib.sklib"
test -f "$TMP/abi/lib_abi.json"
python3 - "$TMP/abi/lib_abi.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["lib_add"], abi["exports"]
PY

# 10h. --state-db (ContextGraphPipeline) incremental ABI: initial, no-op stability, content update,
#      regeneration after deletion, and ABI error blocking binary/manifest writes
mkdir -p "$TMP/abi_cg"
cat > "$TMP/abi_cg/app.sk" << 'EOF'
@export("cg_v1")
fun cgV1(x: Int): Int {
  x + 1
}

fun main(): void {
  print_string(cgV1(41).toString())
}
EOF
CG_DB="$TMP/abi_cg/state.db"
CG_ABI="$TMP/abi_cg/abi.json"
CG_BIN="$TMP/abi_cg/app_bin"
"$SKC" --sysroot "$SYSROOT" --state-db "$CG_DB" --emit-abi "$CG_ABI" -o "$CG_BIN" "$TMP/abi_cg/app.sk"
test "$("$CG_BIN")" = "42"
python3 - "$CG_ABI" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["cg_v1"], abi["exports"]
PY
python3 - "$CG_ABI" << 'PY'
import os, sys
os.utime(sys.argv[1], (1700000000, 1700000000))
PY
CG_STAT1=$(python3 -c 'import os,sys; st=os.stat(sys.argv[1]); print(st.st_ino, st.st_mtime_ns)' "$CG_ABI")
"$SKC" --sysroot "$SYSROOT" --state-db "$CG_DB" --emit-abi "$CG_ABI" -o "$CG_BIN" "$TMP/abi_cg/app.sk"
CG_STAT2=$(python3 -c 'import os,sys; st=os.stat(sys.argv[1]); print(st.st_ino, st.st_mtime_ns)' "$CG_ABI")
test "$CG_STAT1" = "$CG_STAT2"

# Edit source to change ABI symbol and verify existing abi.json IS updated
sleep 1
cat > "$TMP/abi_cg/app.sk" << 'EOF'
@export("cg_v2")
fun cgV2(x: Int): Int {
  // updated symbol
  x + 2
}

fun main(): void {
  print_string(cgV2(40).toString())
}
EOF
"$SKC" --sysroot "$SYSROOT" --state-db "$CG_DB" --emit-abi "$CG_ABI" -o "$CG_BIN" "$TMP/abi_cg/app.sk"
test "$("$CG_BIN")" = "42"
python3 - "$CG_ABI" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["cg_v2"], abi["exports"]
PY

# Delete abi.json and verify it is regenerated with valid content on no-op --state-db rebuild
rm -f "$CG_ABI"
"$SKC" --sysroot "$SYSROOT" --state-db "$CG_DB" --emit-abi "$CG_ABI" -o "$CG_BIN" "$TMP/abi_cg/app.sk"
test -f "$CG_ABI"
python3 - "$CG_ABI" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["cg_v2"], abi["exports"]
PY

# ABI error under --state-db must fail BEFORE writing binary, manifest, or mutating pre-existing abi.json
cat > "$TMP/abi_cg/bad_abi.sk" << 'EOF'
@export("cg_bad")
@ffi_mode("bogus")
fun cgBad(): Int {
  0
}
EOF
cat > "$TMP/abi_cg/bad_plan.toml" << EOF
[[module]]
name = "badapp"
base-dir = "$TMP/abi_cg"
skip-sources = ["$TMP/abi_cg/bad_abi.sk"]
EOF
printf '{"keep":1}\n' > "$TMP/abi_cg/keep.json"
if "$SKC" --sysroot "$SYSROOT" --plan "$TMP/abi_cg/bad_plan.toml" --state-db "$TMP/abi_cg/bad.db" --manifest "$TMP/abi_cg/bad.manifest" --emit-abi "$TMP/abi_cg/keep.json" -o "$TMP/abi_cg/bad_bin" >"$TMP/abi_cg/bad.err" 2>&1; then
  echo "FAIL: expected bad_abi.sk under --state-db to fail" >&2
  exit 1
fi
grep -F -q "Argument 1 of @ffi_mode must be" "$TMP/abi_cg/bad.err"
test ! -f "$TMP/abi_cg/bad_bin"
test ! -f "$TMP/abi_cg/bad.manifest"
test "$(cat "$TMP/abi_cg/keep.json")" = '{"keep":1}'

# 10i. Transitive Skip dependency through non-Skip module must NOT become a false root,
#      and wasm32 allows matching import/export symbol names (distinct namespaces).
mkdir -p "$TMP/abi_trans/core" "$TMP/abi_trans/cshim" "$TMP/abi_trans/app"
cat > "$TMP/abi_trans/core/core.sk" << 'EOF'
module CoreLib;
@export("core_internal")
fun coreInternal(x: Int): Int { x }
module end;
EOF
cat > "$TMP/abi_trans/app/app.sk" << 'EOF'
@export("app_pub")
fun appPub(x: Int): Int { CoreLib.coreInternal(x) }
EOF
cat > "$TMP/abi_trans/plan.toml" << EOF
[[module]]
name = "core"
base-dir = "$TMP/abi_trans/core"
skip-sources = ["$TMP/abi_trans/core/core.sk"]

[[module]]
name = "cshim"
base-dir = "$TMP/abi_trans/cshim"
deps = ["core"]

[[module]]
name = "app"
base-dir = "$TMP/abi_trans/app"
deps = ["cshim"]
skip-sources = ["$TMP/abi_trans/app/app.sk"]
EOF
"$SKC" --sysroot "$SYSROOT" --check --plan "$TMP/abi_trans/plan.toml" --emit-abi "$TMP/abi_trans/abi.json"
python3 - "$TMP/abi_trans/abi.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["app_pub"], abi["exports"]
PY

cat > "$TMP/abi_trans/wasm_same_sym.sk" << 'EOF'
native value class Int

@wasm_import("ping")
@no_alloc
native fun hostPing(x: Int): Int;

@wasm_export("ping")
fun guestPing(x: Int): Int {
  hostPing(x)
}
EOF
if "$SKC" --no-std --target=wasm32-unknown-unknown --check --emit-abi "$TMP/abi_trans/wasm_same_sym.json" "$TMP/abi_trans/wasm_same_sym.sk" > "$TMP/abi_trans/wasm_same_sym.err" 2>&1; then
  echo "expected wasm32 import/export symbol collision to fail" >&2
  exit 1
fi
grep -q "collides with FFI export" "$TMP/abi_trans/wasm_same_sym.err" || {
  cat "$TMP/abi_trans/wasm_same_sym.err" >&2
  exit 1
}
test ! -f "$TMP/abi_trans/wasm_same_sym.json"

# 10j. Non-Skip root module depending on a Skip module must resolve the same
#      Skip scope under --check --plan (Pipeline), --state-db --check --plan
#      (ContextGraphPipeline), and --emit=sklib --plan -o libother.sklib.
mkdir -p "$TMP/abi_nonskip_root/app" "$TMP/abi_nonskip_root/wrapper"
cat > "$TMP/abi_nonskip_root/app/app.sk" << 'EOF'
@export("nsr_app_fn")
fun nsrAppFn(x: Int): Int { x + 1 }
EOF
cat > "$TMP/abi_nonskip_root/plan.toml" << EOF
[[module]]
name = "nsr_app"
base-dir = "$TMP/abi_nonskip_root/app"
skip-sources = ["$TMP/abi_nonskip_root/app/app.sk"]

[[module]]
name = "nsr_wrapper"
base-dir = "$TMP/abi_nonskip_root/wrapper"
deps = ["nsr_app"]
EOF
"$SKC" --sysroot "$SYSROOT" --check --plan "$TMP/abi_nonskip_root/plan.toml" --emit-abi "$TMP/abi_nonskip_root/abi_pipe.json"
"$SKC" --sysroot "$SYSROOT" --state-db "$TMP/abi_nonskip_root/state.db" --check --plan "$TMP/abi_nonskip_root/plan.toml" --emit-abi "$TMP/abi_nonskip_root/abi_cg.json"
"$SKC" --sysroot "$SYSROOT" --emit=sklib --sklib-name nsr_wrapper --plan "$TMP/abi_nonskip_root/plan.toml" --emit-abi "$TMP/abi_nonskip_root/abi_sklib.json" -o "$TMP/abi_nonskip_root/libother.sklib"
cmp "$TMP/abi_nonskip_root/abi_pipe.json" "$TMP/abi_nonskip_root/abi_cg.json"
cmp "$TMP/abi_nonskip_root/abi_pipe.json" "$TMP/abi_nonskip_root/abi_sklib.json"
python3 - "$TMP/abi_nonskip_root/abi_pipe.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["nsr_app_fn"], abi["exports"]
PY

# 10k. Under --state-db --check --plan with a [[c]] unit and an ABI error,
#      ABI validation must fail fast BEFORE compiling C objects.
mkdir -p "$TMP/abi_check_failfast/src" "$TMP/abi_check_failfast/csrc"
cat > "$TMP/abi_check_failfast/src/app.sk" << 'EOF'
@export("ff_bad")
@ffi_mode("bogus")
fun ffBad(): Int { 0 }
EOF
cat > "$TMP/abi_check_failfast/csrc/broken.c" << 'EOF'
#error "C stage must not run when ABI validation fails"
EOF
cat > "$TMP/abi_check_failfast/plan.toml" << EOF
[[module]]
name = "ff_app"
base-dir = "$TMP/abi_check_failfast"
skip-sources = ["src/app.sk"]

[[c]]
module = "ff_app"
name = "broken_c"
source = "csrc/broken.c"
EOF
if "$SKC" --sysroot "$SYSROOT" --state-db "$TMP/abi_check_failfast/state.db" --check --plan "$TMP/abi_check_failfast/plan.toml" --emit-abi "$TMP/abi_check_failfast/abi.json" >"$TMP/abi_check_failfast/err.log" 2>&1; then
  echo "FAIL: expected --state-db --check --plan ABI error to fail" >&2
  exit 1
fi
grep -F -q "Argument 1 of @ffi_mode must be" "$TMP/abi_check_failfast/err.log"
if grep -F -q "C stage must not run" "$TMP/abi_check_failfast/err.log"; then
  echo "FAIL: C stage ran despite ABI error" >&2
  exit 1
fi

# 10l. --emit-abi path collision with input files and --plan, and toggling
#      --emit-abi under --state-db does not invalidate backend/link stages.
if "$SKC" --no-std --check --emit-abi "$TMP/abi/sample.sk" "$TMP/abi/sample.sk" >"$TMP/abi/err_coll_in.log" 2>&1; then
  echo "FAIL: expected --emit-abi colliding with input file to fail" >&2
  exit 1
fi
grep -F -q "collides with input file" "$TMP/abi/err_coll_in.log"

if "$SKC" --sysroot "$SYSROOT" --check --plan "$TMP/abi_nonskip_root/plan.toml" --emit-abi "$TMP/abi_nonskip_root/plan.toml" >"$TMP/abi/err_coll_plan.log" 2>&1; then
  echo "FAIL: expected --emit-abi colliding with --plan to fail" >&2
  exit 1
fi
grep -F -q "collides with --plan" "$TMP/abi/err_coll_plan.log"

mkdir -p "$TMP/abi_relink"
cat > "$TMP/abi_relink/main.sk" << 'EOF'
@export("relink_fn")
fun relinkFn(x: Int): Int { x + 1 }
fun main(): void { _ = relinkFn(1) }
EOF
"$SKC" --sysroot "$SYSROOT" --state-db "$TMP/abi_relink/state.db" -o "$TMP/abi_relink/app" "$TMP/abi_relink/main.sk"
SKC_CG_TRACE=1 "$SKC" --sysroot "$SYSROOT" --state-db "$TMP/abi_relink/state.db" --emit-abi "$TMP/abi_relink/abi.json" -o "$TMP/abi_relink/app" "$TMP/abi_relink/main.sk" >"$TMP/abi_relink/trace.log" 2>&1
test -f "$TMP/abi_relink/abi.json"
grep -E -q '^\[cg\] stage=backend/\S+ executed=false ' "$TMP/abi_relink/trace.log" || {
  echo "FAIL: toggling --emit-abi re-executed backend stage:" >&2
  cat "$TMP/abi_relink/trace.log" >&2
  exit 1
}
grep -E -q '^\[cg\] stage=link/\S+ executed=false ' "$TMP/abi_relink/trace.log" || {
  echo "FAIL: toggling --emit-abi re-executed link stage:" >&2
  cat "$TMP/abi_relink/trace.log" >&2
  exit 1
}

# 10m. frozen and nonNullable type parameter constraints emit kind="constraint"
cat > "$TMP/abi/constraints.sk" << 'EOF'
native value class Void
native value class Int

class ConstrainedBox<T: frozen, U: nonNullable>(t: T, u: U)

@export("make_box")
fun makeBox(x: Int): ConstrainedBox<Int, Int> {
  ConstrainedBox(x, x)
}
EOF
"$SKC" --no-std --check --emit-abi "$TMP/abi/constraints.json" "$TMP/abi/constraints.sk"
python3 - "$TMP/abi/constraints.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
td = abi["types"]["ConstrainedBox"]
tc = td["tparam_constraints"]
assert tc["T"] == [{"kind": "constraint", "name": "frozen"}], tc
assert tc["U"] == [{"kind": "constraint", "name": "nonNullable"}], tc
PY

# 10n. Referenced stdlib value classes (e.g. Int128) are emitted as leaf
#      is_value=true entries without expanding prelude hierarchies.
cat > "$TMP/abi/std_vc.sk" << 'EOF'
@export("echo_i128")
fun echoI128(x: Int128): Int128 {
  x
}
EOF
"$SKC" --sysroot "$SYSROOT" --check --emit-abi "$TMP/abi/std_vc.json" "$TMP/abi/std_vc.sk"
python3 - "$TMP/abi/std_vc.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert sorted(abi["types"].keys()) == ["Int128"], abi["types"]
td = abi["types"]["Int128"]
assert td["kind"] == "class", td
assert td["is_value"] is True, td
assert td["is_native"] is True, td
assert td["extends"] == [] and td["uses"] == [] and td["children"] == [], td
PY

# 10o. FFI-annotated class methods (@cpp_extern, @wasm_import, @ffi_mode)
#      appear in abi.json with static/instance signatures and no subclass duplication.
cat > "$TMP/abi/methods.sk" << 'EOF'
mutable base class BaseHandle {
  @debug
  @cpp_extern("base_close")
  @ffi_mode("callback_async")
  @no_alloc
  native fun close(): void;
}

mutable class MyHandle(id: Int) extends BaseHandle {
  @debug
  @cpp_extern("handle_create")
  @no_alloc
  native static fun create(seed: Int): mutable MyHandle;

  @debug
  @cpp_extern("handle_step")
  @no_alloc
  mutable native fun step(delta: Int): Int;
}
EOF
"$SKC" --sysroot "$SYSROOT" --check --emit-abi "$TMP/abi/methods_native.json" "$TMP/abi/methods.sk"
cat > "$TMP/abi/methods_wasm.sk" << 'EOF'
native value class Void
native value class Int

class WasmHandle(id: Int) {
  @wasm_import("handle_wasm_ping")
  @no_alloc
  native fun wasmPing(x: Int): Int;
}
EOF
"$SKC" --no-std --check --target=wasm32-unknown-unknown --emit-abi "$TMP/abi/methods_wasm.json" "$TMP/abi/methods_wasm.sk"
python3 - "$TMP/abi/methods_native.json" "$TMP/abi/methods_wasm.json" << 'PY'
import json, sys
nat = json.load(open(sys.argv[1]))
wasm = json.load(open(sys.argv[2]))
nat_syms = [i["symbol"] for i in nat["imports"]]
assert nat_syms == ["base_close", "handle_create", "handle_step"], nat_syms
by_sym = {i["symbol"]: i for i in nat["imports"]}
assert by_sym["base_close"]["skip_name"] == "BaseHandle::close"
assert by_sym["base_close"]["execution_mode"] == "callback_async"
assert [p["name"] for p in by_sym["base_close"]["params"]] == ["this"]
assert [p["name"] for p in by_sym["handle_create"]["params"]] == ["seed"]
assert [p["name"] for p in by_sym["handle_step"]["params"]] == ["this", "delta"]
assert by_sym["handle_step"]["params"][0]["mutable"] is True
assert by_sym["handle_step"]["params"][0]["type"]["kind"] == "mutable"
assert [i["symbol"] for i in wasm["imports"]] == ["handle_wasm_ping"], wasm["imports"]
assert [p["name"] for p in wasm["imports"][0]["params"]] == ["this", "x"]
PY

# 10p. @bind wired end-to-end across frontend (native + alloc contract),
#      AbiEmit, Roots, and Emit (matching symbol names in LLVM IR & abi.json).
run_abi_neg bind_native_no_alloc '@bind("f") native fun f(): Int;' 'must declare its allocation contract'
run_abi_neg bind_native_default '@bind("f") @no_alloc native fun f(x: Int = 0): Int;' 'cannot have default parameter values'
run_abi_neg export_default_param '@export("f") fun f(x: Int = 0): Int { x }' 'cannot have default parameter values'
run_abi_neg bind_export_default '@bind("f") fun f{a: Int, b: Int = 1}: Int { a }' 'cannot have default parameter values'
run_abi_neg conflict_imp_sig '@debug @cpp_extern("dup_imp") @no_alloc native fun impA(x: Int): Int; @debug @cpp_extern("dup_imp") @no_alloc native fun impB(): Int;' 'Conflicting FFI import signatures'

cat > "$TMP/abi/bind_e2e.sk" << 'EOF'
@bind("host_mul")
@no_alloc
native fun hostMul(a: Int, b: Int): Int;

@bind("guest_entry")
fun guestEntry(x: Int): Int {
  hostMul(x, 6)
}

@bind
fun bareBindExp(x: Int): Int {
  x + 1
}

fun main(): void {
  void
}
EOF
"$SKC" --sysroot "$SYSROOT" --one-shot --emit=llvm-ir --emit-abi "$TMP/abi/bind_e2e.json" -o "$TMP/abi/bind_e2e.ll" "$TMP/abi/bind_e2e.sk"
grep -F -q 'define i64 @guest_entry(' "$TMP/abi/bind_e2e.ll"
grep -F -q 'define i64 @bareBindExp(' "$TMP/abi/bind_e2e.ll"
grep -F -q 'declare i64 @host_mul(' "$TMP/abi/bind_e2e.ll"
python3 - "$TMP/abi/bind_e2e.json" << 'PY'
import json, sys
abi = json.load(open(sys.argv[1]))
assert [e["symbol"] for e in abi["exports"]] == ["bareBindExp", "guest_entry"], abi["exports"]
assert [i["symbol"] for i in abi["imports"]] == ["host_mul"], abi["imports"]
PY
test ! -f "$TMP/abi_check_failfast/abi.json"
test -z "$(find "$TMP/abi_check_failfast" -name '*.o')"

# 10q. In-process declarative `[[bind]]` (`--module build.toml` and
#      `--plan plan.toml --state-db`): zero intermediate `abi.json`, zero
#      subprocess, byte-identical output across both pipelines, and incremental
#      cutoff on no-op rebuilds.
mkdir -p "$TMP/inproc_bind"
cat > "$TMP/inproc_bind/demo.sk" << 'EOF'
class BindPoint(x: Int, y: Int)

@export("inproc_add")
fun inprocAdd(a: Int, b: Int): Int {
  a + b
}

@export("inproc_make_point")
fun inprocMakePoint(x: Int, y: Int): BindPoint {
  BindPoint(x, y)
}

fun main(): void {
  void
}
EOF
cat > "$TMP/inproc_bind/build.toml" << 'EOF'
[module]
name = "inproc_demo"
sources = ["demo.sk"]

[[bind]]
name = "js"
lang = "js"
out = "dist/bindings"

[[bind]]
name = "c"
lang = "c"
out = "dist/include"
EOF
"$SKC" --sysroot "$SYSROOT" --one-shot --check --module "$TMP/inproc_bind/build.toml" -o "$TMP/inproc_bind/out_mod"
test -f "$TMP/inproc_bind/dist/bindings/binding.generated.ts"
test -f "$TMP/inproc_bind/dist/bindings/wasm.generated.ts"
test -f "$TMP/inproc_bind/dist/bindings/tojs.generated.cc"
test -f "$TMP/inproc_bind/dist/bindings/fromjs.generated.cc"
test -f "$TMP/inproc_bind/dist/include/bindings.generated.h"
grep -q "inproc_add" "$TMP/inproc_bind/dist/bindings/binding.generated.ts"
grep -q "inproc_make_point" "$TMP/inproc_bind/dist/bindings/binding.generated.ts"
grep -q "int64_t inproc_add(int64_t a, int64_t b);" "$TMP/inproc_bind/dist/include/bindings.generated.h"
grep -q "typedef struct sk_BindPoint_t_s\* sk_BindPoint_t;" "$TMP/inproc_bind/dist/include/bindings.generated.h"
test -z "$(find "$TMP/inproc_bind" -name '*abi*.json')"

cat > "$TMP/inproc_bind/plan.toml" << EOF
[[module]]
name = "inproc_demo"
base-dir = "$TMP/inproc_bind"
skip-sources = ["$TMP/inproc_bind/demo.sk"]

[[bind]]
name = "js"
module = "inproc_demo"
lang = "js"
out = "$TMP/inproc_bind/dist/bindings-cg"
EOF
"$SKC" --sysroot "$SYSROOT" --check --plan "$TMP/inproc_bind/plan.toml" --state-db "$TMP/inproc_bind/state.db" -o "$TMP/inproc_bind/out_cg"
diff -ru "$TMP/inproc_bind/dist/bindings" "$TMP/inproc_bind/dist/bindings-cg"
BIND_BEFORE=$(stat -c %Y "$TMP/inproc_bind/dist/bindings-cg/binding.generated.ts")
sleep 1
"$SKC" --sysroot "$SYSROOT" --check --plan "$TMP/inproc_bind/plan.toml" --state-db "$TMP/inproc_bind/state.db" -o "$TMP/inproc_bind/out_cg"
BIND_AFTER=$(stat -c %Y "$TMP/inproc_bind/dist/bindings-cg/binding.generated.ts")
test "$BIND_BEFORE" = "$BIND_AFTER"

echo "ALL 10 DECLBUILD E2E CHECKS PASSED"

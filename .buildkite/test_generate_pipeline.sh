#!/bin/bash

# Scenario and YAML validity tests for .buildkite/generate_pipeline.sh.
# Run by `make check-sh`. Needs bash 4+ and GNU coreutils; elsewhere skips.

set -euo pipefail

if ((BASH_VERSINFO[0] < 4)) || ! realpath -m . >/dev/null 2>&1; then
  echo "test_generate_pipeline.sh: skipped (needs bash 4+ and GNU realpath)" >&2
  exit 0
fi

root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cd "$root"
git ls-files -z -- .buildkite bin/ci_select_jobs.sh bin/ci_bk_annotate.py package.json ':(glob)**/Skargo.toml' \
  | tar --null -T - -cf - | tar -C "$tmp" -xf -
mkdir -p "$tmp/.buildkite" "$tmp/bin"
cp -a "$root/.buildkite/." "$tmp/.buildkite/"
cp -p "$root/bin/ci_select_jobs.sh" "$tmp/bin/ci_select_jobs.sh"
cp -p "$root/bin/ci_bk_annotate.py" "$tmp/bin/ci_bk_annotate.py"
for skargo_toml in $(git ls-files -- ':(glob)**/Skargo.toml'); do
  dir=$(dirname "$skargo_toml")
  if [ -d "$dir/tests" ]; then
    mkdir -p "$tmp/$dir/tests" && touch "$tmp/$dir/tests/.keep"
  fi
done

cd "$tmp"
export GIT_AUTHOR_NAME=test GIT_AUTHOR_EMAIL=test@example.com
export GIT_COMMITTER_NAME=test GIT_COMMITTER_EMAIL=test@example.com
git init -q -b main
git add -A
git commit -q -m base

# Validate YAML syntax and return sorted step keys.
step_keys() {
  local yaml_out
  yaml_out=$(BUILDKITE_BRANCH=case BUILDKITE_PULL_REQUEST=1 .buildkite/generate_pipeline.sh) || return 1
  python3 -c '
import sys, yaml
doc = yaml.safe_load(sys.stdin)
assert isinstance(doc, dict) and isinstance(doc.get("steps"), list), "missing steps list"
keys = [s["key"] for s in doc["steps"] if s.get("key")]
print(" ".join(sorted(keys)))
' <<< "$yaml_out"
}

failures=0
check() {
  local desc=$1 want=$2 got path
  shift 2
  git checkout -q -B case main
  for path in "$@"; do
    mkdir -p "$(dirname "$path")"
    echo "change" >> "$path"
  done
  git add -A
  git commit -q -m "$desc"
  if ! got=$(step_keys); then
    echo "FAIL $desc (generator failed)"
    failures=$((failures + 1))
    return
  fi
  if [ "$got" = "$want" ]; then
    echo "ok   $desc"
  else
    echo "FAIL $desc"
    echo "       expected: $want"
    echo "       got:      $got"
    failures=$((failures + 1))
  fi
}

check "docs only" "" skiplang/skargo/tests/README.md
check "leaf package tests only" "fast-checks semver" skiplang/semver/tests/case.sk
check "skargo tests only" "compiler compiler-aux fast-checks skargo" skiplang/skargo/tests/case.sk
check "compiler source" \
  "backend-regressions compiler compiler-aux compiler-tests fast-checks skargo" \
  skiplang/compiler/src/case.sk
check "backend regression test only" \
  "backend-regressions compiler fast-checks" \
  skiplang/compiler/tests/reactive/case.sk
check "tree-sitter grammar change" \
  "fast-checks tree-sitter-skip tree-sitter-skip-rust" \
  skiplang/tree-sitter-skip/grammar.js
check "ci_tree_sitter.sh change triggers JS and Rust tree-sitter jobs" \
  "fast-checks tree-sitter-skip tree-sitter-skip-rust" \
  bin/ci_tree_sitter.sh
check "docker-bake.hcl change triggers check-ci-images and runtime" \
  "check-ci-images native-addon-unreleased skipruntime skipruntime-bun" \
  docker-bake.hcl
check "merge-bot change triggers fast-checks only" \
  "fast-checks" \
  bin/merge-bot.sh
check "pipeline test edit triggers fast-checks only" \
  "fast-checks" \
  .buildkite/test_generate_pipeline.py
check ".clang-tidy edit triggers fast-checks only" \
  "fast-checks" \
  .clang-tidy
check "tsconfig.prebuild.json only" \
  "check-ts fast-checks" \
  tsconfig.prebuild.json
check "compiler wasm test .mts script" \
  "backend-regressions check-ts compiler fast-checks" \
  skiplang/compiler/tests/reactive/codegen/wasm/case.mts
check "runtime test .mts script" \
  "check-ts compiler-aux fast-checks" \
  skiplang/prelude/runtime/tests/case.mts
check "sql server test .mts script" \
  "check-ts fast-checks skdb skdb-wasm" \
  sql/server/test/case.mts

# Editing .buildkite/generate_pipeline.py runs all core jobs + check-ci-images.
git checkout -q -B case main
echo "# touch" >> .buildkite/generate_pipeline.py
git commit -q -am "edit generate_pipeline.py"
got=$(step_keys)
for expected_key in backend-regressions check-ci-images check-examples check-ts \
  compiler compiler-aux compiler-tests fast-checks native-addon-unreleased \
  skargo skdb skdb-wasm skipruntime skipruntime-bun; do
  if [[ " $got " != *" $expected_key "* ]]; then
    echo "FAIL generate_pipeline.py change missing expected key: $expected_key (got: $got)"
    failures=$((failures + 1))
  fi
done
echo "ok   generate_pipeline.py edit schedules core jobs and check-ci-images"

# Editing bin/ci_bk_annotate.py runs all core jobs.
git checkout -q -B case main
echo "# touch" >> bin/ci_bk_annotate.py
git commit -q -am "edit ci_bk_annotate.py"
got=$(step_keys)
for expected_key in backend-regressions check-examples check-ts \
  compiler compiler-tests fast-checks native-addon-unreleased skargo skdb \
  skdb-wasm skipruntime skipruntime-bun; do
  if [[ " $got " != *" $expected_key "* ]]; then
    echo "FAIL ci_bk_annotate.py change missing expected key: $expected_key (got: $got)"
    failures=$((failures + 1))
  fi
done
echo "ok   ci_bk_annotate.py edit schedules core jobs"

# Full candidate-toolchain + examples + tree-sitter YAML validation.
git checkout -q -B case main
for p in skiplang/prelude/runtime/x.c examples/blogger/x.txt skiplang/tree-sitter-skip/grammar.js; do
  mkdir -p "$(dirname "$p")"
  echo "change" >> "$p"
done
git add -A
git commit -q -m "full candidate + examples + tree-sitter"
got=$(step_keys)
if [[ " $got " != *" stage0 "* ]]; then
  echo "FAIL full candidate build missing stage0 step (got: $got)"
  failures=$((failures + 1))
else
  echo "ok   full candidate-toolchain + examples + tree-sitter YAML valid (includes stage0)"
fi

# Main push emits no extra steps when weekly benchmarks are not due.
git checkout -q -B main main
echo "# touch" >> Dockerfile
git add Dockerfile
git commit -q -m "touch Dockerfile on main"
main_yaml=$(BUILDKITE_BRANCH=main BUILDKITE_PULL_REQUEST=false SKIP_BENCHMARKS_DUE=0 .buildkite/generate_pipeline.sh)
main_steps=$(python3 -c '
import sys, yaml
doc = yaml.safe_load(sys.stdin)
assert doc == {"steps": []}, f"expected empty steps, got: {doc}"
print("empty")
' <<< "$main_yaml")
if [ "$main_steps" = "empty" ]; then
  echo "ok   main push emits empty steps when weekly benchmarks not due"
else
  echo "FAIL main push expected empty steps"
  failures=$((failures + 1))
fi

# Main push emits soft_fail weekly benchmarks step when due.
main_due_yaml=$(BUILDKITE_BRANCH=main BUILDKITE_PULL_REQUEST=false SKIP_BENCHMARKS_DUE=1 .buildkite/generate_pipeline.sh)
python3 -c '
import sys, yaml
doc = yaml.safe_load(sys.stdin)
assert [s["key"] for s in doc["steps"]] == ["benchmarks-weekly"], doc
assert doc["steps"][0]["soft_fail"] is True
' <<< "$main_due_yaml"
echo "ok   main push emits soft_fail benchmarks-weekly when due"

# PR with run-benchmarks label adds soft_fail benchmarks step.
git checkout -q -B case main
echo "change" >> skiplang/semver/tests/case.sk
git add -A
git commit -q -m "semver change with run-benchmarks label"
pr_bench_yaml=$(BUILDKITE_BRANCH=case BUILDKITE_PULL_REQUEST=42 \
  BUILDKITE_PULL_REQUEST_LABELS="run-benchmarks" \
  .buildkite/generate_pipeline.sh)
python3 -c '
import sys, yaml
doc = yaml.safe_load(sys.stdin)
by_key = {s["key"]: s for s in doc["steps"]}
assert set(by_key) == {"fast-checks", "semver", "benchmarks"}, by_key
assert by_key["benchmarks"]["soft_fail"] is True
' <<< "$pr_bench_yaml"
echo "ok   PR with run-benchmarks label appends soft_fail benchmarks step"

# Blobless partial clone (--filter=blob:none) with unreachable origin remote
# (matching Buildkite setup after unsetting GitHub auth) and a delete+add diff
# must never attempt promisor blob fetches or silently skip fast-checks.
git checkout -q -B blobless-base main
mkdir -p skiplang/compiler/tests/reactive/codegen/wasm
printf 'console.log("wasm runner %s");\n' {1..40} \
  > skiplang/compiler/tests/reactive/codegen/wasm/run-wasm.mjs
git add -A
git commit -q -m "add run-wasm.mjs on base"
git checkout -q -B blobless-pr blobless-base
git rm -q skiplang/compiler/tests/reactive/codegen/wasm/run-wasm.mjs
mkdir -p skiplang/compiler/tests/reactive/codegen/wasm
printf 'console.log("wasm runner ts %s");\n' {1..40} \
  > skiplang/compiler/tests/reactive/codegen/wasm/run-wasm.mts
git add -A
git commit -q -m "migrate run-wasm.mjs to run-wasm.mts"

blobless_srv="$tmp/blobless-srv.git"
blobless_cli="$tmp/blobless-cli"
git init --bare -q "$blobless_srv"
git -C "$blobless_srv" config uploadpack.allowFilter true
git -C "$blobless_srv" config uploadpack.allowAnySHA1InWant true
git push -q "$blobless_srv" \
  blobless-base:refs/heads/main \
  blobless-pr:refs/heads/blobless-pr
git init -q "$blobless_cli"
git -C "$blobless_cli" remote add origin "file://$blobless_srv"
git -C "$blobless_cli" fetch -q --no-tags --filter=blob:none origin \
  refs/heads/blobless-pr "+refs/heads/main:refs/remotes/origin/main"
git -C "$blobless_cli" checkout -qf FETCH_HEAD
# Point origin at a nonexistent local path so any promisor fetch fails
# immediately without DNS/network traffic, just like Buildkite setup after
# unsetting GIT_CONFIG_* auth headers.
git -C "$blobless_cli" remote set-url origin "file://$tmp/removed-origin.git"
got=$(cd "$blobless_cli" && step_keys) || got="<generator failed>"
want="backend-regressions check-ts compiler fast-checks"
if [ "$got" = "$want" ]; then
  echo "ok   blobless clone delete+add diff schedules fast-checks without promisor fetch"
else
  echo "FAIL blobless clone delete+add diff"
  echo "       expected: $want"
  echo "       got:      $got"
  failures=$((failures + 1))
fi

# Large diff exceeding the 64 KiB pipe buffer must still trigger fast-checks
# (guards against SIGPIPE from `git diff | grep -q` under `set -o pipefail`).
git checkout -q -B case main
empty_blob=$(git hash-object -w --stdin < /dev/null)
pad="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
{
  for i in $(seq 1 1600); do
    printf '100644 %s\tbin/large_diff_test_%s_%04d.sh\n' "$empty_blob" "$pad" "$i"
  done
} | git update-index --index-info
git commit -q -m "large diff with >128 KiB of .sh filenames"
got=$(step_keys) || got="<generator failed>"
if [[ " $got " == *" fast-checks "* ]]; then
  echo "ok   large diff (>128 KiB filenames) still schedules fast-checks"
else
  echo "FAIL large diff (>128 KiB filenames) missed fast-checks (got: $got)"
  failures=$((failures + 1))
fi

# Selector must fail loudly on git diff errors (exit > 1) rather than silently
# treating failures as changed/unchanged or dropping fast-checks.
git checkout -q -B case main
echo "# touch" >> bin/merge-bot.sh
git add bin/merge-bot.sh
git commit -q -m "touch merge-bot.sh"

if bin/ci_select_jobs.sh --base deadbeefdeadbeefdeadbeefdeadbeefdeadbeef >/dev/null 2>&1; then
  echo "FAIL invalid --base should fail loudly"
  failures=$((failures + 1))
else
  echo "ok   invalid --base fails loudly"
fi

real_git=$(command -v git)
for fail_mode in name-only quiet; do
  fake_bin="$tmp/fake-git-$fail_mode"
  mkdir -p "$fake_bin"
  cat > "$fake_bin/git" <<EOF
#!/bin/bash
if [ "\${1:-}" = "diff" ]; then
  for arg in "\$@"; do
    if [ "\$arg" = "--$fail_mode" ]; then
      echo "fatal: simulated git diff --$fail_mode error" >&2
      exit 128
    fi
  done
fi
exec "$real_git" "\$@"
EOF
  chmod +x "$fake_bin/git"
  if PATH="$fake_bin:$PATH" bin/ci_select_jobs.sh --base main >/dev/null 2>&1; then
    echo "FAIL git diff --$fail_mode exit 128 should fail loudly"
    failures=$((failures + 1))
  else
    echo "ok   git diff --$fail_mode exit 128 fails loudly"
  fi
done

if [ "$failures" -ne 0 ]; then
  echo "test_generate_pipeline.sh: $failures failure(s)" >&2
  exit 1
fi

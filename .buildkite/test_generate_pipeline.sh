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

if [ "$failures" -ne 0 ]; then
  echo "test_generate_pipeline.sh: $failures failure(s)" >&2
  exit 1
fi

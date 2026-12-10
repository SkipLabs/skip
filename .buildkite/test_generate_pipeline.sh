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
git ls-files -z -- ci .buildkite .circleci bin/ci_select_jobs.sh package.json ':(glob)**/Skargo.toml' \
  | tar --null -T - -cf - | tar -C "$tmp" -xf -
mkdir -p "$tmp/ci" "$tmp/.buildkite" "$tmp/bin"
cp -a "$root/ci/." "$tmp/ci/"
cp -a "$root/.buildkite/." "$tmp/.buildkite/"
cp -p "$root/bin/ci_select_jobs.sh" "$tmp/bin/ci_select_jobs.sh"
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

# Validate YAML syntax and return sorted step keys (excluding all-checks).
step_keys() {
  local yaml_out
  yaml_out=$(BUILDKITE_BRANCH=case _PIPELINE_RUNTYPE="" BUILDKITE_SOURCE=webhook .buildkite/generate_pipeline.sh) || return 1
  if python3 -c 'import yaml' 2>/dev/null; then
    python3 -c '
import sys, yaml
doc = yaml.safe_load(sys.stdin)
assert isinstance(doc, dict) and isinstance(doc.get("steps"), list), "missing steps list"
keys = [s["key"] for s in doc["steps"] if s.get("key") and s["key"] != "all-checks"]
print(" ".join(sorted(keys)))
' <<< "$yaml_out"
  else
    awk '/^    key: / && $2 != "all-checks" { print $2 }' <<< "$yaml_out" \
      | sort | tr '\n' ' ' | sed 's/ $//'
  fi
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
check "skargo tests only" "compiler fast-checks skargo" skiplang/skargo/tests/case.sk
check "compiler source" \
  "backend-regressions compiler compiler-tests fast-checks skargo" \
  skiplang/compiler/src/case.sk
check "tree-sitter grammar change" \
  "fast-checks tree-sitter-skip" \
  skiplang/tree-sitter-skip/grammar.js
check "docker-bake.hcl change triggers check-ci-images and runtime" \
  "check-ci-images native-addon-unreleased skipruntime skipruntime-bun" \
  docker-bake.hcl
check "sync script change triggers fast-checks only" \
  "fast-checks" \
  bin/ci_sync_repos.sh

# Editing one job in ci/spec.py runs just that job + producer + fast-checks + check-ci-images.
git checkout -q -B case main
sed -i 's/"timeout_minutes": 45,/"timeout_minutes": 50,/' ci/spec.py
git commit -q -am "edit backend-regressions job"
got=$(step_keys)
if [ "$got" = "backend-regressions check-ci-images compiler fast-checks" ]; then
  echo "ok   backend-regressions job definition in ci/spec.py"
else
  echo "FAIL backend-regressions job definition in ci/spec.py"
  echo "       expected: backend-regressions check-ci-images compiler fast-checks"
  echo "       got:      $got"
  failures=$((failures + 1))
fi

# Full candidate-toolchain + examples + tree-sitter YAML validation.
git checkout -q -B case main
for p in skiplang/prelude/runtime/x.c examples/blogger/x.txt skiplang/tree-sitter-skip/grammar.js; do
  mkdir -p "$(dirname "$p")"
  echo "change" >> "$p"
done
git add -A
git commit -q -m "full candidate + examples + tree-sitter"
if python3 -c 'import yaml' 2>/dev/null; then
  BUILDKITE_BRANCH=case _PIPELINE_RUNTYPE="" BUILDKITE_SOURCE=webhook \
    .buildkite/generate_pipeline.sh | python3 -c 'import sys, yaml; yaml.safe_load(sys.stdin)'
  echo "ok   full candidate-toolchain + examples + tree-sitter YAML valid"
fi

# Main push with Dockerfile change schedules docker-publish + sync-to-upstream.
git checkout -q -B main main
echo "# touch" >> Dockerfile
git add Dockerfile
git commit -q -m "touch Dockerfile on main"
main_yaml=$(BUILDKITE_BRANCH=main _PIPELINE_RUNTYPE="" BUILDKITE_SOURCE=webhook .buildkite/generate_pipeline.sh)
if python3 -c 'import yaml' 2>/dev/null; then
  main_keys=$(python3 -c '
import sys, yaml
doc = yaml.safe_load(sys.stdin)
by_key = {s["key"]: s for s in doc["steps"]}
assert "docker-publish-merge" in by_key["sync-to-upstream"].get("depends_on", []), by_key["sync-to-upstream"]
assert "--flat" not in by_key["docker-publish-merge"]["command"]
print(" ".join(sorted(k for k in by_key if k != "all-checks")))
' <<< "$main_yaml")
else
  main_keys=$(awk '/^    key: / && $2 != "all-checks" { print $2 }' <<< "$main_yaml" \
    | sort | tr '\n' ' ' | sed 's/ $//')
fi
want_main="check-ci-images docker-publish-amd64 docker-publish-arm64 docker-publish-check-access docker-publish-merge sync-to-upstream"
if [ "$main_keys" = "$want_main" ]; then
  echo "ok   main push with Dockerfile change schedules docker-publish + sync"
else
  echo "FAIL main push with Dockerfile change"
  echo "       expected: $want_main"
  echo "       got:      $main_keys"
  failures=$((failures + 1))
fi

# Main push touching only prelude tests / runtime tests / ts bindings must NOT
# schedule docker-publish (none of those are baked into any CI image).
for non_image_path in \
  skiplang/prelude/tests/skfs/TestGc.sk \
  skiplang/prelude/runtime/tests/test_gc.c \
  skiplang/prelude/ts/binding/src/index.ts; do
  git checkout -q -B main main^
  mkdir -p "$(dirname "$non_image_path")"
  echo "// test" >> "$non_image_path"
  git add "$non_image_path"
  git commit -q -m "touch $non_image_path on main"
  non_image_yaml=$(BUILDKITE_BRANCH=main _PIPELINE_RUNTYPE="" BUILDKITE_SOURCE=webhook .buildkite/generate_pipeline.sh)
  if grep -q 'docker-publish-' <<< "$non_image_yaml"; then
    echo "FAIL main push touching $non_image_path unexpectedly scheduled docker-publish"
    failures=$((failures + 1))
  else
    echo "ok   main push touching $non_image_path does not schedule docker-publish"
  fi
done

# Scheduled sync mode emits sync-from-upstream only.
sync_yaml=$(BUILDKITE_BRANCH=main _PIPELINE_RUNTYPE=sync BUILDKITE_SOURCE=schedule .buildkite/generate_pipeline.sh)
if grep -q 'key: sync-from-upstream' <<< "$sync_yaml"; then
  echo "ok   _PIPELINE_RUNTYPE=sync emits sync-from-upstream"
else
  echo "FAIL _PIPELINE_RUNTYPE=sync did not emit sync-from-upstream"
  failures=$((failures + 1))
fi

if [ "$failures" -ne 0 ]; then
  echo "test_generate_pipeline.sh: $failures failure(s)" >&2
  exit 1
fi

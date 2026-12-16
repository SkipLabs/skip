#!/bin/bash

# Scenario tests for generate_config.sh: each case commits a change on top of a
# minimal copy of this checkout and checks the exact set of jobs scheduled.
# Run by `make check-sh` (the fast-checks job).
#
# The generator reads only ci/, .circleci/, bin/ci_select_jobs.sh, package.json,
# every Skargo.toml and whether each package has a tests/ directory from the
# work tree; it learns everything else from `git diff` against main. So the copy
# holds just those (taken from the work tree, to test uncommitted edits too),
# committed as `main`, and each case adds files on a branch. Like the generator,
# this needs bash 4+ and GNU coreutils; elsewhere it skips.

set -euo pipefail

if ((BASH_VERSINFO[0] < 4)) || ! realpath -m . >/dev/null 2>&1; then
  echo "test_generate_config.sh: skipped (needs bash 4+ and GNU realpath)" >&2
  exit 0
fi

root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cd "$root"
git ls-files -z -- ci .circleci bin/ci_select_jobs.sh package.json ':(glob)**/Skargo.toml' \
  | tar --null -T - -cf - | tar -C "$tmp" -xf -
# Include ci/ and bin/ci_select_jobs.sh from the work tree even if newly added.
mkdir -p "$tmp/ci" "$tmp/bin"
cp -a "$root/ci/." "$tmp/ci/"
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

# Print the scheduled jobs, one line, sorted; skip-package-* jobs by their
# `name:` (the package), and without the always-present all-checks gate.
scheduled_jobs() {
  .circleci/generate_config.sh | sed -n '/^workflows:/,$p' | awk '
    /^      - / { if (job != "") print job; job = $2; sub(/:$/, "", job); next }
    /^          name: / { job = $2 }
    END { if (job != "") print job }' \
    | { grep -vx all-checks || true; } | sort | tr '\n' ' ' | sed 's/ $//'
}

failures=0
# check DESCRIPTION "EXPECTED JOBS" PATH...: on a fresh branch from main, add
# a line to each PATH, commit, and compare the scheduled jobs with EXPECTED.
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
  got=$(scheduled_jobs)
  if [ "$got" = "$want" ]; then
    echo "ok   $desc"
  else
    echo "FAIL $desc"
    echo "       expected: $want"
    echo "       got:      $got"
    failures=$((failures + 1))
  fi
}

# Test-only changes schedule just the jobs that read them (#1864): a job that
# only needs the compiler's build schedules `compiler`, not compiler-tests and
# backend-regressions.
check "skargo tests only" "compiler fast-checks skargo" \
  skiplang/skargo/tests/case.sk
check "compiler language suite" "compiler compiler-tests fast-checks" \
  skiplang/compiler/tests/case.sk
check "reactive backend tests" "backend-regressions compiler" \
  skiplang/compiler/tests/reactive/codegen/case.sk.in
check "compiler invalid_tests" "compiler compiler-tests" \
  skiplang/compiler/invalid_tests/case/exp_err.txt
check "backend regression module" "backend-regressions compiler fast-checks" \
  skiplang/compiler/tools/test_case.py
check "incremental_profile.py wraps all compiler jobs" \
  "backend-regressions compiler compiler-tests fast-checks" \
  skiplang/compiler/tools/incremental_profile.py
check "runtime regression tests" "compiler fast-checks" \
  skiplang/prelude/runtime/tests/case.c
check "leaf package tests only" "fast-checks semver" \
  skiplang/semver/tests/case.sk
check "skdb native test data" "skdb" sql/test/case.sql
check "docs only" "" skiplang/skargo/tests/README.md

# A change to the compiler or to skargo's library still runs every compiler job:
# compiler-tests runs `skargo test` with the stage1 skargo the compiler job
# builds from skiplang/skargo.
check "compiler source" \
  "backend-regressions compiler compiler-tests fast-checks skargo" \
  skiplang/compiler/src/case.sk
check "skargo source" \
  "backend-regressions compiler compiler-tests fast-checks skargo" \
  skiplang/skargo/src/case.sk

# skipruntime-ts/typesafety (excluded from npm workspaces) and
# bin/check-tscert.sh run inside check-ts without triggering runtime jobs.
check "skipruntime-ts typesafety probes only" \
  "check-ts fast-checks" \
  skipruntime-ts/typesafety/p99-case.ts
check "bin/check-tscert.sh only" \
  "check-ts fast-checks" \
  bin/check-tscert.sh
check "tsconfig.prebuild.json only" \
  "check-ts fast-checks" \
  tsconfig.prebuild.json
check "runtime test .mts script" \
  "check-ts compiler fast-checks" \
  skiplang/prelude/runtime/tests/case.mts
check "sql server test .mts script" \
  "check-ts fast-checks skdb skdb-wasm" \
  sql/server/test/case.mts

# Editing one compiler test job's CircleCI-visible definition in ci/spec.py
# runs that job, its producer, and fast-checks (since ci/spec.py is a Python file).
git checkout -q -B case main
sed -i '0,/"shards": 2,/s//"shards": 4,/' ci/spec.py
git commit -q -am "edit backend-regressions job"
got=$(scheduled_jobs)
if [ "$got" = "backend-regressions compiler fast-checks" ]; then
  echo "ok   backend-regressions job definition"
else
  echo "FAIL backend-regressions job definition"
  echo "       expected: backend-regressions compiler fast-checks"
  echo "       got:      $got"
  failures=$((failures + 1))
fi

# Editing a Buildkite-only extra job in ci/spec.py runs fast-checks only on CircleCI.
git checkout -q -B case main
sed -i 's/:evergreen_tree: tree-sitter-skip/:evergreen_tree: tree-sitter-skip v2/' ci/spec.py
git commit -q -am "edit tree-sitter-skip extra job"
got=$(scheduled_jobs)
if [ "$got" = "fast-checks" ]; then
  echo "ok   extra job edit does not schedule all core jobs"
else
  echo "FAIL extra job edit"
  echo "       expected: fast-checks"
  echo "       got:      $got"
  failures=$((failures + 1))
fi

# Editing bin/ci_compiler_build.sh validates compiler workspace consumers too.
check "bin/ci_compiler_build.sh runs compiler and consumers" \
  "backend-regressions compiler compiler-tests fast-checks skargo" \
  bin/ci_compiler_build.sh

if [ "$failures" -ne 0 ]; then
  echo "test_generate_config.sh: $failures failure(s)" >&2
  exit 1
fi

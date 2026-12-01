#!/bin/bash

# Scenario tests for generate_config.sh: each case commits a change on top of a
# minimal copy of this checkout and checks the exact set of jobs scheduled.
# Run by `make check-sh` (the fast-checks job).
#
# The generator reads only .circleci/, package.json, every Skargo.toml and
# whether each package has a tests/ directory from the work tree; it learns
# everything else from `git diff` against main. So the copy holds just those
# (taken from the work tree, to test uncommitted edits too), committed as
# `main`, and each case adds files on a branch. Like the generator, this needs
# bash 4+ and GNU coreutils; elsewhere it skips.

set -euo pipefail

if ((BASH_VERSINFO[0] < 4)) || ! realpath -m . >/dev/null 2>&1; then
  echo "test_generate_config.sh: skipped (needs bash 4+ and GNU realpath)" >&2
  exit 0
fi

root=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cd "$root"
git ls-files -z -- .circleci package.json ':(glob)**/Skargo.toml' \
  | tar --null -T - -cf - | tar -C "$tmp" -xf -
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

# TScert runs on PRs touching skipruntime-ts/{core,helpers,server,wasm},
# skipruntime-ts/typesafety, or bin/check-tscert.sh, and not on unrelated TS
# packages (e.g. adapters).
check "skipruntime-ts core triggers check-tscert" \
  "check-ts check-tscert fast-checks native-addon-unreleased skipruntime skipruntime-bun" \
  skipruntime-ts/core/src/case.ts
check "skipruntime-ts helpers triggers check-tscert" \
  "check-ts check-tscert fast-checks native-addon-unreleased skipruntime skipruntime-bun" \
  skipruntime-ts/helpers/src/case.ts
check "skipruntime-ts typesafety probes only" \
  "check-ts check-tscert fast-checks" \
  skipruntime-ts/typesafety/p99-case.ts
check "bin/check-tscert.sh only" \
  "check-tscert fast-checks" \
  bin/check-tscert.sh
check "unrelated skipruntime adapter skips check-tscert" \
  "check-ts fast-checks native-addon-unreleased skipruntime skipruntime-bun" \
  skipruntime-ts/adapters/postgres/src/case.ts

# Editing one compiler test job's definition runs that job and its producer.
git checkout -q -B case main
sed -i 's/^  backend-regressions:$/&\n    working_directory: ~\/project/' .circleci/base.yml
git commit -q -am "edit backend-regressions job"
got=$(scheduled_jobs)
if [ "$got" = "backend-regressions compiler" ]; then
  echo "ok   backend-regressions job definition"
else
  echo "FAIL backend-regressions job definition"
  echo "       expected: backend-regressions compiler"
  echo "       got:      $got"
  failures=$((failures + 1))
fi

# Editing check-tscert's job definition runs check-tscert alone.
git checkout -q -B case main
sed -i 's/^  check-tscert:$/&\n    working_directory: ~\/project/' .circleci/base.yml
git commit -q -am "edit check-tscert job"
got=$(scheduled_jobs)
if [ "$got" = "check-tscert" ]; then
  echo "ok   check-tscert job definition"
else
  echo "FAIL check-tscert job definition"
  echo "       expected: check-tscert"
  echo "       got:      $got"
  failures=$((failures + 1))
fi

if [ "$failures" -ne 0 ]; then
  echo "test_generate_config.sh: $failures failure(s)" >&2
  exit 1
fi

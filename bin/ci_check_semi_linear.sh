#!/usr/bin/env bash
#
# ci_check_semi_linear.sh — enforce semi-linear history on PRs targeting `main`.
#
# Semi-linear history means:
#   - Merging a PR into `main` creates a merge commit (enforced by GitHub's
#     `main` branch ruleset `allowed_merge_methods: ["merge"]` + strict
#     up-to-date status checks).
#   - The PR branch itself must be linear (rebased onto `main`, with no merge
#     commits inside `origin/main..HEAD`).
#
# PRs targeting non-`main` branches are skipped under `--pr` so feature/stacked
# branches remain free to use merge, rebase, or squash.
#
# Usage:
#   bin/ci_check_semi_linear.sh [--pr] [--base-ref REF] [--target-branch BRANCH]
#   bin/ci_check_semi_linear.sh --selftest

set -euo pipefail

usage() {
  cat <<'EOF'
Usage: ci_check_semi_linear.sh [--pr] [--base-ref REF] [--target-branch BRANCH]
       ci_check_semi_linear.sh --selftest

Options:
  --pr                    Only enforce on Buildkite PR builds targeting TARGET_BRANCH
                          (skips non-PR builds and PRs targeting other branches).
  --base-ref REF          Git ref for the base branch (default: origin/<target-branch>).
  --target-branch BRANCH  Branch requiring semi-linear history (default: main).
  --selftest              Run self-contained unit tests in a temp git repo.
  -h, --help              Show this help.
EOF
}

check_semi_linear() {
  local pr_mode=$1
  local target_branch=$2
  local base_ref=$3

  if [ "$pr_mode" = "1" ]; then
    local pr_num="${BUILDKITE_PULL_REQUEST:-}"
    if [ -z "$pr_num" ] || [ "$pr_num" = "false" ]; then
      return 0
    fi
    local pr_base="${BUILDKITE_PULL_REQUEST_BASE_BRANCH:-}"
    if [ -n "$pr_base" ] && [ "$pr_base" != "$target_branch" ]; then
      return 0
    fi
  fi

  if ! git rev-parse --verify "${base_ref}^{commit}" >/dev/null 2>&1; then
    echo "error: semi-linear history check cannot resolve base ref '$base_ref'" >&2
    return 2
  fi

  local merges
  merges=$(git rev-list --merges --oneline "${base_ref}..HEAD")
  if [ -n "$merges" ]; then
    cat >&2 <<EOF
error: PRs targeting '$target_branch' must maintain a semi-linear history (no merge commits in the PR branch).

Offending merge commit(s) in ${base_ref}..HEAD:
${merges}

To fix, rebase your branch onto ${base_ref} instead of merging:
  git fetch origin ${target_branch}
  git rebase ${base_ref}
  git push --force-with-lease
EOF
    return 1
  fi
  return 0
}

run_selftest() {
  local script_path
  script_path=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/$(basename -- "${BASH_SOURCE[0]}")
  local tmp
  tmp=$(mktemp -d)
  trap 'rm -rf "${tmp:-}"' RETURN

  local -a git_base=(
    git -C "$tmp"
    -c user.name=Test
    -c user.email=test@example.com
    -c commit.gpgsign=false
    -c tag.gpgsign=false
    -c core.hooksPath=/dev/null
  )

  "${git_base[@]}" init -q -b main
  printf 'root\n' >"$tmp/file.txt"
  "${git_base[@]}" add file.txt
  "${git_base[@]}" commit -q -m "root"
  "${git_base[@]}" update-ref refs/remotes/origin/main HEAD

  # 1. Linear PR branch directly off origin/main -> PASS
  "${git_base[@]}" checkout -q -b pr-linear
  printf 'a\n' >"$tmp/a.txt"
  "${git_base[@]}" add a.txt
  "${git_base[@]}" commit -q -m "feat: linear commit"
  (cd "$tmp" && "$script_path" --base-ref origin/main) || {
    echo "FAIL: linear branch off origin/main should pass" >&2
    return 1
  }

  # 2. Linear PR branch behind origin/main (even when main has merge commits) -> PASS
  "${git_base[@]}" checkout -q main
  "${git_base[@]}" checkout -q -b other-pr
  printf 'b\n' >"$tmp/b.txt"
  "${git_base[@]}" add b.txt
  "${git_base[@]}" commit -q -m "other work"
  "${git_base[@]}" checkout -q main
  "${git_base[@]}" merge -q --no-ff other-pr -m "Merge pull request #1"
  "${git_base[@]}" update-ref refs/remotes/origin/main HEAD

  "${git_base[@]}" checkout -q pr-linear
  (cd "$tmp" && "$script_path" --base-ref origin/main) || {
    echo "FAIL: linear branch behind origin/main with merges on main should pass" >&2
    return 1
  }

  # 3. PR branch with back-merge from origin/main -> FAIL
  "${git_base[@]}" checkout -q -b pr-backmerge pr-linear
  "${git_base[@]}" merge -q --no-ff origin/main -m "Merge branch 'main' into pr-backmerge"
  local out rc=0
  out=$(cd "$tmp" && "$script_path" --base-ref origin/main 2>&1) || rc=$?
  if [ "$rc" -ne 1 ]; then
    echo "FAIL: back-merged PR branch should fail with exit 1 (got $rc)" >&2
    return 1
  fi
  if ! grep -q "git rebase origin/main" <<<"$out"; then
    echo "FAIL: error message should include rebase remediation" >&2
    return 1
  fi

  # 4. PR branch that merged another feature branch -> FAIL
  "${git_base[@]}" checkout -q -b side-branch origin/main
  printf 'side\n' >"$tmp/side.txt"
  "${git_base[@]}" add side.txt
  "${git_base[@]}" commit -q -m "side commit"
  "${git_base[@]}" checkout -q -b pr-side-merge origin/main
  printf 'pr\n' >"$tmp/pr.txt"
  "${git_base[@]}" add pr.txt
  "${git_base[@]}" commit -q -m "pr commit"
  "${git_base[@]}" merge -q --no-ff side-branch -m "Merge branch 'side-branch'"
  rc=0
  (cd "$tmp" && "$script_path" --base-ref origin/main >/dev/null 2>&1) || rc=$?
  if [ "$rc" -ne 1 ]; then
    echo "FAIL: PR branch merging side branch should fail with exit 1 (got $rc)" >&2
    return 1
  fi

  # 5. --pr mode: non-PR build (e.g. main push) skips even on a merge commit -> PASS
  "${git_base[@]}" checkout -q pr-backmerge
  (cd "$tmp" && BUILDKITE_PULL_REQUEST=false BUILDKITE_PULL_REQUEST_BASE_BRANCH=main \
    "$script_path" --pr --base-ref origin/main) || {
    echo "FAIL: --pr should skip when BUILDKITE_PULL_REQUEST=false" >&2
    return 1
  }

  # 6. --pr mode: PR targeting non-main branch skips even with merge commits -> PASS
  (cd "$tmp" && BUILDKITE_PULL_REQUEST=42 BUILDKITE_PULL_REQUEST_BASE_BRANCH=feat/parent \
    "$script_path" --pr --base-ref origin/main) || {
    echo "FAIL: --pr should skip when targeting non-main branch" >&2
    return 1
  }

  # 7. --pr mode: PR targeting main fails on merge commit -> FAIL
  rc=0
  (cd "$tmp" && BUILDKITE_PULL_REQUEST=42 BUILDKITE_PULL_REQUEST_BASE_BRANCH=main \
    "$script_path" --pr --base-ref origin/main >/dev/null 2>&1) || rc=$?
  if [ "$rc" -ne 1 ]; then
    echo "FAIL: --pr targeting main should fail on merge commit (got $rc)" >&2
    return 1
  fi

  # 8. --pr mode: PR with empty BUILDKITE_PULL_REQUEST_BASE_BRANCH defaults to main -> FAIL
  rc=0
  (cd "$tmp" && BUILDKITE_PULL_REQUEST=42 BUILDKITE_PULL_REQUEST_BASE_BRANCH="" \
    "$script_path" --pr --base-ref origin/main >/dev/null 2>&1) || rc=$?
  if [ "$rc" -ne 1 ]; then
    echo "FAIL: --pr with empty base branch should default to main and fail (got $rc)" >&2
    return 1
  fi

  # 9. --pr mode: linear PR targeting main -> PASS
  "${git_base[@]}" checkout -q pr-linear
  (cd "$tmp" && BUILDKITE_PULL_REQUEST=42 BUILDKITE_PULL_REQUEST_BASE_BRANCH=main \
    "$script_path" --pr --base-ref origin/main) || {
    echo "FAIL: --pr targeting main should pass on linear branch" >&2
    return 1
  }

  echo "ci_check_semi_linear.sh: all selftests passed"
}

main() {
  local pr_mode=0
  local target_branch="main"
  local base_ref=""

  while [ $# -gt 0 ]; do
    case "$1" in
      --pr)
        pr_mode=1
        shift
        ;;
      --base-ref)
        [ $# -ge 2 ] || { echo "error: --base-ref requires an argument" >&2; return 2; }
        base_ref=$2
        shift 2
        ;;
      --target-branch)
        [ $# -ge 2 ] || { echo "error: --target-branch requires an argument" >&2; return 2; }
        target_branch=$2
        shift 2
        ;;
      --selftest)
        run_selftest
        return $?
        ;;
      -h | --help)
        usage
        return 0
        ;;
      *)
        echo "error: unknown argument '$1'" >&2
        usage >&2
        return 2
        ;;
    esac
  done

  if [ -z "$base_ref" ]; then
    base_ref="origin/${target_branch}"
  fi

  check_semi_linear "$pr_mode" "$target_branch" "$base_ref"
}

main "$@"

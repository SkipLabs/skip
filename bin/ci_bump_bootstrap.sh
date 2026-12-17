#!/bin/bash
#
# ci_bump_bootstrap.sh — Buildkite orchestration helpers for the
# `_PIPELINE_RUNTYPE=bump-bootstrap` runs on `skip` (preflight, stage0, publish).
#
# Uses /opt/ci-tools/bin/warden-cli with X_PRIVATE_ACCESS_STAGING to mint
# per-repo short-lived GitHub tokens (`skip` and `skiplang-bootstrap`),
# authenticating git strictly via `http.<url>.extraHeader` (never tokens in
# URLs) and calling the GitHub REST API with pure `curl` + `jq` (no `gh` CLI
# required inside the CI image).
#
# Usage:
#   bin/ci_bump_bootstrap.sh preflight
#   bin/ci_bump_bootstrap.sh stage0
#   bin/ci_bump_bootstrap.sh publish

set -euo pipefail

WARDEN_CLI="${WARDEN_CLI:-/opt/ci-tools/bin/warden-cli}"
WARDEN_URL="${WARDEN_URL:-https://warden.globalaegis.net}"
GITHUB_API_URL="${GITHUB_API_URL:-https://api.github.com}"
GITHUB_API_URL="${GITHUB_API_URL%/}"

SKIP_REPO="${SKIP_REPO:-mistralai/skip}"
BOOTSTRAP_REPO="${BOOTSTRAP_REPO:-mistralai/skiplang-bootstrap}"
SKIP_REMOTE_URL="${SKIP_REMOTE_URL:-https://github.com/${SKIP_REPO}.git}"
BOOTSTRAP_REMOTE_URL="${BOOTSTRAP_REMOTE_URL:-https://github.com/${BOOTSTRAP_REPO}.git}"

IR_ARTIFACT_DIR=".buildkite-artifacts/bootstrap-ir"
STAGE0_TAR=".buildkite-artifacts/stage0-toolchain.tar.gz"

is_dry_run() {
  case "${1:-${DRY_RUN:-false}}" in
    1 | true | TRUE | yes | YES) return 0 ;;
    *) return 1 ;;
  esac
}

mint_warden_token() {
  local repo_name="$1"
  shift
  : "${X_PRIVATE_ACCESS_STAGING:?X_PRIVATE_ACCESS_STAGING must be set}"
  local tok_file tok
  tok_file=$(mktemp /tmp/warden-tok.XXXXXX)
  # shellcheck disable=SC2064 # expand tok_file now so RETURN cleans this exact file
  trap "rm -f '$tok_file'" RETURN
  "$WARDEN_CLI" github \
    --private-access-token "$X_PRIVATE_ACCESS_STAGING" \
    --url "$WARDEN_URL" \
    --repository "$repo_name" \
    "$@" \
    --retries 6 --retry-delay-ms 3000 \
    -o "$tok_file"
  if [ ! -s "$tok_file" ]; then
    echo "ERROR: Warden returned an empty token for $repo_name" >&2
    return 1
  fi
  tok=$(cat "$tok_file")
  rm -f "$tok_file"
  printf '%s' "$tok"
}

git_auth_header() {
  local tok="$1"
  printf 'Authorization: Basic %s' "$(printf 'x-access-token:%s' "$tok" | base64 | tr -d '\n')"
}

restore_promoted_ir() {
  local dest="skiplang/compiler/bootstrap"
  shopt -s nullglob
  local files=("$IR_ARTIFACT_DIR"/*.ll.gz)
  if [ "${#files[@]}" -eq 0 ]; then
    echo "ERROR: no promoted bootstrap IR files found in $IR_ARTIFACT_DIR" >&2
    exit 1
  fi
  # Clear old IR before restoring the promoted set so removed optional
  # *_vtables64.ll.gz files do not survive into stage0 or the commit.
  rm -f "$dest"/*.ll.gz
  cp -p "${files[@]}" "$dest/"
}

cmd_preflight() {
  local check_out changed
  check_out=$(./bin/bump_bootstrap.sh --phase check-changed)
  changed=$(awk -F= '/^changed=/{print $2; exit}' <<< "$check_out")
  if [ "$changed" != "true" ]; then
    echo "==> Skipping bootstrap bump (check-changed reported changed=${changed:-empty})" >&2
    return 0
  fi

  local skip_name="${SKIP_REPO#*/}"
  local boot_name="${BOOTSTRAP_REPO#*/}"
  local skip_tok boot_tok
  skip_tok="${SKIP_GH_TOKEN:-$(mint_warden_token "$skip_name" --perm contents:write --perm pull_requests:read --perm pull_requests:write)}"
  boot_tok="${BOOTSTRAP_GH_TOKEN:-$(mint_warden_token "$boot_name" --perm contents:write)}"

  GH_TOKEN="$skip_tok" ./bin/check_bootstrap_token.sh "$SKIP_REPO"
  GH_TOKEN="$boot_tok" ./bin/check_bootstrap_token.sh "$BOOTSTRAP_REPO"
  unset boot_tok

  local dry_norm="false"
  if is_dry_run "${DRY_RUN:-false}"; then
    dry_norm="true"
    echo "==> DRY_RUN=true: will build and verify only (no push or PR)" >&2
  else
    local commit owner branch pr_url
    commit=$(git rev-parse --short HEAD)
    owner="${SKIP_REPO%%/*}"
    branch="bump-bootstrap-${commit}"
    pr_url=$(
      curl -sf \
        -H "Accept: application/vnd.github+json" \
        -H "Authorization: Bearer ${skip_tok}" \
        -H "X-GitHub-Api-Version: 2022-11-28" \
        "${GITHUB_API_URL}/repos/${SKIP_REPO}/pulls?state=open&head=${owner}:${branch}" \
        | jq -r '.[0].html_url // empty'
    )
    if [ -n "$pr_url" ]; then
      echo "==> Open bootstrap bump PR already exists for $commit: $pr_url; skipping" >&2
      unset skip_tok
      return 0
    fi
  fi
  unset skip_tok

  buildkite-agent meta-data set bump-bootstrap:dry-run "$dry_norm"

  local pipe_yml
  pipe_yml=$(mktemp /tmp/bump-bootstrap-promote.XXXXXX.yml)
  # shellcheck disable=SC2064 # expand pipe_yml now
  trap "rm -f '$pipe_yml'" RETURN
  python3 .buildkite/generate_bump_bootstrap.py --stage promote > "$pipe_yml"
  buildkite-agent pipeline upload --no-interpolation "$pipe_yml"
}

cmd_stage0() {
  restore_promoted_ir

  if [ -z "$(git -C skiplang/compiler/bootstrap status --porcelain)" ]; then
    echo "==> Promoted bootstrap IR is identical to pinned bootstrap; skipping verification and publish" >&2
    return 0
  fi
  git -C skiplang/compiler/bootstrap status --short >&2

  ./bin/bump_bootstrap.sh --phase stage0

  if [ ! -f skiplang/compiler/build/skc_out64.ll ]; then
    echo "ERROR: skiplang/compiler/build/skc_out64.ll missing after stage0 build" >&2
    exit 1
  fi
  # Modern reactive CGU verification compares against bootstrap/skc_*.ll.gz
  # directly (~17 MiB); only legacy monolithic/vtables bootstraps still need
  # unpacked build/skc_{out,vtables}64.ll in the stage0 tarball.
  local extra_promoted=()
  shopt -s nullglob
  local cgu_gz=(skiplang/compiler/bootstrap/skc_cgu_*.ll.gz)
  if [ "${#cgu_gz[@]}" -eq 0 ]; then
    extra_promoted=(skiplang/compiler/build/skc_out64.ll)
    if [ -f skiplang/compiler/build/skc_vtables64.ll ]; then
      extra_promoted+=(skiplang/compiler/build/skc_vtables64.ll)
    fi
  fi

  mkdir -p "$(dirname "$STAGE0_TAR")"
  # Tar preserves executable bits on stage0/bin/* across artifact handoff;
  # gzip -1 gives ~10x smaller transfers than raw tar with minimal CPU cost.
  tar -cf - \
    skiplang/compiler/stage0/bin \
    skiplang/compiler/stage0/lib \
    skiplang/prelude/build/libbacktrace.a \
    "${extra_promoted[@]}" | gzip -1 > "$STAGE0_TAR"
  buildkite-agent artifact upload "$STAGE0_TAR"

  local dry_run gen_args=(--stage verify)
  dry_run=$(buildkite-agent meta-data get bump-bootstrap:dry-run --default "${DRY_RUN:-false}")
  if is_dry_run "$dry_run"; then
    gen_args+=(--dry-run)
  fi

  local pipe_yml
  pipe_yml=$(mktemp /tmp/bump-bootstrap-verify.XXXXXX.yml)
  # shellcheck disable=SC2064 # expand pipe_yml now
  trap "rm -f '$pipe_yml'" RETURN
  python3 .buildkite/generate_bump_bootstrap.py "${gen_args[@]}" > "$pipe_yml"
  buildkite-agent pipeline upload --no-interpolation "$pipe_yml"
}

cmd_publish() {
  if is_dry_run "${DRY_RUN:-false}"; then
    echo "==> DRY_RUN=true: skipping publish" >&2
    return 0
  fi

  restore_promoted_ir

  if [ -z "$(git -C skiplang/compiler/bootstrap status --porcelain)" ]; then
    echo "==> Promoted bootstrap IR matches pinned bootstrap; nothing to publish" >&2
    return 0
  fi

  local skip_name="${SKIP_REPO#*/}"
  local boot_name="${BOOTSTRAP_REPO#*/}"
  local skip_tok boot_tok skip_hdr boot_hdr
  skip_tok="${SKIP_GH_TOKEN:-$(mint_warden_token "$skip_name" --perm contents:write --perm pull_requests:read --perm pull_requests:write)}"
  boot_tok="${BOOTSTRAP_GH_TOKEN:-$(mint_warden_token "$boot_name" --perm contents:write)}"
  skip_hdr=$(git_auth_header "$skip_tok")
  boot_hdr=$(git_auth_header "$boot_tok")
  unset boot_tok

  local commit full_sha boot_short
  commit=$(git rev-parse --short HEAD)
  full_sha=$(git rev-parse HEAD)

  (
    cd skiplang/compiler/bootstrap
    git config user.name 'buildkite[bot]'
    git config user.email 'buildkite[bot]@users.noreply.github.com'
    # Reparent the promoted IR onto the CURRENT remote main tip so the push is
    # always a fast-forward even if an earlier bump PR on skip has not merged.
    git -c "http.${BOOTSTRAP_REMOTE_URL}.extraHeader=${boot_hdr}" \
      fetch --depth 1 "$BOOTSTRAP_REMOTE_URL" main
    git reset --soft FETCH_HEAD
    git add -A
    if git diff --cached --quiet; then
      echo "==> Remote ${BOOTSTRAP_REPO} main already matches promoted IR ($(git rev-parse --short HEAD)); reusing it" >&2
    else
      git -c commit.gpgsign=false -c tag.gpgsign=false commit -m "Update to ${commit}"
      git -c "http.${BOOTSTRAP_REMOTE_URL}.extraHeader=${boot_hdr}" \
        push "$BOOTSTRAP_REMOTE_URL" HEAD:main
    fi
  )
  unset boot_hdr

  boot_short=$(git -C skiplang/compiler/bootstrap rev-parse --short HEAD)

  git config user.name 'buildkite[bot]'
  git config user.email 'buildkite[bot]@users.noreply.github.com'
  git add skiplang/compiler/bootstrap
  if git diff --cached --quiet; then
    echo "==> Submodule pointer already up to date; skipping PR creation" >&2
    unset skip_tok skip_hdr
    return 0
  fi

  local branch="bump-bootstrap-${commit}"
  git switch -c "$branch"
  git -c commit.gpgsign=false -c tag.gpgsign=false commit -m "Update bootstrap compiler to ${commit}"
  git -c "http.${SKIP_REMOTE_URL}.extraHeader=${skip_hdr}" \
    push "$SKIP_REMOTE_URL" "HEAD:refs/heads/${branch}"
  unset skip_hdr

  local trigger_desc
  if [ "${BUILDKITE_SOURCE:-}" = "schedule" ]; then
    trigger_desc="the nightly schedule"
  elif [ -n "${BUILDKITE_BUILD_CREATOR:-}" ]; then
    trigger_desc="${BUILDKITE_BUILD_CREATOR} (${BUILDKITE_SOURCE:-manual})"
  else
    trigger_desc="${BUILDKITE_SOURCE:-manual}"
  fi

  local pr_body payload pr_url
  pr_body=$(cat <<EOF
Rebuilds the bootstrap compiler from ${full_sha} and bumps the
\`skiplang/compiler/bootstrap\` submodule to
\`${BOOTSTRAP_REPO}@${boot_short}\`.

Triggered by ${trigger_desc}.

Produced by the \`skip\` Buildkite pipeline (\`_PIPELINE_RUNTYPE=bump-bootstrap\`), which published
the new IR only after it passed, on a clean rebuild from that IR:

- a clean self-hosting rebuild and fixpoint check (**stage0** == **stage1** when codegen is unchanged, otherwise **stage1** == **stage2** with **stage3** fallback),
- a clean **skfmt** build, and
- the **full compiler test suite**.
EOF
)
  payload=$(jq -n \
    --arg title "Update bootstrap compiler to ${commit}" \
    --arg head "$branch" \
    --arg base "main" \
    --arg body "$pr_body" \
    '{title: $title, head: $head, base: $base, body: $body}')

  pr_url=$(
    printf '%s' "$payload" \
      | curl -sf -X POST \
          -H "Accept: application/vnd.github+json" \
          -H "Authorization: Bearer ${skip_tok}" \
          -H "X-GitHub-Api-Version: 2022-11-28" \
          -H "Content-Type: application/json" \
          --data-binary @- \
          "${GITHUB_API_URL}/repos/${SKIP_REPO}/pulls" \
      | jq -r '.html_url // empty'
  )
  unset skip_tok

  if [ -z "$pr_url" ]; then
    echo "ERROR: GitHub REST API did not return a PR URL" >&2
    exit 1
  fi
  echo "==> Opened bootstrap bump PR: $pr_url"
}

case "${1:-}" in
  preflight) shift; cmd_preflight "$@" ;;
  stage0) shift; cmd_stage0 "$@" ;;
  publish) shift; cmd_publish "$@" ;;
  *)
    echo "usage: $0 {preflight|stage0|publish}" >&2
    exit 2
    ;;
esac

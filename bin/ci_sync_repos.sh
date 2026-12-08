#!/bin/bash
#
# ci_sync_repos.sh — bidirectional Git synchronization between an upstream
# SkipLabs/<repo> repository and a downstream mirror, without ever
# force-pushing main or causing ping-pong CI loops.
#
# Modes:
#   --mode to-upstream    Fast-forward push mirror/<branch> -> upstream/<branch>.
#                         No-op if already equal or if upstream is ahead.
#                         Fails loudly on divergence so from-upstream merges first.
#   --mode from-upstream  Pull upstream/<branch> into mirror/<branch>:
#                         - already ancestor -> no-op
#                         - fast-forwardable -> fast-forward push (or sync PR)
#                         - diverged -> clean merge on sync/from-upstream + PR
#   --selftest            Offline unit tests using local bare repos (run by
#                         `make check-sh`).
#
# Auth & config env vars:
#   UPSTREAM_SYNC_TOKEN    GitHub token with push access to upstream (used via
#                          temporary GIT_ASKPASS, never logged or in URLs)
#   MIRROR_SYNC_TOKEN      Optional GitHub token for the mirror remote (defaults
#                          to the checkout's existing origin credentials)
#   MIRROR_REPO            Optional GitHub "owner/repo" for `gh pr create`
#                          (derived from the mirror remote URL when unset)
#   SYNC_GIT_AUTHOR_NAME   Committer/author name for merge commits
#   SYNC_GIT_AUTHOR_EMAIL  Committer/author email for merge commits
#
# Usage:
#   bin/ci_sync_repos.sh --mode {to-upstream|from-upstream} --repo <skip|skjs> \
#     [--branch main] [--upstream-url <url>] [--mirror-url <url>] \
#     [--sync-branch sync/from-upstream] [--dry-run]
#   bin/ci_sync_repos.sh --selftest

set -euo pipefail

MODE=""
REPO=""
BRANCH="main"
UPSTREAM_URL=""
MIRROR_URL=""
SYNC_BRANCH="sync/from-upstream"
DRY_RUN=false

log() {
  printf '[ci_sync_repos] %s\n' "$*"
}

die() {
  printf '[ci_sync_repos] ERROR: %s\n' "$*" >&2
  exit 1
}

# Run git with a short-lived GIT_ASKPASS script when an HTTPS token is provided,
# avoiding putting credentials in remote URLs, command lines, or .git/config.
git_with_token() {
  local token="$1"
  shift
  if [ -z "$token" ]; then
    git "$@"
    return
  fi
  local askpass
  askpass=$(mktemp)
  chmod 700 "$askpass"
  cat > "$askpass" <<'EOF'
#!/bin/sh
case "$1" in
  *Username*) printf '%s\n' "x-access-token" ;;
  *Password*) printf '%s\n' "$CI_SYNC_GIT_TOKEN" ;;
esac
EOF
  local rc=0
  GIT_TERMINAL_PROMPT=0 GIT_ASKPASS="$askpass" CI_SYNC_GIT_TOKEN="$token" git "$@" || rc=$?
  rm -f "$askpass"
  return "$rc"
}

is_https_url() {
  case "$1" in
    https://*) return 0 ;;
    *) return 1 ;;
  esac
}

derive_github_slug() {
  local url="$1"
  case "$url" in
    git@github.com:*)
      url="${url#git@github.com:}"
      printf '%s\n' "${url%.git}"
      ;;
    https://github.com/*)
      url="${url#https://github.com/}"
      printf '%s\n' "${url%.git}"
      ;;
    *)
      printf ''
      ;;
  esac
}

# Unshallow a shallow CI checkout before running merge-base ancestry checks;
# otherwise git merge-base --is-ancestor can falsely report diverged histories.
ensure_unshallow() {
  if [ "$(git rev-parse --is-shallow-repository 2>/dev/null || echo false)" = "true" ]; then
    log "Checkout is shallow; fetching full history for ancestry checks ..."
    git_with_token "${MIRROR_SYNC_TOKEN:-}" fetch --unshallow --no-tags "$MIRROR_URL" "refs/heads/$BRANCH"       || git_with_token "${MIRROR_SYNC_TOKEN:-}" fetch --unshallow --no-tags origin       || true
  fi
}

run_to_upstream() {
  ensure_unshallow
  local upstream_token="${UPSTREAM_SYNC_TOKEN:-}"
  if is_https_url "$UPSTREAM_URL" && [ -z "$upstream_token" ] && ! $DRY_RUN; then
    die "UPSTREAM_SYNC_TOKEN is required to push to $UPSTREAM_URL"
  fi

  local mirror_sha upstream_sha
  mirror_sha=$(git rev-parse HEAD)

  log "Fetching $BRANCH from $UPSTREAM_URL ..."
  git_with_token "$upstream_token" fetch --no-tags "$UPSTREAM_URL" "refs/heads/$BRANCH"
  upstream_sha=$(git rev-parse FETCH_HEAD)

  if [ "$mirror_sha" = "$upstream_sha" ]; then
    log "Already in sync ($mirror_sha); nothing to push."
    return 0
  fi

  if git merge-base --is-ancestor "$mirror_sha" "$upstream_sha"; then
    log "Upstream $REPO:$BRANCH ($upstream_sha) is already ahead of HEAD ($mirror_sha); skipping push (run --mode from-upstream first)."
    return 0
  fi

  if git merge-base --is-ancestor "$upstream_sha" "$mirror_sha"; then
    log "Fast-forwarding upstream $REPO:$BRANCH ($upstream_sha -> $mirror_sha)"
    if $DRY_RUN; then
      log "[dry-run] would push $mirror_sha:refs/heads/$BRANCH to $UPSTREAM_URL"
      return 0
    fi
    git_with_token "$upstream_token" push "$UPSTREAM_URL" "$mirror_sha:refs/heads/$BRANCH"
    log "Fast-forward push succeeded."
    return 0
  fi

  local base
  base=$(git merge-base "$upstream_sha" "$mirror_sha" 2>/dev/null || echo "unknown")
  die "Diverged histories on $BRANCH (merge-base=$base, mirror=$mirror_sha, upstream=$upstream_sha). Run --mode from-upstream to merge upstream $REPO:$BRANCH into the mirror via PR first."
}

open_or_update_sync_pr() {
  local title="$1" body="$2"
  local slug="${MIRROR_REPO:-$(derive_github_slug "$MIRROR_URL")}"
  if $DRY_RUN; then
    log "[dry-run] would open/update PR $SYNC_BRANCH -> $BRANCH on ${slug:-mirror}"
    return 0
  fi
  if [ -z "$slug" ] || ! command -v gh >/dev/null 2>&1; then
    log "gh CLI or mirror slug unavailable; pushed branch $SYNC_BRANCH — open a PR into $BRANCH manually."
    return 0
  fi
  local gh_tok="${GH_TOKEN:-${MIRROR_SYNC_TOKEN:-}}"
  local existing
  existing=$(GH_TOKEN="$gh_tok" gh pr list --repo "$slug" --head "$SYNC_BRANCH" --base "$BRANCH" --state open --json number --jq '.[0].number // empty' 2>/dev/null || true)
  if [ -n "$existing" ]; then
    log "Updated existing sync PR #$existing on $slug"
  else
    GH_TOKEN="$gh_tok" gh pr create --repo "$slug" --base "$BRANCH" --head "$SYNC_BRANCH" \
      --title "$title" --body "$body"
  fi
}

run_from_upstream() {
  ensure_unshallow
  local mirror_token="${MIRROR_SYNC_TOKEN:-}"
  local author_name="${SYNC_GIT_AUTHOR_NAME:-Mirror Sync Bot}"
  local author_email="${SYNC_GIT_AUTHOR_EMAIL:-sync-bot@users.noreply.github.com}"
  local upstream_sha mirror_sha

  log "Fetching $BRANCH from upstream ($UPSTREAM_URL) ..."
  git fetch --no-tags "$UPSTREAM_URL" "refs/heads/$BRANCH"
  upstream_sha=$(git rev-parse FETCH_HEAD)

  log "Fetching $BRANCH from mirror ($MIRROR_URL) ..."
  git_with_token "$mirror_token" fetch --no-tags "$MIRROR_URL" "refs/heads/$BRANCH"
  mirror_sha=$(git rev-parse FETCH_HEAD)

  if [ "$upstream_sha" = "$mirror_sha" ]; then
    log "Already in sync ($mirror_sha); nothing to pull."
    return 0
  fi

  if git merge-base --is-ancestor "$upstream_sha" "$mirror_sha"; then
    log "Mirror $REPO:$BRANCH ($mirror_sha) already contains upstream $REPO:$BRANCH ($upstream_sha); nothing to pull."
    return 0
  fi

  if git merge-base --is-ancestor "$mirror_sha" "$upstream_sha"; then
    log "Fast-forwarding mirror $REPO:$BRANCH ($mirror_sha -> $upstream_sha)"
    if $DRY_RUN; then
      log "[dry-run] would fast-forward push $upstream_sha:refs/heads/$BRANCH to $MIRROR_URL"
      return 0
    fi
    if git_with_token "$mirror_token" push "$MIRROR_URL" "$upstream_sha:refs/heads/$BRANCH"; then
      log "Fast-forward push to mirror $REPO:$BRANCH succeeded."
      return 0
    fi
    log "Direct push to $BRANCH was rejected (likely branch protection); opening fast-forward PR via $SYNC_BRANCH."
    git_with_token "$mirror_token" push --force "$MIRROR_URL" "$upstream_sha:refs/heads/$SYNC_BRANCH"
    open_or_update_sync_pr \
      "sync: fast-forward $BRANCH from upstream $REPO" \
      "Automated sync from upstream \`$REPO@$BRANCH\` (\`$upstream_sha\`)."
    return 0
  fi

  # Diverged histories: perform a clean merge in a disposable worktree so we
  # never leave the caller's working tree dirty.
  log "Histories diverged (mirror=$mirror_sha, upstream=$upstream_sha); attempting clean merge on $SYNC_BRANCH."
  local tmp_wt
  tmp_wt=$(mktemp -d)
  git worktree add --detach "$tmp_wt" "$mirror_sha" >/dev/null 2>&1
  local merge_rc=0
  (
    cd "$tmp_wt"
    git -c user.name="$author_name" -c user.email="$author_email" \
      merge --no-ff --no-edit \
      -m "Merge upstream $REPO:$BRANCH ($upstream_sha) into $BRANCH" \
      "$upstream_sha"
  ) || merge_rc=$?

  if [ "$merge_rc" -ne 0 ]; then
    local conflicts
    conflicts=$(git -C "$tmp_wt" diff --name-only --diff-filter=U 2>/dev/null || true)
    git -C "$tmp_wt" merge --abort >/dev/null 2>&1 || true
    git worktree remove --force "$tmp_wt" >/dev/null 2>&1 || rm -rf "$tmp_wt"
    die "Automatic merge of upstream $REPO:$BRANCH ($upstream_sha) into mirror ($mirror_sha) had conflicts in: ${conflicts:-<unknown>}. Resolve manually on branch $SYNC_BRANCH and open a PR."
  fi

  local merged_sha
  merged_sha=$(git -C "$tmp_wt" rev-parse HEAD)
  git worktree remove --force "$tmp_wt" >/dev/null 2>&1 || rm -rf "$tmp_wt"

  if $DRY_RUN; then
    log "[dry-run] clean merge produced $merged_sha; would push $SYNC_BRANCH and open PR."
    return 0
  fi

  git_with_token "$mirror_token" push --force "$MIRROR_URL" "$merged_sha:refs/heads/$SYNC_BRANCH"
  open_or_update_sync_pr \
    "sync: merge upstream $REPO:$BRANCH into $BRANCH" \
    "Automated merge of upstream \`$REPO@$BRANCH\` (\`$upstream_sha\`) into \`$BRANCH\` (\`$mirror_sha\`). Once CI passes and this PR merges, the post-merge sync will fast-forward upstream."
}

# --- selftest ------------------------------------------------------------------

cmd_selftest() {
  local tmp self failures=0
  self=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' RETURN

  export GIT_AUTHOR_NAME=test GIT_AUTHOR_EMAIL=test@example.com
  export GIT_COMMITTER_NAME=test GIT_COMMITTER_EMAIL=test@example.com

  assert_eq() {
    local desc="$1" want="$2" got="$3"
    if [ "$want" = "$got" ]; then
      echo "ok   $desc"
    else
      echo "FAIL $desc: expected [$want] got [$got]"
      failures=$((failures + 1))
    fi
  }

  local up="$tmp/upstream.git" mr="$tmp/mirror.git" work="$tmp/work"
  git init -q --bare -b main "$up"
  git init -q --bare -b main "$mr"
  git init -q -b main "$work"
  git -C "$work" remote add origin "$mr"
  echo "v0" > "$work/file.txt"
  git -C "$work" add file.txt
  git -C "$work" commit -q -m "base"
  git -C "$work" push -q "$up" main
  git -C "$work" push -q "$mr" main
  local base_sha
  base_sha=$(git -C "$work" rev-parse HEAD)

  # 1. Already in sync -> no-op in both directions.
  (cd "$work" && "$self" --mode to-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null)
  assert_eq "already synced to-upstream" "$base_sha" "$(git -C "$up" rev-parse main)"
  (cd "$work" && "$self" --mode from-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null)
  assert_eq "already synced from-upstream" "$base_sha" "$(git -C "$mr" rev-parse main)"

  # 2. Mirror ahead -> to-upstream fast-forwards upstream.
  echo "m1" > "$work/mirror.txt"
  git -C "$work" add mirror.txt
  git -C "$work" commit -q -m "mirror commit 1"
  git -C "$work" push -q "$mr" main
  local m1_sha
  m1_sha=$(git -C "$work" rev-parse HEAD)
  (cd "$work" && "$self" --mode to-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null)
  assert_eq "fast-forward mirror -> upstream" "$m1_sha" "$(git -C "$up" rev-parse main)"

  # 3. Upstream ahead -> from-upstream fast-forwards mirror.
  local up_work="$tmp/up_work"
  git clone -q "$up" "$up_work"
  echo "u1" > "$up_work/upstream.txt"
  git -C "$up_work" add upstream.txt
  git -C "$up_work" commit -q -m "upstream commit 1"
  git -C "$up_work" push -q origin main
  local u1_sha
  u1_sha=$(git -C "$up_work" rev-parse HEAD)
  # to-upstream while behind is a safe no-op (does not clobber upstream).
  (cd "$work" && "$self" --mode to-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null)
  assert_eq "to-upstream when behind is no-op" "$u1_sha" "$(git -C "$up" rev-parse main)"
  # from-upstream fast-forwards mirror.
  (cd "$work" && "$self" --mode from-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null)
  assert_eq "fast-forward upstream -> mirror" "$u1_sha" "$(git -C "$mr" rev-parse main)"

  # 4. Diverged (clean merge): to-upstream refuses; from-upstream creates merge on sync/from-upstream.
  git -C "$work" pull -q --ff-only "$mr" main
  echo "m2" > "$work/m2.txt"
  git -C "$work" add m2.txt
  git -C "$work" commit -q -m "mirror commit 2"
  git -C "$work" push -q "$mr" main

  echo "u2" > "$up_work/u2.txt"
  git -C "$up_work" add u2.txt
  git -C "$up_work" commit -q -m "upstream commit 2"
  git -C "$up_work" push -q origin main

  local div_rc=0
  (cd "$work" && "$self" --mode to-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null 2>&1) || div_rc=$?
  assert_eq "diverged to-upstream fails loudly" "1" "$div_rc"

  (cd "$work" && PATH="/usr/bin:/bin" "$self" --mode from-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null)
  local sync_sha
  sync_sha=$(git -C "$mr" rev-parse refs/heads/sync/from-upstream 2>/dev/null || echo missing)
  local parents
  parents=$(git -C "$mr" rev-list --parents -n 1 "$sync_sha" | awk '{print NF-1}')
  assert_eq "diverged from-upstream creates 2-parent merge on sync/from-upstream" "2" "$parents"

  # 5. Diverged with conflict -> from-upstream fails cleanly with no leftover worktrees.
  echo "conflict-m" > "$work/file.txt"
  git -C "$work" commit -q -am "mirror conflict"
  git -C "$work" push -q "$mr" main
  echo "conflict-u" > "$up_work/file.txt"
  git -C "$up_work" commit -q -am "upstream conflict"
  git -C "$up_work" push -q origin main
  local conf_rc=0
  (cd "$work" && "$self" --mode from-upstream --repo skip --upstream-url "$up" --mirror-url "$mr" >/dev/null 2>&1) || conf_rc=$?
  assert_eq "conflicting merge fails cleanly" "1" "$conf_rc"

  # 6. Shallow checkout (--depth=1) unshallows before ancestry checks.
  local shallow_work="$tmp/shallow_work"
  git clone -q --depth=1 "file://$mr" "$shallow_work"
  assert_eq "shallow clone starts shallow" "true" "$(git -C "$shallow_work" rev-parse --is-shallow-repository)"
  local up_before
  up_before=$(git -C "$up" rev-parse main)
  # Mirror has m2 (from step 4); make a clean mirror-ahead repo pair for shallow fast-forward test.
  local sup="$tmp/shallow_up.git" smr="$tmp/shallow_mr.git" sinit="$tmp/sinit"
  git init -q --bare -b main "$sup"
  git init -q --bare -b main "$smr"
  git init -q -b main "$sinit"
  echo "a" > "$sinit/a.txt" && git -C "$sinit" add a.txt && git -C "$sinit" commit -q -m "c1"
  git -C "$sinit" push -q "$sup" main
  echo "b" > "$sinit/b.txt" && git -C "$sinit" add b.txt && git -C "$sinit" commit -q -m "c2"
  echo "c" > "$sinit/c.txt" && git -C "$sinit" add c.txt && git -C "$sinit" commit -q -m "c3"
  git -C "$sinit" push -q "$smr" main
  local c3_sha
  c3_sha=$(git -C "$sinit" rev-parse HEAD)
  local sclone="$tmp/sclone"
  git clone -q --depth=1 "file://$smr" "$sclone"
  (cd "$sclone" && "$self" --mode to-upstream --repo skip --upstream-url "file://$sup" --mirror-url "file://$smr" >/dev/null)
  assert_eq "shallow checkout fast-forwards mirror -> upstream" "$c3_sha" "$(git -C "$sup" rev-parse main)"
  : "$up_before"

  if [ "$failures" -ne 0 ]; then
    echo "ci_sync_repos.sh selftest: $failures failure(s)" >&2
    exit 1
  fi
  echo "ci_sync_repos.sh selftest: all passed"
}

# --- CLI argument parsing ------------------------------------------------------

if [ "${1:-}" = "--selftest" ]; then
  cmd_selftest
  exit 0
fi

while [ "$#" -gt 0 ]; do
  case "$1" in
    --mode)
      [ "$#" -ge 2 ] || die "--mode requires an argument"
      MODE="$2"; shift 2 ;;
    --repo)
      [ "$#" -ge 2 ] || die "--repo requires an argument"
      REPO="$2"; shift 2 ;;
    --branch)
      [ "$#" -ge 2 ] || die "--branch requires an argument"
      BRANCH="$2"; shift 2 ;;
    --upstream-url)
      [ "$#" -ge 2 ] || die "--upstream-url requires an argument"
      UPSTREAM_URL="$2"; shift 2 ;;
    --mirror-url)
      [ "$#" -ge 2 ] || die "--mirror-url requires an argument"
      MIRROR_URL="$2"; shift 2 ;;
    --sync-branch)
      [ "$#" -ge 2 ] || die "--sync-branch requires an argument"
      SYNC_BRANCH="$2"; shift 2 ;;
    --dry-run)
      DRY_RUN=true; shift ;;
    *)
      die "unknown argument: $1" ;;
  esac
done

[ -n "$MODE" ] || die "--mode is required (to-upstream | from-upstream)"
[ -n "$REPO" ] || die "--repo is required (e.g. skip or skjs)"

if [ -z "$UPSTREAM_URL" ]; then
  UPSTREAM_URL="https://github.com/SkipLabs/${REPO}.git"
fi
if [ -z "$MIRROR_URL" ]; then
  MIRROR_URL=$(git remote get-url origin 2>/dev/null || true)
  [ -n "$MIRROR_URL" ] || die "cannot determine mirror URL; pass --mirror-url"
fi

case "$MODE" in
  to-upstream)   run_to_upstream ;;
  from-upstream) run_from_upstream ;;
  *)             die "invalid --mode: $MODE (expected to-upstream or from-upstream)" ;;
esac

#!/bin/bash

# Assert the configured token can push to every repository a bootstrap bump
# writes to, BEFORE the ~40-minute rebuild. A token that is unscoped,
# read-only, or missing org approval otherwise fails only at the push step,
# after the whole compiler has already been rebuilt and tested.
#
# Uses pure `curl` + `jq` (no `gh` CLI required) so it runs inside `skiplabs/ci`.
# For PATs/OAuth tokens, `GET /repos/<repo>` reports `.permissions.push`.
# For GitHub App installation tokens (such as short-lived tokens minted by
# Warden), `GET /repos/<repo>` omits `.permissions`, so this falls back to
# `GET /installation/repositories?per_page=100` to inspect the repository's
# `.permissions.push` field.
#
# Usage: GH_TOKEN=<token> check_bootstrap_token.sh [owner/repo ...]

set -euo pipefail

: "${GH_TOKEN:?GH_TOKEN must be set}"

api_url="${GITHUB_API_URL:-https://api.github.com}"
api_url="${api_url%/}"

if [[ $# -gt 0 ]]; then
    repos=("$@")
else
    repos=(mistralai/skiplang-bootstrap mistralai/skip)
fi

gh_get() {
    local path="$1"
    curl -sf \
        -H "Accept: application/vnd.github+json" \
        -H "Authorization: Bearer ${GH_TOKEN}" \
        -H "X-GitHub-Api-Version: 2022-11-28" \
        "${api_url}/${path}"
}

inst_repos_json=""
check_repo_push() {
    local repo="$1"
    local resp push
    if ! resp=$(gh_get "repos/${repo}" 2>/dev/null); then
        echo "unreachable"
        return 0
    fi
    push=$(jq -r 'if has("permissions") and (.permissions | type == "object")
                  then (.permissions.push // false | tostring)
                  else "missing" end' <<< "$resp" 2>/dev/null || echo "unreachable")
    if [[ "$push" == "missing" ]]; then
        # GitHub App installation tokens omit `.permissions` on /repos/<repo>;
        # fall back to /installation/repositories.
        if [[ -z "$inst_repos_json" ]]; then
            inst_repos_json=$(gh_get "installation/repositories?per_page=100" 2>/dev/null || echo "")
        fi
        if [[ -n "$inst_repos_json" ]]; then
            push=$(jq -r --arg r "$repo" \
                '(.repositories // [] | map(select(.full_name == $r)) | .[0].permissions.push // false) | tostring' \
                <<< "$inst_repos_json" 2>/dev/null || echo "unreachable")
        else
            push="false"
        fi
    fi
    echo "$push"
}

failed=()
for repo in "${repos[@]}"; do
    push=$(check_repo_push "$repo")
    case "$push" in
        true)
            echo "  $repo: push ok"
            ;;
        false)
            echo "  $repo: NO push access (needs Contents: write)" >&2
            failed+=("$repo")
            ;;
        *)
            echo "  $repo: not reachable with this token (unscoped, invalid, or org approval pending)" >&2
            failed+=("$repo")
            ;;
    esac
done

if [[ ${#failed[@]} -gt 0 ]]; then
    cat >&2 <<EOF

Error: the token cannot push to ${#failed[@]} of ${#repos[@]} required repositories:
$(printf '  %s\n' "${failed[@]}")

Fix the token behind GH_TOKEN (or the Warden policy for this step) so it grants
Contents: Read and write on every target repository (and Pull requests: Read
and write on mistralai/skip).
EOF
    exit 1
fi

echo "OK: token can push to all ${#repos[@]} repositories"

#!/bin/bash

# Assert the configured token can push to every repository a bootstrap bump
# writes to, BEFORE the ~40-minute rebuild. A token that is unscoped,
# read-only, or missing org approval otherwise fails only at the push step,
# after the whole compiler has already been rebuilt and tested.
#
# Uses pure `curl` + `jq` (no `gh` CLI required) so it runs inside `skiplabs/ci`.
# For classic PATs, `GET /repos/<repo>` reports `.permissions.push == true`.
# For GitHub App installation tokens (such as short-lived tokens minted by
# Warden), `GET /repos/<repo>` either omits `.permissions` or reports
# `.permissions.push == false` (user-level permissions, not token scopes).
# Whenever `.permissions.push` is not `true`, we probe GitHub's authoritative
# Git smart-HTTP receive-pack endpoint
# (`<git_url>/<repo>.git/info/refs?service=git-receive-pack`), which returns
# HTTP 200 iff the token has `Contents: write` and HTTP 403 otherwise.
#
# Usage: GH_TOKEN=<token> check_bootstrap_token.sh [owner/repo ...]

set -euo pipefail

: "${GH_TOKEN:?GH_TOKEN must be set}"

api_url="${GITHUB_API_URL:-https://api.github.com}"
api_url="${api_url%/}"
git_url="${GITHUB_GIT_URL:-https://github.com}"
git_url="${git_url%/}"

if [[ $# -gt 0 ]]; then
    repos=("$@")
else
    repos=(mistralai/skiplang-bootstrap mistralai/skip)
fi

gh_get() {
    local path="$1"
    printf 'header = "Authorization: Bearer %s"\n' "${GH_TOKEN}" | \
        curl -sf \
            --config - \
            -H "Accept: application/vnd.github+json" \
            -H "X-GitHub-Api-Version: 2022-11-28" \
            "${api_url}/${path}"
}

check_git_receive_pack() {
    local repo="$1"
    local auth_b64 code
    auth_b64=$(printf 'x-access-token:%s' "${GH_TOKEN}" | base64 | tr -d '\n')
    code=$(
        printf 'header = "Authorization: Basic %s"\n' "${auth_b64}" | \
            curl -s -o /dev/null -w '%{http_code}' \
                --config - \
                "${git_url}/${repo}.git/info/refs?service=git-receive-pack" \
            || echo "000"
    )
    case "$code" in
        200) echo "true" ;;
        403) echo "false:403" ;;
        *) echo "unreachable:${code}" ;;
    esac
}

check_repo_push() {
    local repo="$1"
    local resp push
    if ! resp=$(gh_get "repos/${repo}" 2>/dev/null); then
        echo "unreachable:api"
        return 0
    fi
    push=$(jq -r 'if has("permissions") and (.permissions | type == "object")
                  then (.permissions.push // false | tostring)
                  else "missing" end' <<< "$resp" 2>/dev/null || echo "unreachable")
    if [[ "$push" == "true" ]]; then
        echo "true"
        return 0
    fi
    check_git_receive_pack "$repo"
}

failed=()
for repo in "${repos[@]}"; do
    push=$(check_repo_push "$repo")
    case "$push" in
        true)
            echo "  $repo: push ok"
            ;;
        false:*)
            echo "  $repo: NO push access (needs Contents: write; git-receive-pack HTTP ${push#false:})" >&2
            failed+=("$repo")
            ;;
        *)
            echo "  $repo: not reachable with this token (${push}; unscoped, invalid, or org approval pending)" >&2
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

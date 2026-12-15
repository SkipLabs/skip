#!/bin/bash
#
# ci_check_examples.sh — build, start, health-check, and tear down every
# Docker Compose example app. Shared by CircleCI and Buildkite.

set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
curl_image="${CURL_IMAGE:-curlimages/curl:8.11.1}"

check_example() {
  local dir="$1" network="$2" max_time="$3" url="$4" pattern="$5"
  local full_dir="$root/examples/$dir"

  echo "=== Example: $dir ==="
  (
    cd "$full_dir"
    trap 'docker compose down --volumes' EXIT
    docker compose build --progress=plain
    docker compose up --wait
    output=$(docker run --rm --network "$network" --entrypoint "" "$curl_image" \
      curl --silent --show-error --max-time "$max_time" --insecure --location "$url" 2>&1 || true)
    if ! printf '%s\n' "$output" | grep --quiet "$pattern"; then
      echo "Example $dir check failed: expected '$pattern' from $url within ${max_time}s; got:" >&2
      printf '%s\n' "$output" | head -c 2000 >&2
      echo >&2
      exit 1
    fi
  )
}

check_example hackernews hackernews_default 5 https://haproxy/api/posts "data:"
check_example chatroom chatroom_default 5 https://haproxy/api/messages "data:"
check_example blogger blogger_default 5 https://blogger_haproxy/api/posts "event:"
check_example cache_invalidation cache_invalidation_default 5 https://invalidation_proxy/api/posts "event:"

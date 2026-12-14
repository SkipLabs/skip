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
    (docker run --rm --network "$network" --entrypoint "" "$curl_image" \
      curl --silent --max-time "$max_time" --insecure --location "$url" || true) \
      | grep --quiet "$pattern"
  )
}

check_example hackernews hackernews_default 0.1 https://haproxy/api/posts "data:"
check_example chatroom chatroom_default 0.1 https://haproxy/api/messages "data:"
check_example blogger blogger_default 5 https://blogger_haproxy/api/posts "event:"
check_example cache_invalidation cache_invalidation_default 5 https://invalidation_proxy/api/posts "event:"

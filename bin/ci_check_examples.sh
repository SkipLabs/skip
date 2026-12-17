#!/bin/bash
#
# ci_check_examples.sh — build, start, health-check, and tear down every
# Docker Compose example app.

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

# Ordered so mod-2 sharding balances runtime and reuses pulled Docker base
# layers within each pod: shard 0 runs blogger + chatroom, shard 1 runs
# hackernews + cache_invalidation.
EXAMPLES=(
  "blogger|blogger_default|5|https://blogger_haproxy/api/posts|event:"
  "hackernews|hackernews_default|5|https://haproxy/api/posts|data:"
  "chatroom|chatroom_default|5|https://haproxy/api/messages|data:"
  "cache_invalidation|cache_invalidation_default|5|https://invalidation_proxy/api/posts|event:"
)

shard_index="${BUILDKITE_PARALLEL_JOB:-0}"
shard_total="${BUILDKITE_PARALLEL_JOB_COUNT:-1}"
case "$shard_index" in
  '' | *[!0-9]*)
    echo "ci_check_examples.sh: invalid shard ${shard_index}/${shard_total}" >&2
    exit 2
    ;;
esac
case "$shard_total" in
  '' | *[!0-9]*)
    echo "ci_check_examples.sh: invalid shard ${shard_index}/${shard_total}" >&2
    exit 2
    ;;
esac
if [ "$shard_total" -lt 1 ] || [ "$shard_index" -ge "$shard_total" ]; then
  echo "ci_check_examples.sh: invalid shard ${shard_index}/${shard_total}" >&2
  exit 2
fi

for idx in "${!EXAMPLES[@]}"; do
  if [ $((idx % shard_total)) -ne "$shard_index" ]; then
    continue
  fi
  IFS='|' read -r dir network max_time url pattern <<< "${EXAMPLES[$idx]}"
  check_example "$dir" "$network" "$max_time" "$url" "$pattern"
done

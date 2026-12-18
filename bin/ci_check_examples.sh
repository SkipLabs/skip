#!/bin/bash
#
# ci_check_examples.sh — build, start, health-check, and tear down every
# Docker Compose example app.
#
# Every example binds host ports 80/443, so `docker compose up` is serialized
# per pod. However, `docker compose build` (and pulling prebuilt service images)
# does not bind ports, so each example's build runs in the background while the
# preceding example executes `up --wait`, health-check, and `down --volumes`.

set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
curl_image="${CURL_IMAGE:-curlimages/curl:8.11.1}"

tmpdir=""
active_compose_dir=""
bg_build_pid=""
curl_pull_pid=""

cleanup() {
  if [ -n "$active_compose_dir" ]; then
    (cd "$active_compose_dir" && docker compose down --volumes) || true
  fi
  if [ -n "$bg_build_pid" ]; then
    kill "$bg_build_pid" 2>/dev/null || true
    wait "$bg_build_pid" 2>/dev/null || true
  fi
  if [ -n "$curl_pull_pid" ]; then
    kill "$curl_pull_pid" 2>/dev/null || true
    wait "$curl_pull_pid" 2>/dev/null || true
  fi
  if [ -n "$tmpdir" ]; then
    rm -rf "$tmpdir"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

wait_curl_pull() {
  if [ -n "$curl_pull_pid" ]; then
    if ! wait "$curl_pull_pid"; then
      echo "Warning: background pull of $curl_image failed; docker run will retry:" >&2
      cat "$tmpdir/curl-pull.log" >&2 || true
    fi
    curl_pull_pid=""
  fi
}

build_example() {
  local dir="$1"
  local full_dir="$root/examples/$dir"
  (
    cd "$full_dir"
    docker compose --progress=plain pull --ignore-buildable --quiet
    exec docker compose --progress=plain build
  )
}

run_example() {
  local dir="$1" network="$2" max_time="$3" url="$4" pattern="$5"
  local full_dir="$root/examples/$dir"

  echo "=== Example: $dir (run) ==="
  active_compose_dir="$full_dir"
  (cd "$full_dir" && docker compose up --wait)
  wait_curl_pull
  local output
  output=$(docker run --rm --network "$network" --entrypoint "" "$curl_image" \
    curl --silent --show-error --max-time "$max_time" --insecure --location "$url" 2>&1 || true)
  (cd "$full_dir" && docker compose down --volumes)
  active_compose_dir=""

  if ! printf '%s\n' "$output" | grep --quiet "$pattern"; then
    echo "Example $dir check failed: expected '$pattern' from $url within ${max_time}s; got:" >&2
    printf '%s\n' "$output" | head -c 2000 >&2
    echo >&2
    exit 1
  fi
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

shard_examples=()
for idx in "${!EXAMPLES[@]}"; do
  if [ $((idx % shard_total)) -eq "$shard_index" ]; then
    shard_examples+=("${EXAMPLES[$idx]}")
  fi
done

if [ "${#shard_examples[@]}" -eq 0 ]; then
  exit 0
fi

tmpdir=$(mktemp -d)

# Pre-pull the curl health-check image while the first example builds so the
# first `docker run` does not stall waiting on image layers.
docker pull "$curl_image" >"$tmpdir/curl-pull.log" 2>&1 &
curl_pull_pid=$!

IFS='|' read -r first_dir _ <<< "${shard_examples[0]}"
echo "=== Example: $first_dir (build) ==="
build_example "$first_dir"

next_dir=""
bg_build_log=""
for ((i = 0; i < ${#shard_examples[@]}; i++)); do
  IFS='|' read -r dir network max_time url pattern <<< "${shard_examples[$i]}"

  if [ $((i + 1)) -lt "${#shard_examples[@]}" ]; then
    IFS='|' read -r next_dir _ <<< "${shard_examples[$((i + 1))]}"
    bg_build_log="$tmpdir/build-$((i + 1)).log"
    build_example "$next_dir" >"$bg_build_log" 2>&1 &
    bg_build_pid=$!
  fi

  run_example "$dir" "$network" "$max_time" "$url" "$pattern"

  if [ -n "$bg_build_pid" ]; then
    build_rc=0
    wait "$bg_build_pid" || build_rc=$?
    bg_build_pid=""
    echo "=== Example: $next_dir (build) ==="
    cat "$bg_build_log"
    if [ "$build_rc" -ne 0 ]; then
      echo "Example $next_dir build failed (exit $build_rc)" >&2
      exit "$build_rc"
    fi
  fi
done

#!/bin/bash
#
# bench_docker_ci.sh — reproducible benchmark for the `docker-publish` CI image
# build (`docker buildx bake -f docker-bake.hcl ci`).
#
# Measures:
#   1. Effective BuildKit build context size (respecting `.dockerignore`)
#   2. Built image sizes for every target in the `ci` bake group
#   3. Wall-clock build time for each requested scenario (cold / warm / edits)
#
# Synthetic edits are always reverted on exit via `git checkout --`.
#
# Usage:
#   benchmarks/docker/bench_docker_ci.sh [options]
#
# Options:
#   --repo-dir DIR       Repo checkout / worktree to benchmark (default: repo root)
#   --scenarios LIST     Comma-separated scenarios to run
#                        (default: warm,prelude,sql,init-sql,server-dev)
#                        Supported: cold, warm, prelude, sql, init-sql, server-dev
#   --context-only       Measure effective BuildKit context size only (fast, no image build)
#   --json FILE          Write structured JSON results to FILE
#   -h, --help           Show this help

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO_DIR=$(cd -- "$SCRIPT_DIR/../.." &>/dev/null && pwd)
SCENARIOS="warm,prelude,sql,init-sql,server-dev"
CONTEXT_ONLY=false
JSON_OUT=""

usage() {
  sed -n '3,23p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --repo-dir)
      [ "$#" -ge 2 ] || { echo "ERROR: --repo-dir requires a path" >&2; exit 2; }
      REPO_DIR=$(cd -- "$2" && pwd)
      shift 2
      ;;
    --scenarios)
      [ "$#" -ge 2 ] || { echo "ERROR: --scenarios requires a list" >&2; exit 2; }
      SCENARIOS="$2"
      shift 2
      ;;
    --context-only)
      CONTEXT_ONLY=true
      shift
      ;;
    --json)
      [ "$#" -ge 2 ] || { echo "ERROR: --json requires a path" >&2; exit 2; }
      JSON_OUT="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

IFS=',' read -r -a scenario_list <<< "$SCENARIOS"

# Map each edit scenario to the tracked file it touches and its comment prefix.
scenario_file() {
  case "$1" in
    prelude)    echo "skiplang/prelude/src/core/Box.sk" ;;
    sql)        echo "sql/src/Main.sk" ;;
    init-sql)   echo "sql/privacy/init.sql" ;;
    server-dev) echo "sql/server/dev/start_dev.sh" ;;
    *)          echo "" ;;
  esac
}

scenario_comment() {
  case "$1" in
    prelude|sql) echo "// bench-docker-ci nonce:" ;;
    init-sql)    echo "-- bench-docker-ci nonce:" ;;
    server-dev)  echo "# bench-docker-ci nonce:" ;;
    *)           echo "" ;;
  esac
}

# Validate scenarios and ensure none of the files we will touch are dirty.
touched_files=()
if [ "$CONTEXT_ONLY" = false ]; then
  for sc in "${scenario_list[@]}"; do
    case "$sc" in
      cold|warm|prelude|sql|init-sql|server-dev) ;;
      *)
        echo "ERROR: unknown scenario '$sc' (expected: cold, warm, prelude, sql, init-sql, server-dev)" >&2
        exit 2
        ;;
    esac
    f=$(scenario_file "$sc")
    if [ -n "$f" ]; then
      if [ ! -f "$REPO_DIR/$f" ]; then
        echo "ERROR: scenario '$sc' target file not found: $REPO_DIR/$f" >&2
        exit 1
      fi
      if [ -n "$(git -C "$REPO_DIR" status --porcelain -- "$f")" ]; then
        echo "ERROR: $REPO_DIR/$f has uncommitted changes; commit or stash before benchmarking" >&2
        exit 1
      fi
      touched_files+=("$f")
    fi
  done
fi

tmp_dir=$(mktemp -d)
cleanup() {
  if [ "${#touched_files[@]}" -gt 0 ]; then
    git -C "$REPO_DIR" checkout -- "${touched_files[@]}" 2>/dev/null || true
  fi
  rm -rf "$tmp_dir"
}
trap cleanup EXIT INT TERM

now_s() {
  python3 -c 'import time; print(f"{time.monotonic():.3f}")'
}

diff_s() {
  python3 -c "print(f'{float(\"$2\") - float(\"$1\"):.1f}')"
}

# Measure exact BuildKit context size (respecting .dockerignore) by bind-mounting
# the context inside a tiny ubuntu:24.04 stage and exporting the byte count.
measure_context_bytes() {
  local out_dir="$tmp_dir/ctx-measure"
  rm -rf "$out_dir"
  mkdir -p "$out_dir"
  local nonce
  nonce="$(date +%s)-$$"
  if ! docker buildx build \
    --quiet \
    --output "type=local,dest=$out_dir" \
    --build-arg "NONCE=$nonce" \
    -f - "$REPO_DIR" >"$tmp_dir/ctx.log" 2>&1 <<'EOF'
FROM ubuntu:24.04 AS measure
ARG NONCE
RUN --mount=type=bind,source=.,target=/ctx du -sb /ctx | awk '{print $1}' > /bytes
FROM scratch
COPY --from=measure /bytes /bytes
EOF
  then
    cat "$tmp_dir/ctx.log" >&2
    exit 1
  fi
  cat "$out_dir/bytes"
}

git_rev=$(git -C "$REPO_DIR" rev-parse --short HEAD)
host_arch=$(docker version --format '{{.Server.Arch}}')

if [ "$CONTEXT_ONLY" = true ]; then
  ctx_bytes=$(measure_context_bytes)
  ctx_mib=$(python3 -c "print(f'{int(\"$ctx_bytes\") / (1024 * 1024):.1f}')")
  echo "### Docker CI Context Benchmark (\`$git_rev\`, \`linux/$host_arch\`)"
  echo ""
  echo "- **Effective build context**: ${ctx_mib} MiB (${ctx_bytes} bytes)"
  if [ -n "$JSON_OUT" ]; then
    {
      printf '{\n'
      printf '  "rev": "%s",\n' "$git_rev"
      printf '  "arch": "%s",\n' "$host_arch"
      printf '  "context_bytes": %s\n' "$ctx_bytes"
      printf '}\n'
    } > "$JSON_OUT"
  fi
  exit 0
fi

# Discover the published targets and tags directly from docker-bake.hcl so the
# benchmark stays in sync with docker-publish.yml. Avoid `mapfile` so the script
# works with macOS's default /bin/bash 3.2 as well as Linux bash 4+.
bake_plan=$(cd "$REPO_DIR" && docker buildx bake -f docker-bake.hcl --print ci)
ci_targets=()
while IFS= read -r t; do
  [ -n "$t" ] && ci_targets+=("$t")
done < <(jq -r '.group.ci.targets[]' <<< "$bake_plan")

ci_tags=()
while IFS= read -r entry; do
  [ -n "$entry" ] && ci_tags+=("$entry")
done < <(jq -r '.group.ci.targets[] as $t | "\($t)\t\(.target[$t].tags[0])"' <<< "$bake_plan")

if [ "${#ci_targets[@]}" -eq 0 ]; then
  echo "ERROR: no targets found in bake group 'ci'" >&2
  exit 1
fi

echo "Benchmarking $REPO_DIR ($git_rev) on linux/$host_arch" >&2
echo "Targets: ${ci_targets[*]}" >&2
echo "Scenarios: ${scenario_list[*]}" >&2

# Ensure the build cache is warm before timing edit scenarios unless `cold` is
# already first in the list.
if [ "${scenario_list[0]}" != "cold" ]; then
  echo "Priming bake cache (not timed)..." >&2
  if ! (cd "$REPO_DIR" && docker buildx bake -f docker-bake.hcl --load ci >"$tmp_dir/prime.log" 2>&1); then
    cat "$tmp_dir/prime.log" >&2
    exit 1
  fi
fi

ctx_bytes=$(measure_context_bytes)
ctx_mib=$(python3 -c "print(f'{int(\"$ctx_bytes\") / (1024 * 1024):.1f}')")

# Run each requested scenario and record elapsed seconds.
declare -a result_names=()
declare -a result_secs=()
run_nonce="$(date +%s)-$$"

for sc in "${scenario_list[@]}"; do
  echo "Running scenario: $sc..." >&2
  f=$(scenario_file "$sc")
  comment=$(scenario_comment "$sc")
  extra_args=()
  if [ "$sc" = "cold" ]; then
    extra_args+=(--no-cache)
  elif [ -n "$f" ]; then
    printf '\n%s %s-%s\n' "$comment" "$sc" "$run_nonce" >> "$REPO_DIR/$f"
  fi

  t0=$(now_s)
  if ! (cd "$REPO_DIR" && docker buildx bake -f docker-bake.hcl ${extra_args[@]+"${extra_args[@]}"} --load ci >"$tmp_dir/sc-$sc.log" 2>&1); then
    cat "$tmp_dir/sc-$sc.log" >&2
    exit 1
  fi
  t1=$(now_s)
  elapsed=$(diff_s "$t0" "$t1")

  if [ -n "$f" ]; then
    git -C "$REPO_DIR" checkout -- "$f"
  fi

  result_names+=("$sc")
  result_secs+=("$elapsed")
  echo "  -> $sc: ${elapsed}s" >&2
done

# Collect image sizes from the locally loaded `ci` images.
# On containerd-backed Docker daemons, `docker image inspect .Size` reports
# compressed content size (network transfer) while `docker images` reports
# unpacked size on disk; emit both so comparisons are unambiguous.
declare -a img_names=()
declare -a img_bytes=()
declare -a img_unpacked=()
total_bytes=0
for entry in "${ci_tags[@]}"; do
  IFS=$'\t' read -r _t tag <<< "$entry"
  sz=$(docker image inspect --format '{{.Size}}' "$tag")
  unpacked=$(docker images --format '{{.Size}}' "$tag" | head -1)
  img_names+=("$tag")
  img_bytes+=("$sz")
  img_unpacked+=("${unpacked:-n/a}")
  total_bytes=$((total_bytes + sz))
done

# Emit Markdown report to stdout.
echo "### Docker CI Benchmark (\`$git_rev\`, \`linux/$host_arch\`)"
echo ""
echo "- **Effective build context**: ${ctx_mib} MiB (${ctx_bytes} bytes)"
echo ""
echo "#### Scenario Timings (\`docker buildx bake ci\`)"
echo ""
echo "| Scenario | Wall time |"
echo "| --- | ---: |"
for i in "${!result_names[@]}"; do
  echo "| \`${result_names[$i]}\` | ${result_secs[$i]}s |"
done
echo ""
echo "#### Image Sizes (\`linux/$host_arch\`)"
echo ""
echo "| Image | Content size (\`inspect\`) | Unpacked (\`docker images\`) |"
echo "| --- | ---: | ---: |"
for i in "${!img_names[@]}"; do
  mib=$(python3 -c "print(f'{int(\"${img_bytes[$i]}\") / (1000 * 1000):.0f}')")
  echo "| \`${img_names[$i]}\` | ${mib} MB | ${img_unpacked[$i]} |"
done
total_gb=$(python3 -c "print(f'{int(\"$total_bytes\") / (1000 * 1000 * 1000):.2f}')")
echo "| **Total (5 CI images)** | **${total_gb} GB** | — |"

# Optionally write structured JSON for automated before/after comparison.
if [ -n "$JSON_OUT" ]; then
  {
    printf '{\n'
    printf '  "rev": "%s",\n' "$git_rev"
    printf '  "arch": "%s",\n' "$host_arch"
    printf '  "context_bytes": %s,\n' "$ctx_bytes"
    printf '  "scenarios_sec": {\n'
    for i in "${!result_names[@]}"; do
      comma=","
      [ "$i" -eq $(( ${#result_names[@]} - 1 )) ] && comma=""
      printf '    "%s": %s%s\n' "${result_names[$i]}" "${result_secs[$i]}" "$comma"
    done
    printf '  },\n'
    printf '  "image_bytes": {\n'
    for i in "${!img_names[@]}"; do
      comma=","
      [ "$i" -eq $(( ${#img_names[@]} - 1 )) ] && comma=""
      printf '    "%s": %s%s\n' "${img_names[$i]}" "${img_bytes[$i]}" "$comma"
    done
    printf '  },\n'
    printf '  "image_unpacked": {\n'
    for i in "${!img_names[@]}"; do
      comma=","
      [ "$i" -eq $(( ${#img_names[@]} - 1 )) ] && comma=""
      printf '    "%s": "%s"%s\n' "${img_names[$i]}" "${img_unpacked[$i]}" "$comma"
    done
    printf '  },\n'
    printf '  "total_image_bytes": %s\n' "$total_bytes"
    printf '}\n'
  } > "$JSON_OUT"
fi

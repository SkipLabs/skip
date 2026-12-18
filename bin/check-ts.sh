#!/bin/bash

# Typecheck and lint all non-example npm workspaces, skipruntime-ts/typesafety,
# and standalone .mts scripts.
#
# Environment variables:
#   SKIP_LINT=1      Run typecheck/build only (skip ESLint).
#   ONLY_LINT=1      Run ESLint only (requires prior typecheck/prebuild outputs).
#   CHECK_TS_JOBS=N  Max concurrent workers for typecheck DAG and lint pool
#                    (default: detected CPU count, capped at 8).

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."

cd "$REPO"

if [ -n "${SKIP_LINT:-}" ] && [ -n "${ONLY_LINT:-}" ]; then
  echo "check-ts.sh: SKIP_LINT and ONLY_LINT cannot both be set" >&2
  exit 2
fi

detect_jobs() {
  local cpus=""
  if command -v nproc >/dev/null 2>&1; then
    cpus=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    cpus=$(sysctl -n hw.ncpu 2>/dev/null || true)
  fi
  case "$cpus" in
    '' | *[!0-9]* | 0) cpus=2 ;;
  esac
  if [ "$cpus" -gt 8 ]; then
    cpus=8
  fi
  echo "$cpus"
}

MAX_JOBS="${CHECK_TS_JOBS:-$(detect_jobs)}"
case "$MAX_JOBS" in
  '' | *[!0-9]* | 0)
    echo "check-ts.sh: invalid CHECK_TS_JOBS='$MAX_JOBS'" >&2
    exit 2
    ;;
esac

# Avoid concurrent npm update-notifier checks touching ~/.npm across workers.
export npm_config_update_notifier=false

TSC="$REPO/node_modules/.bin/tsc"
ESLINT="$REPO/node_modules/.bin/eslint"

# Exclude the top-level examples/* apps: check-examples builds them in Docker
# against the published @skipruntime/core, not the local workspace, so
# type-checking them here against local source would impose two mutually
# exclusive API versions on the same file whenever the two diverge.
# skipruntime-ts/examples is unaffected (it doesn't start with "examples/")
# and has no other type-checking coverage, so it stays included.
WORKSPACES=()
while IFS= read -r dir; do
  [ -n "$dir" ] && WORKSPACES+=("$dir")
done < <(jq --raw-output '.workspaces[] | select(startswith("examples/") | not)' package.json)

WS_NAME=()
WS_IS_LIB=()
WS_TC_CMD=()
WS_LINT_CMD=()
WS_DEP_NAMES=()

for dir in "${WORKSPACES[@]}"; do
  pkg="$dir/package.json"
  IFS='|' read -r name is_lib tc_kind lint_kind dep_names < <(
    jq -r '[
      (.name // "-"),
      (if (.exports != null or .main != null or .types != null) then "1" else "0" end),
      (if .scripts.typecheck != null then "typecheck"
       elif .scripts.build != null then "build"
       else "none" end),
      (if .scripts.lint != null then "lint" else "none" end),
      (((.dependencies // {}) + (.devDependencies // {}) + (.peerDependencies // {}) + (.optionalDependencies // {})) | keys | join(" "))
    ] | join("|")' "$pkg"
  )
  WS_NAME+=("$name")
  WS_IS_LIB+=("$is_lib")
  case "$tc_kind" in
    typecheck) WS_TC_CMD+=("npm run typecheck") ;;
    build) WS_TC_CMD+=("npm run build") ;;
    *) WS_TC_CMD+=("") ;;
  esac
  if [ "$lint_kind" = "lint" ]; then
    WS_LINT_CMD+=("npm run lint")
  else
    WS_LINT_CMD+=("")
  fi
  WS_DEP_NAMES+=("$dep_names")
done

logdir=$(mktemp -d)
trap 'rm -rf "$logdir"' EXIT

run_task() {
  local dir="$1"
  local cmd="$2"
  if [ "$dir" = "." ]; then
    bash -c "$cmd"
  else
    "$SCRIPT_DIR/cd_sh" "$dir" "$cmd"
  fi
}

run_typecheck_phase() {
  local TC_LABELS=()
  local TC_DIRS=()
  local TC_CMDS=()
  local TC_WS_IDX=()
  local TC_DEPS=()
  local TC_OUTDEGREE=()
  local TC_STATE=()
  local TC_PID=()
  local TC_RC=()

  local lib_tc_indices=()
  local i j dep_name dep_idx idx

  for i in "${!WORKSPACES[@]}"; do
    [ -n "${WS_TC_CMD[$i]}" ] || continue
    idx="${#TC_LABELS[@]}"
    TC_LABELS+=("${WORKSPACES[$i]}")
    TC_DIRS+=("${WORKSPACES[$i]}")
    TC_CMDS+=("${WS_TC_CMD[$i]}")
    TC_WS_IDX+=("$i")
    TC_DEPS+=("")
    TC_OUTDEGREE+=(0)
    TC_STATE+=("pending")
    TC_PID+=("")
    TC_RC+=(0)
    if [ "${WS_IS_LIB[$i]}" = "1" ]; then
      lib_tc_indices+=("$idx")
    fi
  done

  # Resolve workspace typecheck dependencies:
  # - Library workspaces (exports/main/types) depend on workspace packages
  #   declared in their package.json dependency fields.
  # - Consumer/test workspaces (no exports/main/types) wait for all preceding
  #   library workspaces so undeclared transitive/test imports always find dist/.
  for idx in "${!TC_LABELS[@]}"; do
    i="${TC_WS_IDX[$idx]}"
    local deps=""
    if [ "${WS_IS_LIB[$i]}" = "1" ]; then
      for dep_name in ${WS_DEP_NAMES[$i]}; do
        for dep_idx in "${lib_tc_indices[@]}"; do
          [ "$dep_idx" -ne "$idx" ] || continue
          j="${TC_WS_IDX[$dep_idx]}"
          if [ "${WS_NAME[$j]}" = "$dep_name" ]; then
            deps="${deps:+$deps }$dep_idx"
            TC_OUTDEGREE[dep_idx]=$((TC_OUTDEGREE[dep_idx] + 1))
            break
          fi
        done
      done
    else
      for dep_idx in "${lib_tc_indices[@]}"; do
        [ "$dep_idx" -lt "$idx" ] || continue
        deps="${deps:+$deps }$dep_idx"
        TC_OUTDEGREE[dep_idx]=$((TC_OUTDEGREE[dep_idx] + 1))
      done
    fi
    TC_DEPS[idx]="$deps"
  done

  # skipruntime-ts/typesafety depends on all built library workspaces.
  local ts_deps=""
  for dep_idx in "${lib_tc_indices[@]}"; do
    ts_deps="${ts_deps:+$ts_deps }$dep_idx"
    TC_OUTDEGREE[dep_idx]=$((TC_OUTDEGREE[dep_idx] + 1))
  done
  TC_LABELS+=("skipruntime-ts/typesafety")
  TC_DIRS+=("skipruntime-ts/typesafety")
  TC_CMDS+=("npm run typecheck")
  TC_WS_IDX+=(-1)
  TC_DEPS+=("$ts_deps")
  TC_OUTDEGREE+=(0)
  TC_STATE+=("pending")
  TC_PID+=("")
  TC_RC+=(0)

  # Standalone .mts typechecks have no workspace dist/ dependencies.
  TC_LABELS+=("prebuild.mts")
  TC_DIRS+=(".")
  TC_CMDS+=("\"$TSC\" -p tsconfig.prebuild.json --incremental false")
  TC_WS_IDX+=(-1)
  TC_DEPS+=("")
  TC_OUTDEGREE+=(0)
  TC_STATE+=("pending")
  TC_PID+=("")
  TC_RC+=(0)

  local script_dir
  for script_dir in skiplang/compiler/tests/reactive/codegen/wasm skiplang/prelude/runtime/tests sql/server/test; do
    TC_LABELS+=("$script_dir")
    TC_DIRS+=("$script_dir")
    TC_CMDS+=("\"$TSC\" -p tsconfig.json --incremental false")
    TC_WS_IDX+=(-1)
    TC_DEPS+=("")
    TC_OUTDEGREE+=(0)
    TC_STATE+=("pending")
    TC_PID+=("")
    TC_RC+=(0)
  done

  local total="${#TC_LABELS[@]}"
  local finished=0
  local running=0

  while [ "$finished" -lt "$total" ]; do
    # Reap any finished workers.
    for idx in "${!TC_LABELS[@]}"; do
      [ "${TC_STATE[$idx]}" = "running" ] || continue
      if ! kill -0 "${TC_PID[$idx]}" 2>/dev/null; then
        local rc=0
        wait "${TC_PID[$idx]}" || rc=$?
        TC_RC[idx]="$rc"
        if [ "$rc" -eq 0 ]; then
          TC_STATE[idx]="done"
        else
          TC_STATE[idx]="failed"
        fi
        running=$((running - 1))
        finished=$((finished + 1))
      fi
    done

    # Mark tasks whose dependency failed as skipped, and launch ready tasks
    # prioritizing highest out-degree so fan-out hubs (e.g. core) start first.
    while [ "$running" -lt "$MAX_JOBS" ]; do
      local best_idx=-1
      local best_deg=-1
      local any_skipped=0

      for idx in "${!TC_LABELS[@]}"; do
        [ "${TC_STATE[$idx]}" = "pending" ] || continue
        local ready=1
        local dep_failed=0
        for dep_idx in ${TC_DEPS[$idx]}; do
          case "${TC_STATE[$dep_idx]}" in
            done) ;;
            failed | skipped)
              dep_failed=1
              ready=0
              break
              ;;
            *)
              ready=0
              ;;
          esac
        done
        if [ "$dep_failed" -eq 1 ]; then
          TC_STATE[idx]="skipped"
          finished=$((finished + 1))
          any_skipped=1
        elif [ "$ready" -eq 1 ]; then
          if [ "${TC_OUTDEGREE[$idx]}" -gt "$best_deg" ]; then
            best_deg="${TC_OUTDEGREE[$idx]}"
            best_idx="$idx"
          fi
        fi
      done

      if [ "$best_idx" -ge 0 ]; then
        run_task "${TC_DIRS[$best_idx]}" "${TC_CMDS[$best_idx]}" >"$logdir/tc-$best_idx.log" 2>&1 &
        TC_PID[best_idx]="$!"
        TC_STATE[best_idx]="running"
        running=$((running + 1))
      elif [ "$any_skipped" -eq 0 ]; then
        break
      fi
    done

    if [ "$finished" -lt "$total" ]; then
      if [ "$running" -eq 0 ]; then
        echo "check-ts.sh: dependency cycle detected in workspace typecheck graph" >&2
        exit 2
      fi
      sleep 0.05
    fi
  done

  local failed=()
  for idx in "${!TC_LABELS[@]}"; do
    if [ -f "$logdir/tc-$idx.log" ]; then
      cat "$logdir/tc-$idx.log"
    fi
    if [ "${TC_STATE[$idx]}" = "failed" ]; then
      echo "FAILED: typecheck ${TC_LABELS[$idx]} (exit ${TC_RC[$idx]})" >&2
      failed+=("${TC_LABELS[$idx]}")
    fi
  done

  if [ "${#failed[@]}" -gt 0 ]; then
    echo "check-ts.sh: typecheck failed in: ${failed[*]}" >&2
    return 1
  fi
}

run_lint_phase() {
  local LINT_LABELS=()
  local LINT_DIRS=()
  local LINT_CMDS=()

  local i script_dir
  for i in "${!WORKSPACES[@]}"; do
    [ -n "${WS_LINT_CMD[$i]}" ] || continue
    LINT_LABELS+=("${WORKSPACES[$i]}")
    LINT_DIRS+=("${WORKSPACES[$i]}")
    LINT_CMDS+=("${WS_LINT_CMD[$i]}")
  done

  LINT_LABELS+=("skipruntime-ts/typesafety")
  LINT_DIRS+=("skipruntime-ts/typesafety")
  LINT_CMDS+=("npm run lint")

  LINT_LABELS+=("prebuild.mts")
  LINT_DIRS+=(".")
  LINT_CMDS+=("\"$ESLINT\" -c eslint.prebuild.config.mjs prebuild.mts")

  for script_dir in skiplang/compiler/tests/reactive/codegen/wasm skiplang/prelude/runtime/tests sql/server/test; do
    LINT_LABELS+=("$script_dir")
    LINT_DIRS+=("$script_dir")
    LINT_CMDS+=("\"$ESLINT\" -c eslint.config.mjs ./*.mts")
  done

  local total="${#LINT_LABELS[@]}"
  local pids=()
  local active=()
  local idx

  for ((idx = 0; idx < total; idx++)); do
    pids+=("")
  done

  wait_for_lint_slot() {
    while [ "${#active[@]}" -ge "$MAX_JOBS" ]; do
      local next=() p
      for p in "${active[@]}"; do
        if kill -0 "$p" 2>/dev/null; then
          next+=("$p")
        fi
      done
      active=("${next[@]+"${next[@]}"}")
      if [ "${#active[@]}" -ge "$MAX_JOBS" ]; then
        sleep 0.05
      fi
    done
  }

  # Launch in reverse order so heavier downstream packages (sql/ts,
  # skipruntime-ts/tests) start early rather than forming a serial tail.
  # Output is still printed in deterministic forward order below.
  for ((idx = total - 1; idx >= 0; idx--)); do
    wait_for_lint_slot
    run_task "${LINT_DIRS[$idx]}" "${LINT_CMDS[$idx]}" >"$logdir/lint-$idx.log" 2>&1 &
    local pid=$!
    pids[idx]="$pid"
    active+=("$pid")
  done

  local failed=()
  for ((idx = 0; idx < total; idx++)); do
    local rc=0
    wait "${pids[$idx]}" || rc=$?
    cat "$logdir/lint-$idx.log"
    if [ "$rc" -ne 0 ]; then
      echo "FAILED: lint ${LINT_LABELS[$idx]} (exit $rc)" >&2
      failed+=("${LINT_LABELS[$idx]}")
    fi
  done

  if [ "${#failed[@]}" -gt 0 ]; then
    echo "check-ts.sh: lint failed in: ${failed[*]}" >&2
    return 1
  fi
}

if [ -z "${ONLY_LINT:-}" ]; then
  run_typecheck_phase
fi

if [ -z "${SKIP_LINT:-}" ]; then
  run_lint_phase
fi

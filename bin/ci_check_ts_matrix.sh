#!/bin/bash
#
# ci_check_ts_matrix.sh — typecheck, lint, verify TScert probes, and typecheck
# across the supported TypeScript version matrix.
#
# Runs the locked TypeScript 5.7.x typecheck in the repo checkout concurrently
# with isolated copies of the workspaces for each extra TypeScript matrix
# version (~5.8.0, ~6.0.0, ~7.0.0). As soon as the locked TypeScript 5.7.x
# typecheck finishes (producing all dist/ outputs and prebuild symlinks),
# parallel ESLint (`ONLY_LINT=1`) and `bin/check-tscert.sh` start concurrently
# rather than serializing lint before TScert. All `npm install` / `npm ci`
# calls execute sequentially so `~/.npm` is never written concurrently.

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."
cd "$REPO"

detect_cpus() {
  local cpus=""
  if command -v nproc >/dev/null 2>&1; then
    cpus=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    cpus=$(sysctl -n hw.ncpu 2>/dev/null || true)
  fi
  case "$cpus" in
    '' | *[!0-9]* | 0) cpus=2 ;;
  esac
  echo "$cpus"
}

clamp_jobs() {
  local val="$1"
  local max="$2"
  if [ "$val" -lt 1 ]; then
    val=1
  elif [ "$val" -gt "$max" ]; then
    val="$max"
  fi
  echo "$val"
}

CPUS=$(detect_cpus)
LOCKED_JOBS="${CI_CHECK_TS_LOCKED_JOBS:-$(clamp_jobs $((CPUS * 3 / 4)) 6)}"
MATRIX_JOBS="${CI_CHECK_TS_MATRIX_JOBS:-$(clamp_jobs $((CPUS / 4)) 2)}"
LINT_JOBS="${CI_CHECK_TS_LINT_JOBS:-$(clamp_jobs $((CPUS / 2)) 4)}"

make -C skipruntime-ts install-all-no-native

ts_version=$(npx tsc --version | awk '{print $2}')
if [[ ! "$ts_version" =~ ^5\.7\. ]]; then
  echo "ERROR: Locked TypeScript version is $ts_version, expected 5.7.x" >&2
  echo "Update the additional typecheck steps in bin/ci_check_ts_matrix.sh." >&2
  exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Snapshot the clean workspace sources once before any `tsc` writes `dist/` or
# `prebuild.mts` symlinks in the main checkout.
base="$tmp/base"
mkdir -p "$base/bin"
cp -p "$REPO/package.json" "$REPO/prebuild.mts" "$REPO/tsconfig.prebuild.json" "$REPO/eslint.prebuild.config.mjs" "$base/"
cp -p "$REPO/bin/cd_sh" "$REPO/bin/check-ts.sh" "$base/bin/"

while IFS= read -r dir; do
  [ -n "$dir" ] || continue
  # Skip nested workspaces (e.g. sql/ts/tests) already copied with their parent.
  [ -d "$base/$dir" ] && continue
  mkdir -p "$(dirname "$base/$dir")"
  cp -a "$REPO/$dir" "$(dirname "$base/$dir")/"
done < <(
  {
    jq --raw-output '.workspaces[] | select(startswith("examples/") | not)' "$REPO/package.json"
    echo "skipruntime-ts/typesafety"
    echo "skiplang/compiler/tests/reactive/codegen/wasm"
    echo "skiplang/prelude/runtime/tests"
    echo "sql/server/test"
  } | LC_ALL=C sort
)
rm -rf "$base/skipruntime-ts/typesafety/tscert/node_modules"

stage_ts_workspace() {
  local dest="$1"
  local ts_prefix="$2"

  cp -a "$base" "$dest"
  mkdir -p "$dest/node_modules/.bin"

  # Mirror root node_modules into $dest/node_modules:
  # - relative symlinks (npm workspace links) are preserved as-is so they
  #   resolve inside $dest rather than back into $REPO;
  # - third-party packages are symlinked read-only to $REPO/node_modules;
  # - typescript, @typescript (TS 7.x native binaries), and .bin/tsc* come
  #   from $ts_prefix.
  local entry name target sub sub_name
  for entry in "$REPO/node_modules"/*; do
    [ -e "$entry" ] || [ -L "$entry" ] || continue
    name=$(basename "$entry")
    case "$name" in
      typescript | @typescript) continue ;;
    esac
    if [ -L "$entry" ]; then
      target=$(readlink "$entry")
      ln -s "$target" "$dest/node_modules/$name"
    elif [[ "$name" == @* ]] && [ -d "$entry" ]; then
      mkdir -p "$dest/node_modules/$name"
      for sub in "$entry"/*; do
        [ -e "$sub" ] || [ -L "$sub" ] || continue
        sub_name=$(basename "$sub")
        if [ -L "$sub" ]; then
          target=$(readlink "$sub")
          ln -s "$target" "$dest/node_modules/$name/$sub_name"
        else
          ln -s "$sub" "$dest/node_modules/$name/$sub_name"
        fi
      done
    else
      ln -s "$entry" "$dest/node_modules/$name"
    fi
  done

  ln -s "$ts_prefix/node_modules/typescript" "$dest/node_modules/typescript"
  if [ -d "$ts_prefix/node_modules/@typescript" ]; then
    ln -s "$ts_prefix/node_modules/@typescript" "$dest/node_modules/@typescript"
  fi

  for entry in "$REPO/node_modules/.bin"/*; do
    [ -e "$entry" ] || [ -L "$entry" ] || continue
    name=$(basename "$entry")
    case "$name" in
      tsc | tsserver) continue ;;
    esac
    ln -s "$entry" "$dest/node_modules/.bin/$name"
  done
  for entry in "$ts_prefix/node_modules/.bin"/*; do
    [ -e "$entry" ] || [ -L "$entry" ] || continue
    name=$(basename "$entry")
    ln -s "$entry" "$dest/node_modules/.bin/$name"
  done
}

# Start the locked TS 5.7.x typecheck in the main checkout immediately.
# Lint runs in parallel with TScert right after typecheck produces dist/ outputs
# and prebuild.mts symlinks.
t_locked_start=$SECONDS
CHECK_TS_JOBS="$LOCKED_JOBS" SKIP_LINT=1 bin/check-ts.sh >"$tmp/locked-tc.log" 2>&1 &
locked_tc_pid=$!

# Reuse a pre-baked TypeScript prefix under /opt/ts-matrix/<major>.<minor>
# when its installed version satisfies `~<major>.<minor>.0`; otherwise install
# into $tmp sequentially (keeping ~/.npm access serialized).
find_prebaked_ts_prefix() {
  local range="$1" mm prebaked ver
  if [[ "$range" =~ ^~([0-9]+\.[0-9]+)\.0$ ]]; then
    mm="${BASH_REMATCH[1]}"
    prebaked="/opt/ts-matrix/${mm}"
    if [ -x "$prebaked/node_modules/.bin/tsc" ] && \
       [ -f "$prebaked/node_modules/typescript/package.json" ]; then
      ver=$(jq -r '.version // ""' "$prebaked/node_modules/typescript/package.json" 2>/dev/null || true)
      if [[ "$ver" == "${mm}."* ]]; then
        printf '%s' "$prebaked"
        return 0
      fi
    fi
  fi
  return 1
}

RANGES=('~5.8.0' '~6.0.0' '~7.0.0')
matrix_pids=()
matrix_install_rcs=()

for i in "${!RANGES[@]}"; do
  range="${RANGES[$i]}"
  ws_dir="$tmp/ws-$i"
  install_rc=0
  if ts_prefix=$(find_prebaked_ts_prefix "$range"); then
    printf 'Using pre-baked TypeScript prefix %s for %s\n' "$ts_prefix" "$range" >"$tmp/matrix-$i.log"
  else
    ts_prefix="$tmp/ts-$i"
    mkdir -p "$ts_prefix"
    npm install --prefix "$ts_prefix" --no-save --ignore-scripts --no-audit --no-fund \
      "typescript@$range" >"$tmp/matrix-$i.log" 2>&1 || install_rc=$?
  fi
  matrix_install_rcs+=("$install_rc")
  if [ "$install_rc" -eq 0 ]; then
    stage_ts_workspace "$ws_dir" "$ts_prefix"
    (
      t_m0=$SECONDS
      cd "$ws_dir"
      echo "Resolved TypeScript: $(npx tsc --version)"
      # Run matrix workers at lower CPU priority so the critical-path locked
      # TS 5.7.x typecheck -> TScert chain gets first claim on CPU cycles while
      # matrix workers saturate any remaining cores.
      nice -n 10 env CHECK_TS_JOBS="$MATRIX_JOBS" SKIP_LINT=1 "$ws_dir/bin/check-ts.sh"
      echo "Matrix $range completed in $((SECONDS - t_m0))s"
    ) >>"$tmp/matrix-$i.log" 2>&1 &
    matrix_pids+=("$!")
  else
    matrix_pids+=("")
  fi
done

failures=0

locked_tc_rc=0
wait "$locked_tc_pid" || locked_tc_rc=$?
locked_tc_secs=$((SECONDS - t_locked_start))
echo "=== Typecheck with locked TypeScript $ts_version (${locked_tc_secs}s, jobs=$LOCKED_JOBS) ==="
cat "$tmp/locked-tc.log"

if [ "$locked_tc_rc" -ne 0 ]; then
  echo "FAILED: locked TypeScript $ts_version typecheck (exit $locked_tc_rc)" >&2
  failures=$((failures + 1))
else
  # All dist/ outputs and prebuild.mts symlinks exist, and all matrix npm
  # installs above have finished. Run parallel ESLint (read-only) concurrently
  # with bin/check-tscert.sh (which has exclusive access to ~/.npm and only
  # writes inside skipruntime-ts/typesafety/tscert/node_modules).
  t_lint_start=$SECONDS
  nice -n 5 env CHECK_TS_JOBS="$LINT_JOBS" ONLY_LINT=1 bin/check-ts.sh >"$tmp/locked-lint.log" 2>&1 &
  locked_lint_pid=$!

  t_tscert_start=$SECONDS
  SKIP_TS_BUILD=1 bin/check-tscert.sh >"$tmp/tscert.log" 2>&1 &
  tscert_pid=$!

  locked_lint_rc=0
  wait "$locked_lint_pid" || locked_lint_rc=$?
  locked_lint_secs=$((SECONDS - t_lint_start))
  echo "=== Lint with locked TypeScript $ts_version (${locked_lint_secs}s, jobs=$LINT_JOBS) ==="
  cat "$tmp/locked-lint.log"
  if [ "$locked_lint_rc" -ne 0 ]; then
    echo "FAILED: locked TypeScript $ts_version lint (exit $locked_lint_rc)" >&2
    failures=$((failures + 1))
  fi

  tscert_rc=0
  wait "$tscert_pid" || tscert_rc=$?
  tscert_secs=$((SECONDS - t_tscert_start))
  echo "=== Verify TScert probes (${tscert_secs}s) ==="
  cat "$tmp/tscert.log"
  if [ "$tscert_rc" -ne 0 ]; then
    echo "FAILED: TScert verification (exit $tscert_rc)" >&2
    failures=$((failures + 1))
  fi
fi

for i in "${!RANGES[@]}"; do
  range="${RANGES[$i]}"
  rc="${matrix_install_rcs[$i]}"
  pid="${matrix_pids[$i]}"
  if [ -n "$pid" ]; then
    wait "$pid" || rc=$?
  fi
  echo "=== Typecheck with TypeScript $range ==="
  cat "$tmp/matrix-$i.log"
  if [ "$rc" -ne 0 ]; then
    echo "FAILED: TypeScript $range typecheck (exit $rc)" >&2
    failures=$((failures + 1))
  fi
done

if [ "$failures" -ne 0 ]; then
  exit 1
fi

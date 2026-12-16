#!/bin/bash
#
# ci_check_ts_matrix.sh — typecheck, lint, verify TScert probes, and typecheck
# across the supported TypeScript version matrix.
# Shared by CircleCI and Buildkite.
#
# Runs the locked TypeScript 5.7.x pass (typecheck + lint -> TScert) in the
# repo checkout concurrently with isolated copies of the workspaces for each
# extra TypeScript matrix version (~5.8.0, ~6.0.0, ~7.0.0). All `npm install`
# / `npm ci` calls execute sequentially so `~/.npm` is never written
# concurrently and every matrix tarball's access time is recorded for
# `npm-cache-save` (`bin/ci_npm_cache.sh prune`).

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."
cd "$REPO"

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

# Start the locked TS 5.7.x typecheck + lint in the main checkout immediately.
bin/check-ts.sh >"$tmp/locked.log" 2>&1 &
locked_pid=$!

# Install each matrix TypeScript version sequentially (keeping ~/.npm access
# serialized) and launch its isolated typecheck worker immediately.
RANGES=('~5.8.0' '~6.0.0' '~7.0.0')
matrix_pids=()
matrix_install_rcs=()

for i in "${!RANGES[@]}"; do
  range="${RANGES[$i]}"
  ts_prefix="$tmp/ts-$i"
  ws_dir="$tmp/ws-$i"
  mkdir -p "$ts_prefix"
  install_rc=0
  npm install --prefix "$ts_prefix" --no-save --ignore-scripts --no-audit --no-fund \
    "typescript@$range" >"$tmp/matrix-$i.log" 2>&1 || install_rc=$?
  matrix_install_rcs+=("$install_rc")
  if [ "$install_rc" -eq 0 ]; then
    stage_ts_workspace "$ws_dir" "$ts_prefix"
    (
      cd "$ws_dir"
      echo "Resolved TypeScript: $(npx tsc --version)"
      SKIP_LINT=1 "$ws_dir/bin/check-ts.sh"
    ) >>"$tmp/matrix-$i.log" 2>&1 &
    matrix_pids+=("$!")
  else
    matrix_pids+=("")
  fi
done

failures=0

locked_rc=0
wait "$locked_pid" || locked_rc=$?
echo "=== Typecheck and lint with locked TypeScript $ts_version ==="
cat "$tmp/locked.log"
if [ "$locked_rc" -ne 0 ]; then
  echo "FAILED: locked TypeScript $ts_version check-ts (exit $locked_rc)" >&2
  failures=$((failures + 1))
else
  # All matrix npm installs above have finished, so bin/check-tscert.sh's
  # isolated `npm ci` has exclusive access to ~/.npm while the matrix `tsc`
  # workers run concurrently on the remaining cores.
  echo "=== Verify TScert probes ==="
  tscert_rc=0
  SKIP_TS_BUILD=1 bin/check-tscert.sh || tscert_rc=$?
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

#!/usr/bin/env bash
#
# ci_bk_cache.sh — Azure Blob cross-build cache helper for Buildkite jobs using
# Microsoft Entra OIDC workload identity federation (no static keys, no SAS).
#
# Usage:
#   bin/ci_bk_cache.sh restore <key> <dest_dir> [--fallback-prefix <prefix>]
#   bin/ci_bk_cache.sh save <key> [-C <base_dir>] <path>...
#   bin/ci_bk_cache.sh exists <key>   # exit 0=exists, 1=absent (404), 3=unavailable
#   bin/ci_bk_cache.sh --selftest
#
# Environment variables:
#   BK_AZURE_CLIENT_ID      Entra Managed Identity client ID (unset/empty => no-op)
#   BK_CACHE_CONTAINER_URL  Azure Blob container URL, e.g.
#                           https://mistralaibkcacheswe.blob.core.windows.net/skip
#                           (unset/empty => no-op)
#   BK_AZURE_TENANT_ID      Entra tenant ID (default: Mistral tenant)
#   BK_AZURE_TOKEN_URL      Override Entra token endpoint (for testing)
#   BK_CACHE_API_VERSION    Azure Storage REST API version (default: 2020-10-02)
#
# Design invariants:
# - Never fails the build on cache miss, corrupt archive, or transient network
#   errors (always exits 0; usage errors exit 2).
# - Safe atomic extraction: validates archive entries (no leading '/' or '..')
#   and extracts into a sibling staging directory before moving/copying into
#   <dest_dir>.
# - Deduplicates uploads: checks HTTP HEAD before packing/uploading, and sends
#   `If-None-Match: *` so concurrent writers never overwrite or fail.

set -euo pipefail

DEFAULT_TENANT_ID="4fbc1168-2984-4d17-af19-ac5138c2378e"
DEFAULT_API_VERSION="2020-10-02"
OIDC_AUDIENCE="api://AzureADTokenExchange"
STORAGE_SCOPE="https://storage.azure.com/.default"

log() {
  printf '[bk-cache] %s\n' "$*" >&2
}

human_size() {
  local bytes="$1"
  if command -v numfmt >/dev/null 2>&1; then
    numfmt --to=iec-i --suffix=B "$bytes" 2>/dev/null || printf '%sB' "$bytes"
  else
    printf '%sB' "$bytes"
  fi
}

file_size() {
  local path="$1"
  if stat -c %s "$path" >/dev/null 2>&1; then
    stat -c %s "$path"
  else
    stat -f %z "$path"
  fi
}

validate_key() {
  local val="$1"
  if [[ ! "$val" =~ ^[A-Za-z0-9._-]+$ ]] || [[ "$val" == *".."* ]]; then
    return 1
  fi
  return 0
}

check_config() {
  local action="$1" key="$2"
  if [ -z "${BK_AZURE_CLIENT_ID:-}" ]; then
    log "disabled (BK_AZURE_CLIENT_ID unset); skipping ${action} ${key}"
    return 1
  fi
  if [ -z "${BK_CACHE_CONTAINER_URL:-}" ]; then
    log "disabled (BK_CACHE_CONTAINER_URL unset); skipping ${action} ${key}"
    return 1
  fi
  local tool
  for tool in buildkite-agent curl jq tar; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      log "WARNING: missing required tool '${tool}'; skipping ${action} ${key}"
      return 1
    fi
  done
  return 0
}

# Exchange a Buildkite OIDC JWT for an Azure Storage bearer token, caching the
# token in a private per-pod file so jobs with multiple cache operations only
# perform a single OIDC + Entra round trip.
# Prints the bearer token on stdout; returns non-zero on failure.
get_access_token() {
  local tenant_id="${BK_AZURE_TENANT_ID:-$DEFAULT_TENANT_ID}"
  local token_url="${BK_AZURE_TOKEN_URL:-https://login.microsoftonline.com/${tenant_id}/oauth2/v2.0/token}"
  local token_file="${BK_CACHE_TOKEN_FILE-/tmp/.bk-cache-token-${BK_AZURE_CLIENT_ID}}"
  local now exp cached_token oidc_token resp access_token expires_in err_desc tmp_tok

  now=$(date +%s)
  if [ -n "$token_file" ] && [ -f "$token_file" ]; then
    IFS=$'\t' read -r exp cached_token < "$token_file" 2>/dev/null || true
    if [[ "${exp:-}" =~ ^[0-9]+$ ]] && [ "$exp" -gt "$now" ] && [ -n "${cached_token:-}" ]; then
      printf '%s' "$cached_token"
      return 0
    fi
  fi

  if ! oidc_token=$(buildkite-agent oidc request-token --audience "$OIDC_AUDIENCE" 2>/dev/null) || [ -z "$oidc_token" ]; then
    log "WARNING: failed to request Buildkite OIDC token"
    return 1
  fi

  if ! resp=$(curl -sS --connect-timeout 10 --max-time 30 \
    -X POST "$token_url" \
    -H "Content-Type: application/x-www-form-urlencoded" \
    --data-urlencode "grant_type=client_credentials" \
    --data-urlencode "client_id=${BK_AZURE_CLIENT_ID}" \
    --data-urlencode "client_assertion_type=urn:ietf:params:oauth:client-assertion-type:jwt-bearer" \
    --data-urlencode "client_assertion=${oidc_token}" \
    --data-urlencode "scope=${STORAGE_SCOPE}" \
    2>/dev/null); then
    log "WARNING: Entra OIDC token exchange request failed"
    return 1
  fi

  if ! access_token=$(printf '%s' "$resp" | jq -er '.access_token' 2>/dev/null) || [ -z "$access_token" ]; then
    err_desc=$(printf '%s' "$resp" | jq -r '.error_description // .error // "invalid response"' 2>/dev/null || true)
    [ -n "$err_desc" ] || err_desc="empty or invalid JSON response"
    log "WARNING: Entra OIDC token exchange rejected: ${err_desc}"
    return 1
  fi

  if [ -n "$token_file" ]; then
    expires_in=$(printf '%s' "$resp" | jq -r '.expires_in // 3600' 2>/dev/null || echo 3600)
    [[ "$expires_in" =~ ^[0-9]+$ ]] || expires_in=3600
    exp=$(( now + expires_in - 300 ))
    if [ "$exp" -gt "$now" ]; then
      (
        umask 077
        tmp_tok=$(mktemp "${token_file}.XXXXXX" 2>/dev/null) || exit 0
        printf '%s\t%s\n' "$exp" "$access_token" > "$tmp_tok"
        mv -f "$tmp_tok" "$token_file"
      ) 2>/dev/null || true
    fi
  fi

  printf '%s' "$access_token"
}

# Choose archive codec: prefer multi-threaded zstd when available (4-5x faster
# decompression and smaller blobs than gzip), falling back transparently to
# gzip when zstd is absent (or forced via BK_CACHE_CODEC=gzip).
cache_codec() {
  case "${BK_CACHE_CODEC:-auto}" in
    zstd)
      if command -v zstd >/dev/null 2>&1; then
        printf 'zstd'
      else
        printf 'gzip'
      fi
      ;;
    gzip)
      printf 'gzip'
      ;;
    auto | '')
      if command -v zstd >/dev/null 2>&1; then
        printf 'zstd'
      else
        printf 'gzip'
      fi
      ;;
    *)
      printf 'gzip'
      ;;
  esac
}

codec_ext() {
  if [ "$1" = "zstd" ]; then printf '.tar.zst'; else printf '.tar.gz'; fi
}

codec_content_type() {
  if [ "$1" = "zstd" ]; then printf 'application/zstd'; else printf 'application/gzip'; fi
}

# Pick the most recently modified cache blob name from Azure List Blobs XML.
# Accepts .tar.zst (when zstd is available) and .tar.gz for seamless rollout.
select_newest_fallback_blob() {
  local xml_file="$1" prefix="$2" allow_zst="${3:-0}"
  python3 - "$xml_file" "$prefix" "$allow_zst" <<'PY'
import email.utils
import sys
import xml.etree.ElementTree as ET

xml_path, prefix, allow_zst = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
suffixes = (".tar.zst", ".tar.gz") if allow_zst else (".tar.gz",)
try:
    root = ET.parse(xml_path).getroot()
except Exception:
    sys.exit(0)

best_ts = None
best_name = ""
for blob in root.findall(".//Blob"):
    name = (blob.findtext("Name") or "").strip()
    if not name.startswith(prefix) or not name.endswith(suffixes):
        continue
    lm_text = (blob.findtext("Properties/Last-Modified") or "").strip()
    try:
        ts = email.utils.parsedate_to_datetime(lm_text).timestamp()
    except Exception:
        ts = 0.0
    if best_ts is None or (ts, name) > (best_ts, best_name):
        best_ts = ts
        best_name = name

if best_name:
    print(best_name)
PY
}

# Validate archive entries and extract atomically into <dest_dir>.
extract_archive() {
  local archive="$1" dest_dir="$2" ext="${3:-.tar.gz}"
  local listing entry dest_parent stage_dir

  if [ "$ext" = ".tar.zst" ]; then
    if ! listing=$(tar --use-compress-program="zstd -dc" -tf "$archive" 2>/dev/null); then
      log "WARNING: corrupt or unreadable cache archive; skipping extraction"
      return 1
    fi
  else
    if ! listing=$(tar -tzf "$archive" 2>/dev/null); then
      log "WARNING: corrupt or unreadable cache archive; skipping extraction"
      return 1
    fi
  fi

  while IFS= read -r entry; do
    [ -n "$entry" ] || continue
    case "$entry" in
      /* | .. | ../* | */.. | */../*)
        log "WARNING: refusing unsafe archive entry '${entry}'"
        return 1
        ;;
    esac
  done <<< "$listing"

  if [ "$dest_dir" = "." ] || [ "$dest_dir" = "./" ]; then
    dest_parent="."
  else
    dest_parent=$(dirname "$dest_dir")
  fi
  mkdir -p "$dest_parent"
  stage_dir=$(mktemp -d "${dest_parent}/.bk-cache-stage.XXXXXX")

  if [ "$ext" = ".tar.zst" ]; then
    if ! tar --use-compress-program="zstd -dc" -xf "$archive" --no-same-owner -C "$stage_dir" 2>/dev/null; then
      rm -rf "$stage_dir"
      log "WARNING: failed to extract cache archive into staging directory"
      return 1
    fi
  else
    if ! tar -xzf "$archive" --no-same-owner -C "$stage_dir" 2>/dev/null; then
      rm -rf "$stage_dir"
      log "WARNING: failed to extract cache archive into staging directory"
      return 1
    fi
  fi

  if [ ! -e "$dest_dir" ]; then
    mv "$stage_dir" "$dest_dir"
  elif [ -d "$dest_dir" ] && [ "$dest_dir" != "." ] && [ "$dest_dir" != "./" ] && [ "$dest_dir" != "/" ] && [ -z "$(ls -A "$dest_dir")" ]; then
    rmdir "$dest_dir" && mv "$stage_dir" "$dest_dir"
  else
    mkdir -p "$dest_dir"
    cp -a "$stage_dir/." "$dest_dir/"
    rm -rf "$stage_dir"
  fi
  return 0
}

cmd_restore() {
  if [ $# -lt 2 ]; then
    echo "usage: $0 restore <key> <dest_dir> [--fallback-prefix <prefix>]" >&2
    exit 2
  fi
  local key="$1" dest_dir="$2" fallback_prefix=""
  shift 2
  while [ $# -gt 0 ]; do
    case "$1" in
      --fallback-prefix)
        [ $# -ge 2 ] || {
          echo "usage: --fallback-prefix requires a value" >&2
          exit 2
        }
        fallback_prefix="$2"
        shift 2
        ;;
      *)
        echo "usage: unknown restore option: $1" >&2
        exit 2
        ;;
    esac
  done

  if ! validate_key "$key"; then
    log "WARNING: invalid cache key '${key}'; skipping restore"
    return 0
  fi
  if [ -n "$fallback_prefix" ] && ! validate_key "$fallback_prefix"; then
    log "WARNING: invalid fallback prefix '${fallback_prefix}'; skipping restore"
    return 0
  fi

  check_config "restore" "$key" || return 0

  local token
  token=$(get_access_token) || return 0

  local container_url="${BK_CACHE_CONTAINER_URL%/}"
  local api_version="${BK_CACHE_API_VERSION:-$DEFAULT_API_VERSION}"
  local codec ext allow_zst tmp_dir archive list_xml http_code list_code fallback_blob fb_ext fb_key sz
  codec=$(cache_codec)
  ext=$(codec_ext "$codec")
  allow_zst=$([ "$codec" = "zstd" ] && echo 1 || echo 0)
  tmp_dir=$(mktemp -d)
  # shellcheck disable=SC2064 # expand tmp_dir now so RETURN trap cleans up this call's dir
  trap "rm -rf '$tmp_dir'" RETURN
  archive="${tmp_dir}/cache${ext}"
  list_xml="${tmp_dir}/list.xml"

  http_code=$(curl -sS --connect-timeout 15 --max-time 300 \
    -H "Authorization: Bearer ${token}" \
    -H "x-ms-version: ${api_version}" \
    -o "$archive" \
    -w '%{http_code}' \
    "${container_url}/${key}${ext}" 2>/dev/null) || http_code="000"

  # Seamless transition: if zstd blob does not exist yet, fall back to any
  # existing .tar.gz blob for the same exact key before prefix fallback.
  local got_ext="$ext"
  if [ "$http_code" = "404" ] && [ "$ext" = ".tar.zst" ]; then
    got_ext=".tar.gz"
    archive="${tmp_dir}/cache.tar.gz"
    http_code=$(curl -sS --connect-timeout 15 --max-time 300 \
      -H "Authorization: Bearer ${token}" \
      -H "x-ms-version: ${api_version}" \
      -o "$archive" \
      -w '%{http_code}' \
      "${container_url}/${key}.tar.gz" 2>/dev/null) || http_code="000"
  fi

  if [ "$http_code" = "200" ]; then
    sz=$(human_size "$(file_size "$archive")")
    if extract_archive "$archive" "$dest_dir" "$got_ext"; then
      log "restored ${key} (${sz}) -> ${dest_dir}"
    fi
    return 0
  fi

  if [ "$http_code" = "404" ] && [ -n "$fallback_prefix" ]; then
    list_code=$(curl -sS --connect-timeout 10 --max-time 30 \
      -H "Authorization: Bearer ${token}" \
      -H "x-ms-version: ${api_version}" \
      -o "$list_xml" \
      -w '%{http_code}' \
      "${container_url}?restype=container&comp=list&prefix=${fallback_prefix}" \
      2>/dev/null) || list_code="000"

    if [ "$list_code" = "200" ]; then
      fallback_blob=$(select_newest_fallback_blob "$list_xml" "$fallback_prefix" "$allow_zst")
      if [ -n "$fallback_blob" ] && validate_key "$fallback_blob"; then
        if [[ "$fallback_blob" == *.tar.zst ]]; then
          fb_ext=".tar.zst"
          fb_key="${fallback_blob%.tar.zst}"
        else
          fb_ext=".tar.gz"
          fb_key="${fallback_blob%.tar.gz}"
        fi
        archive="${tmp_dir}/fallback${fb_ext}"
        rm -f "$archive"
        http_code=$(curl -sS --connect-timeout 15 --max-time 300 \
          -H "Authorization: Bearer ${token}" \
          -H "x-ms-version: ${api_version}" \
          -o "$archive" \
          -w '%{http_code}' \
          "${container_url}/${fallback_blob}" 2>/dev/null) || http_code="000"
        if [ "$http_code" = "200" ]; then
          sz=$(human_size "$(file_size "$archive")")
          if extract_archive "$archive" "$dest_dir" "$fb_ext"; then
            log "restored fallback ${fb_key} for ${key} (${sz}) -> ${dest_dir}"
          fi
          return 0
        fi
      fi
    fi
    log "miss: ${key} (no fallback for prefix ${fallback_prefix})"
    return 0
  fi

  if [ "$http_code" = "404" ]; then
    log "miss: ${key}"
  else
    log "WARNING: restore ${key} failed (HTTP ${http_code}); continuing without cache"
  fi
  return 0
}

cmd_save() {
  if [ $# -lt 2 ]; then
    echo "usage: $0 save <key> [-C <base_dir>] <path>..." >&2
    exit 2
  fi
  local key="$1"
  shift

  local base_dir="."
  if [ "${1:-}" = "-C" ]; then
    [ $# -ge 3 ] || {
      echo "usage: $0 save <key> -C <base_dir> <path>..." >&2
      exit 2
    }
    base_dir="$2"
    shift 2
  fi

  if ! validate_key "$key"; then
    log "WARNING: invalid cache key '${key}'; skipping save"
    return 0
  fi

  check_config "save" "$key" || return 0

  local -a existing=()
  local p check_path
  for p in "$@"; do
    case "$p" in
      /*)
        log "WARNING: refusing absolute save path '${p}' (use -C <dir> <relpath>); skipping save ${key}"
        return 0
        ;;
    esac
    if [ "$base_dir" = "." ]; then
      check_path="$p"
    else
      check_path="${base_dir}/${p}"
    fi
    if [ -e "$check_path" ] || [ -L "$check_path" ]; then
      existing+=("$p")
    fi
  done

  if [ "${#existing[@]}" -eq 0 ]; then
    log "save: no paths exist for ${key}; skipping"
    return 0
  fi

  local token
  token=$(get_access_token) || return 0

  local container_url="${BK_CACHE_CONTAINER_URL%/}"
  local api_version="${BK_CACHE_API_VERSION:-$DEFAULT_API_VERSION}"
  local codec ext ctype blob_url head_code put_code tmp_dir archive resp_file sz
  codec=$(cache_codec)
  ext=$(codec_ext "$codec")
  ctype=$(codec_content_type "$codec")
  blob_url="${container_url}/${key}${ext}"

  head_code=$(curl -sS --connect-timeout 10 --max-time 30 \
    -I \
    -H "Authorization: Bearer ${token}" \
    -H "x-ms-version: ${api_version}" \
    -o /dev/null \
    -w '%{http_code}' \
    "$blob_url" 2>/dev/null) || head_code="000"

  if [ "$head_code" = "200" ]; then
    log "save: ${key} already exists; skipping upload"
    return 0
  fi
  if [ "$head_code" != "404" ]; then
    log "WARNING: HEAD ${key} failed (HTTP ${head_code}); skipping upload"
    return 0
  fi

  tmp_dir=$(mktemp -d)
  # shellcheck disable=SC2064 # expand tmp_dir now so RETURN trap cleans up this call's dir
  trap "rm -rf '$tmp_dir'" RETURN
  archive="${tmp_dir}/cache${ext}"
  resp_file="${tmp_dir}/resp"

  if [ "$codec" = "zstd" ]; then
    if ! (tar -cf - -C "$base_dir" -- "${existing[@]}" 2>/dev/null | zstd -q -T0 -1 -o "$archive"); then
      log "WARNING: failed to pack archive for ${key}; skipping upload"
      return 0
    fi
  else
    if ! (tar -cf - -C "$base_dir" -- "${existing[@]}" 2>/dev/null | gzip -1 >"$archive"); then
      log "WARNING: failed to pack archive for ${key}; skipping upload"
      return 0
    fi
  fi

  sz=$(human_size "$(file_size "$archive")")
  put_code=$(curl -sS --connect-timeout 15 --max-time 300 \
    -X PUT \
    -H "Authorization: Bearer ${token}" \
    -H "x-ms-version: ${api_version}" \
    -H "x-ms-blob-type: BlockBlob" \
    -H "Content-Type: ${ctype}" \
    -H "If-None-Match: *" \
    --upload-file "$archive" \
    -o "$resp_file" \
    -w '%{http_code}' \
    "$blob_url" 2>/dev/null) || put_code="000"

  case "$put_code" in
    201)
      log "saved ${key} (${sz})"
      ;;
    412)
      log "save: ${key} uploaded concurrently (HTTP 412); skipping"
      ;;
    *)
      log "WARNING: upload ${key} failed (HTTP ${put_code}); continuing"
      ;;
  esac
  return 0
}

# Check whether <key> already exists in the Azure Blob container.
# Exit codes:
#   0  blob exists (HTTP 200)
#   1  blob confirmed absent (HTTP 404)
#   3  cache disabled, invalid key, or transient error (unknown)
cmd_exists() {
  if [ $# -ne 1 ]; then
    echo "usage: $0 exists <key>" >&2
    exit 2
  fi
  local key="$1"

  if ! validate_key "$key"; then
    log "WARNING: invalid cache key '${key}'"
    return 3
  fi

  check_config "exists" "$key" || return 3

  local token
  token=$(get_access_token) || return 3

  local container_url="${BK_CACHE_CONTAINER_URL%/}"
  local api_version="${BK_CACHE_API_VERSION:-$DEFAULT_API_VERSION}"
  local codec ext blob_url head_code
  codec=$(cache_codec)
  ext=$(codec_ext "$codec")
  blob_url="${container_url}/${key}${ext}"

  head_code=$(curl -sS --connect-timeout 10 --max-time 30 \
    -I \
    -H "Authorization: Bearer ${token}" \
    -H "x-ms-version: ${api_version}" \
    -o /dev/null \
    -w '%{http_code}' \
    "$blob_url" 2>/dev/null) || head_code="000"

  if [ "$head_code" = "404" ] && [ "$ext" = ".tar.zst" ]; then
    head_code=$(curl -sS --connect-timeout 10 --max-time 30 \
      -I \
      -H "Authorization: Bearer ${token}" \
      -H "x-ms-version: ${api_version}" \
      -o /dev/null \
      -w '%{http_code}' \
      "${container_url}/${key}.tar.gz" 2>/dev/null) || head_code="000"
  fi

  case "$head_code" in
    200) return 0 ;;
    404) return 1 ;;
    *)
      log "WARNING: HEAD ${key} failed (HTTP ${head_code})"
      return 3
      ;;
  esac
}

cmd_selftest() {
  local self
  self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
  local td
  td=$(mktemp -d)
  # shellcheck disable=SC2064 # expand td now so RETURN trap cleans up test dir
  trap "rm -rf '$td'" RETURN

  local stub_bin="$td/bin" store="$td/store" log_file="$td/calls.log"
  mkdir -p "$stub_bin" "$store"
  : > "$log_file"

  cat > "$stub_bin/buildkite-agent" <<'STUB'
#!/usr/bin/env bash
set -euo pipefail
echo "buildkite-agent $*" >> "$TEST_CALL_LOG"
if [ "${1:-}" = "oidc" ] && [ "${2:-}" = "request-token" ] && [ "${3:-}" = "--audience" ] && [ "${4:-}" = "api://AzureADTokenExchange" ]; then
  printf 'fake-oidc-jwt'
  exit 0
fi
exit 1
STUB
  chmod +x "$stub_bin/buildkite-agent"

  cat > "$stub_bin/curl" <<'STUB'
#!/usr/bin/env bash
set -euo pipefail
method="GET"
auth="" ms_ver="" blob_type="" if_none_match=""
out_file="" upload_file="" write_out="" url=""
form_data=""
while [ $# -gt 0 ]; do
  case "$1" in
    -sS | -s | -S) shift ;;
    -I) method="HEAD"; shift ;;
    -X) method="$2"; shift 2 ;;
    -H)
      case "$2" in
        Authorization:*) auth="${2#Authorization: }" ;;
        x-ms-version:*) ms_ver="${2#x-ms-version: }" ;;
        x-ms-blob-type:*) blob_type="${2#x-ms-blob-type: }" ;;
        If-None-Match:*) if_none_match="${2#If-None-Match: }" ;;
      esac
      shift 2
      ;;
    --data-urlencode) form_data="${form_data}${2}"$'\n'; shift 2 ;;
    -o) out_file="$2"; shift 2 ;;
    --upload-file) upload_file="$2"; shift 2 ;;
    -w) write_out="$2"; shift 2 ;;
    --connect-timeout | --max-time) shift 2 ;;
    *) url="$1"; shift ;;
  esac
done

echo "curl ${method} ${url}" >> "$TEST_CALL_LOG"

if [[ "$url" == *"/oauth2/v2.0/token"* ]]; then
  [ "$method" = "POST" ] || exit 1
  grep -qx 'grant_type=client_credentials' <<< "$form_data"
  grep -qx 'client_assertion_type=urn:ietf:params:oauth:client-assertion-type:jwt-bearer' <<< "$form_data"
  grep -qx 'client_assertion=fake-oidc-jwt' <<< "$form_data"
  grep -qx 'scope=https://storage.azure.com/.default' <<< "$form_data"
  grep -qx 'client_id=test-client-id' <<< "$form_data"
  printf '{"access_token":"fake-storage-token"}'
  exit 0
fi

if [ -n "${TEST_FAIL_HTTP:-}" ]; then
  [ -n "$out_file" ] && [ "$out_file" != "/dev/null" ] && : > "$out_file"
  [ "$write_out" = "%{http_code}" ] && printf '%s' "$TEST_FAIL_HTTP"
  exit 0
fi

[ "$auth" = "Bearer fake-storage-token" ] || { echo "bad auth: $auth" >&2; exit 1; }
[ "$ms_ver" = "2020-10-02" ] || { echo "bad version: $ms_ver" >&2; exit 1; }

code="404"
if [[ "$url" == *"comp=list"* ]]; then
  prefix="${url##*prefix=}"
  {
    printf '<?xml version="1.0" encoding="utf-8"?><EnumerationResults><Blobs>'
    for f in "$TEST_BLOB_STORE/${prefix}"*.tar.zst "$TEST_BLOB_STORE/${prefix}"*.tar.gz; do
      [ -f "$f" ] || continue
      name=$(basename "$f")
      lm=$(awk -F'\t' -v n="$name" '$1 == n { print $2 }' "$TEST_BLOB_STORE/_mtimes.txt" 2>/dev/null || true)
      [ -n "$lm" ] || lm="Mon, 14 Dec 2026 10:00:00 GMT"
      printf '<Blob><Name>%s</Name><Properties><Last-Modified>%s</Last-Modified></Properties></Blob>' "$name" "$lm"
    done
    printf '</Blobs></EnumerationResults>'
  } > "$out_file"
  code="200"
else
  blob_name="${url##*/}"
  blob_path="${TEST_BLOB_STORE}/${blob_name}"
  case "$method" in
    HEAD)
      [ -f "$blob_path" ] && code="200" || code="404"
      ;;
    PUT)
      [ "$blob_type" = "BlockBlob" ] || { echo "bad blob type" >&2; exit 1; }
      [ "$if_none_match" = "*" ] || { echo "missing If-None-Match" >&2; exit 1; }
      if [ "${TEST_PUT_RACE:-0}" = "1" ]; then
        code="412"
      else
        cp "$upload_file" "$blob_path"
        code="201"
      fi
      ;;
    GET)
      if [ -f "$blob_path" ]; then
        cp "$blob_path" "$out_file"
        code="200"
      else
        : > "$out_file"
        code="404"
      fi
      ;;
  esac
fi

[ "$write_out" = "%{http_code}" ] && printf '%s' "$code"
STUB
  chmod +x "$stub_bin/curl"

  local run_env=(
    "PATH=${stub_bin}:${PATH}"
    "TEST_CALL_LOG=${log_file}"
    "TEST_BLOB_STORE=${store}"
  )
  local auth_env=(
    "${run_env[@]}"
    "BK_AZURE_CLIENT_ID=test-client-id"
    "BK_CACHE_CONTAINER_URL=https://mistralaibkcacheswe.blob.core.windows.net/test"
    "BK_CACHE_TOKEN_FILE=${td}/token-cache"
    "BK_CACHE_CODEC=gzip"
  )

  # 1. Graceful no-op when BK_AZURE_CLIENT_ID is empty/unset.
  local out
  out=$(env "${run_env[@]}" BK_AZURE_CLIENT_ID="" BK_CACHE_CONTAINER_URL="https://example.invalid/c" \
    "$self" restore k1 "$td/noop" 2>&1)
  [[ "$out" == *"disabled (BK_AZURE_CLIENT_ID unset)"* ]] || { echo "FAIL noop client_id: $out" >&2; return 1; }
  [ ! -s "$log_file" ] || { echo "FAIL noop made external calls" >&2; return 1; }
  echo "ok   graceful no-op when BK_AZURE_CLIENT_ID unset"

  # 2. Graceful no-op when BK_CACHE_CONTAINER_URL is unset.
  out=$(env "${run_env[@]}" BK_AZURE_CLIENT_ID="id" BK_CACHE_CONTAINER_URL="" \
    "$self" save k1 "$td" 2>&1)
  [[ "$out" == *"disabled (BK_CACHE_CONTAINER_URL unset)"* ]] || { echo "FAIL noop container_url: $out" >&2; return 1; }
  echo "ok   graceful no-op when BK_CACHE_CONTAINER_URL unset"

  # 3. Invalid key rejected without network calls.
  out=$(env "${auth_env[@]}" "$self" restore "../bad/key" "$td/bad" 2>&1)
  [[ "$out" == *"invalid cache key"* ]] || { echo "FAIL invalid key: $out" >&2; return 1; }
  [ ! -s "$log_file" ] || { echo "FAIL invalid key made network calls" >&2; return 1; }
  echo "ok   invalid key rejected cleanly"

  # 4. Save with -C, HEAD-dedup skip on second save, and atomic restore into new dir.
  mkdir -p "$td/src_dir/sub"
  printf 'hello-cache\n' > "$td/src_dir/sub/data.txt"
  printf '#!/bin/sh\necho ok\n' > "$td/src_dir/tool.sh"
  chmod +x "$td/src_dir/tool.sh"

  env "${auth_env[@]}" "$self" save key-v1-abc -C "$td/src_dir" . 2>/dev/null
  [ -f "$store/key-v1-abc.tar.gz" ] || { echo "FAIL save did not upload blob" >&2; return 1; }

  : > "$log_file"
  out=$(env "${auth_env[@]}" "$self" save key-v1-abc -C "$td/src_dir" . 2>&1)
  [[ "$out" == *"already exists; skipping upload"* ]] || { echo "FAIL HEAD dedup: $out" >&2; return 1; }
  if grep -q "curl PUT" "$log_file"; then
    echo "FAIL second save issued PUT despite HEAD 200" >&2
    return 1
  fi
  echo "ok   save + HEAD deduplication"

  env "${auth_env[@]}" "$self" restore key-v1-abc "$td/restored_dir" 2>/dev/null
  [ "$(cat "$td/restored_dir/sub/data.txt")" = "hello-cache" ] || { echo "FAIL restored content mismatch" >&2; return 1; }
  [ -x "$td/restored_dir/tool.sh" ] || { echo "FAIL executable bit lost on restore" >&2; return 1; }
  echo "ok   exact restore into new directory (preserves permissions)"

  # 5. Multi-path save with missing optional path + restore overlay into existing dir.
  mkdir -p "$td/repo/build" "$td/repo/existing"
  printf 'keep-me\n' > "$td/repo/existing/tracked.txt"
  printf 'artifact\n' > "$td/repo/build/lib.so"
  (cd "$td/repo" && env "${auth_env[@]}" "$self" save multi-v1 build does-not-exist/foo 2>/dev/null)
  rm -rf "$td/repo/build"
  (cd "$td/repo" && env "${auth_env[@]}" "$self" restore multi-v1 . 2>/dev/null)
  [ "$(cat "$td/repo/build/lib.so")" = "artifact" ] || { echo "FAIL multi-path restore" >&2; return 1; }
  [ "$(cat "$td/repo/existing/tracked.txt")" = "keep-me" ] || { echo "FAIL overlay clobbered existing file" >&2; return 1; }
  echo "ok   multi-path save (missing optional path) + non-destructive overlay restore"

  # 6. Fallback prefix selects chronologically newest Last-Modified (not lexicographic weekday!).
  mkdir -p "$td/fb_old" "$td/fb_new"
  printf 'old\n' > "$td/fb_old/v.txt"
  printf 'new\n' > "$td/fb_new/v.txt"
  tar -czf "$store/npm-v1-job-aaa.tar.gz" -C "$td/fb_old" .
  tar -czf "$store/npm-v1-job-bbb.tar.gz" -C "$td/fb_new" .
  # "Wed, 09 Dec" sorts after "Mon, 14 Dec" alphabetically, but Mon 14 Dec is newer!
  printf 'npm-v1-job-aaa.tar.gz\tWed, 09 Dec 2026 12:00:00 GMT\nnpm-v1-job-bbb.tar.gz\tMon, 14 Dec 2026 08:00:00 GMT\n' > "$store/_mtimes.txt"
  env "${auth_env[@]}" "$self" restore npm-v1-job-ccc "$td/fb_out" --fallback-prefix npm-v1-job- 2>/dev/null
  [ "$(cat "$td/fb_out/v.txt")" = "new" ] || { echo "FAIL fallback picked wrong blob: $(cat "$td/fb_out/v.txt" 2>/dev/null)" >&2; return 1; }
  echo "ok   fallback-prefix selects chronologically newest blob"

  # 7. Concurrent PUT 412 race exits 0 cleanly.
  out=$(env "${auth_env[@]}" TEST_PUT_RACE=1 "$self" save race-v1 -C "$td/src_dir" . 2>&1)
  [[ "$out" == *"HTTP 412"* ]] || { echo "FAIL 412 race handling: $out" >&2; return 1; }
  echo "ok   concurrent PUT 412 handled gracefully"

  # 8. Transient HTTP 500 on restore and save exits 0 cleanly.
  out=$(env "${auth_env[@]}" TEST_FAIL_HTTP=500 "$self" restore key-v1-abc "$td/err_out" 2>&1)
  [[ "$out" == *"HTTP 500"* ]] || { echo "FAIL HTTP 500 restore: $out" >&2; return 1; }
  [ ! -e "$td/err_out" ] || { echo "FAIL HTTP 500 created dest" >&2; return 1; }
  out=$(env "${auth_env[@]}" TEST_FAIL_HTTP=500 "$self" save err-v1 -C "$td/src_dir" . 2>&1)
  [[ "$out" == *"HTTP 500"* ]] || { echo "FAIL HTTP 500 save: $out" >&2; return 1; }
  echo "ok   transient HTTP 500 never fails build"

  # 9. Corrupt archive and path-traversal archive leave dest untouched.
  printf 'not-a-valid-gzip' > "$store/corrupt-v1.tar.gz"
  mkdir -p "$td/safe_dest"
  printf 'intact\n' > "$td/safe_dest/keep.txt"
  out=$(env "${auth_env[@]}" "$self" restore corrupt-v1 "$td/safe_dest" 2>&1)
  [[ "$out" == *"corrupt"* ]] || { echo "FAIL corrupt archive: $out" >&2; return 1; }
  [ "$(cat "$td/safe_dest/keep.txt")" = "intact" ] || { echo "FAIL corrupt archive modified dest" >&2; return 1; }

  python3 - "$store/evil-v1.tar.gz" <<'PY'
import io, sys, tarfile
with tarfile.open(sys.argv[1], "w:gz") as tf:
    info = tarfile.TarInfo("../escape.txt")
    data = b"pwned"
    info.size = len(data)
    tf.addfile(info, io.BytesIO(data))
PY
  out=$(env "${auth_env[@]}" "$self" restore evil-v1 "$td/safe_dest" 2>&1)
  [[ "$out" == *"unsafe archive entry"* ]] || { echo "FAIL traversal not rejected: $out" >&2; return 1; }
  [ ! -e "$td/escape.txt" ] || { echo "FAIL traversal escaped dest" >&2; return 1; }
  echo "ok   corrupt and path-traversal archives safely rejected"

  # 10. Save with no existing paths exits 0 without OIDC/HTTP calls.
  : > "$log_file"
  out=$(cd "$td" && env "${auth_env[@]}" "$self" save missing-v1 does-not-exist 2>&1)
  [[ "$out" == *"no paths exist"* ]] || { echo "FAIL missing paths: $out" >&2; return 1; }
  [ ! -s "$log_file" ] || { echo "FAIL missing paths made network calls" >&2; return 1; }
  echo "ok   save with no existing paths skips cleanly"

  # 11. Save refuses absolute paths without -C.
  : > "$log_file"
  out=$(env "${auth_env[@]}" "$self" save abs-v1 "$td/src_dir" 2>&1)
  [[ "$out" == *"refusing absolute save path"* ]] || { echo "FAIL abs path guard: $out" >&2; return 1; }
  [ ! -s "$log_file" ] || { echo "FAIL abs path made network calls" >&2; return 1; }
  echo "ok   save refuses absolute paths without -C"

  # 12. exists returns 0 on 200, 1 on 404, 3 on disabled/invalid/HTTP 500.
  local rc=0
  env "${auth_env[@]}" "$self" exists key-v1-abc 2>/dev/null || rc=$?
  [ "$rc" -eq 0 ] || { echo "FAIL exists hit: rc=$rc" >&2; return 1; }
  rc=0
  env "${auth_env[@]}" "$self" exists does-not-exist-v1 2>/dev/null || rc=$?
  [ "$rc" -eq 1 ] || { echo "FAIL exists miss: rc=$rc" >&2; return 1; }
  rc=0
  env "${auth_env[@]}" TEST_FAIL_HTTP=500 "$self" exists key-v1-abc 2>/dev/null || rc=$?
  [ "$rc" -eq 3 ] || { echo "FAIL exists HTTP 500: rc=$rc" >&2; return 1; }
  rc=0
  env "${run_env[@]}" BK_AZURE_CLIENT_ID="" BK_CACHE_CONTAINER_URL="https://example.invalid/c" \
    "$self" exists key-v1-abc 2>/dev/null || rc=$?
  [ "$rc" -eq 3 ] || { echo "FAIL exists disabled: rc=$rc" >&2; return 1; }
  echo "ok   exists returns 0/1/3 for hit/miss/unavailable"

  # 13. Cached Entra token is reused across calls without repeating OIDC exchange,
  #     and refreshes when expired.
  : > "$log_file"
  env "${auth_env[@]}" "$self" exists key-v1-abc 2>/dev/null
  if grep -q "oauth2/v2.0/token" "$log_file"; then
    echo "FAIL cached token was not reused" >&2
    return 1
  fi
  printf '1\tstale-token\n' > "$td/token-cache"
  : > "$log_file"
  env "${auth_env[@]}" "$self" exists key-v1-abc 2>/dev/null
  if ! grep -q "oauth2/v2.0/token" "$log_file"; then
    echo "FAIL expired token did not refresh" >&2
    return 1
  fi
  echo "ok   bearer token cache reuses valid token and refreshes when expired"

  # 14. zstd codec save/restore and seamless .tar.gz fallback when zstd is installed.
  if command -v zstd >/dev/null 2>&1; then
    local zstd_env=(
      "${run_env[@]}"
      "BK_AZURE_CLIENT_ID=test-client-id"
      "BK_CACHE_CONTAINER_URL=https://mistralaibkcacheswe.blob.core.windows.net/test"
      "BK_CACHE_TOKEN_FILE=${td}/token-cache"
      "BK_CACHE_CODEC=zstd"
    )
    env "${zstd_env[@]}" "$self" save zst-v1 -C "$td/src_dir" . 2>/dev/null
    [ -f "$store/zst-v1.tar.zst" ] || { echo "FAIL zstd save did not upload .tar.zst" >&2; return 1; }
    env "${zstd_env[@]}" "$self" restore zst-v1 "$td/zst_restored" 2>/dev/null
    [ "$(cat "$td/zst_restored/sub/data.txt")" = "hello-cache" ] || { echo "FAIL zstd restore content" >&2; return 1; }
    # Exact-key fallback from .tar.zst miss to existing legacy .tar.gz blob:
    env "${zstd_env[@]}" "$self" restore key-v1-abc "$td/zst_legacy" 2>/dev/null
    [ "$(cat "$td/zst_legacy/sub/data.txt")" = "hello-cache" ] || { echo "FAIL zstd->gz fallback restore" >&2; return 1; }
    env "${zstd_env[@]}" "$self" exists key-v1-abc 2>/dev/null || { echo "FAIL zstd exists legacy gz" >&2; return 1; }
    echo "ok   zstd codec save/restore + transparent legacy .tar.gz fallback"
  else
    echo "ok   zstd codec fallback skipped (zstd binary not installed)"
  fi

  echo "ci_bk_cache.sh --selftest: all passed"
}

case "${1:-}" in
  restore)
    shift
    cmd_restore "$@"
    ;;
  save)
    shift
    cmd_save "$@"
    ;;
  exists)
    shift
    cmd_exists "$@"
    ;;
  --selftest)
    cmd_selftest
    ;;
  *)
    echo "usage: $0 {restore <key> <dest_dir> [--fallback-prefix <prefix>] | save <key> [-C <dir>] <path>... | exists <key> | --selftest}" >&2
    exit 2
    ;;
esac

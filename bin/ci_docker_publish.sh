#!/bin/bash
#
# ci_docker_publish.sh — multi-arch CI Docker image publisher for Buildkite
# (`skip-docker-publish`). Runs buildx bake (push-by-digest), imagetools merge
# + attestation verification, and mutable-tag (`:latest`, `:core`) rollback
# retagging.
#
# Usage:
#   bin/ci_docker_publish.sh build-arch [--target <target>[:<tag>] ... --image <repo>] <arch> <platform> <meta_out_json>
#   bin/ci_docker_publish.sh merge [--expected-platforms N] [--version-tag TAG] <meta_dir>
#   bin/ci_docker_publish.sh retag-latest [--expected-platforms N] [--tag TAG] <image_repo> <source_tag_or_digest>

set -euo pipefail

_validate_tag() {
  local label="$1" val="$2"
  if [[ ! "$val" =~ ^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$ ]]; then
    echo "ERROR: invalid ${label}: '$val'" >&2
    exit 2
  fi
}

_versioned_tag() {
  local tag="$1" version_tag="$2"
  if [ "$tag" = "latest" ]; then
    printf '%s\n' "$version_tag"
  else
    printf '%s-%s\n' "$tag" "$version_tag"
  fi
}

cmd_build_arch() {
  local image_repo=""
  local -a requested_targets=()
  while [ "$#" -gt 0 ]; do
    case "$1" in
      --target)
        [ "$#" -ge 2 ] || { echo "usage: $0 build-arch [--target <target>[:<tag>] ... --image <repo>] <arch> <platform> <meta_out_json>" >&2; exit 2; }
        requested_targets+=("$2")
        shift 2
        ;;
      --image)
        [ "$#" -ge 2 ] || { echo "usage: $0 build-arch [--target <target>[:<tag>] ... --image <repo>] <arch> <platform> <meta_out_json>" >&2; exit 2; }
        image_repo="$2"
        shift 2
        ;;
      -*)
        echo "usage: $0 build-arch [--target <target>[:<tag>] ... --image <repo>] <arch> <platform> <meta_out_json>" >&2
        exit 2
        ;;
      *)
        break
        ;;
    esac
  done
  if [ "$#" -ne 3 ]; then
    echo "usage: $0 build-arch [--target <target>[:<tag>] ... --image <repo>] <arch> <platform> <meta_out_json>" >&2
    exit 2
  fi
  if { [ "${#requested_targets[@]}" -gt 0 ] && [ -z "$image_repo" ]; } ||
     { [ "${#requested_targets[@]}" -eq 0 ] && [ -n "$image_repo" ]; }; then
    echo "ERROR: --target and --image must be provided together" >&2
    exit 2
  fi
  local arch="$1" platform="$2" meta_out="$3"
  local raw_meta bake_plan expected count
  raw_meta=$(mktemp)
  trap 'echo "=== Disk space after build ($arch) ==="; df -h / || true; rm -f "$raw_meta"' RETURN

  local -a bake_targets=()
  local -a target_specs=()
  if [ "${#requested_targets[@]}" -gt 0 ]; then
    local spec t tag existing ex_t ex_repo ex_tag
    for spec in "${requested_targets[@]}"; do
      if [[ "$spec" == *:* ]]; then
        t="${spec%%:*}"
        tag="${spec#*:}"
      else
        t="$spec"
        tag="latest"
      fi
      if [ -z "$t" ] || [[ "$t" == *:* ]] || [[ "$tag" == *:* ]]; then
        echo "ERROR: invalid --target specification '$spec' (expected <target> or <target>:<tag>)" >&2
        exit 2
      fi
      _validate_tag "target tag" "$tag"
      for existing in "${target_specs[@]+"${target_specs[@]}"}"; do
        IFS=$'\t' read -r ex_t ex_repo ex_tag <<< "$existing"
        if [ "$ex_t" = "$t" ]; then
          echo "ERROR: duplicate --target '$t'" >&2
          exit 2
        fi
        if [ "$ex_repo" = "$image_repo" ] && [ "$ex_tag" = "$tag" ]; then
          echo "ERROR: duplicate destination tag '${image_repo}:${tag}'" >&2
          exit 2
        fi
      done
      bake_targets+=("$t")
      target_specs+=("${t}"$'\t'"${image_repo}"$'\t'"${tag}")
    done

    bake_plan=$(docker buildx bake -f docker-bake.hcl --print "${bake_targets[@]}")
    for t in "${bake_targets[@]}"; do
      if ! jq -e --arg t "$t" '.target | has($t)' <<< "$bake_plan" >/dev/null; then
        echo "ERROR: target '$t' not found in docker-bake.hcl" >&2
        exit 1
      fi
    done
    expected="${#target_specs[@]}"
  else
    # Each runner pushes by digest, which needs a name with no tag, so replace
    # each target's `skiplabs/foo:latest` with a bare repository. Derived from
    # the bake "ci" group rather than listed here, so this script cannot
    # disagree with docker-bake.hcl about what we publish.
    bake_targets=("ci")
    bake_plan=$(docker buildx bake -f docker-bake.hcl --print "${bake_targets[@]}")
    expected=$(jq '.group.ci.targets | length' <<< "$bake_plan")
    local line
    while IFS= read -r line; do
      [ -n "$line" ] && target_specs+=("$line")
    done < <(
      jq -r '.group.ci.targets[] as $t
             | .target[$t].tags[0]
             | sub(":.*$"; "")
             | "\($t)\tdocker.io/\(.)\tlatest"' <<< "$bake_plan"
    )
    if [ "${#target_specs[@]}" -ne "$expected" ] || [ "$expected" -eq 0 ]; then
      echo "ERROR: resolved ${#target_specs[@]} target repo(s), expected $expected" >&2
      exit 1
    fi
  fi

  echo "=== Disk space before build ($arch) ==="
  df -h /

  local bake_args=(
    -f ./docker-bake.hcl
    --pull
    --metadata-file "$raw_meta"
    --set "*.platform=$platform"
    --set "*.output=type=image,push-by-digest=true,name-canonical=true,push=true"
  )

  # Scope attestations and inline registry cache to the pushed targets only:
  # - Per-target attestations prevent BuildKit from running syft SBOM scans
  #   on internal cacheonly helper targets (stage0-objs, skip-base,
  #   skiplang-toolchain, skdb-builder).
  # - Inline cache embeds cache metadata directly into each pushed image
  #   config (no extra registry tags) so Buildkite reuses unchanged base/tool
  #   layers from its published mutable tag (and :latest as fallback for new
  #   sub-image tags like :core on their very first publish).
  local entry t repo tag target_tags_json='{}'
  for entry in "${target_specs[@]}"; do
    IFS=$'\t' read -r t repo tag <<< "$entry"
    target_tags_json=$(
      jq -n --argjson acc "$target_tags_json" --arg t "$t" --arg tag "$tag" \
        '$acc + {($t): $tag}'
    )
    bake_args+=(
      --set "$t.tags=$repo"
      --set "$t.attest=type=provenance,mode=max"
      --set "$t.attest=type=sbom"
      --set "$t.cache-from=type=registry,ref=$repo:$tag"
    )
    if [ "$tag" != "latest" ]; then
      bake_args+=(
        --set "$t.cache-from=type=registry,ref=$repo:latest"
      )
    fi
    bake_args+=(
      --set "$t.cache-to=type=inline"
    )
  done

  # Seed internal cacheonly helper targets from the published :latest image
  # whose final layers contain their base stages.
  if [ -n "$image_repo" ]; then
    for t in stage0-objs skip-base skiplang-toolchain skdb-builder; do
      if jq -e --arg t "$t" '.target | has($t)' <<< "$bake_plan" >/dev/null; then
        bake_args+=(
          --set "$t.cache-from=type=registry,ref=$image_repo:latest"
        )
      fi
    done
  fi

  docker buildx bake "${bake_args[@]}" "${bake_targets[@]}"

  mkdir -p "$(dirname "$meta_out")"
  # Two things in the metadata are not pushed images and must not be counted:
  # buildx.build.warnings (not an object) and targets reached only as a named
  # context dependency (no containerimage.digest).
  jq --argjson target_tags "$target_tags_json" \
    '[to_entries[]
      | select(.value | type == "object"
               and has("containerimage.digest"))
      | {image: .value["image.name"],
         tag: ($target_tags[.key] // error("unexpected bake target in metadata: " + .key)),
         digest: .value["containerimage.digest"]}]' \
    "$raw_meta" > "$meta_out"
  cat "$meta_out"

  count=$(jq 'length' "$meta_out")
  if [ "$count" -ne "$expected" ]; then
    echo "ERROR: pushed $count image(s) for $arch, expected $expected" >&2
    exit 1
  fi
}

cmd_merge() {
  local expected_platforms="" version_tag="" version_tag_set=false
  while [ "$#" -gt 0 ]; do
    case "$1" in
      --expected-platforms)
        [ "$#" -ge 2 ] || { echo "usage: $0 merge [--expected-platforms N] [--version-tag TAG] <meta_dir>" >&2; exit 2; }
        expected_platforms="$2"
        shift 2
        ;;
      --version-tag)
        [ "$#" -ge 2 ] || { echo "usage: $0 merge [--expected-platforms N] [--version-tag TAG] <meta_dir>" >&2; exit 2; }
        version_tag="$2"
        version_tag_set=true
        shift 2
        ;;
      -*)
        echo "usage: $0 merge [--expected-platforms N] [--version-tag TAG] <meta_dir>" >&2
        exit 2
        ;;
      *)
        break
        ;;
    esac
  done
  if [ "$#" -ne 1 ]; then
    echo "usage: $0 merge [--expected-platforms N] [--version-tag TAG] <meta_dir>" >&2
    exit 2
  fi
  if [ "$version_tag_set" = false ] && git rev-parse --verify HEAD >/dev/null 2>&1; then
    local commit_date commit_sha
    commit_date=$(TZ=UTC0 git show -s --format='%cd' --date=format-local:'%Y%m%d' HEAD)
    commit_sha=$(git rev-parse --short=12 HEAD)
    version_tag="${commit_date}-${commit_sha}"
  fi
  if [ -n "$version_tag" ]; then
    _validate_tag "version tag" "$version_tag"
    echo "Publishing multi-arch tags (version suffix: $version_tag)"
  fi
  local meta_dir="$1"
  local images_json work_dir
  images_json=$(mktemp)
  work_dir=$(mktemp -d)
  trap 'rm -rf "$images_json" "$work_dir"' RETURN

  shopt -s nullglob
  local files=("$meta_dir"/*.json)
  local platforms=${#files[@]}
  if [ "$platforms" -eq 0 ]; then
    echo "ERROR: no build metadata JSON files found in $meta_dir" >&2
    exit 1
  fi
  if [ -n "$expected_platforms" ] && [ "$platforms" -ne "$expected_platforms" ]; then
    echo "ERROR: found $platforms build metadata file(s) in $meta_dir, expected $expected_platforms" >&2
    exit 1
  fi

  jq -s 'add
         | map(. + {tag: (.tag // "latest")})
         | group_by([.image, .tag])
         | map({image: .[0].image, tag: .[0].tag, digests: map(.digest)})' \
    "${files[@]}" > "$images_json"
  cat "$images_json"

  if [ "$(jq 'length' "$images_json")" -eq 0 ]; then
    echo "ERROR: no pushed image metadata entries found in $meta_dir" >&2
    exit 1
  fi

  # Check every (image, tag) before publishing any of them. Interleaving the
  # two would let a tag that sorts early get updated before a later one fails,
  # which is the split-state this is meant to prevent.
  local image tag digests ver_tag
  while IFS=$'\t' read -r image tag digests; do
    _validate_tag "image tag" "$tag"
    if [ -n "$version_tag" ]; then
      ver_tag=$(_versioned_tag "$tag" "$version_tag")
      _validate_tag "versioned tag" "$ver_tag"
    fi
    read -r -a refs <<< "$digests"
    if [ "${#refs[@]}" -ne "$platforms" ]; then
      echo "ERROR: ${image}:${tag} has ${#refs[@]} digest(s), expected $platforms" >&2
      exit 1
    fi
  done < <(jq -r '.[] | "\(.image)\t\(.tag)\t\(.digests | join(" "))"' "$images_json")

  # Each (image, tag) pair writes distinct registry tags, so create all
  # multi-arch tags concurrently and replay logs in deterministic order.
  local -a create_pids=()
  local idx=0
  while IFS=$'\t' read -r image tag digests; do
    read -r -a refs <<< "$digests"
    local args=() d
    for d in "${refs[@]}"; do
      args+=("$image@$d")
    done
    local tag_args=(-t "$image:$tag")
    if [ -n "$version_tag" ]; then
      ver_tag=$(_versioned_tag "$tag" "$version_tag")
      tag_args+=(-t "$image:$ver_tag")
    fi
    (
      docker buildx imagetools create "${tag_args[@]}" "${args[@]}"
    ) >"$work_dir/create-$idx.log" 2>&1 &
    create_pids+=("$!")
    idx=$((idx + 1))
  done < <(jq -r '.[] | "\(.image)\t\(.tag)\t\(.digests | join(" "))"' "$images_json")

  local status=0 i
  for i in "${!create_pids[@]}"; do
    if ! wait "${create_pids[$i]}"; then
      status=1
    fi
    cat "$work_dir/create-$i.log"
  done
  if [ "$status" -ne 0 ]; then
    exit 1
  fi

  # Verify attestations survived the merge concurrently: each platform
  # contributes its image manifest plus an attestation manifest.
  local expected_manifests=$((platforms * 2))
  local -a inspect_pids=()
  idx=0
  while IFS=$'\t' read -r image tag; do
    (
      set -euo pipefail
      raw=$(docker buildx imagetools inspect "$image:$tag" --raw)
      total=$(jq '.manifests | length' <<< "$raw")
      attested=$(jq '[.manifests[]
                      | select(.annotations["vnd.docker.reference.type"]
                               == "attestation-manifest")] | length' <<< "$raw")
      echo "$image:$tag: $total manifest(s), $attested attestation(s)"
      if [ "$total" -ne "$expected_manifests" ] || [ "$attested" -ne "$platforms" ]; then
        echo "ERROR: $image:$tag: expected $expected_manifests manifests and $platforms attestations" >&2
        exit 1
      fi
      if [ -n "$version_tag" ]; then
        ver_tag=$(_versioned_tag "$tag" "$version_tag")
        raw_ver=$(docker buildx imagetools inspect "$image:$ver_tag" --raw)
        if [ "$raw_ver" != "$raw" ]; then
          echo "ERROR: $image:$ver_tag manifest differs from $image:$tag" >&2
          exit 1
        fi
      fi
    ) >"$work_dir/inspect-$idx.log" 2>&1 &
    inspect_pids+=("$!")
    idx=$((idx + 1))
  done < <(jq -r '.[] | "\(.image)\t\(.tag)"' "$images_json")

  status=0
  for i in "${!inspect_pids[@]}"; do
    if ! wait "${inspect_pids[$i]}"; then
      status=1
    fi
    cat "$work_dir/inspect-$i.log"
  done
  if [ "$status" -ne 0 ]; then
    exit 1
  fi
}

cmd_retag_latest() {
  local expected_platforms=2 target_tag="latest"
  while [ "$#" -gt 0 ]; do
    case "$1" in
      --expected-platforms)
        [ "$#" -ge 2 ] || { echo "usage: $0 retag-latest [--expected-platforms N] [--tag TAG] <image_repo> <source_tag_or_digest>" >&2; exit 2; }
        expected_platforms="$2"
        shift 2
        ;;
      --tag)
        [ "$#" -ge 2 ] || { echo "usage: $0 retag-latest [--expected-platforms N] [--tag TAG] <image_repo> <source_tag_or_digest>" >&2; exit 2; }
        target_tag="$2"
        shift 2
        ;;
      -*)
        echo "usage: $0 retag-latest [--expected-platforms N] [--tag TAG] <image_repo> <source_tag_or_digest>" >&2
        exit 2
        ;;
      *)
        break
        ;;
    esac
  done
  if [ "$#" -ne 2 ]; then
    echo "usage: $0 retag-latest [--expected-platforms N] [--tag TAG] <image_repo> <source_tag_or_digest>" >&2
    exit 2
  fi
  _validate_tag "target tag" "$target_tag"
  local image="$1" source="$2" src_ref=""
  if [[ "$source" =~ ^sha256:[0-9a-f]{64}$ ]]; then
    src_ref="${image}@${source}"
  elif [[ "$source" != "$target_tag" && "$source" =~ ^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$ ]]; then
    src_ref="${image}:${source}"
  else
    echo "ERROR: invalid source tag or sha256 digest (and cannot equal '${target_tag}'): '$source'" >&2
    exit 2
  fi
  if ! [[ "$expected_platforms" =~ ^[1-9][0-9]*$ ]]; then
    echo "ERROR: --expected-platforms must be a positive integer (got '$expected_platforms')" >&2
    exit 2
  fi

  local expected_manifests=$((expected_platforms * 2))
  local raw total attested raw_target
  raw=$(docker buildx imagetools inspect "$src_ref" --raw)
  total=$(jq '.manifests | length' <<< "$raw")
  attested=$(jq '[.manifests[]
                  | select(.annotations["vnd.docker.reference.type"]
                           == "attestation-manifest")] | length' <<< "$raw")
  echo "Source $src_ref: $total manifest(s), $attested attestation(s)"
  if [ "$total" -ne "$expected_manifests" ] || [ "$attested" -ne "$expected_platforms" ]; then
    echo "ERROR: $src_ref: expected $expected_manifests manifests and $expected_platforms attestations" >&2
    exit 1
  fi

  echo "Retagging ${image}:${target_tag} -> ${src_ref}"
  docker buildx imagetools create -t "${image}:${target_tag}" "$src_ref"

  raw_target=$(docker buildx imagetools inspect "${image}:${target_tag}" --raw)
  if [ "$raw_target" != "$raw" ]; then
    echo "ERROR: ${image}:${target_tag} manifest differs from ${src_ref} after retag" >&2
    exit 1
  fi
  echo "Verified ${image}:${target_tag} matches ${src_ref}"
}

case "${1:-}" in
  build-arch) shift; cmd_build_arch "$@" ;;
  merge) shift; cmd_merge "$@" ;;
  retag-latest) shift; cmd_retag_latest "$@" ;;
  *)
    echo "usage: $0 {build-arch [--target <target>[:<tag>] ... --image <repo>] <arch> <platform> <meta_out_json>|merge [--expected-platforms N] [--version-tag TAG] <meta_dir>|retag-latest [--expected-platforms N] [--tag TAG] <image_repo> <source_tag_or_digest>}" >&2
    exit 2
    ;;
esac

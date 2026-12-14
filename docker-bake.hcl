# Docker image build definitions.
#
# Usage:
#   docker buildx bake [--push] [TARGET...]
#
# Override variables from the command line:
#   docker buildx bake --set '*.platform=linux/amd64,linux/arm64' --push
#
# BuildKit automatically parallelizes independent targets and deduplicates
# shared layers (e.g. skiplang and skip share the same Dockerfile).

# ---------------------------------------------------------------------------
# Groups
# ---------------------------------------------------------------------------

group "default" {
  targets = [
    "skiplang", "skiplang-bin-builder", "skip",
    "ci-image", "skdb", "skdb-dev-server",
  ]
}

# The set of images published to Docker Hub, and the single source of truth for
# what both bin/release_docker_ci_images.sh and .github/workflows/docker-publish.yml
# publish. bin/check_ci_images.sh asserts that every skiplabs/ image CircleCI
# pulls appears here.
#
# Mostly toolchain images: their final stages contain compiled binaries and apt
# packages but no repo source, so any commit on main can rebuild them and
# republishing is not a release.
#
# skdb-dev-server is the exception. It bakes in source, so publishing it from
# main IS a release of main, and its :latest tracks main rather than the last
# tagged release. That is deliberate: left manual it went a year without a
# rebuild and rotted to 1 critical / 18 high (#1363), and it is the only one of
# these images that users actually run. A stale :latest is the worse failure.
# Release-semantic tags (e.g. skdb-dev-server:quickstart) stay manual, via
# bin/release_docker_skdb_dev_server.sh.
#
# skdb-builder is absent from the group but still gets rebuilt here as a
# link-only dependency of skdb-dev-server: bake forces such targets to
# output=cacheonly, so the skdb binary is built fresh directly on skiplang and
# consumed without assembling or pushing skiplabs/skdb. Publishing
# skiplabs/skdb itself stays manual.
#
# skiplang-bin-builder is published but never pulled by CI, which is why this
# list cannot be derived from .circleci/ -- and why it went a year without a
# rebuild (#1338).
group "ci" {
  targets = [
    "skiplang", "skiplang-bin-builder", "skip", "ci-image", "skdb-base", "skdb-dev-server",
  ]
}

group "local" {
  targets = [
    "skiplang", "skiplang-bin-builder", "skip",
    "ci-image", "skdb-base", "skdb", "server-core", "skdb-dev-server",
  ]
}

# ---------------------------------------------------------------------------
# Targets
# ---------------------------------------------------------------------------

# Precompiled bootstrap LLVM IR objects (pure ELF relocatable .o files,
# independent of glibc). Built once on Debian bookworm (faster base apt
# install) and shared with the Ubuntu root Dockerfile via named context.
target "stage0-objs" {
  dockerfile = "skiplang/Dockerfile"
  target     = "stage0-objs-export"
}

# Compiled stage0 toolchain binaries and libraries only (scratch stage),
# copied on top of skiplang-base, skip-base, and skdb-base via COPY --link
# so heavy apt/npm/Java/Playwright layers stay below and remain cached across
# prelude/bootstrap changes.
target "skiplang-toolchain" {
  dockerfile = "Dockerfile"
  target     = "skiplang-toolchain"
  contexts   = { "stage0-objs" = "target:stage0-objs" }
}

# Root Dockerfile — Node/Docker/Python tools layer without the stage0 binaries.
target "skip-base" {
  dockerfile = "Dockerfile"
  target     = "skip-base"
}

# Root Dockerfile — skiplang target (compiler only)
target "skiplang" {
  dockerfile = "Dockerfile"
  target     = "skiplang"
  tags       = ["skiplabs/skiplang:latest"]
  contexts   = { "stage0-objs" = "target:stage0-objs" }
}

# Separate Dockerfile for the bin-builder image (debian-based)
target "skiplang-bin-builder" {
  dockerfile = "skiplang/Dockerfile"
  tags       = ["skiplabs/skiplang-bin-builder:latest"]
}

# Root Dockerfile — full build (skip-base + COPY --link skiplang-toolchain)
target "skip" {
  dockerfile = "Dockerfile"
  target     = "skip"
  tags       = ["skiplabs/skip:latest"]
  contexts   = { "stage0-objs" = "target:stage0-objs" }
}

# Unified CI image (`skiplabs/ci:latest`) — all toolchain, runtime, Node,
# Docker CLI, Python, Java/Gradle, Bun, and Playwright OS dependencies in one
# image so CI jobs (and mirrors) only track a single `skiplabs/*` image.
# Named `ci-image` rather than `ci` to avoid colliding with `group "ci"`.
target "ci-image" {
  inherits = ["skdb-base"]
  tags     = ["skiplabs/ci:latest"]
}

# sql/Dockerfile — base target (tools only, no source).
# Built on skip-base (without stage0 binaries) with skiplang-toolchain copied
# on top via COPY --link so the ~600 MB Java/Bun/Playwright/Gradle layer builds
# in parallel with bootstrap and stays cached across toolchain rebuilds.
target "skdb-base" {
  dockerfile = "sql/Dockerfile"
  target     = "base"
  tags       = ["skiplabs/skdb-base:latest"]
  args       = { SKIP_BASE_IMAGE = "skiplabs/skip-base" }
  contexts = {
    "skiplabs/skip-base" = "target:skip-base"
    "skiplang-toolchain" = "target:skiplang-toolchain"
  }
}

# sql/Dockerfile — compiled skdb binary + init.sql built directly on skiplang
# (no wait on skdb-base's Java/Bun/Playwright/Gradle layer).
target "skdb-builder" {
  dockerfile = "sql/Dockerfile"
  target     = "skdb-builder"
  contexts   = { "skiplabs/skiplang" = "target:skiplang" }
}

# sql/Dockerfile — full build (skdb-base + COPY --link skdb-builder artifacts)
target "skdb" {
  dockerfile = "sql/Dockerfile"
  tags       = ["skiplabs/skdb:latest"]
  args       = { SKIP_BASE_IMAGE = "skiplabs/skip-base" }
  contexts = {
    "skiplabs/skip-base" = "target:skip-base"
    "skiplang-toolchain" = "target:skiplang-toolchain"
    "skiplabs/skiplang"  = "target:skiplang"
  }
}

# Standalone Gradle build — not published, local/prod only
target "server-core" {
  dockerfile = "sql/server/core/Dockerfile"
  tags       = ["skiplabs/server-core:latest"]
}

# Multi-stage: copies artifacts from skdb-builder + builds Gradle jar
target "skdb-dev-server" {
  dockerfile = "sql/server/dev/Dockerfile"
  tags       = ["skiplabs/skdb-dev-server:latest"]
  contexts   = { "skiplabs/skdb" = "target:skdb-builder" }
}

# Native shared library for Skip runtime (opt-in, not in any group)
target "skipruntime" {
  dockerfile = "skipruntime-ts/Dockerfile"
  contexts   = { "skiplabs/skiplang-bin-builder" = "target:skiplang-bin-builder" }
}

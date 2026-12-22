ARG STAGE=0

FROM ubuntu:24.04 AS skiplang-base

ARG TARGETARCH

ENV DEBIAN_FRONTEND=noninteractive
RUN --mount=type=bind,source=./bin/apt-install.sh,target=/tmp/apt-install.sh \
    --mount=type=bind,source=./bin/llvm-snapshot.gpg.key,target=/tmp/llvm-snapshot.gpg.key \
    --mount=type=cache,id=apt-cache-$TARGETARCH,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,id=apt-lists-$TARGETARCH,target=/var/lib/apt/lists,sharing=locked \
    /tmp/apt-install.sh skiplang-build-deps

ENV CC=clang
ENV CXX=clang++

# Override at build time with --build-arg SKIP_CAPACITY=<value> to fit the
# build host's memory budget. Empty (the default) preserves the runtime's
# own default: a small initial mapping that grows on demand up to 64 GiB.
ARG SKIP_CAPACITY=
ENV SKIP_CAPACITY=$SKIP_CAPACITY

# Fallback empty /objs directory for standalone `docker build .` without bake.
# docker-bake.hcl overrides the `stage0-objs` named context with
# `target:stage0-objs` (from skiplang/Dockerfile) so bootstrap/*.ll.gz is
# compiled once instead of twice.
FROM skiplang-base AS stage0-objs
RUN mkdir -p /objs

FROM skiplang-base AS bootstrap-0

COPY ./skiplang/compiler/Makefile /work/compiler/Makefile
COPY ./skiplang/compiler/bootstrap /work/compiler/bootstrap
COPY --from=stage0-objs /objs/ /work/compiler/build/

WORKDIR /work/compiler
# When precompiled .o files came from the stage0-objs context, bump their mtime
# past bootstrap/*.ll.gz so make skips recompiling them; on standalone builds
# without bake, /objs is empty and make compiles them here.
RUN touch build/*.o 2>/dev/null || true; make stage0-objs && rm -f build/*.ll

# Build the Ubuntu C runtime and libbacktrace before copying prelude/src so
# Skip-only prelude edits reuse the compiled C runtime layer.
COPY ./skiplang/prelude/Makefile /work/prelude/Makefile
COPY ./skiplang/prelude/libbacktrace /work/prelude/libbacktrace
COPY ./skiplang/prelude/preamble /work/prelude/preamble
COPY ./skiplang/prelude/runtime /work/prelude/runtime
RUN make build/libskip_runtime64.a build/libbacktrace.a

COPY ./skiplang/prelude/src /work/prelude/src
RUN make STAGE=0

FROM bootstrap-0 AS bootstrap-1

COPY ./skiplang /work
RUN touch build/*.o && make STAGE=1

FROM bootstrap-${STAGE} AS bootstrap

FROM scratch AS skiplang-toolchain

ARG STAGE=0
COPY --from=bootstrap /work/compiler/stage${STAGE}/bin/ /usr/bin/
COPY --from=bootstrap /work/compiler/stage${STAGE}/lib/ /usr/lib/

FROM skiplang-base AS skiplang

COPY --link --from=skiplang-toolchain /usr/bin/ /usr/bin/
COPY --link --from=skiplang-toolchain /usr/lib/ /usr/lib/

# Install skip's Node/Docker/Python tooling on skiplang-base (before copying
# the frequently-changing stage0 binaries) so this layer builds in parallel
# with bootstrap, stays cached across prelude/bootstrap edits, and is never
# re-pushed to Docker Hub or re-pulled by CI when only the toolchain changes.
FROM skiplang-base AS skip-base

ARG TARGETARCH

RUN --mount=type=bind,source=./bin/apt-install.sh,target=/tmp/apt-install.sh \
    --mount=type=bind,source=./requirements-dev.txt,target=/tmp/requirements-dev.txt \
    --mount=type=cache,id=apt-cache-$TARGETARCH,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,id=apt-lists-$TARGETARCH,target=/var/lib/apt/lists,sharing=locked \
    --mount=type=cache,target=/root/.npm,sharing=locked \
    --mount=type=cache,target=/root/.cache/pip,sharing=locked \
    /tmp/apt-install.sh skipruntime-deps other-CI-tools other-dev-tools

# Pre-install pinned JS/TS CI tools so fast-checks and check-ts avoid per-run
# npm/npx downloads while automatically falling back if package.json or
# ci_check_ts_matrix.sh bumps a version.
RUN --mount=type=cache,target=/root/.npm,sharing=locked \
    npm install -g --ignore-scripts --no-audit --no-fund prettier@3.4.1 && \
    mkdir -p /opt/ts-matrix/5.8 /opt/ts-matrix/6.0 /opt/ts-matrix/7.0 && \
    npm install --prefix=/opt/ts-matrix/5.8 --no-save --ignore-scripts --no-audit --no-fund typescript@5.8.3 && \
    npm install --prefix=/opt/ts-matrix/6.0 --no-save --ignore-scripts --no-audit --no-fund typescript@6.0.3 && \
    npm install --prefix=/opt/ts-matrix/7.0 --no-save --ignore-scripts --no-audit --no-fund typescript@7.0.2

# Pre-install the pinned tree-sitter CLI binary from GitHub Releases with
# SHA256 verification (avoiding npm lifecycle scripts) so tree-sitter-skip
# skips per-run `npm install` while falling back if package.json bumps.
# To update the pins: ./bin/update_docker_checksums.sh --apply
ARG TREE_SITTER_AMD64_SHA256=7ed56d152c52437397b9fcaa43cf341f49933cecc1ca291843f0d347c6e2cb3a
ARG TREE_SITTER_ARM64_SHA256=34fcc5c4fa7bdd2058a2a45a03b6eb9a49b03a93b6d52ec750f99b1516d98d33
RUN set -e; \
    case "$TARGETARCH" in \
      amd64) ts_arch=x64; ts_sha="${TREE_SITTER_AMD64_SHA256}" ;; \
      arm64) ts_arch=arm64; ts_sha="${TREE_SITTER_ARM64_SHA256}" ;; \
      *) echo "Unsupported TARGETARCH: $TARGETARCH" >&2; exit 1 ;; \
    esac; \
    wget -q --tries=3 \
      "https://github.com/tree-sitter/tree-sitter/releases/download/v0.27.2/tree-sitter-linux-${ts_arch}.gz" \
      -O /tmp/tree-sitter.gz; \
    echo "${ts_sha}  /tmp/tree-sitter.gz" | sha256sum -c -; \
    gunzip -c /tmp/tree-sitter.gz > /usr/local/bin/tree-sitter; \
    chmod +x /usr/local/bin/tree-sitter; \
    rm -f /tmp/tree-sitter.gz

# Pre-bake a bare mirror of the public libbacktrace submodule (~2.5 MiB) so
# Buildkite's 24 libbacktrace submodule checkouts reuse local git objects via
# `--reference /opt/git-mirrors/libbacktrace.git` instead of re-fetching from
# GitHub on every pod.
RUN mkdir -p /opt/git-mirrors && \
    git clone --bare https://github.com/ianlancetaylor/libbacktrace.git \
      /opt/git-mirrors/libbacktrace.git

# Pre-create /workspace so sandboxed harnesses (e.g. Harbor separate verifiers)
# can enter workdir = "/workspace" without a wrapper image.
RUN mkdir -p /workspace

FROM skip-base AS skip

COPY --link --from=skiplang-toolchain /usr/bin/ /usr/bin/
COPY --link --from=skiplang-toolchain /usr/lib/ /usr/lib/

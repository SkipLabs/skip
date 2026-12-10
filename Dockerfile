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

FROM skip-base AS skip

COPY --link --from=skiplang-toolchain /usr/bin/ /usr/bin/
COPY --link --from=skiplang-toolchain /usr/lib/ /usr/lib/

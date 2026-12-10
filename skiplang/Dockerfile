# skiplabs/skiplang-bin-builder
# Dockerfile to build skiplang toolchain to build binary releases

# aim to start from an image with a version of glibc that is as widely
# compatible as possible while still receiving security updates
#
# Keep the codename at bookworm: it sets the glibc floor (2.36) for the
# libskipruntime.so binary releases built from this image, and bumping it
# would drop support for Debian 12 / Ubuntu 22.04 / RHEL 9 users. Only the
# date pin should be refreshed, which picks up security updates while
# leaving glibc at 2.36.
FROM debian:bookworm-20260713-slim AS base

ARG LLVM_VERSION=20
ARG TARGETARCH

# Install LLVM via apt repository, signed by the LLVM key committed at
# bin/llvm-snapshot.gpg.key (see bin/apt-install.sh for why it is not
# downloaded). Retries match bin/apt-install.sh.
# Use a bookworm-scoped cache mount ID so this Debian apt step never shares
# (or blocks on) the Ubuntu noble apt cache lock used by the root Dockerfile.
RUN --mount=type=bind,source=./bin/llvm-snapshot.gpg.key,target=/tmp/llvm-snapshot.gpg.key \
    --mount=type=cache,id=apt-cache-bookworm-$TARGETARCH,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,id=apt-lists-bookworm-$TARGETARCH,target=/var/lib/apt/lists,sharing=locked \
    echo 'Acquire::Retries "3";' > /etc/apt/apt.conf.d/80-retries && \
    apt-get update --quiet && \
    apt-get install --quiet --yes --no-install-recommends ca-certificates make && \
    install -D -m 0644 /tmp/llvm-snapshot.gpg.key /etc/apt/keyrings/llvm.asc && \
    echo "deb [signed-by=/etc/apt/keyrings/llvm.asc] https://apt.llvm.org/bookworm/ llvm-toolchain-bookworm-${LLVM_VERSION} main" > /etc/apt/sources.list.d/llvm.list && \
    apt-get update --quiet && \
    apt-get install --quiet --yes --no-install-recommends \
        clang-${LLVM_VERSION} \
        llvm-${LLVM_VERSION} \
        llvm-${LLVM_VERSION}-dev \
        lld-${LLVM_VERSION} && \
    update-alternatives \
      --install /usr/bin/clang clang /usr/bin/clang-${LLVM_VERSION} 101 \
      --slave /usr/bin/clang++ clang++ /usr/bin/clang++-${LLVM_VERSION} \
      --slave /usr/bin/ld.lld ld.lld /usr/bin/ld.lld-${LLVM_VERSION} \
      --slave /usr/bin/llc llc /usr/bin/llc-${LLVM_VERSION} \
      --slave /usr/bin/lld lld /usr/bin/lld-${LLVM_VERSION} \
      --slave /usr/bin/llvm-ar llvm-ar /usr/bin/llvm-ar-${LLVM_VERSION} \
      --slave /usr/bin/llvm-config llvm-config /usr/bin/llvm-config-${LLVM_VERSION} \
      --slave /usr/bin/llvm-link llvm-link /usr/bin/llvm-link-${LLVM_VERSION} \
      --slave /usr/bin/opt opt /usr/bin/opt-${LLVM_VERSION} \
      --slave /usr/bin/wasm-ld wasm-ld /usr/bin/wasm-ld-${LLVM_VERSION}

ENV CC=clang
ENV CXX=clang++

# Compile the OS-independent bootstrap LLVM IR modules into ELF object files
# first, depending only on the compiler Makefile and bootstrap submodule.
# Remove the unpacked .ll text (~200 MB) in the same layer so only the .o files
# are cached; GNU Make skips re-unpacking .ll when .o already exists.
FROM base AS stage0-objs

COPY ./skiplang/compiler/Makefile /work/skiplang/compiler/Makefile
COPY ./skiplang/compiler/bootstrap /work/skiplang/compiler/bootstrap

WORKDIR /work/skiplang/compiler
RUN make stage0-objs && rm -f build/*.ll

# Export just the compiled .o files so the root Dockerfile can reuse them via
# docker-bake.hcl without running the ~2 min LLVM IR compilation a second time.
FROM scratch AS stage0-objs-export

COPY --from=stage0-objs /work/skiplang/compiler/build/ /objs/

FROM stage0-objs AS skiplang

# Override at build time with --build-arg SKIP_CAPACITY=<value> to fit the
# build host's memory budget. Empty (the default) preserves the runtime's
# own default: a small initial mapping that grows on demand up to 64 GiB.
ARG SKIP_CAPACITY=
ENV SKIP_CAPACITY=$SKIP_CAPACITY

# Build the Debian bookworm C runtime and libbacktrace before copying
# prelude/src so Skip-only prelude edits reuse the compiled C runtime layer.
COPY ./skiplang/prelude/Makefile /work/skiplang/prelude/Makefile
COPY ./skiplang/prelude/libbacktrace /work/skiplang/prelude/libbacktrace
COPY ./skiplang/prelude/preamble /work/skiplang/prelude/preamble
COPY ./skiplang/prelude/runtime /work/skiplang/prelude/runtime
RUN make build/libskip_runtime64.a build/libbacktrace.a

COPY ./skiplang/prelude/src /work/skiplang/prelude/src
RUN make STAGE=0

FROM base AS final

ARG SKIP_CAPACITY=
ENV SKIP_CAPACITY=$SKIP_CAPACITY

COPY --link --from=skiplang /work/skiplang/compiler/stage0/bin/ /usr/bin/
COPY --link --from=skiplang /work/skiplang/compiler/stage0/lib/ /usr/lib/

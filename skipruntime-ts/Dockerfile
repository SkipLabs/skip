# Dockerfile to build skipruntime binary release
# see also: ../skiplang/Dockerfile and ../bin/build_runtime.sh

FROM skiplabs/skiplang-bin-builder AS build

# Override at build time with --build-arg SKIP_CAPACITY=<value> to fit the
# build host's memory budget. Empty (the default) preserves the runtime's
# own default: a small initial mapping that grows on demand up to 64 GiB.
ARG SKIP_CAPACITY=
ENV SKIP_CAPACITY=$SKIP_CAPACITY

# Opt-in one-shot compilation (e.g. --build-arg SKARGO_ONE_SHOT=1 in ephemeral
# CI builds) to avoid creating throwaway state.db / ThinLTO caches; gated on
# `skargo build --help` so older toolchains without --one-shot degrade gracefully.
ARG SKARGO_ONE_SHOT=
ARG SKARGO_JOBS=4

COPY ./skiplang /work/skiplang
COPY ./skipruntime-ts /work/skipruntime-ts

WORKDIR /work
RUN skargo build $([ "$SKARGO_ONE_SHOT" = 1 ] && skargo build --help 2>&1 | grep -q -- --one-shot && echo --one-shot) --jobs "$SKARGO_JOBS" --release --lib --manifest-path=skipruntime-ts/skiplang/ffi/Skargo.toml --out-dir=build/skipruntime

FROM scratch
COPY --from=build /work/build/skipruntime/libskipruntime.so /libskipruntime.so
ENTRYPOINT ["/libskipruntime.so"]

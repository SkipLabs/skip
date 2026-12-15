# Default to skiplabs/skip so standalone `docker build -f sql/Dockerfile .`
# works without bake. docker-bake.hcl sets SKIP_BASE_IMAGE=skiplabs/skip-base
# and overrides the skiplang-toolchain context with target:skiplang-toolchain
# so the heavy Java/Bun/Playwright/Gradle layer sits BELOW the small
# COPY --link toolchain layers and stays cached across prelude/bootstrap edits.
ARG SKIP_BASE_IMAGE=skiplabs/skip

FROM ${SKIP_BASE_IMAGE} AS tools

ARG TARGETARCH

# Install system deps, Java 21 (Adoptium Temurin), and Gradle 9.6.1.
# The .sdkman stub dirs below are a build-time sentinel that lets
# sql/ts/tests/service_common.mk skip its SDKMAN install (Java here comes
# from apt above). Its version string only has to match that Makefile — it
# does not track the JDK version and is intentionally left at 20.0.2-tem.
#
# Gradle has no apt repository, so the distribution zip is downloaded over
# the network: pin its SHA256 and verify before unpacking, so a compromised
# mirror cannot feed the image a tampered archive. To update the pin when
# bumping the Gradle version: ./bin/update_docker_checksums.sh --apply
# Install Chromium and Firefox Playwright OS deps plus the pinned browser
# binaries (matching package-lock.json's locked `playwright` version and
# sql/ts/tests/playwright.config.ts), skipping ~159 unused WebKit packages,
# and overlap the Gradle zip download with apt/bun/playwright. Baking the
# browsers into PLAYWRIGHT_BROWSERS_PATH eliminates ~375 MiB per-run downloads
# from cdn.playwright.dev in `skdb-wasm`; if package-lock.json bumps Playwright
# ahead of the next image publish, `npx playwright install` falls back to
# downloading the new revision.
ARG GRADLE_SHA256=9c0f7faeeb306cb14e4279a3e084ca6b596894089a0638e68a07c945a32c9e14
ARG PLAYWRIGHT_VERSION=1.56.1
ENV PLAYWRIGHT_BROWSERS_PATH=/opt/ms-playwright
RUN --mount=type=cache,id=apt-cache-$TARGETARCH,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,id=apt-lists-$TARGETARCH,target=/var/lib/apt/lists,sharing=locked \
    --mount=type=cache,target=/root/.npm,sharing=locked \
    set -e; \
    wget -q --tries=3 https://services.gradle.org/distributions/gradle-9.6.1-bin.zip -O /tmp/gradle.zip & \
    gradle_pid=$!; \
    mkdir -p /etc/apt/keyrings; \
    wget -q --tries=3 -O /etc/apt/keyrings/adoptium.asc https://packages.adoptium.net/artifactory/api/gpg/key/public; \
    echo "deb [signed-by=/etc/apt/keyrings/adoptium.asc] https://packages.adoptium.net/artifactory/deb $(. /etc/os-release && echo $VERSION_CODENAME) main" \
      > /etc/apt/sources.list.d/adoptium.list; \
    apt-get update; \
    apt-get install -q -y --no-install-recommends curl sqlite3 unzip zip temurin-21-jdk; \
    npm install -g bun; \
    npx -y "playwright@${PLAYWRIGHT_VERSION}" install --with-deps chromium firefox; \
    wait "$gradle_pid"; \
    echo "${GRADLE_SHA256}  /tmp/gradle.zip" | sha256sum -c -; \
    unzip -q /tmp/gradle.zip -d /opt; \
    rm /tmp/gradle.zip; \
    ln -s /opt/gradle-9.6.1/bin/gradle /usr/local/bin/gradle; \
    mkdir -p /root/.sdkman/bin \
      /root/.sdkman/candidates/java/20.0.2-tem \
      /root/.sdkman/candidates/gradle; \
    touch /root/.sdkman/bin/sdkman-init.sh

ENV JAVA_HOME=/usr/lib/jvm/temurin-21-jdk-${TARGETARCH}

# Empty /usr/bin and /usr/lib fallback for standalone builds (where tools
# already inherits the toolchain from skiplabs/skip); docker-bake.hcl
# overrides the `skiplang-toolchain` context with `target:skiplang-toolchain`
# without fetching skiplabs/skiplang metadata.
FROM tools AS skiplang-toolchain-fallback
RUN mkdir -p /empty/usr/bin /empty/usr/lib

FROM scratch AS skiplang-toolchain
COPY --from=skiplang-toolchain-fallback /empty/ /

FROM tools AS base

COPY --link --from=skiplang-toolchain /usr/bin/ /usr/bin/
COPY --link --from=skiplang-toolchain /usr/lib/ /usr/lib/

# Build the skdb binary directly on skiplabs/skiplang (not skdb-base) so it
# starts as soon as the toolchain is ready without waiting for the Java/Bun/
# Playwright/Gradle layer, and copy only sql and its transitive Skargo path
# dependencies so unrelated repo edits do not invalidate this build.
FROM skiplabs/skiplang AS skdb-builder

ARG SKARGO_JOBS=

WORKDIR /skdb

COPY skiplang/cc /skdb/skiplang/cc
COPY skiplang/cli /skdb/skiplang/cli
COPY skiplang/prelude /skdb/skiplang/prelude
COPY skiplang/skdate /skdb/skiplang/skdate
COPY skiplang/skjson /skdb/skiplang/skjson
COPY skiplang/sktest /skdb/skiplang/sktest
COPY skiplang/sqlparser /skdb/skiplang/sqlparser
COPY sql/Skargo.toml /skdb/sql/Skargo.toml
COPY sql/src /skdb/sql/src

# Let `skargo build --one-shot` manage `--split-support-module` and
# `--codegen-units` per unit profile (release units get parallel codegen
# shards while dev-profile build scripts stay single-module; forcing those
# flags globally via --skcopt slows build scripts by ~16s locally / ~26s on CI).
RUN jobs="${SKARGO_JOBS:-$(n=$(nproc 2>/dev/null || echo 4); echo $((n > 8 ? 8 : n)))}" && \
    cd sql && \
    skargo build \
      $(skargo build --help 2>&1 | grep -q -- --one-shot && echo --one-shot) \
      --jobs "$jobs" --release --bin skdb && \
    mkdir -p /skdb/build && \
    cp target/host/release/skdb /skdb/build/skdb

COPY sql/privacy/init.sql /skdb/build/init.sql

FROM base AS skdb

WORKDIR /skdb

COPY --link --from=skdb-builder /skdb/build /skdb/build

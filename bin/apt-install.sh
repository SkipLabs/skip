#!/bin/bash

set -e

default_steps=(skiplang-build-deps skipruntime-deps)
LLVM_VERSION=20
PRIORITY=101
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)

# apt-get update fails transiently in two distinct ways during these image
# builds, and they need different remedies:
#
#  - A dropped connection (common on the QEMU arm64 builds, which pull from
#    ports.ubuntu.com). Handled by Acquire::Retries below, which re-fetches
#    immediately.
#  - A mirror caught mid-sync, which serves a Packages index whose size no
#    longer matches the Release file it already sent ("File has unexpected size
#    ... Mirror sync in progress?"). An immediate re-fetch just hits the same
#    inconsistent snapshot, so Acquire::Retries does not help; the mirror needs
#    a moment to finish. Retry at the script level with a growing delay.
apt_update() {
    local attempt=1 max=5 delay
    while ! apt-get update; do
        if [ "$attempt" -ge "$max" ]; then
            echo "apt-get update: giving up after $max attempts" >&2
            return 1
        fi
        delay=$((attempt * 15))
        echo "apt-get update failed (attempt $attempt/$max); retrying in ${delay}s" >&2
        sleep "$delay"
        attempt=$((attempt + 1))
    done
}

# Install ca-certificates and wget if not already present.
# Called by steps that need to fetch GPG keys from HTTPS URLs.
_ensure_base_deps() {
    if ! command -v wget &>/dev/null || ! dpkg -s ca-certificates &>/dev/null; then
        apt_update
        apt-get install -q -y --no-install-recommends ca-certificates wget
    fi
    mkdir -p /etc/apt/keyrings
}

usage() {
    echo "Usage: $0 step*"
    echo "  step is one of"
    echo "    - skiplang-build-deps: required to build skiplang"
    echo "    - skipruntime-deps: required to build and run skipruntime, in addition to skiplang"
    echo "    - other-CI-tools: used by the CI, in addition to other steps"
    echo "  default steps are: ${default_steps[*]}"
}

if [ $# -eq 0 ]; then
    steps=("${default_steps[@]}")
else
    steps=("$@")
fi

# Validate requested steps up front before modifying apt sources or installing
# anything, and record which steps were selected so we can batch repo setup,
# apt-get update, and apt-get install across multi-step invocations.
want_skiplang=false
want_skipruntime=false
want_ci_tools=false
want_dev_tools=false
for step in "${steps[@]}"; do
    case "$step" in
        skiplang-build-deps) want_skiplang=true ;;
        skipruntime-deps)    want_skipruntime=true ;;
        other-CI-tools)      want_ci_tools=true ;;
        other-dev-tools)     want_dev_tools=true ;;
        *)
            echo "Unknown step $step"
            usage
            exit 1
            ;;
    esac
done

# Retry transient mirror fetch failures rather than aborting the whole build.
# arm64 builds run under QEMU emulation and pull from ports.ubuntu.com, which
# intermittently drops connections; without this a single dropped fetch fails
# the entire apt-get and the multi-arch image build with it.
#
# Best effort: only written when the apt config dir is writable (i.e. running
# as root, as in the Docker builds this targets). Retries are an optimisation,
# so a non-root invocation should skip this rather than fail on it.
if [ -w /etc/apt/apt.conf.d ]; then
    echo 'Acquire::Retries "3";' > /etc/apt/apt.conf.d/80-retries
fi

if [ "$want_skiplang" = true ] || [ "$want_skipruntime" = true ] || [ "$want_ci_tools" = true ]; then
    _ensure_base_deps
fi

# Configure all requested apt repositories before running a single apt_update
# and a single apt-get install. Fetch external GPG keys in parallel.
key_pids=()
if [ "$want_skiplang" = true ]; then
    # The LLVM signing key is committed next to this script instead of being
    # downloaded: it is a fixed trust anchor (fingerprint
    # 6084F3CF814B57C1CF12EFD515CF4D18AF4F7421, no expiry), and the one-shot
    # download from apt.llvm.org kept failing image builds on transient network
    # errors that wget will not retry. Dockerfiles that run this step must
    # bind-mount the key alongside the script.
    llvm_key="$SCRIPT_DIR/llvm-snapshot.gpg.key"
    if [ ! -f "$llvm_key" ]; then
        echo "Error: $llvm_key not found; it must sit next to apt-install.sh" >&2
        exit 1
    fi
    install -D -m 0644 "$llvm_key" /etc/apt/keyrings/llvm.asc
    echo "deb [signed-by=/etc/apt/keyrings/llvm.asc] https://apt.llvm.org/noble/ llvm-toolchain-noble-$LLVM_VERSION main" > /etc/apt/sources.list.d/llvm.list
fi
if [ "$want_skipruntime" = true ]; then
    wget -q --tries=3 -O /etc/apt/keyrings/nodesource.asc https://deb.nodesource.com/gpgkey/nodesource-repo.gpg.key &
    key_pids+=("$!")
    echo "deb [signed-by=/etc/apt/keyrings/nodesource.asc] https://deb.nodesource.com/node_22.x nodistro main" > /etc/apt/sources.list.d/nodejs.list
fi
if [ "$want_ci_tools" = true ]; then
    wget -q --tries=3 -O /etc/apt/keyrings/docker.asc https://download.docker.com/linux/ubuntu/gpg &
    key_pids+=("$!")
    # shellcheck disable=SC1091  # /etc/os-release is provided by the base image, not this repo
    echo "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.asc] https://download.docker.com/linux/ubuntu $(. /etc/os-release && echo "$VERSION_CODENAME") stable" > /etc/apt/sources.list.d/docker.list
fi
key_status=0
for pid in "${key_pids[@]}"; do
    wait "$pid" || key_status=1
done
[ "$key_status" -eq 0 ] || exit 1

apt_pkgs=()
if [ "$want_skiplang" = true ]; then
    # gzip and tar ship in the ubuntu base with fixable CVEs; listing them here
    # upgrades them to the patched Noble security versions in the same dpkg pass.
    # llvm-$LLVM_VERSION already provides llc, opt, llvm-ar, llvm-link, and
    # llvm-config; llvm-$LLVM_VERSION-dev (~440 MB of C++ headers/static libs)
    # is unused by Skiplang, skipruntime, SKDB, and skjs.
    apt_pkgs+=(automake "clang-$LLVM_VERSION" file gawk git gzip libpq-dev libssl-dev "lld-$LLVM_VERSION" "llvm-$LLVM_VERSION" make openssh-client openssl pkg-config tar)
fi
if [ "$want_skipruntime" = true ]; then
    apt_pkgs+=(nodejs jq)
fi
if [ "$want_ci_tools" = true ]; then
    # Use Docker's own packages rather than Ubuntu's docker.io: they are built
    # against a current Go toolchain (Ubuntu's lag, carrying Go stdlib/x-crypto
    # CVEs), and they install only the client. CI talks to a remote daemon via
    # setup_remote_docker, so dockerd/containerd/runc are never used.
    # python3-yaml is used by Buildkite pipeline tests in mistralai/skip and
    # downstream mistralai/skjs (previously pulled in accidentally via llvm-dev).
    apt_pkgs+=(ccache "clang-format-$LLVM_VERSION" curl docker-ce-cli docker-buildx-plugin docker-compose-plugin parallel pigz pip python3-yaml shellcheck zstd)
fi
if [ "$want_dev_tools" = true ]; then
    apt_pkgs+=(rsync)
fi

if [ "${#apt_pkgs[@]}" -gt 0 ]; then
    apt_update
    apt-get install -q -y --no-install-recommends "${apt_pkgs[@]}"
fi

if [ "$want_skiplang" = true ]; then
    update-alternatives --install /usr/bin/clang clang /usr/bin/clang-$LLVM_VERSION $PRIORITY \
        --slave /usr/bin/clang++ clang++ /usr/bin/clang++-$LLVM_VERSION \
        --slave /usr/bin/clang-format clang-format /usr/bin/clang-format-$LLVM_VERSION \
        --slave /usr/bin/ld.lld ld.lld /usr/bin/ld.lld-$LLVM_VERSION \
        --slave /usr/bin/llc llc /usr/bin/llc-$LLVM_VERSION \
        --slave /usr/bin/lld lld /usr/bin/lld-$LLVM_VERSION \
        --slave /usr/bin/llvm-ar llvm-ar /usr/bin/llvm-ar-$LLVM_VERSION \
        --slave /usr/bin/llvm-config llvm-config /usr/bin/llvm-config-$LLVM_VERSION \
        --slave /usr/bin/llvm-link llvm-link /usr/bin/llvm-link-$LLVM_VERSION \
        --slave /usr/bin/opt opt /usr/bin/opt-$LLVM_VERSION \
        --slave /usr/bin/wasm-ld wasm-ld /usr/bin/wasm-ld-$LLVM_VERSION
fi

# Run npm and pip installs concurrently when both steps are requested.
post_pids=()
if [ "$want_skipruntime" = true ]; then
    # NodeSource's nodejs bundles npm 10.9.8, whose own bundled dependencies
    # (tar, brace-expansion, sigstore, ...) carry CVEs including a critical in
    # tar. Update npm to current 11.x, which bundles fixed versions.
    # Major-pinned, not floating to @latest, so a rebuild self-heals within
    # 11.x without jumping to a major that would require a newer node than the
    # pinned node_22.x.
    npm install -g npm@11 &
    post_pids+=("$!")
fi
if [ "$want_ci_tools" = true ]; then
    # Version from requirements-dev.txt (check repo root, then /tmp for docker builds)
    BLACK_VERSION=$(grep '^black==' requirements-dev.txt /tmp/requirements-dev.txt 2>/dev/null | head -1 | cut -d'=' -f3)
    # --break-system-packages: Ubuntu 24.04+ enforces PEP 668; safe in a throwaway container image
    pip install --break-system-packages black=="${BLACK_VERSION:-26.1.0}" &
    post_pids+=("$!")
fi
post_status=0
for pid in "${post_pids[@]}"; do
    wait "$pid" || post_status=1
done
[ "$post_status" -eq 0 ] || exit 1

if [ "$want_ci_tools" = true ]; then
    update-alternatives --auto clang
fi

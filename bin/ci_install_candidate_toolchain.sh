#!/bin/bash
#
# ci_install_candidate_toolchain.sh — install a freshly built stage0 toolchain
# over the image's /usr/bin and /usr/lib, logging before/after checksums.
# Shared by CircleCI (use-candidate-toolchain) and Buildkite.
#
# Usage:
#   bin/ci_install_candidate_toolchain.sh <stage0_dir>

set -euo pipefail

if [ "$#" -ne 1 ]; then
  echo "usage: $0 <stage0_dir>" >&2
  exit 2
fi

stage0="$1"
sudo_cmd=""
[ "$(id -u)" -eq 0 ] || sudo_cmd="sudo"

toolchain() {
  echo "$1: $(skc --version 2>&1 | tail -n 1)"
  for f in /usr/bin/skc /usr/bin/skargo /usr/lib/libstd.sklib; do
    echo "  $(sha256sum "$f" 2>/dev/null | cut -c1-16 || echo missing) $f"
  done
}

# `skc --version` names the skip commit the bootstrap IR was generated from,
# not this checkout, so a runtime-only change keeps the same string. The
# checksums show the binaries and std actually changed.
toolchain "Image toolchain"
$sudo_cmd cp -a "$stage0/bin/." /usr/bin/
$sudo_cmd cp -a "$stage0/lib/." /usr/lib/
toolchain "Candidate toolchain"

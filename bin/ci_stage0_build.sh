#!/bin/bash
#
# ci_stage0_build.sh — build the stage0 toolchain and stage its runtime objects
# for caching so candidate-toolchain jobs can start without waiting for stage1.

set -euo pipefail

make -C skiplang/compiler stage0 JOBS=16
mkdir -p /tmp/stage0-runtime
cd skiplang/prelude/runtime
cp -p ./*.o ./*.a /tmp/stage0-runtime/

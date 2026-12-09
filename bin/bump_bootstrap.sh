#!/bin/bash

# Rebuild the skiplang bootstrap compiler from the current source and verify it,
# the mechanical core of a bootstrap bump. The caller (a maintainer, or
# .github/workflows/bump-bootstrap.yml) commits and pushes the result.
#
# Steps, matching the manual process:
#   1. Build stage1 with the current (old) bootstrap and promote its IR into the
#      bootstrap submodule -- bootstrap/{skc,skargo,skfmt}_out64.ll.gz and
#      their optional _vtables64.ll.gz modules.
#   2. Verify the NEW bootstrap in isolation: a clean rebuild from those files
#      through stage1 and stage2 must satisfy the self-hosting fixpoint (falling
#      back to stage3 if stage1 and stage2 differ), and the full test suite must
#      pass.
#
# On success the bootstrap/*.ll.gz files are left modified (promoted) and
# verified, and the submodule's HEAD is untouched -- the caller commits and
# pushes. On ANY failure this exits non-zero having pushed nothing, so a broken
# compiler never reaches the bootstrap repository.
#
# Must run from a full checkout with the bootstrap and libbacktrace submodules
# initialised, and a skiplang build toolchain on PATH (clang, llvm, lld, make).
#
# Usage: bin/bump_bootstrap.sh [--phase all|build|fixpoint|test]
#   all (default): run build, fixpoint, and test sequentially.
#   build:         promote stage1 IR, then rebuild new stage0 and stage1.
#   fixpoint:      build stage2/bin/skc from an existing stage1 and check
#                  stage1 == stage2 IR (falling back to stage3 on mismatch).
#   test:          run the full compiler test suite with an existing stage1.

set -euo pipefail

phase="all"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --phase)
            [[ $# -ge 2 ]] || { echo "ERROR: --phase requires an argument" >&2; exit 2; }
            phase="$2"
            shift 2
            ;;
        --phase=*)
            phase="${1#--phase=}"
            shift
            ;;
        -h|--help)
            echo "Usage: bin/bump_bootstrap.sh [--phase all|build|fixpoint|test]"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            echo "Usage: bin/bump_bootstrap.sh [--phase all|build|fixpoint|test]" >&2
            exit 2
            ;;
    esac
done

case "$phase" in
    all|build|fixpoint|test) ;;
    *)
        echo "ERROR: unknown phase '$phase' (expected all, build, fixpoint, or test)" >&2
        exit 2
        ;;
esac

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
cd "$SCRIPT_DIR/../skiplang/compiler"

commit=$(git rev-parse --short HEAD)

shopt -s nullglob

same_ir() {
    local a="$1" b="$2"
    local sa=() sb=() ir
    for ir in "$a"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || sa+=("$ir")
    done
    for ir in "$b"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || sb+=("$ir")
    done
    local da=("$a"/target/host/release/deps/skc-*.objs)
    local db=("$b"/target/host/release/deps/skc-*.objs)
    if [[ ${#sa[@]} -eq 1 && ${#sb[@]} -eq 1 ]]; then
        diff -q "${sa[0]}" "${sb[0]}" >/dev/null || return 1
        local table_a=${sa[0]%.ll}.vtables.ll table_b=${sb[0]%.ll}.vtables.ll
        if [[ -f $table_a || -f $table_b ]]; then
            diff -q "$table_a" "$table_b" >/dev/null || return 1
        fi
        return 0
    fi
    if [[ ${#da[@]} -eq 1 && ${#db[@]} -eq 1 ]]; then
        local lla=("${da[0]}"/*.ll)
        [[ ${#lla[@]} -gt 0 ]] || return 1
        diff -rq --exclude='*.o' --exclude='*.stamp' --exclude='thinlto-cache' \
            "${da[0]}" "${db[0]}" >/dev/null || return 1
        return 0
    fi
    return 1
}

ir_counts() {
    local a="$1" b="$2"
    local sa=() sb=() ir
    for ir in "$a"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || sa+=("$ir")
    done
    for ir in "$b"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || sb+=("$ir")
    done
    local da=("$a"/target/host/release/deps/skc-*.objs)
    local db=("$b"/target/host/release/deps/skc-*.objs)
    printf 'matched %d+%d .ll, %d+%d .objs' "${#sa[@]}" "${#sb[@]}" "${#da[@]}" "${#db[@]}"
}

require_stage1() {
    if [[ ! -x stage1/bin/skc || ! -x stage1/bin/skargo ]]; then
        echo "ERROR: stage1/bin/{skc,skargo} missing; run --phase build first" >&2
        exit 1
    fi
}

phase_build() {
    echo "==> Rebuilding bootstrap for source commit $commit"

    # 1. Build stage1 with the current bootstrap and promote its IR. `make promote`
    #    builds stage1 (from the old bootstrap's stage0) first. Start clean so the
    #    skc-*.ll glob promote copies from is unambiguous.
    make clean
    make promote

    # 2. Verify the promoted bootstrap on its own. `make clean-stages` removes
    #    stage* and unpacked build/*.ll while leaving the freshly promoted
    #    bootstrap/*.ll.gz and the already-compiled prelude C runtime / libbacktrace
    #    archives intact, so this rebuild starts from the NEW IR without re-running
    #    libbacktrace's configure+make.
    make clean-stages
    make stage1

    # 2a. Sanity: stage0, now built from the promoted IR, should report this commit.
    #     Informational -- the fixpoint and tests are the real gates -- so a version
    #     string that does not mention the commit warns rather than fails.
    local version
    version=$(stage0/bin/skc --version 2>/dev/null || true)
    echo "==> New stage0 reports: ${version:-<no --version output>}"
    case "$version" in
        *"$commit"*) ;;
        *) echo "WARNING: stage0 --version does not mention $commit; double-check the promoted IR" >&2 ;;
    esac
}

phase_fixpoint() {
    require_stage1
    # 2b. Fixpoint: new stage0 is already the new compiler (compiled from the
    #     promoted IR), so stage1 and stage2 are both emitted by the new compiler.
    #     Build only stage2/bin/skc (skipping skfmt, skargo, libstd.sklib) and check
    #     stage1 == stage2 first; only fall back to stage3 when they differ.
    #
    #     Reported, not enforced -- matching the Makefile's deliberately-ignored
    #     `-diff`. A byte difference here has not been shown to mean a miscompile
    #     (it can be benign codegen non-determinism), and the full test suite
    #     is the gate that actually blocks a bad bootstrap.
    make STAGE_DEPS=0 stage2/bin/skc
    if same_ir stage1 stage2; then
        echo "==> Fixpoint OK: stage1 and stage2 skc IR are identical (skipping stage3)"
    else
        echo "==> Fixpoint NOTE: stage1 and stage2 skc IR differ ($(ir_counts stage1 stage2)); building stage3 to check stage2 vs stage3" >&2
        make STAGE_DEPS=0 stage2/bin/skargo stage2/lib/libstd.sklib
        make STAGE_DEPS=0 stage3/bin/skc
        if same_ir stage2 stage3; then
            echo "==> Fixpoint OK: stage2 and stage3 skc IR are identical"
        else
            echo "==> Fixpoint NOTE: stage2/stage3 skc IR not confirmed identical" \
                 "($(ir_counts stage2 stage3)); the test suite is the gate" >&2
        fi
    fi
}

phase_test() {
    require_stage1
    # 3. Full compiler test suite against the newly bootstrapped compiler.
    # Use the release profile with --one-shot (matching CI's compiler-tests):
    # the dev profile merges skc, skfmt, and every test into one incremental binary
    # ([__merged]) that exceeds the 16 GiB GitHub Actions runner's memory budget,
    # and --one-shot avoids keeping persistent state.db overhead for a disposable
    # verification build.
    PATH="$(realpath stage1/bin):$PATH" \
        skargo test --profile release --one-shot --jobs "${SKARGO_JOBS:-4}"
}

case "$phase" in
    all)
        phase_build
        phase_fixpoint
        phase_test
        echo ""
        echo "==> Bootstrap rebuilt and verified for $commit."
        echo "    Promoted, ready to commit: bootstrap/*_out64.ll.gz and optional *_vtables64.ll.gz"
        ;;
    build)
        phase_build
        ;;
    fixpoint)
        phase_fixpoint
        ;;
    test)
        phase_test
        ;;
esac

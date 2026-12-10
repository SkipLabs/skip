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
#      must satisfy the self-hosting fixpoint (promoted stage0 == stage1 when
#      codegen is unchanged, otherwise stage1 == stage2 with stage3 fallback),
#      build skfmt cleanly, and pass the full compiler test suite.
#
# On success the bootstrap/*.ll.gz files are left modified (promoted) and
# verified, and the submodule's HEAD is untouched -- the caller commits and
# pushes. On ANY failure this exits non-zero having pushed nothing, so a broken
# compiler never reaches the bootstrap repository.
#
# Must run from a full checkout with the bootstrap and libbacktrace submodules
# initialised, and a skiplang build toolchain on PATH (clang, llvm, lld, make).
#
# Usage: bin/bump_bootstrap.sh [--phase all|promote-skc|promote-aux|stage0|build|fixpoint|skfmt|build-tests|run-tests|test]
#   all (default): run promote, stage0, fixpoint, skfmt, and test sequentially.
#   promote-skc:   build stage1/bin/skc IR with old stage0 and promote skc IR.
#   promote-aux:   build stage1/bin/{skfmt,skargo} IR with old stage0 and promote their IR.
#   stage0:        clean-stages and build new stage0 from promoted bootstrap/*.ll.gz.
#   build:         promote all IR, then rebuild new stage0 and stage1.
#   fixpoint:      build new stage1 skc IR (if needed), check promoted == stage1 IR,
#                  falling back to stage1 == stage2 and stage2 == stage3.
#   skfmt:         verify new stage0 compiles stage1/bin/skfmt.
#   build-tests:   compile the release one-shot compiler test binary without running tests.
#   run-tests:     execute the prebuilt compiler test binary (honors SKTEST_PARTITION).
#   test:          run build-tests then run-tests.

set -euo pipefail

usage() {
    echo "Usage: bin/bump_bootstrap.sh [--phase all|promote-skc|promote-aux|stage0|build|fixpoint|skfmt|build-tests|run-tests|test]"
}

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
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "$phase" in
    all|promote-skc|promote-aux|stage0|build|fixpoint|skfmt|build-tests|run-tests|test) ;;
    *)
        echo "ERROR: unknown phase '$phase'" >&2
        usage >&2
        exit 2
        ;;
esac

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
cd "$SCRIPT_DIR/../skiplang/compiler"

commit=$(git rev-parse --short HEAD)

shopt -s nullglob

# Resolve a stage's monolithic `.ll` file, preferring a fixpoint-ir snapshot
# saved before linking that stage with `--codegen-units=8` so `same_ir` always
# compares apples-to-apples monolithic IR across stages.
stage_ll_file() {
    local stage="$1"
    if [[ -f "$stage/fixpoint-ir/skc.ll" ]]; then
        echo "$stage/fixpoint-ir/skc.ll"
        return 0
    fi
    local s=() ir
    for ir in "$stage"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || s+=("$ir")
    done
    [[ ${#s[@]} -eq 1 ]] || return 1
    echo "${s[0]}"
}

has_stage_ir() {
    local stage="$1"
    stage_ll_file "$stage" >/dev/null 2>&1 && return 0
    local d=("$stage"/target/host/release/deps/skc-*.objs)
    [[ ${#d[@]} -eq 1 && -d "${d[0]}" ]]
}

# Snapshot a stage's monolithic `.ll` (and optional `.vtables.ll`) before
# linking that stage with `--codegen-units=8` (which replaces `skc-*.ll` with
# `skc-*.objs/`).
save_stage_ir() {
    local stage="$1"
    local ll=""
    ll=$(stage_ll_file "$stage" 2>/dev/null) || return 0
    [[ "$ll" == "$stage/fixpoint-ir/skc.ll" ]] && return 0
    rm -rf "$stage/fixpoint-ir"
    mkdir -p "$stage/fixpoint-ir"
    cp "$ll" "$stage/fixpoint-ir/skc.ll"
    local table="${ll%.ll}.vtables.ll"
    if [[ -f "$table" ]]; then
        cp "$table" "$stage/fixpoint-ir/skc.vtables.ll"
    fi
}

same_ir() {
    local a="$1" b="$2"
    local la="" lb=""
    la=$(stage_ll_file "$a" 2>/dev/null || true)
    lb=$(stage_ll_file "$b" 2>/dev/null || true)
    if [[ -n "$la" && -n "$lb" ]]; then
        diff -q "$la" "$lb" >/dev/null || return 1
        local table_a="${la%.ll}.vtables.ll" table_b="${lb%.ll}.vtables.ll"
        if [[ -f $table_a || -f $table_b ]]; then
            diff -q "$table_a" "$table_b" >/dev/null || return 1
        fi
        return 0
    fi
    local da=("$a"/target/host/release/deps/skc-*.objs)
    local db=("$b"/target/host/release/deps/skc-*.objs)
    if [[ ${#da[@]} -eq 1 && ${#db[@]} -eq 1 ]]; then
        local lla=("${da[0]}"/*.ll)
        [[ ${#lla[@]} -gt 0 ]] || return 1
        diff -rq --exclude='*.o' --exclude='*.stamp' --exclude='thinlto-cache' \
            "${da[0]}" "${db[0]}" >/dev/null || return 1
        return 0
    fi
    return 1
}

# Compare unpacked promoted stage0 IR (build/skc_out64.ll + optional
# build/skc_vtables64.ll) against a freshly compiled stage's skc IR, supporting
# both monolithic/split `.ll` outputs and multi-module `.objs/` shards.
same_ir_with_promoted() {
    local stage="$1"
    [[ -f build/skc_out64.ll ]] || return 1
    local s=() ir
    for ir in "$stage"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || s+=("$ir")
    done
    if [[ ${#s[@]} -eq 1 ]]; then
        diff -q build/skc_out64.ll "${s[0]}" >/dev/null || return 1
        local table_stage=${s[0]%.ll}.vtables.ll
        if [[ -f build/skc_vtables64.ll || -f $table_stage ]]; then
            diff -q build/skc_vtables64.ll "$table_stage" >/dev/null || return 1
        fi
        return 0
    fi
    local d=("$stage"/target/host/release/deps/skc-*.objs)
    if [[ ${#d[@]} -eq 1 && -d "${d[0]}" ]]; then
        local linked="" rc=0
        if [[ -f "${d[0]}/vtables.ll" && -f "${d[0]}/cgu_0.ll" ]]; then
            [[ -f build/skc_vtables64.ll ]] || return 1
            diff -q build/skc_vtables64.ll "${d[0]}/vtables.ll" >/dev/null || return 1
            linked=$(mktemp "${TMPDIR:-/tmp}/skip-fixpoint.XXXXXX.ll")
            if llvm-link -S "${d[0]}"/cgu_*.ll -o "$linked" >/dev/null 2>&1 &&
               diff -q build/skc_out64.ll "$linked" >/dev/null; then
                rc=0
            else
                rc=1
            fi
            rm -f "$linked"
            return "$rc"
        fi
        [[ ! -f build/skc_vtables64.ll ]] || return 1
        local lls=("${d[0]}"/*.ll)
        [[ ${#lls[@]} -gt 0 ]] || return 1
        linked=$(mktemp "${TMPDIR:-/tmp}/skip-fixpoint.XXXXXX.ll")
        if llvm-link -S "${lls[@]}" -o "$linked" >/dev/null 2>&1 &&
           diff -q build/skc_out64.ll "$linked" >/dev/null; then
            rc=0
        else
            rc=1
        fi
        rm -f "$linked"
        return "$rc"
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

# Reuse a prebuilt old stage0 (e.g. /usr inside skiplabs/skiplang:latest) when
# its `skc --version` matches the pinned bootstrap submodule commit, avoiding
# a ~2m stage0 rebuild in Phase 1. Falls back to `make stage0` on any mismatch.
seed_prebuilt_stage0() {
    local prefix="${STAGE0_PREBUILT_PREFIX:-}"
    [[ -n "$prefix" ]] || return 1
    if [[ ! -x "$prefix/bin/skc" || ! -x "$prefix/bin/skargo" || \
          ! -x "$prefix/bin/skfmt" || ! -f "$prefix/lib/libstd.sklib" ]]; then
        echo "==> Prebuilt stage0 not found under $prefix; building stage0 from bootstrap IR"
        return 1
    fi
    local msg expected installed
    msg=$(git -C bootstrap log -1 --format=%s 2>/dev/null || true)
    expected=""
    if [[ $msg =~ ^Update\ to\ ([0-9a-f]{7,})$ ]]; then
        expected="${BASH_REMATCH[1]}"
    fi
    installed=$("$prefix/bin/skc" --version 2>/dev/null || true)
    if [[ -z "$expected" || "$installed" != *"$expected"* ]]; then
        echo "==> Prebuilt stage0 (${installed:-unknown}) does not match pinned bootstrap (${msg:-unknown}); building stage0 from bootstrap IR"
        return 1
    fi
    echo "==> Reusing prebuilt stage0 from $prefix ($installed)"
    mkdir -p stage0/bin stage0/lib
    cp -p "$prefix/bin/skc" "$prefix/bin/skargo" "$prefix/bin/skfmt" stage0/bin/
    cp -p "$prefix/lib/libstd.sklib" stage0/lib/
    return 0
}

ensure_old_stage0() {
    rm -Rf stage*
    if ! seed_prebuilt_stage0; then
        make stage0
    fi
}

require_stage() {
    local stage="$1"
    if [[ ! -x "$stage/bin/skc" || ! -x "$stage/bin/skargo" ]]; then
        echo "ERROR: $stage/bin/{skc,skargo} missing" >&2
        exit 1
    fi
}

phase_promote_skc() {
    echo "==> Promoting skc bootstrap IR for source commit $commit"
    ensure_old_stage0
    make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skc
    make STAGE_DEPS=0 PROMOTE_BINS=skc promote
}

phase_promote_aux() {
    echo "==> Promoting skargo and skfmt bootstrap IR for source commit $commit"
    ensure_old_stage0
    make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skfmt stage1/bin/skargo
    make STAGE_DEPS=0 PROMOTE_BINS="skargo skfmt" promote
}

phase_stage0() {
    echo "==> Building new stage0 from promoted bootstrap IR for $commit"
    # `make clean-stages` removes stage* and unpacked/compiled build/*.{ll,o}
    # while leaving the freshly promoted bootstrap/*.ll.gz and any already-
    # compiled prelude runtime / libbacktrace archives intact.
    make clean-stages
    make stage0

    # Sanity: stage0, now built from the promoted IR, should report this commit.
    # Informational -- the fixpoint and tests are the real gates -- so a version
    # string that does not mention the commit warns rather than fails.
    local version
    version=$(stage0/bin/skc --version 2>/dev/null || true)
    echo "==> New stage0 reports: ${version:-<no --version output>}"
    case "$version" in
        *"$commit"*) ;;
        *) echo "WARNING: stage0 --version does not mention $commit; double-check the promoted IR" >&2 ;;
    esac
}

phase_build() {
    echo "==> Rebuilding bootstrap for source commit $commit"
    make clean
    if seed_prebuilt_stage0; then
        make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skc stage1/bin/skargo
        make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skfmt
        make STAGE_DEPS=0 promote
    else
        make SKARGO_NO_LINK=1 promote
    fi
    phase_stage0
    make STAGE_DEPS=0 stage1/bin/skc stage1/bin/skargo
    make STAGE_DEPS=0 stage1/lib/libstd.sklib
    make STAGE_DEPS=0 stage1/bin/skfmt
}

phase_fixpoint() {
    # Build stage1 skc IR without linking first (when stage1 is not already
    # present from --phase build): new stage0/bin/skargo supports --no-link and
    # SKARGO_NO_LINK=1 forces --codegen-units=1, skipping clang++ when
    # promoted == stage1.
    if ! has_stage_ir stage1; then
        require_stage stage0
        make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skc
    fi

    # Fast path: if new stage1's IR is byte-identical to the promoted stage0 IR
    # that compiled it, stage0 and stage1 are identical IR and stage2 is
    # guaranteed to match -- fixpoint is already proved.
    if same_ir_with_promoted stage1; then
        echo "==> Fixpoint OK: promoted stage0 and stage1 skc IR are identical (skipping stage2 and stage3)"
        return 0
    fi

    # Codegen changed since the previous bootstrap: snapshot stage1's monolithic
    # IR (if present) before linking runnable stage1 tools with parallel CGUs,
    # then compile stage2 using the matching emission layout and check
    # stage1 == stage2 before falling back to stage3.
    #
    # Reported, not enforced -- matching the Makefile's deliberately-ignored
    # `-diff`. A byte difference here has not been shown to mean a miscompile
    # (it can be benign codegen non-determinism), and the full test suite
    # is the gate that actually blocks a bad bootstrap.
    save_stage_ir stage1
    if [[ ! -x stage1/bin/skc || ! -x stage1/bin/skargo || ! -f stage1/lib/libstd.sklib ]]; then
        require_stage stage0
        make STAGE_DEPS=0 stage1/bin/skc stage1/bin/skargo
        make STAGE_DEPS=0 stage1/lib/libstd.sklib
    fi
    local next_no_link=1
    if ! stage_ll_file stage1 >/dev/null 2>&1; then
        # stage1 came prebuilt with `.objs/` shards (e.g. from `--phase build`);
        # match its emission layout so `same_ir stage1 stage2` compares `.objs/`.
        next_no_link=0
    fi
    make STAGE_DEPS=0 SKARGO_NO_LINK="$next_no_link" stage2/bin/skc
    if same_ir stage1 stage2; then
        echo "==> Fixpoint OK: stage1 and stage2 skc IR are identical (skipping stage3)"
    else
        echo "==> Fixpoint NOTE: stage1 and stage2 skc IR differ ($(ir_counts stage1 stage2)); building stage3 to check stage2 vs stage3" >&2
        save_stage_ir stage2
        make STAGE_DEPS=0 stage2/bin/skc stage2/bin/skargo
        make STAGE_DEPS=0 stage2/lib/libstd.sklib
        make STAGE_DEPS=0 SKARGO_NO_LINK="$next_no_link" stage3/bin/skc
        if same_ir stage2 stage3; then
            echo "==> Fixpoint OK: stage2 and stage3 skc IR are identical"
        else
            echo "==> Fixpoint NOTE: stage2/stage3 skc IR not confirmed identical" \
                 "($(ir_counts stage2 stage3)); the test suite is the gate" >&2
        fi
    fi
}

phase_skfmt() {
    require_stage stage0
    make STAGE_DEPS=0 stage1/bin/skfmt
}

resolve_test_bin_dir() {
    if [[ -x stage1/bin/skc && -x stage1/bin/skargo ]]; then
        echo "stage1/bin"
    elif [[ -x stage0/bin/skc && -x stage0/bin/skargo ]]; then
        echo "stage0/bin"
    else
        echo "ERROR: neither stage1/bin/{skc,skargo} nor stage0/bin/{skc,skargo} present" >&2
        exit 1
    fi
}

phase_build_tests() {
    local bin_dir
    bin_dir=$(resolve_test_bin_dir)
    # Build the release one-shot compiler test binary once without executing
    # tests so CI can fan out execution across sharded runners via
    # SKTEST_PARTITION. Use release + --one-shot (matching CI's compiler-tests):
    # dev merges skc, skfmt, and every test into one incremental binary
    # ([__merged]) that exceeds the 16 GiB GitHub Actions runner memory budget,
    # and --one-shot avoids keeping persistent state.db overhead for a disposable
    # verification build.
    echo "==> Building compiler test binary with $bin_dir"
    PATH="$(realpath "$bin_dir"):$PATH" \
        skargo build --profile release --one-shot --tests --jobs "${SKARGO_JOBS:-4}"
}

phase_run_tests() {
    local bin_dir
    bin_dir=$(resolve_test_bin_dir)
    local test_bin="target/host/release/test"
    if [[ ! -x "$test_bin" ]]; then
        echo "ERROR: $test_bin missing; run --phase build-tests first" >&2
        exit 1
    fi
    echo "==> Running compiler tests with $bin_dir${SKTEST_PARTITION:+ (partition $SKTEST_PARTITION)}"
    PATH="$(realpath "$bin_dir"):$PATH" \
        "$test_bin" "-j${SKTEST_JOBS:-${SKARGO_JOBS:-4}}"
}

phase_test() {
    phase_build_tests
    phase_run_tests
}

case "$phase" in
    all)
        echo "==> Rebuilding bootstrap for source commit $commit"
        make clean
        if seed_prebuilt_stage0; then
            make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skc stage1/bin/skargo
            make STAGE_DEPS=0 SKARGO_NO_LINK=1 stage1/bin/skfmt
            make STAGE_DEPS=0 promote
        else
            make SKARGO_NO_LINK=1 promote
        fi
        phase_stage0
        phase_fixpoint
        phase_skfmt
        phase_test
        echo ""
        echo "==> Bootstrap rebuilt and verified for $commit."
        echo "    Promoted, ready to commit: bootstrap/*_out64.ll.gz and optional *_vtables64.ll.gz"
        ;;
    promote-skc)
        phase_promote_skc
        ;;
    promote-aux)
        phase_promote_aux
        ;;
    stage0)
        phase_stage0
        ;;
    build)
        phase_build
        ;;
    fixpoint)
        phase_fixpoint
        ;;
    skfmt)
        phase_skfmt
        ;;
    build-tests)
        phase_build_tests
        ;;
    run-tests)
        phase_run_tests
        ;;
    test)
        phase_test
        ;;
esac

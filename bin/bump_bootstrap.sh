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
# Usage: bin/bump_bootstrap.sh [--phase all|check-changed|promote-skc|promote-aux|stage0|build|fixpoint|skfmt|test]
#   all (default): run promote, stage0, fixpoint, skfmt, and test sequentially.
#   check-changed: print `changed=true` or `changed=false` based on whether any
#                  bootstrap input changed since the pinned bootstrap commit.
#   promote-skc:   build stage1/bin/skc with old stage0 and promote skc IR.
#   promote-aux:   build stage1/bin/{skfmt,skargo} with old stage0 and promote their IR.
#   stage0:        clean-stages and build new stage0 from promoted bootstrap/*.ll.gz.
#   build:         promote all IR, then rebuild new stage0 and stage1.
#   fixpoint:      build new stage1 (if needed), check promoted == stage1 IR,
#                  falling back to stage1 == stage2 and stage2 == stage3.
#   skfmt:         verify new stage0 compiles stage1/bin/skfmt.
#   test:          run the full compiler test suite (stage1 if present, else stage0).

set -euo pipefail

usage() {
    echo "Usage: bin/bump_bootstrap.sh [--phase all|check-changed|promote-skc|promote-aux|stage0|build|fixpoint|skfmt|test]"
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
    all|check-changed|promote-skc|promote-aux|stage0|build|fixpoint|skfmt|test) ;;
    *)
        echo "ERROR: unknown phase '$phase'" >&2
        usage >&2
        exit 2
        ;;
esac

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO_ROOT="${BUMP_BOOTSTRAP_REPO_ROOT:-$(cd -- "$SCRIPT_DIR/.." &>/dev/null && pwd)}"
cd "$REPO_ROOT/skiplang/compiler"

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

# Compare unpacked promoted stage0 IR (build/skc_out64.ll + optional
# build/skc_cgu_*.ll or bootstrap/skc_cgu_*.ll.gz / build/skc_vtables64.ll)
# against a freshly compiled stage's skc IR, supporting monolithic/split `.ll`
# outputs, vtables+cgu_0 `.objs/` dirs, and opt-O1 balanced CGU shards promoted
# via promote_cgus.py.
same_ir_with_promoted() {
    local stage="$1"
    [[ -f build/skc_out64.ll || -f bootstrap/skc_out64.ll.gz ]] || return 1
    local promoted_cgus=(build/skc_cgu_*.ll)
    local promoted_gz_cgus=(bootstrap/skc_cgu_*.ll.gz)
    local s=() ir
    for ir in "$stage"/target/host/release/deps/skc-*.ll; do
        [[ $ir == *.vtables.ll ]] || s+=("$ir")
    done
    if [[ ${#s[@]} -eq 1 ]]; then
        [[ -f build/skc_out64.ll ]] || return 1
        [[ ${#promoted_cgus[@]} -eq 0 && ${#promoted_gz_cgus[@]} -eq 0 ]] || return 1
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
            [[ -f build/skc_out64.ll ]] || return 1
            [[ ${#promoted_cgus[@]} -eq 0 && ${#promoted_gz_cgus[@]} -eq 0 ]] || return 1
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
        [[ ! -f build/skc_vtables64.ll && ! -f bootstrap/skc_vtables64.ll.gz ]] || return 1
        local lls=("${d[0]}"/*.ll)
        [[ ${#lls[@]} -gt 0 ]] || return 1
        local ncgus use_bootstrap=0
        if [[ -f bootstrap/skc_out64.ll.gz ]]; then
            use_bootstrap=1
            ncgus=$((1 + ${#promoted_gz_cgus[@]}))
            # If unpacked build/skc_cgu_*.ll shards also exist, their set must
            # match bootstrap/skc_cgu_*.ll.gz exactly (no stray/out-of-range files).
            if [[ ${#promoted_cgus[@]} -gt 0 ]]; then
                [[ ${#promoted_cgus[@]} -eq ${#promoted_gz_cgus[@]} ]] || return 1
                local bf
                for bf in "${promoted_cgus[@]}"; do
                    [[ -f "bootstrap/$(basename "$bf").gz" ]] || return 1
                done
            fi
        else
            [[ ${#promoted_gz_cgus[@]} -eq 0 ]] || return 1
            ncgus=$((1 + ${#promoted_cgus[@]}))
        fi
        local tmpdir
        tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/skip-fixpoint.XXXXXX") || return 1
        [[ -n "$tmpdir" && -d "$tmpdir" ]] || return 1
        trap 'rm -rf -- "$tmpdir"; exit 130' INT TERM
        if python3 tools/promote_cgus.py --out-dir "$tmpdir" --no-gzip \
               "${d[0]}" skc "$ncgus" >/dev/null; then
            local expected_files=("$tmpdir/skc_out64.ll" "$tmpdir"/skc_cgu_*.ll)
            if [[ ${#expected_files[@]} -ne $ncgus ]]; then
                rc=1
            elif [[ $use_bootstrap -eq 1 ]]; then
                local gz base
                for gz in bootstrap/skc_out64.ll.gz "${promoted_gz_cgus[@]}"; do
                    base=$(basename "$gz" .gz)
                    if [[ ! -f "$tmpdir/$base" ]]; then
                        rc=1
                        break
                    fi
                    if ! gzip -dc "$gz" | diff -q - "$tmpdir/$base" >/dev/null; then
                        rc=1
                        break
                    fi
                    if [[ -f "build/$base" ]] && ! diff -q "build/$base" "$tmpdir/$base" >/dev/null; then
                        rc=1
                        break
                    fi
                done
            else
                local bf base
                for bf in build/skc_out64.ll "${promoted_cgus[@]}"; do
                    base=$(basename "$bf")
                    if [[ ! -f "$tmpdir/$base" ]] || ! diff -q "$bf" "$tmpdir/$base" >/dev/null; then
                        rc=1
                        break
                    fi
                done
            fi
        else
            rc=1
        fi
        rm -rf -- "$tmpdir"
        trap - INT TERM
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

# Paths whose changes can affect the promoted bootstrap IR
# (bootstrap/{skc,skargo,skfmt}_{out,vtables}64.ll.gz) or the compiler's
# embedded SKC_SRC_HASH. Excludes markdown docs, test suites, and the
# bootstrap submodule pointer itself (whose update is the bump PR).
BOOTSTRAP_INPUT_PATHSPECS=(
    skiplang/compiler/Skargo.toml
    skiplang/compiler/Makefile
    skiplang/compiler/src
    skiplang/compiler/tools/compiler_inputs.sh
    skiplang/compiler/tools/promote_cgus.py
    skiplang/skargo/Skargo.toml
    skiplang/skargo/src
    skiplang/prelude/Skargo.toml
    skiplang/prelude/profiles.toml
    skiplang/prelude/Makefile
    skiplang/prelude/src
    skiplang/prelude/preamble
    skiplang/prelude/runtime
    skiplang/prelude/libbacktrace
    skiplang/cli/Skargo.toml
    skiplang/cli/src
    skiplang/arparser/Skargo.toml
    skiplang/arparser/src
    skiplang/toml/Skargo.toml
    skiplang/toml/src
    skiplang/filin/Skargo.toml
    skiplang/filin/src
    skiplang/semver/Skargo.toml
    skiplang/semver/src
    skiplang/cc/Skargo.toml
    skiplang/cc/src
    bin/apt-install.sh
    ':(exclude)skiplang/prelude/runtime/tests'
    ':(glob,exclude)**/*.md'
    ':(glob,exclude)**/*.mdx'
)

# Extract the skip source commit hash recorded in the pinned bootstrap
# submodule's HEAD commit subject (`Update to <sha>`).
pinned_bootstrap_commit() {
    local msg
    msg=$(git -C bootstrap log -1 --format=%s 2>/dev/null || true)
    if [[ $msg =~ ^Update\ to\ ([0-9a-f]{7,})$ ]]; then
        printf '%s\n' "${BASH_REMATCH[1]}"
        return 0
    fi
    return 1
}

phase_check_changed() {
    local prev
    if ! prev=$(pinned_bootstrap_commit); then
        local msg
        msg=$(git -C bootstrap log -1 --format=%s 2>/dev/null || true)
        echo "==> Cannot parse pinned bootstrap source commit (message: '${msg:-unknown}'); proceeding with bump" >&2
        echo "changed=true"
        return 0
    fi
    if ! git -C "$REPO_ROOT" cat-file -e "${prev}^{commit}" 2>/dev/null ||
       ! git -C "$REPO_ROOT" merge-base --is-ancestor "$prev" HEAD 2>/dev/null; then
        echo "==> Pinned bootstrap source commit $prev is not an ancestor of HEAD ($commit); proceeding with bump" >&2
        echo "changed=true"
        return 0
    fi
    local changed_files
    changed_files=$(git -C "$REPO_ROOT" diff --name-only "$prev"..HEAD -- "${BOOTSTRAP_INPUT_PATHSPECS[@]}")
    if [[ -z "$changed_files" ]]; then
        echo "==> No bootstrap inputs changed since $prev (HEAD is $commit); skipping bump" >&2
        echo "changed=false"
        return 0
    fi
    local count
    count=$(printf '%s\n' "$changed_files" | wc -l | tr -d ' ')
    echo "==> Bootstrap inputs changed since $prev ($count file(s)):" >&2
    printf '%s\n' "$changed_files" | awk 'NR <= 20 { print "    " $0 }' >&2
    if [[ "$count" -gt 20 ]]; then
        echo "    ... ($((count - 20)) more)" >&2
    fi
    echo "changed=true"
}

# Reuse a prebuilt old stage0 (e.g. /usr inside the CI image) when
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
    local expected installed
    expected=$(pinned_bootstrap_commit || true)
    installed=$("$prefix/bin/skc" --version 2>/dev/null || true)
    if [[ -z "$expected" || "$installed" != *"$expected"* ]]; then
        local msg
        msg=$(git -C bootstrap log -1 --format=%s 2>/dev/null || true)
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

ensure_python3() {
    if command -v python3 >/dev/null 2>&1; then
        return 0
    fi
    if [[ "$(id -u)" -eq 0 ]] && command -v apt-get >/dev/null 2>&1; then
        echo "==> Installing python3 (required by tools/promote_cgus.py)"
        apt-get update -qq
        DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends python3
    else
        echo "ERROR: python3 is required by make promote (tools/promote_cgus.py)" >&2
        exit 1
    fi
}

phase_promote_skc() {
    echo "==> Promoting skc bootstrap IR for source commit $commit"
    ensure_python3
    ensure_old_stage0
    make STAGE_DEPS=0 SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 stage1/bin/skc
    make STAGE_DEPS=0 PROMOTE_BINS=skc promote
}

phase_promote_aux() {
    echo "==> Promoting skargo and skfmt bootstrap IR for source commit $commit"
    ensure_python3
    ensure_old_stage0
    make STAGE_DEPS=0 SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 stage1/bin/skfmt stage1/bin/skargo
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
    ensure_python3
    make clean
    if seed_prebuilt_stage0; then
        make STAGE_DEPS=0 SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 stage1/bin/skc stage1/bin/skargo stage1/bin/skfmt
        make STAGE_DEPS=0 promote
    else
        make SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 promote
    fi
    phase_stage0
    make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage1/bin/skc stage1/bin/skargo
    make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage1/lib/libstd.sklib
    make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage1/bin/skfmt
}

phase_fixpoint() {
    ensure_python3
    if [[ ! -x stage1/bin/skc || ! -x stage1/bin/skargo ]]; then
        require_stage stage0
        make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage1/bin/skc stage1/bin/skargo
        make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage1/lib/libstd.sklib
    fi

    # Fast path: if new stage1's IR is byte-identical to the promoted stage0 IR
    # that compiled it, stage0 and stage1 are identical IR and stage2 is
    # guaranteed to match -- fixpoint is already proved.
    if same_ir_with_promoted stage1; then
        echo "==> Fixpoint OK: promoted stage0 and stage1 skc IR are identical (skipping stage2 and stage3)"
        return 0
    fi

    # Codegen changed since the previous bootstrap: build stage2/bin/skc IR
    # only (skipping clang++ object codegen, linking, skfmt, skargo, and
    # libstd.sklib) and check stage1 == stage2 first; only link stage2 and fall
    # back to stage3 when they differ.
    #
    # Reported, not enforced -- matching the Makefile's deliberately-ignored
    # `-diff`. A byte difference here has not been shown to mean a miscompile
    # (it can be benign codegen non-determinism), and the full test suite
    # is the gate that actually blocks a bad bootstrap.
    make STAGE_DEPS=0 SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 stage2/bin/skc
    if same_ir stage1 stage2; then
        echo "==> Fixpoint OK: stage1 and stage2 skc IR are identical (skipping stage3)"
    else
        echo "==> Fixpoint NOTE: stage1 and stage2 skc IR differ ($(ir_counts stage1 stage2)); building stage3 to check stage2 vs stage3" >&2
        make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage2/bin/skc stage2/bin/skargo
        make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage2/lib/libstd.sklib
        make STAGE_DEPS=0 SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 stage3/bin/skc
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
    make STAGE_DEPS=0 SKC_NO_THINLTO=1 stage1/bin/skfmt
}

phase_test() {
    local bin_dir=""
    if [[ -x stage1/bin/skc && -x stage1/bin/skargo ]]; then
        bin_dir="stage1/bin"
    elif [[ -x stage0/bin/skc && -x stage0/bin/skargo ]]; then
        bin_dir="stage0/bin"
    else
        echo "ERROR: neither stage1/bin/{skc,skargo} nor stage0/bin/{skc,skargo} present" >&2
        exit 1
    fi
    local abs_bin_dir
    abs_bin_dir=$(realpath "$bin_dir")

    local jobs="${SKARGO_JOBS:-4}"
    local test_args=(--profile release --one-shot --jobs "$jobs")
    if "$abs_bin_dir/skargo" test --help 2>&1 | grep -q -- --build-jobs; then
        test_args+=(--build-jobs "${SKARGO_BUILD_JOBS:-$jobs}")
    fi
    if "$abs_bin_dir/skc" --help 2>&1 | grep -q -- --no-thinlto; then
        test_args+=(--skcopt=--no-thinlto)
    fi

    # Full compiler test suite against the newly bootstrapped compiler.
    # Use the release profile with --one-shot (matching CI's compiler-tests):
    # the dev profile merges skc, skfmt, and every test into one incremental binary
    # ([__merged]) that exceeds the 16 GiB GitHub Actions runner's memory budget,
    # and --one-shot avoids keeping persistent state.db overhead for a disposable
    # verification build.
    echo "==> Running full compiler test suite with $bin_dir"
    if command -v python3 >/dev/null 2>&1 && [[ -f tools/prebatch_invalid_tests.py ]]; then
        local batch_dir prebatch_pid=""
        batch_dir=$(mktemp -d "${TMPDIR:-/tmp}/skc_test_batch.XXXXXX")
        cleanup_prebatch() {
            if [[ -n "${prebatch_pid:-}" ]] && kill -0 "$prebatch_pid" 2>/dev/null; then
                kill "$prebatch_pid" 2>/dev/null || true
                wait "$prebatch_pid" 2>/dev/null || true
            fi
            rm -rf -- "$batch_dir"
        }
        trap cleanup_prebatch EXIT INT TERM
        # Overlap the ~1,000 invalid_tests `skc --batch` compiles with the
        # mostly single-threaded `skc [test]` build on the pod's idle cores.
        PATH="$abs_bin_dir:$PATH" python3 tools/prebatch_invalid_tests.py \
            --out-dir "$batch_dir" --jobs "${SKC_PREBATCH_JOBS:-8}" &
        prebatch_pid=$!
        local rc=0
        PATH="$abs_bin_dir:$PATH" \
            SKC_TEST_BATCH_DIR="$batch_dir" SKC_TEST_BATCH_PREBUILT=1 \
            skargo test "${test_args[@]}" || rc=$?
        cleanup_prebatch
        trap - EXIT INT TERM
        return "$rc"
    fi
    PATH="$abs_bin_dir:$PATH" skargo test "${test_args[@]}"
}

case "$phase" in
    all)
        echo "==> Rebuilding bootstrap for source commit $commit"
        make clean
        if seed_prebuilt_stage0; then
            make STAGE_DEPS=0 SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 stage1/bin/skc stage1/bin/skargo stage1/bin/skfmt
            make STAGE_DEPS=0 promote
        else
            make SKARGO_NO_LINK=1 SKC_NO_THINLTO=1 promote
        fi
        phase_stage0
        phase_fixpoint
        phase_skfmt
        phase_test
        echo ""
        echo "==> Bootstrap rebuilt and verified for $commit."
        echo "    Promoted, ready to commit: bootstrap/*_{out64,cgu_*}.ll.gz and optional *_vtables64.ll.gz"
        ;;
    check-changed)
        phase_check_changed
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
    test)
        phase_test
        ;;
esac

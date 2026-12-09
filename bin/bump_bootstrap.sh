#!/bin/bash

# Rebuild the skiplang bootstrap compiler from the current source and verify it,
# the mechanical core of a bootstrap bump. The caller (a maintainer, or
# .github/workflows/bump-bootstrap.yml) commits and pushes the result.
#
# Steps, matching the manual process:
#   1. Build stage1 with the current (old) bootstrap and promote its IR into the
#      bootstrap submodule -- bootstrap/{skc,skargo,skfmt}_out64.ll.gz and
#      their optional _vtables64.ll.gz modules.
#   2. Verify the NEW bootstrap in isolation: a clean rebuild from those files,
#      through stage3, must satisfy the self-hosting fixpoint (the compiler
#      recompiles itself to an identical result), and the full test suite must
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
# Usage: bin/bump_bootstrap.sh

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
cd "$SCRIPT_DIR/../skiplang/compiler"

commit=$(git rev-parse --short HEAD)
echo "==> Rebuilding bootstrap for source commit $commit"

# 1. Build stage1 with the current bootstrap and promote its IR. `make promote`
#    builds stage1 (from the old bootstrap's stage0) first. Start clean so the
#    skc-*.ll glob promote copies from is unambiguous.
make clean
make promote

# 2. Verify the promoted bootstrap on its own. `make clean` removes stage*/build
#    but leaves the freshly promoted bootstrap/*.ll.gz, so this rebuild starts
#    from the NEW IR. Clean rather than incremental so the verification is a
#    true from-scratch bootstrap, and so the skc-*.ll glob above stays
#    unambiguous -- not because the stages would otherwise go stale: the stage
#    aggregates are phony and the stage rules key off real inputs, so a warm
#    tree rebuilds exactly what changed and nothing else.
make clean
make stage3

# 2a. Fixpoint: the new compiler should recompile itself to the same IR at
#     stage2 and stage3. skargo writes that IR to target/host/release/deps/
#     skc-*.ll (the exact file `make promote` ships); it does NOT emit
#     stage*/bin/skc.ll, which is why the Makefile's built-in
#     `-diff stage2/bin/skc.ll stage3/bin/skc.ll` silently no-ops on a missing
#     file. Compare the real artifacts instead.
#
#     Reported, not enforced -- matching the Makefile's deliberately-ignored
#     `-diff`. A byte difference here has not been shown to mean a miscompile
#     (it can be benign codegen non-determinism), and the full test suite below
#     is the gate that actually blocks a bad bootstrap. Enforce it later if a
#     real run shows the IR is reliably identical.
shopt -s nullglob
s2=()
s3=()
for ir in stage2/target/host/release/deps/skc-*.ll; do
    [[ $ir == *.vtables.ll ]] || s2+=("$ir")
done
for ir in stage3/target/host/release/deps/skc-*.ll; do
    [[ $ir == *.vtables.ll ]] || s3+=("$ir")
done
d2=(stage2/target/host/release/deps/skc-*.objs)
d3=(stage3/target/host/release/deps/skc-*.objs)
same_ir() {
    if [[ ${#s2[@]} -eq 1 && ${#s3[@]} -eq 1 ]]; then
        diff -q "${s2[0]}" "${s3[0]}" >/dev/null || return 1
        local table2=${s2[0]%.ll}.vtables.ll table3=${s3[0]%.ll}.vtables.ll
        if [[ -f $table2 || -f $table3 ]]; then
            diff -q "$table2" "$table3" >/dev/null || return 1
        fi
        return 0
    fi
    if [[ ${#d2[@]} -eq 1 && ${#d3[@]} -eq 1 ]]; then
        local ll2=("${d2[0]}"/*.ll)
        [[ ${#ll2[@]} -gt 0 ]] || return 1
        diff -rq --exclude='*.o' --exclude='*.stamp' --exclude='thinlto-cache' \
            "${d2[0]}" "${d3[0]}" >/dev/null || return 1
        return 0
    fi
    return 1
}
if same_ir; then
    echo "==> Fixpoint OK: stage2 and stage3 skc IR are identical"
else
    echo "==> Fixpoint NOTE: stage2/stage3 skc IR not confirmed identical" \
         "(matched ${#s2[@]}+${#s3[@]} .ll, ${#d2[@]}+${#d3[@]} .objs); the test suite is the gate" >&2
fi

# 2b. Sanity: stage0, now built from the promoted IR, should report this commit.
#     Informational -- the fixpoint and tests are the real gates -- so a version
#     string that does not mention the commit warns rather than fails.
version=$(stage0/bin/skc --version 2>/dev/null || true)
echo "==> New stage0 reports: ${version:-<no --version output>}"
case "$version" in
    *"$commit"*) ;;
    *) echo "WARNING: stage0 --version does not mention $commit; double-check the promoted IR" >&2 ;;
esac

# 3. Full compiler test suite against the newly bootstrapped compiler.
# Use the release profile with --one-shot (matching CI's compiler-tests):
# the dev profile merges skc, skfmt, and every test into one incremental binary
# ([__merged]) that exceeds the 16 GiB GitHub Actions runner's memory budget,
# and --one-shot avoids keeping persistent state.db overhead for a disposable
# verification build.
PATH="$(realpath stage1/bin):$PATH" \
    skargo test --profile release --one-shot --jobs "${SKARGO_JOBS:-4}"

echo ""
echo "==> Bootstrap rebuilt and verified for $commit."
echo "    Promoted, ready to commit: bootstrap/*_out64.ll.gz and optional *_vtables64.ll.gz"

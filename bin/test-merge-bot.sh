#!/usr/bin/env bash
# Unit tests for bin/merge-bot.sh (invoked via `bin/merge-bot.sh --selftest`).
# shellcheck disable=SC1091,SC2034,SC2153,SC2154
set -euo pipefail

TEST_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
MERGE_BOT_LIB_ONLY=1
source "$TEST_DIR/merge-bot.sh"

# ---------------------------------------------------------------------------
# selftest: exercise the jq classification/estimate/scan/pick logic on fixtures
# ---------------------------------------------------------------------------

cmd_selftest() {
    local fails=0
    check() { # name expected actual
        if [ "$2" = "$3" ]; then
            echo "ok - $1"
        else
            echo "FAIL - $1: expected [$2] got [$3]"
            fails=$((fails + 1))
        fi
    }

    # Fixtures use the skip layout: run them against the DEFAULT heuristic,
    # regardless of any MERGE_BOT_PATH_EST override in the environment.
    local saved_body=$PATH_EST_BODY
    PATH_EST_BODY=$(default_path_est_body)
    build_jq_defs "$PATH_EST_BODY"
    build_jq_programs

    local fx
    fx=$(jq -n '[
      # 0: green + auto-merge + up-to-date (wall 120s) -> ready, wait bucket
      {number: 1, title: "green up-to-date", headRefName: "a", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "CLEAN", mergeable: "MERGEABLE", headRefOid: "aaa",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:02:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:02:00Z"}],
       files: [{path: "skiplang/compiler/src/x.sk"}]},
      # 1: green + auto-merge + BEHIND (wall 600s) -> ready, rebase bucket
      {number: 2, title: "green behind", headRefName: "b", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "bbb",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:10:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:10:00Z"}],
       files: [{path: "README.md"}]},
      # 2: RED CI + auto-merge + BLOCKED -> never considered
      {number: 3, title: "red CI", headRefName: "c", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE", headRefOid: "ccc",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: compiler", state: "FAILURE", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"},
         {__typename: "CheckRun", name: "actionlint", conclusion: "FAILURE", status: "COMPLETED", startedAt: "2026-11-20T10:00:00Z", completedAt: "2026-11-20T10:01:00Z"}],
       files: [{path: ".github/workflows/x.yml"}]},
      # 3: no auto-merge -> never considered
      {number: 4, title: "no auto-merge", headRefName: "d", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: null,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "ddd", statusCheckRollup: [], files: []},
      # 4: draft -> never considered
      {number: 5, title: "draft", headRefName: "e", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: true, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "CLEAN", mergeable: "MERGEABLE", headRefOid: "eee",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}],
       files: []},
      # 5: green + BEHIND, doc-only, wall 300s -> rebase bucket, est 300
      {number: 6, title: "green behind doc-only", headRefName: "f", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "fff",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"}],
       files: [{path: "HACKING.md"}, {path: "www/docs_site/x.md"}]},
      # 6: green + CONFLICTING, compiler paths, wall 1500s -> rebase bucket, est 1500
      {number: 7, title: "green conflicting compiler", headRefName: "g", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BLOCKED", mergeable: "CONFLICTING", headRefOid: "ggg",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:25:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:25:00Z"}],
       files: [{path: "skiplang/compiler/src/pass.sk"}]},
      # 7: fork head WITH "allow edits from maintainers" (maintainerCanModify) -> considered (wall 900s)
      {number: 8, title: "fork with maintainer edits", headRefName: "h", author: {login: "x"},
       headRepositoryOwner: {login: "someone-else"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "hhh",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:15:00Z"},
         {__typename: "StatusContext", context: "ci/circleci: ci/all-checks", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:15:00Z"}],
       files: []},
      # 8: skip label -> never considered
      {number: 9, title: "labelled", headRefName: "i", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [{name: "do-not-merge"}], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "iii",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []},
      # 9: pending CI -> not ready yet
      {number: 10, title: "pending CI", headRefName: "j", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "jjj",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "PENDING"}], files: []},
      # 10: est-only fixture, no rollup, doc-only paths -> path heuristic 120
      {number: 11, title: "est doc-only", headRefName: "k", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "kkk", statusCheckRollup: [],
       files: [{path: "HACKING.md"}]},
      # 11: est-only fixture, no rollup, compiler path -> 1500
      {number: 12, title: "est compiler", headRefName: "l", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: {mergeMethod: "MERGE"},
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "lll", statusCheckRollup: [],
       files: [{path: "skiplang/compiler/src/pass.sk"}]},
      # 12: fork head WITHOUT maintainer edits -> never considered
      {number: 13, title: "fork no maintainer edits", headRefName: "m", author: {login: "x"},
       headRepositoryOwner: {login: "someone-else"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: false,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "mmm",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS", startedAt: "2026-11-20T10:00:00Z", createdAt: "2026-11-20T10:05:00Z"}],
       files: []}
    ]')

    check "green+auto+up-to-date is considered" \
        "true" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[0]' <<<"$fx")" | jq -r .considered)"
    check "its ciState is green and it is up-to-date" \
        "green/true" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[0]' <<<"$fx")" | jq -r '.ciState + "/" + (.upToDate|tostring)')"
    check "green+auto+BEHIND is considered and needs rebase" \
        "true/true" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[1]' <<<"$fx")" | jq -r '(.considered|tostring) + "/" + (.needsRebase|tostring)')"
    check "red CI is not considered (even with auto-merge)" \
        "red/false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[2]' <<<"$fx")" | jq -r '.ciState + "/" + (.considered|tostring)')"
    check "red CI names failed checks" \
        '["ci/circleci: compiler","actionlint"]' "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[2]' <<<"$fx")" | jq -c .failed_checks)"
    check "no auto-merge is not considered" \
        "false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[3]' <<<"$fx")" | jq -r .considered)"
    check "draft is not considered" \
        "false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[4]' <<<"$fx")" | jq -r .considered)"
    check "pending CI is not ready yet" \
        "pending/false" "$(jq "$JQ_CLASSIFY" <<<"$(jq '.[9]' <<<"$fx")" | jq -r '.ciState + "/" + (.considered|tostring)')"

    check "est: last pipeline wall (120s)" \
        "120" "$(jq "$JQ_EST" <<<"$(jq '.[0]' <<<"$fx")")"
    check "est: last pipeline wall (600s)" \
        "600" "$(jq "$JQ_EST" <<<"$(jq '.[1]' <<<"$fx")")"
    check "est: doc-only heuristic" \
        "20" "$(jq "$JQ_EST" <<<"$(jq '.[10]' <<<"$fx")")"
    check "est: compiler heuristic" \
        "480" "$(jq "$JQ_EST" <<<"$(jq '.[11]' <<<"$fx")")"
    check "est: skargo / sql / skipruntime-ts / bin heuristics" \
        "480/220/240/75" "$(
            printf '%s/%s/%s/%s' \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/skargo/src/main.sk"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"sql/Makefile"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skipruntime-ts/Makefile"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"bin/merge-bot.sh"}]}')"
        )"
    check "est: prelude subpaths (src 480s vs tests 160s vs ts 240s vs runtime/tests 240s) and pipeline.yml (480s)" \
        "480/160/240/240/480" "$(
            printf '%s/%s/%s/%s/%s' \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/prelude/src/skstore/Context.sk"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/prelude/tests/skfs/TestFixpoint.sk"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/prelude/ts/wasm/src/sk_node.ts"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/prelude/runtime/tests/run.sh"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":".buildkite/pipeline.yml"}]}')"
        )"
    check "est: multi-StatusContext CircleCI wall time (startedAt span)" \
        "104" "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-10T10:00:00Z"},{"__typename":"StatusContext","context":"ci/circleci: ci/all-checks","state":"SUCCESS","startedAt":"2026-12-10T10:01:44Z"}],"files":[{"path":"bin/merge-bot.sh"}]}')"
    check "est: ignores SKIPPED CheckRun fired later on label (e.g. docker-publish dispatch)" \
        "112" "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-11T11:11:05Z"},{"__typename":"StatusContext","context":"ci/circleci: ci/all-checks","state":"SUCCESS","startedAt":"2026-12-11T11:12:57Z"},{"__typename":"CheckRun","name":"dispatch","conclusion":"SKIPPED","startedAt":"2026-12-11T11:35:10Z","completedAt":"2026-12-11T11:35:09Z"}],"files":[{"path":"bin/merge-bot.sh"}]}')"
    check "est: ignores partial pipeline_wall while CI is pending (falls back to observedCiSeconds then path_est)" \
        "840/480" "$(
            printf '%s/%s' \
                "$(jq "$JQ_EST" <<<'{"observedCiSeconds":840,"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-11T11:00:00Z"},{"__typename":"StatusContext","context":"ci/circleci: compiler","state":"PENDING","startedAt":"2026-12-11T11:00:10Z"}],"files":[{"path":"skiplang/compiler/src/foo.sk"}]}')" \
                "$(jq "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: setup","state":"SUCCESS","startedAt":"2026-12-11T11:00:00Z"},{"__typename":"StatusContext","context":"ci/circleci: compiler","state":"PENDING","startedAt":"2026-12-11T11:00:10Z"}],"files":[{"path":"skiplang/compiler/src/foo.sk"}]}')"
        )"
    check "est: uses observedCiSeconds when pipeline_wall is 0 (single-StatusContext repo like skjs)" \
        "275" "$(jq "$JQ_EST" <<<'{"observedCiSeconds":275,"statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS","startedAt":"2026-12-11T11:00:00Z"}],"files":[{"path":"src/index.ts"}]}')"
    local obs_td obs_saved_state
    obs_td=$(mktemp -d)
    obs_saved_state=$STATE_DIR
    STATE_DIR=$obs_td
    record_ci_duration 42 10
    record_ci_duration 43 245
    check "observed-ci: records >=15s durations and attaches observedCiSeconds" \
        "null/245" "$(printf '[{"number":42},{"number":43}]' | attach_observed_ci | jq -r '(.[0].observedCiSeconds|tostring) + "/" + (.[1].observedCiSeconds|tostring)')"
    check "observed-ci: attach_observed_ci single works with explicit PR number (wait_phase shape)" \
        "245/null" "$(
            printf '%s/%s' \
                "$(printf '{"state":"OPEN","statusCheckRollup":[]}' | attach_observed_ci single 43 | jq -r '.observedCiSeconds|tostring')" \
                "$(printf '{"state":"OPEN","statusCheckRollup":[]}' | attach_observed_ci single 99 | jq -r '.observedCiSeconds|tostring')"
        )"
    seed_observed_ci_from_prs '[
      {"number":44,"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","description":"Build #343 passed (7 minutes, 48 seconds)"}]},
      {"number":45,"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE","description":"Build #344 failed (32 seconds)"}]},
      {"number":46,"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"PENDING","description":"Build #345 started"}]},
      {"number":47,"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","description":"Build #346 passed (10 seconds)"}]}
    ]'
    check "observed-ci: seed_observed_ci_from_prs persists green >=15s runs and ignores red/pending/short" \
        "245/468/null/null/null" "$(printf '[{"number":43},{"number":44},{"number":45},{"number":46},{"number":47}]' | attach_observed_ci | jq -r '[.[].observedCiSeconds | tostring] | join("/")')"
    check "observed-ci: pending wait_phase eval reuses seeded pre-rebase green duration" \
        "468" "$(printf '{"state":"OPEN","headRefOid":"newsha","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"labels":[],"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"PENDING","description":"Build #352 started"}],"files":[{"path":"skiplang/compiler/src/x.sk"}]}' | attach_observed_ci single 44 | jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .est")"
    check "observed-ci: resolve_observed_ci_seconds prefers exact Buildkite pipeline_wall over inflated wait elapsed" \
        "75/245/" "$(
            printf '%s/%s/%s' \
                "$(resolve_observed_ci_seconds '{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","description":"Build #319 passed (1 minute, 15 seconds)"}]}' 112)" \
                "$(resolve_observed_ci_seconds '{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS"}]}' 245)" \
                "$(resolve_observed_ci_seconds '{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE","description":"Build #320 failed (32 seconds)"}]}' '')"
        )"
    check "est: red fast-fail does not under-estimate compiler PR (uses observedCiSeconds or max(wall, path_est))" \
        "480/510" "$(
            printf '%s/%s' \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE","description":"Build #320 failed (32 seconds)"}],"files":[{"path":"skiplang/compiler/src/a.sk"}]}')" \
                "$(jq -r "$JQ_EST" <<<'{"observedCiSeconds":510,"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE","description":"Build #320 failed (32 seconds)"}],"files":[{"path":"skiplang/compiler/src/a.sk"}]}')"
        )"
    STATE_DIR=$obs_saved_state
    rm -rf "$obs_td"

    local scan
    scan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_SCAN" <<<"$fx")
    check "scan keeps green+auto-merge PRs incl. forks with maintainer edits (red/no-auto/draft/labelled/pending/fork-no-mcm dropped)" \
        "[1,6,2,8,7]" "$(jq -c '[.[].number]' <<<"$scan")"
    check "scan sorts up-to-date first, then fastest expected CI (300s #6, 600s #2, 900s fork #8, 1500s #7)" \
        "[1,6,2,8,7]" "$(jq -c '[.[].number]' <<<"$scan")"
    check "scan marks the wait vs rebase buckets" \
        "[true,false,false,false,false]" "$(jq -c '[.[].upToDate]' <<<"$scan")"
    check "scan flags the fork PR and its head repo url" \
        "true|https://github.com/someone-else/skip.git" \
        "$(jq -r '[.[] | select(.number == 8) | (.fork|tostring) + "|" + .headRepoUrl] | .[0]' <<<"$scan")"
    check "fork PR without maintainer edits is never considered" \
        "[]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$(jq '[.[12]]' <<<"$fx")" | jq -c .)"

    # stacked PR detection: non-main base or "Stacked on #N" where #N is open -> deferred;
    # "Stacked on #999" where #999 is not open (already merged) -> eligible
    local fx_stacked
    fx_stacked=$(jq '. + [
      {number: 20, title: "stacked by base", baseRefName: "b", headRefName: "s1", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "CLEAN", mergeable: "MERGEABLE", headRefOid: "s20",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []},
      {number: 21, title: "stacked on open #2", baseRefName: "main", headRefName: "s2", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "s21",
       body: "Stacked on #2 (parent still open).",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []},
      {number: 22, title: "stacked on merged #999", baseRefName: "main", headRefName: "s3", author: {login: "x"},
       headRepositoryOwner: {login: "SkipLabs"}, headRepository: {name: "skip"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, maintainerCanModify: true,
       mergeStateStatus: "BEHIND", mergeable: "MERGEABLE", headRefOid: "s22",
       body: "Stacked on #999 (already merged).",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: setup", state: "SUCCESS"}], files: []}
    ]' <<<"$fx")
    check "scan defers stacked PRs (non-main base #20 and open parent #21) but keeps #22 whose parent #999 merged" \
        "[1,6,22,2,8,7]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_SCAN" <<<"$fx_stacked" | jq -c '[.[].number]')"

    # merge-queue label: PRs without autoMergeRequest but with merge-queue label are considered
    local fx_qlabel qscan
    fx_qlabel='[
      {"number": 40, "title": "label clean", "baseRefName": "main", "headRefName": "q40",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q40",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []},
      {"number": 41, "title": "label behind", "baseRefName": "main", "headRefName": "q41",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "BEHIND", "mergeable": "MERGEABLE", "headRefOid": "q41",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []},
      {"number": 42, "title": "label stacked on #40", "baseRefName": "q40", "headRefName": "q42",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q42",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []}
    ]'
    qscan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_qlabel")
    check "queue label: scan includes clean #40 and behind #41, defers stacked #42" \
        "[40,41]" "$(jq -c '[.[].number]' <<<"$qscan")"
    check "queue label: pick flags viaLabel on up-to-date PR (#40)" \
        '{"action":"wait","pr":40,"viaLabel":true}' "$(jq -c "$JQ_PICK" <<<"$qscan")"
    local fx_qmulti qmulti_scan
    fx_qmulti=$(jq '. + [
      {"number": 43, "title": "clean compiler label (1500s)", "baseRefName": "main", "headRefName": "q43", "body": "",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q43",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}],
       "files": [{"path": "skiplang/compiler/src/foo.sk"}]},
      {"number": 44, "title": "clean docs label (60s)", "baseRefName": "main", "headRefName": "q44", "body": "",
       "author": {"login": "x"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [{"name": "merge-queue"}], "isDraft": false, "autoMergeRequest": null, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "q44",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}],
       "files": [{"path": "README.md"}]}
    ]' <<<"$fx_qlabel")
    qmulti_scan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_qmulti")
    check "queue label: pick prefers longest expected CI among up-to-date green PRs (#43 660s over #40 300s and #44 30s)" \
        '{"action":"wait","pr":43,"viaLabel":true}' "$(jq -c "$JQ_PICK" <<<"$qmulti_scan")"
    check "queue label: pick flags viaLabel on behind PR (#41)" \
        '{"action":"rebase","pr":41,"est":300,"viaLabel":true}' "$(jq -c "$JQ_PICK" <<<"$(jq 'map(select(.number != 40))' <<<"$qscan")")"
    check "queue label: board shows clean #40, behind #41, and stacked #42" \
        "40:wait-merge,41:rebase,42:stacked" "$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx_qlabel" | jq -r '[.[] | "\(.number):\(.bucket)"] | sort | join(",")')"

    check "pick: up-to-date green PR wins (wait for merge before any rebase)" \
        '{"action":"wait","pr":1}' "$(jq -c "$JQ_PICK" <<<"$scan")"
    check "pick: without up-to-date PRs, fastest expected CI rebase first" \
        '{"action":"rebase","pr":6,"est":300}' "$(jq -c "$JQ_PICK" <<<"$(jq 'map(select(.number != 1))' <<<"$scan")")"
    check "pick: nothing ready -> idle" \
        '{"action":"idle"}' "$(jq -c "$JQ_PICK" <<<"[]")"

    # startup in-flight guard: only auto-merge + up-to-date + pending CI PRs
    local fx_inflight
    fx_inflight=$(jq '. + [
      {number: 30, title: "in-flight up-to-date pending", baseRefName: "main", headRefName: "f30",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}], files: []},
      {number: 31, title: "pending without auto-merge", baseRefName: "main", headRefName: "f31",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: null, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}], files: []},
      {number: 32, title: "pending on non-main base", baseRefName: "feat/other", headRefName: "f32",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}], files: []},
      {number: 33, title: "red and still running", baseRefName: "main", headRefName: "f33",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [
         {__typename: "StatusContext", context: "ci/circleci: lint", state: "FAILURE"},
         {__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}
       ], files: []}
    ]' <<<"$fx")
    check "inflight: selects only auto-merge + up-to-date + non-red pending CI PR (#30, ignoring BEHIND #10 / no-auto #31 / non-main #32 / red+running #33)" \
        "[30]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_INFLIGHT" <<<"$fx_inflight" | jq -c '[.[].number]')"
    local fx_racing
    fx_racing=$(jq '. + [
      {number: 34, title: "racing compiler (1500s)", baseRefName: "main", headRefName: "f34",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}],
       files: [{path: "skiplang/compiler/src/foo.sk"}]},
      {number: 35, title: "racing docs (60s)", baseRefName: "main", headRefName: "f35",
       headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false,
       autoMergeRequest: {mergeMethod: "MERGE"}, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE",
       statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "PENDING"}],
       files: [{path: "README.md"}]}
    ]' <<<"$fx_inflight")
    check "inflight: sorts multiple racing PRs by longest expected CI first (#34 660s, #30 300s, #35 30s)" \
        "[34,30,35]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_INFLIGHT" <<<"$fx_racing" | jq -c '[.[].number]')"

    # wait evaluation: post-push lag guards against stale DIRTY / stale CI failure
    local w_old_dirty w_new_dirty w_old_fail w_new_fail w_new_behind w_merged
    w_old_dirty='{"state":"OPEN","mergeStateStatus":"DIRTY","mergeable":"CONFLICTING","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"oldsha","statusCheckRollup":[]}'
    w_new_dirty='{"state":"OPEN","mergeStateStatus":"DIRTY","mergeable":"CONFLICTING","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"newsha","statusCheckRollup":[]}'
    w_old_fail='{"state":"OPEN","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"oldsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"FAILURE"}]}'
    w_new_fail='{"state":"OPEN","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"FAILURE"}]}'
    w_new_behind='{"state":"OPEN","mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}]}'
    w_merged='{"state":"MERGED","mergeStateStatus":"UNKNOWN","mergeable":"UNKNOWN","autoMergeRequest":null,"headRefOid":"newsha","statusCheckRollup":[]}'
    check "wait-eval: ignores old head DIRTY before new headRefOid appears" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_old_dirty")"
    check "wait-eval: ignores old head CI failure before new headRefOid appears" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_old_fail")"
    check "wait-eval: suppresses DIRTY during post-push settle window" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_new_dirty")"
    check "wait-eval: reports stale on DIRTY once settle window expires" \
        "stale" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_new_dirty")"
    check "wait-eval: suppresses CI failure during post-push settle window" \
        "wait" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_new_fail")"
    check "wait-eval: reports ci-failed once settle window expires" \
        "ci-failed" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_new_fail")"
    local w_bk_fail
    w_bk_fail='{"state":"OPEN","headRefOid":"newsha","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"labels":[],"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE"}]}'
    check "wait-eval: reports ci-failed on red buildkite/* StatusContext" \
        "ci-failed" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_bk_fail")"
    local bk_green_fx bk_red_fx
    bk_green_fx='[{"number":71,"title":"bk green","baseRefName":"main","headRefName":"b71","author":{"login":"x"},"headRepositoryOwner":{"login":"mistralai"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h71","observedCiSeconds":185,"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","createdAt":"2026-12-15T10:00:00Z"}],"files":[{"path":"bin/merge-bot.sh"}]}]'
    bk_red_fx='[{"number":72,"title":"bk red","baseRefName":"main","headRefName":"b72","author":{"login":"x"},"headRepositoryOwner":{"login":"mistralai"},"headRepository":{"name":"skjs"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","headRefOid":"h72","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skjs","state":"FAILURE","createdAt":"2026-12-15T10:00:00Z"}],"files":[{"path":"src/index.ts"}]}]'
    check "scan+pick: single buildkite/skip StatusContext uses observedCiSeconds and picks rebase" \
        '{"action":"rebase","pr":71,"est":185}' \
        "$(jq --arg owner mistralai --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$bk_green_fx" | jq -c "$JQ_PICK")"
    check "scan-red: detects failing single buildkite/skjs StatusContext" \
        '["buildkite/skjs"]' \
        "$(jq --arg owner mistralai --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN_RED" <<<"$bk_red_fx" | jq -c '.[0].failed_checks')"
    # Org-wide security CheckRuns (Wiz, GitGuardian) completing before Buildkite
    # posts `buildkite/*` must NOT make ci_state green or trigger ready-to-merge.
    local sec_only='{"state":"OPEN","headRefOid":"sec1","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"labels":[{"name":"merge-queue"}],"statusCheckRollup":[{"__typename":"CheckRun","name":"GitGuardian Security Checks","status":"COMPLETED","conclusion":"SUCCESS","startedAt":"2026-12-16T10:00:00Z","completedAt":"2026-12-16T10:00:05Z"},{"__typename":"CheckRun","name":"Wiz SAST Scanner","status":"COMPLETED","conclusion":"NEUTRAL","startedAt":"2026-12-16T10:00:00Z","completedAt":"2026-12-16T10:00:10Z"}]}'
    check "ci_state: Wiz+GitGuardian without buildkite/* stays pending" \
        "pending" "$(jq -r "$JQ_CLASSIFY | .ciState" <<<"$sec_only")"
    check "wait-eval: Wiz+GitGuardian without buildkite/* waits (no premature ready-to-merge)" \
        "wait" "$(jq -r --arg head "sec1" --argjson head_seen 1 --argjson push_lag 0 --arg qlabel "merge-queue" "$JQ_WAIT_EVAL | .action" <<<"$sec_only")"

    # Once buildkite/skip succeeds alongside Wiz+GitGuardian, ci_state is green
    # and pipeline_wall ignores Wiz/GitGuardian timestamps (falling back to observed/path_est).
    local bk_plus_sec='{"state":"OPEN","headRefOid":"sec2","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"files":[{"path":"README.md"}],"statusCheckRollup":[{"__typename":"CheckRun","name":"GitGuardian Security Checks","status":"COMPLETED","conclusion":"SUCCESS","startedAt":"2026-12-16T10:00:00Z","completedAt":"2026-12-16T10:00:05Z"},{"__typename":"CheckRun","name":"Wiz SAST Scanner","status":"COMPLETED","conclusion":"SUCCESS","startedAt":"2026-12-16T10:00:00Z","completedAt":"2026-12-16T10:00:15Z"},{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","startedAt":"2026-12-16T10:15:00Z"}]}'
    check "ci_state: buildkite/skip + Wiz/GitGuardian is green" \
        "green" "$(jq -r "$JQ_CLASSIFY | .ciState" <<<"$bk_plus_sec")"
    check "est: Wiz/GitGuardian timestamps excluded from pipeline_wall (uses path_est 20)" \
        "20" "$(jq -r "$JQ_EST" <<<"$bk_plus_sec")"
    # Buildkite StatusContext.description carries exact finished duration (hours/minutes/seconds).
    check "est: parses Buildkite StatusContext description (26s / 635s / 3723s / pending->path_est)" \
        "26/635/3723/480" "$(
            printf '%s/%s/%s/%s' \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","description":"Build #77 passed (26 seconds)"}],"files":[{"path":"README.md"}]}')" \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","description":"Build #70 passed (10 minutes, 35 seconds)"}],"files":[{"path":"skiplang/compiler/src/a.sk"}]}')" \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE","description":"Build #1 failed (1 hour, 2 minutes, 3 seconds)"}],"files":[{"path":"bin/merge-bot.sh"}]}')" \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"PENDING","description":"Build #79 started"}],"files":[{"path":"skiplang/compiler/src/a.sk"}]}')"
        )"
    check "est: leaf skiplang/* package heuristic (160s) vs pipeline generator (480s)" \
        "160/480" "$(
            printf '%s/%s' \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":"skiplang/filin/src/Main.sk"}]}')" \
                "$(jq -r "$JQ_EST" <<<'{"statusCheckRollup":[],"files":[{"path":".buildkite/generate_pipeline.py"}]}')"
        )"
    check "wait-eval: reports stale on BEHIND with completed rollup after settle" \
        "stale" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_new_behind")"
    check "wait-eval: reports merged immediately even during settle window" \
        "merged" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_merged")"
    check "wait-eval: if head was already seen and later force-pushed dirty, reports stale" \
        "stale" "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_old_dirty")"
    local w_qlabel w_qclean w_auto_clean
    w_qlabel='{"state":"OPEN","mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","autoMergeRequest":null,"labels":[{"name":"merge-queue"}],"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"PENDING"}]}'
    w_qclean='{"state":"OPEN","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","autoMergeRequest":null,"labels":[{"name":"merge-queue"}],"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}]}'
    w_auto_clean='{"state":"OPEN","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","autoMergeRequest":{"mergeMethod":"MERGE"},"labels":[],"headRefOid":"newsha","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}]}'
    check "wait-eval: PR queued via merge-queue label (no autoMergeRequest) stays in wait while CI pending" \
        "wait" "$(jq -r --arg head "" --arg qlabel merge-queue --argjson head_seen 0 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_qlabel")"
    check "wait-eval: up-to-date CLEAN green PR with merge-queue label triggers ready-to-merge after settle" \
        "ready-to-merge/wait/wait" "$(
            printf '%s/%s/%s' \
                "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_qclean")" \
                "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_qclean")" \
                "$(jq -r --arg head newsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_auto_clean")"
        )"
    check "wait_track_head: keeps/matches/waits within grace, adopts external pushes after head_seen or grace expiry" \
        "keep/matched/waiting-for-head/adopt-moved/adopt-overwritten" "$(
            printf '%s/%s/%s/%s/%s' \
                "$(wait_track_head extsha "" 0 0 60)" \
                "$(wait_track_head newsha newsha 0 5 60)" \
                "$(wait_track_head oldsha newsha 0 10 60)" \
                "$(wait_track_head extsha newsha 1 10 60)" \
                "$(wait_track_head extsha newsha 0 60 60)"
        )"
    local w_ext_clean
    w_ext_clean='{"state":"OPEN","mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","autoMergeRequest":null,"labels":[{"name":"merge-queue"}],"headRefOid":"extsha","statusCheckRollup":[{"__typename":"CheckRun","name":"Wiz SAST Scanner","status":"COMPLETED","conclusion":"NEUTRAL"},{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS","description":"Build #413 passed (6 minutes, 43 seconds)"}]}'
    check "wait-eval: after adopting externally pushed CLEAN green head (+ NEUTRAL Wiz), waits through settle then ready-to-merge" \
        "wait/ready-to-merge" "$(
            printf '%s/%s' \
                "$(jq -r --arg head extsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 1 "$JQ_WAIT_EVAL | .action" <<<"$w_ext_clean")" \
                "$(jq -r --arg head extsha --arg qlabel merge-queue --argjson head_seen 1 --argjson push_lag 0 "$JQ_WAIT_EVAL | .action" <<<"$w_ext_clean")"
        )"
    check "pick: up-to-date green PR with both auto-merge and merge-queue label flags hasQueueLabel for direct merge" \
        '{"action":"wait","pr":50,"hasQueueLabel":true}' \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<'[{"number":50,"title":"both auto and label","baseRefName":"main","headRefName":"b50","author":{"login":"x"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[{"name":"merge-queue"}],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"CLEAN","mergeable":"MERGEABLE","headRefOid":"h50","statusCheckRollup":[{"__typename":"StatusContext","context":"ci/circleci: build","state":"SUCCESS"}],"files":[]}]' | jq -c "$JQ_PICK")"

    check "scan-red keeps only red-CI auto-merge PRs (fixture #3)" \
        "[3]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '["do-not-merge"]' "$JQ_SCAN_RED" <<<"$fx" | jq -c '[.[].number]')"
    check "scan-red marks the failing checks" \
        '["ci/circleci: compiler","actionlint"]' "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN_RED" <<<"$fx" | jq -c '.[0].failed_checks')"
    check "scan-red-noauto also selects red PRs without auto-merge" \
        "[99]" "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN_RED_NOAUTO" <<<"$(jq '. + [{number: 99, title: "red no-auto", headRefName: "x", headRepositoryOwner: {login: "SkipLabs"}, labels: [], isDraft: false, autoMergeRequest: null, mergeStateStatus: "BLOCKED", mergeable: "MERGEABLE", statusCheckRollup: [{__typename: "StatusContext", context: "ci/circleci: build", state: "FAILURE"}], files: []}]' <<<"$fx")" | jq -c '[.[].number]')"

    check "board: buckets (rebase first by est, then wait-merge, ci-running, ignored-red)" \
        "6,9,13,2,8,7,1,11,10,12,3|rebase,rebase,rebase,rebase,rebase,rebase,wait-merge,ci-running,ci-running,ci-running,ignored-red" \
        "$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx" | jq -r '[.[] | {n: .number, b: .bucket}] | ([.[].n] | join(",")) + "|" + ([.[].b] | join(","))')"
    check "board: stacked PRs land in dedicated stacked bucket with parent reason" \
        "20:stacked:base=#2,21:stacked:stacked-on=#2,22:rebase:" \
        "$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx_stacked" | jq -r '[.[] | select(.number >= 20) | "\(.number):\(.bucket):\(.stackedReason // "")"] | sort | join(",")')"

    # MERGE_BOT_PATH_EST override: rebuild with a custom path_est body, check
    # it is honored, then restore the DEFAULT heuristic for all subsequent
    # skip-layout fixtures ($saved_body is restored at the end of cmd_selftest
    # so downstream wrappers exporting MERGE_BOT_PATH_EST never leak into later
    # fixtures).
    # shellcheck disable=SC2016 # single quotes intentional: jq program, not shell
    build_jq_defs 'if ($p | all(test("\\.md$"))) then 111 else 222 end'
    build_jq_programs
    check "est: MERGE_BOT_PATH_EST override honored (doc-only -> 111)" \
        "111" "$(jq "$JQ_EST" <<<"$(jq '.[10]' <<<"$fx")")"
    check "est: MERGE_BOT_PATH_EST override honored (non-doc -> 222)" \
        "222" "$(jq "$JQ_EST" <<<"$(jq '.[11]' <<<"$fx")")"
    PATH_EST_BODY=$(default_path_est_body)
    build_jq_defs "$PATH_EST_BODY"
    build_jq_programs
    check "est: default heuristic restored after override check (compiler -> 480)" \
        "480" "$(jq "$JQ_EST" <<<"$(jq '.[11]' <<<"$fx")")"

    # Skargo.toml version fast-path: unit tests on synthetic conflicted files
    local tdir g
    tdir=$(mktemp -d)
    LOG_FILE="$tdir/selftest.log"
    # the e2e rebases below continue rebases (new commits): CI containers have
    # no git identity configured, so provide one for the selftest
    export GIT_AUTHOR_NAME=selftest GIT_AUTHOR_EMAIL=selftest@t
    export GIT_COMMITTER_NAME=selftest GIT_COMMITTER_EMAIL=selftest@t
    cat >"$tdir/Skargo.toml" <<'EOF'
[package]
name = "foo"
<<<<<<< HEAD
version = "1.2.0"
=======
version = "1.10.0"
>>>>>>> feat
EOF
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: version-only conflict resolved to higher semver (numeric, not lexical)" \
            "1.10.0" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/Skargo.toml")"
    else
        check "fastpath: version-only conflict resolved to higher semver (numeric, not lexical)" "resolved" "rejected"
    fi
    cat >"$tdir/Skargo.toml" <<'EOF'
[package]
<<<<<<< HEAD
name = "a"
=======
name = "b"
>>>>>>> feat
EOF
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: non-version conflict is rejected" "rejected" "resolved"
    else
        check "fastpath: non-version conflict is rejected" "rejected" "rejected"
    fi
    check "fastpath: rejected file left untouched" "1" "$(grep -c '^<<<<<<<' "$tdir/Skargo.toml")"

    # diff3/zdiff3 conflict markers (with ||||||| base section)
    cat >"$tdir/Skargo.toml" <<'EOF'
[package]
name = "foo"
<<<<<<< HEAD
version = "1.2.0"
||||||| parent of feat
version = "1.1.0"
=======
version = "1.3.0"
>>>>>>> feat
EOF
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: diff3 conflict markers resolved cleanly" \
            "1.3.0" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/Skargo.toml")"
    else
        check "fastpath: diff3 conflict markers resolved cleanly" "resolved" "rejected"
    fi

    # file without conflict markers (e.g. modify/delete) must be rejected
    printf '[package]\nname = "foo"\nversion = "1.0.0"\n' >"$tdir/Skargo.toml"
    if skargo_version_resolve "$tdir" Skargo.toml; then
        check "fastpath: file with no conflict markers is rejected" "rejected" "resolved"
    else
        check "fastpath: file with no conflict markers is rejected" "rejected" "rejected"
    fi

    # end-to-end: rebase conflicting only on Skargo.toml version -> completes
    g="git -c user.email=t@t -c user.name=t -c commit.gpgsign=false"
    mkdir -p "$tdir/repo"
    git -C "$tdir/repo" init -q -b main
    printf '[package]\nname = "x"\nversion = "1.0.0"\n' >"$tdir/repo/Skargo.toml"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm base
    $g -C "$tdir/repo" checkout -qb feat
    printf '[package]\nname = "x"\nversion = "1.2.0"\n' >"$tdir/repo/Skargo.toml"
    $g -C "$tdir/repo" commit -qam bump-feat
    $g -C "$tdir/repo" checkout -q main
    printf '[package]\nname = "x"\nversion = "1.1.0"\n' >"$tdir/repo/Skargo.toml"
    $g -C "$tdir/repo" commit -qam bump-main
    $g -C "$tdir/repo" checkout -q feat
    $g -C "$tdir/repo" rebase main >/dev/null 2>&1 || true # stops on the version conflict
    if try_skargo_version_fastpath "$tdir/repo"; then
        check "fastpath: e2e rebase completed with higher version" \
            "1.2.0" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/repo/Skargo.toml")"
    else
        check "fastpath: e2e rebase completed with higher version" "completed" "failed"
    fi
    # end-to-end bump-kind: base 1.0.0, main bumps minor (1.1.0), PR bumps patch
    # (1.0.1) -> the PR's patch bump is applied on top of main's version (1.1.1),
    # not dropped by a plain "higher wins" (which would give 1.1.0)
    mkdir -p "$tdir/repo2"
    git -C "$tdir/repo2" init -q -b main
    printf '[package]\nname = "x"\nversion = "1.0.0"\n' >"$tdir/repo2/Skargo.toml"
    $g -C "$tdir/repo2" add . && $g -C "$tdir/repo2" commit -qm base
    $g -C "$tdir/repo2" checkout -qb feat
    printf '[package]\nname = "x"\nversion = "1.0.1"\n' >"$tdir/repo2/Skargo.toml"
    $g -C "$tdir/repo2" commit -qam bump-feat-patch
    $g -C "$tdir/repo2" checkout -q main
    printf '[package]\nname = "x"\nversion = "1.1.0"\n' >"$tdir/repo2/Skargo.toml"
    $g -C "$tdir/repo2" commit -qam bump-main-minor
    $g -C "$tdir/repo2" checkout -q feat
    $g -C "$tdir/repo2" rebase main >/dev/null 2>&1 || true
    if try_skargo_version_fastpath "$tdir/repo2"; then
        check "fastpath: PR's bump kind applied on top of main's version (patch over minor -> 1.1.1)" \
            "1.1.1" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/repo2/Skargo.toml")"
        check "fastpath: version-bump-only commit is preserved (not skipped)" \
            "1" "$(git -C "$tdir/repo2" rev-list --count main..HEAD)"
    else
        check "fastpath: PR's bump kind applied on top of main's version (patch over minor -> 1.1.1)" "completed" "failed"
    fi
    # end-to-end stacked PR after parent merged with bumped Skargo.toml (#1911 scenario):
    # parent added a.sk + bumped 1.0.0->1.0.1; child stacked on parent added b.sk + 1.0.1->1.0.2;
    # main moved to 1.0.1, then parent was rebased onto main (a.sk + 1.0.1->1.0.2) and merged;
    # rebasing child onto main must skip parent's already-landed commit instead of creating a
    # phantom 1-line Skargo.toml bump commit, leaving 1 commit and version 1.0.3 (not 1.0.4).
    mkdir -p "$tdir/repo3"
    git -C "$tdir/repo3" init -q -b main
    printf '[package]\nname = "x"\nversion = "1.0.0"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm base
    $g -C "$tdir/repo3" checkout -qb parent
    printf 'a\n' >"$tdir/repo3/a.sk"
    printf '[package]\nname = "x"\nversion = "1.0.1"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm parent-commit
    $g -C "$tdir/repo3" checkout -qb child
    printf 'b\n' >"$tdir/repo3/b.sk"
    printf '[package]\nname = "x"\nversion = "1.0.2"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm child-commit
    # main advances to 1.0.2, and parent is rebased onto main (1.0.2->1.0.3) + merged
    $g -C "$tdir/repo3" checkout -q main
    printf 'other\n' >"$tdir/repo3/other.sk"
    printf '[package]\nname = "x"\nversion = "1.0.2"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm other-pr
    printf 'a\n' >"$tdir/repo3/a.sk"
    printf '[package]\nname = "x"\nversion = "1.0.3"\n' >"$tdir/repo3/Skargo.toml"
    $g -C "$tdir/repo3" add . && $g -C "$tdir/repo3" commit -qm parent-commit-rebased
    # now rebase child onto main
    $g -C "$tdir/repo3" checkout -q child
    $g -C "$tdir/repo3" rebase main >/dev/null 2>&1 || true
    if try_skargo_version_fastpath "$tdir/repo3"; then
        check "fastpath: stacked PR skips already-landed parent commit (1 commit, not 2)" \
            "1" "$(git -C "$tdir/repo3" rev-list --count main..HEAD)"
        check "fastpath: stacked PR bumps Skargo.toml once (1.0.4, not 1.0.5)" \
            "1.0.4" "$(sed -n 's/^version = "\(.*\)"/\1/p' "$tdir/repo3/Skargo.toml")"
        check "fastpath: stacked PR keeps parent+child files intact" \
            "a/b" "$(cat "$tdir/repo3/a.sk")/$(cat "$tdir/repo3/b.sk")"
    else
        check "fastpath: stacked PR skips already-landed parent commit (1 commit, not 2)" "completed" "failed"
    fi
    # end-to-end negative: conflict on a non-Skargo.toml file -> not touched
    git -C "$tdir/repo" rebase --abort 2>/dev/null || true
    $g -C "$tdir/repo" checkout -q main
    printf 'base\n' >"$tdir/repo/README.md"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm readme-base
    $g -C "$tdir/repo" checkout -q feat
    printf 'feat\n' >"$tdir/repo/README.md"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm readme-feat
    $g -C "$tdir/repo" checkout -q main
    printf 'main\n' >"$tdir/repo/README.md"
    $g -C "$tdir/repo" add . && $g -C "$tdir/repo" commit -qm readme-main
    $g -C "$tdir/repo" checkout -q feat
    $g -C "$tdir/repo" rebase main >/dev/null 2>&1 || true
    if try_skargo_version_fastpath "$tdir/repo"; then
        check "fastpath: non-Skargo conflict left for the fixer" "left" "resolved"
    else
        check "fastpath: non-Skargo conflict left for the fixer" "left" "left"
    fi
    git -C "$tdir/repo" rebase --abort 2>/dev/null || true
    rm -rf "$tdir"

    # TUI helpers (ASCII dash char: locale-independent — in the C locale bash
    # counts string length in bytes and multibyte box chars would break)
    check "tui_fmt_dur formats seconds/minutes/hours" "45s/2m/1m44s/1h05m" \
        "$(tui_fmt_dur 45)/$(tui_fmt_dur 120)/$(tui_fmt_dur 104)/$(tui_fmt_dur 3900)"
    check "tui_fit truncates" "hel" "$(tui_fit "hello" 3)"
    check "tui_fit pads" "hi  " "$(tui_fit "hi" 4)"
    check "tui_fit exact" "abc" "$(tui_fit "abc" 3)"
    check "tui_fit expands tabs so lines never wrap" "a  b  " "$(tui_fit $'a\tb' 6)"
    check "tui_fit strips CR and flattens LF" "ab c  " "$(tui_fit $'a\rb\nc' 6)"
    check "tui_hline width (chars)" "20" "$(tui_hline '+' ' Q ' '+' 20 '-' | wc -m | tr -d ' ')"
    check "tui_hline corners" "+- Q  -------+" "$(tui_hline '+' ' Q ' '+' 14 '-')"
    local ell_exp="hello w…" ell_probe="…"
    [ "${#ell_probe}" -gt 1 ] && ell_exp="hello..."
    check "tui_ellipsize: keeps short strings and adds ellipsis when truncated" "hi/${ell_exp}" \
        "$(tui_ellipsize "hi" 8)/$(tui_ellipsize "hello world" 8)"
    tui_wrap "alpha beta gamma delta" 12 "  "
    check "tui_wrap: word-breaks with continuation indent" "alpha beta|  gamma|  delta" \
        "$(IFS='|'; printf '%s' "${TUI_WRAPPED[*]}")"
    tui_wrap "    superlongunbrokentoken" 10 "  "
    check "tui_wrap: hard-breaks indented unbroken token without looping" "    superl|  ongunbro|  kentoken" \
        "$(IFS='|'; printf '%s' "${TUI_WRAPPED[*]}")"
    local td_wrap_out
    td_wrap_out=$(COLUMNS=60 LINES=20 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["[2026-12-11T12:54:06Z] very long log message that definitely exceeds fifty six columns and ends with SENTINEL_TAIL"]}' 5 </dev/null)
    check "tui_fmt_log_line: shortens ISO UTC timestamps to [HH:MM:SS]" "[12:54:06] hi|plain" \
        "$(tui_fmt_log_line "[2026-12-11T12:54:06Z] hi")|$(tui_fmt_log_line "plain")"
    check "tui_draw: wraps long LOG lines and shortens timestamps instead of truncating" "1/1/1" \
        "$(grep -c '\[12:54:06\] very long log' <<<"$td_wrap_out")/$(grep -c 'SENTINEL_TAIL' <<<"$td_wrap_out")/$(grep -vc '2026-12-11T12:54:06Z' <<<"$td_wrap_out" | awk '{print ($1 > 0) ? 1 : 0}')"
    local td_narrow_json td_narrow_80 td_narrow_68
    td_narrow_json='{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[{"number":99,"bucket":"ignored-red","est":120,"mss":"BEHIND","hasAuto":true,"hasLabel":true,"failed":["ci/circleci: super-long-failing-check-name-that-would-starve-titles"],"title":"very long pull request title ending with TITLE_TAIL_OK"}],"work":[],"log":[]}'
    td_narrow_80=$(COLUMNS=80 LINES=24 tui_draw "$td_narrow_json" 5 </dev/null)
    td_narrow_68=$(COLUMNS=68 LINES=24 tui_draw "$td_narrow_json" 5 </dev/null)
    check "tui_draw: hides VIA at 80 cols, hides VIA+STATUS at 68 cols, and wraps full PR title" "0/1/0/1" \
        "$(grep -c '  VIA  ' <<<"$td_narrow_80")/$(grep -c 'STATUS' <<<"$td_narrow_80")/$(grep -c 'STATUS' <<<"$td_narrow_68")/$(grep -c 'TITLE_TAIL_OK' <<<"$td_narrow_68")"
    local tf140 tf80 tf45
    tf140=$(tui_footer 5 140)
    tf80=$(tui_footer 5 80)
    tf45=$(tui_footer 5 45)
    check "tui_footer: adapts cleanly to terminal width without overflowing" "1/1/1/1" \
        "$(( ${#tf140} <= 136 ))/$(( ${#tf80} <= 76 ))/$(( ${#tf45} <= 41 ))/$(grep -c 'q:quit' <<<"$tf45")"

    # tui_size: returns 0 under set -e for normal sizes and clamps tiny sizes
    local ts_rc=0
    COLUMNS=100 LINES=24 tui_size </dev/null || ts_rc=$?
    check "tui_size: normal terminal succeeds under set -e" "0/100/24" "$ts_rc/$TUI_W/$TUI_H"
    ts_rc=0
    COLUMNS=20 LINES=5 tui_size </dev/null || ts_rc=$?
    check "tui_size: clamps tiny terminal to 40x10" "0/40/10" "$ts_rc/$TUI_W/$TUI_H"

    # tui_draw + tui_dispatch_key: selection, status bar, and help overlay
    local td_json td_out td_rc
    td_json='{"now":"2026-12-09T00:00:00Z","repo":"SkipLabs/skip","alive":"not running","state_dir":"/tmp","decision":{"action":"rebase","pr":10,"est":120},"dash":[{"number":10,"bucket":"rebase","est":120,"mss":"BEHIND","hasAuto":true,"hasLabel":false,"title":"first"},{"number":11,"bucket":"wait-merge","est":60,"mss":"CLEAN","hasAuto":false,"hasLabel":true,"viaLabel":true,"title":"second"},{"number":12,"bucket":"ignored-red","est":900,"mss":"DIRTY","hasAuto":true,"hasLabel":true,"failed":["ci/circleci: compiler-tests","actionlint"],"title":"broken"}],"work":[],"log":[]}'
    UI_SEL_IDX=0 UI_HELP=0 UI_MSG="hello"
    td_out=$(COLUMNS=120 LINES=24 tui_draw "$td_json" 5 </dev/null)
    check "tui_draw: renders selected marker on first row" "1" "$(grep -c '▸ #10' <<<"$td_out")"
    check "tui_draw: renders PR title when stackedReason is empty" "1" "$(grep -c 'first' <<<"$td_out")"
    check "tui_draw: aligns queue columns with header (incl. VIA)" "1" "$(grep -c 'PR.*BUCKET.*VIA.*DETAIL.*STATUS.*TITLE' <<<"$td_out")"
    check "tui_draw: shows queue source (auto/label/auto+lbl) and failing check name" "1/1/1" \
        "$(grep -c '#10.*auto.*est=2m' <<<"$td_out")/$(grep -c '#11.*label.*est=1m' <<<"$td_out")/$(grep -c '#12.*auto+lbl.*red: compiler-tests +1' <<<"$td_out")"
    check "tui_draw: queue header excludes already-green wait-merge from active est total" "1" \
        "$(grep -c 'QUEUE (3 PRs · ~2m est)' <<<"$td_out")"
    local td_rem_out
    td_rem_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T10:05:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[{"bucket":"ci-running","number":21,"est":480,"mss":"BLOCKED","checksKind":"buildkite","bkBuild":351,"bkStartedAt":"2026-12-10T10:02:00Z","hasAuto":true,"title":"running"},{"bucket":"rebase","number":22,"est":120,"mss":"BEHIND","hasAuto":true,"title":"queued"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: queue header subtracts elapsed time for ci-running PRs (300s rem + 120s = 7m)" "1" \
        "$(grep -c 'QUEUE (2 PRs · ~7m est)' <<<"$td_rem_out")"
    check "tui_draw: renders status message" "1" "$(grep -c 'hello' <<<"$td_out")"
    check "tui_draw: hides IN-FLIGHT WORKTREES when empty" "0" "$(grep -c 'IN-FLIGHT WORKTREES' <<<"$td_out")"
    local td_wt_out
    td_wt_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","now_local":"14:32:05","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[{"name":"pr-42","head":"abc1234","branch":"feat","dirty":"no"}],"log":[]}' 5 </dev/null)
    check "tui_draw: shows local clock in header and IN-FLIGHT WORKTREES when non-empty" "1/1/1" \
        "$(grep -c '14:32:05' <<<"$td_wt_out")/$(grep -c 'IN-FLIGHT WORKTREES' <<<"$td_wt_out")/$(grep -c 'pr-42  head=abc1234' <<<"$td_wt_out")"
    local td_inf td_inf_out
    td_inf='{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","current_action":"waiting for CI on PR #2066","current_action_elapsed_s":372,"state_dir":"/tmp","decision":{"action":"wait-inflight","pr":2066,"count":2,"next":{"action":"rebase","pr":2055,"est":120}},"racing":[{"number":2066,"mergeStateStatus":"BLOCKED","checksDone":14,"checksTotal":22,"title":"first racer"},{"number":2068,"mergeStateStatus":"BLOCKED","checksDone":3,"checksTotal":5,"title":"second racer"}],"dash":[{"number":2066,"bucket":"ci-running","est":900,"mss":"BLOCKED","checksDone":14,"checksTotal":22,"title":"first racer"},{"number":2055,"bucket":"rebase","est":120,"mss":"BEHIND","title":"queued next"}],"work":[],"log":[]}'
    td_inf_out=$(COLUMNS=120 LINES=24 tui_draw "$td_inf" 5 </dev/null)
    check "tui_draw: renders current action with elapsed time" "1" "$(grep -c '▶ current: waiting for CI on PR #2066 (6m12s)' <<<"$td_inf_out")"
    check "tui_draw: waiting for CI shows next=waiting for merge then queued PR, and excludes active PR from QUEUE" "1/0/1" \
        "$(grep -c 'next:    waiting for merge on PR #2066 · then REBASE #2055 (est 2m)' <<<"$td_inf_out")/$(grep -c '#2066.*ci-running' <<<"$td_inf_out")/$(grep -c 'QUEUE (1 PR · ~2m est)' <<<"$td_inf_out")"
    check "tui_draw: renders RACING with check progress for both racers" "1/1/1" "$(grep -c 'RACING (up-to-date' <<<"$td_inf_out")/$(grep -c '#2066.*14/22 checks.*first racer' <<<"$td_inf_out")/$(grep -c '#2068.*3/5 checks.*second racer' <<<"$td_inf_out")"
    local td_fix_out td_mrg_out td_idle_inf_out
    td_fix_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","current_action":"fixing CI on PR #2126 (fixer agent, attempt 1/2)","current_action_elapsed_s":45,"decision":{"action":"idle"},"dash":[{"number":2126,"bucket":"ignored-red","est":120,"mss":"BLOCKED","title":"being fixed"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: fixing CI shows next=waiting for CI and excludes active PR from QUEUE" "1/0" \
        "$(grep -c 'next:    waiting for CI on PR #2126' <<<"$td_fix_out")/$(grep -c '#2126.*ignored-red' <<<"$td_fix_out")"
    td_mrg_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","current_action":"waiting for merge on PR #2126","decision":{"action":"rebase","pr":2055,"est":120},"dash":[{"number":2126,"bucket":"wait-merge","est":60,"mss":"CLEAN","title":"merging now"},{"number":2055,"bucket":"rebase","est":120,"mss":"BEHIND","title":"next pr"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: waiting for merge shows next queued PR and excludes active PR from QUEUE" "1/0/1" \
        "$(grep -c 'next:    REBASE #2055 (est 2m)' <<<"$td_mrg_out")/$(grep -c '#2126.*wait-merge' <<<"$td_mrg_out")/$(grep -c '#2055.*rebase' <<<"$td_mrg_out")"
    td_idle_inf_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"not running","decision":{"action":"wait-inflight","pr":2066,"count":2,"next":{"action":"rebase","pr":2055,"est":120}},"racing":[{"number":2066,"mergeStateStatus":"BLOCKED","checksDone":14,"checksTotal":22,"title":"first racer"},{"number":2068,"mergeStateStatus":"BLOCKED","checksDone":3,"checksTotal":5,"title":"second racer"}],"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: when stopped, wait-inflight shows racing count and next est" "1" \
        "$(grep -c 'next:    wait on 2 racing PRs (up-to-date + CI running) · then REBASE #2055 (est 2m)' <<<"$td_idle_inf_out")"
    local td_one_racer_out
    td_one_racer_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"wait-inflight","pr":2066,"count":1,"next":{"action":"idle"}},"racing":[{"number":2066,"mergeStateStatus":"BLOCKED","checksDone":14,"checksTotal":22,"title":"only racer"}],"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: hides RACING section when only 1 PR is in-flight" "0" "$(grep -c 'RACING (up-to-date' <<<"$td_one_racer_out")"
    # Buildkite single-line status + Wiz/GitGuardian security CheckRuns:
    # 1) Security CheckRuns are excluded from CI checks (no misleading "3/4 checks").
    local bk_run_fx='[{"number":79,"title":"bk running","baseRefName":"main","headRefName":"b79","author":{"login":"x"},"headRepositoryOwner":{"login":"mistralai"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","headRefOid":"h79","observedCiSeconds":660,"statusCheckRollup":[{"__typename":"CheckRun","name":"Wiz SAST Scanner","status":"COMPLETED","conclusion":"SUCCESS"},{"__typename":"CheckRun","name":"Wiz Data Scanner","status":"COMPLETED","conclusion":"SUCCESS"},{"__typename":"CheckRun","name":"GitGuardian Security Checks","status":"COMPLETED","conclusion":"SUCCESS"},{"__typename":"StatusContext","context":"buildkite/skip","state":"PENDING","description":"Build #79 started","createdAt":"2026-12-16T10:00:00Z","targetUrl":"https://buildkite.com/mistralai/skip/builds/79"}],"files":[{"path":"skiplang/compiler/src/a.sk"}]}]'
    local bk_dash_j
    bk_dash_j=$(jq -c --arg base main --arg qlabel merge-queue "$JQ_DASH | .[0]" <<<"$bk_run_fx")
    check "JQ_DASH: excludes Wiz/GitGuardian from CI check counts and identifies buildkite #79" \
        "buildkite/0/1/79/3/3/660" \
        "$(jq -r '[.checksKind, (.checksDone|tostring), (.checksTotal|tostring), (.bkBuild|tostring), (.secDone|tostring), (.secTotal|tostring), (.est|tostring)] | join("/")' <<<"$bk_dash_j")"
    local td_bk_out
    td_bk_out=$(COLUMNS=120 LINES=24 tui_draw "$(jq -nc --argjson row "$bk_dash_j" '{now:"2026-12-16T10:03:20Z",repo:"mistralai/skip",alive:"RUNNING (pid 1)",decision:{action:"idle"},dash:[$row],work:[],log:[]}')" 5 </dev/null)
    check "tui_draw: single-line Buildkite shows bk #79 elapsed/~est instead of 3/4 checks" \
        "1/0" "$(grep -c 'bk #79 3m20s/~11m' <<<"$td_bk_out")/$(grep -c '3/4 checks' <<<"$td_bk_out")"

    # 2) With Buildkite API .bkJobs attached, shows real per-job progress ("14/34 jobs").
    local bk_jobs_j
    bk_jobs_j=$(jq -c --arg base main --arg qlabel merge-queue '.[0] += {bkJobs:{build:79,done:14,running:3,total:34}} | '"$JQ_DASH"' | .[0]' <<<"$bk_run_fx")
    check "JQ_DASH: uses .bkJobs for checksKind=jobs and real 14/34 counts" \
        "jobs/14/34/3" \
        "$(jq -r '[.checksKind, (.checksDone|tostring), (.checksTotal|tostring), (.bkRunning|tostring)] | join("/")' <<<"$bk_jobs_j")"
    local td_bkj_out
    td_bkj_out=$(COLUMNS=120 LINES=24 tui_draw "$(jq -nc --argjson row "$bk_jobs_j" '{now:"2026-12-16T10:03:20Z",repo:"mistralai/skip",alive:"RUNNING (pid 1)",decision:{action:"idle"},dash:[$row],work:[],log:[]}')" 5 </dev/null)
    check "tui_draw: renders Buildkite per-job progress as 14/34 jobs" \
        "1" "$(grep -c '14/34 jobs' <<<"$td_bkj_out")"

    # 3) Before Buildkite posts (only Wiz/GitGuardian completed), shows CI queued ~est.
    local bk_q_fx='[{"number":80,"title":"bk queued","baseRefName":"main","headRefName":"b80","author":{"login":"x"},"headRepositoryOwner":{"login":"mistralai"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","headRefOid":"h80","observedCiSeconds":30,"statusCheckRollup":[{"__typename":"CheckRun","name":"Wiz SAST Scanner","status":"COMPLETED","conclusion":"SUCCESS"}],"files":[{"path":"README.md"}]}]'
    local bk_q_j td_bkq_out
    bk_q_j=$(jq -c --arg base main --arg qlabel merge-queue "$JQ_DASH | .[0]" <<<"$bk_q_fx")
    td_bkq_out=$(COLUMNS=120 LINES=24 tui_draw "$(jq -nc --argjson row "$bk_q_j" '{now:"2026-12-16T10:00:05Z",repo:"mistralai/skip",alive:"RUNNING (pid 1)",decision:{action:"idle"},dash:[$row],work:[],log:[]}')" 5 </dev/null)
    check "tui_draw: Wiz-only pending PR shows CI queued ~30s instead of 1/1 checks" \
        "queued/1/0" "$(jq -r .checksKind <<<"$bk_q_j")/$(grep -c 'CI queued ~30s' <<<"$td_bkq_out")/$(grep -c '1/1 checks' <<<"$td_bkq_out")"
    check "tui_draw: renders prominent DAEMON RUNNING banner and header badge" "1/1" \
        "$(grep -c '● DAEMON RUNNING (pid 1)' <<<"$td_inf_out")/$(grep -c '\[RUNNING\]' <<<"$td_inf_out")"
    local td_stale td_stale_out td_err_out
    td_stale='{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skjs","alive":"not running (stale lock, pid 25289)","state_dir":"/tmp","decision":{"action":"rebase","pr":1341,"est":900},"dash":[],"work":[],"log":[]}'
    td_stale_out=$(COLUMNS=100 LINES=24 tui_draw "$td_stale" 5 </dev/null)
    check "tui_draw: renders prominent DAEMON STOPPED banner with stale lock info" "1/1" \
        "$(grep -c '○ DAEMON STOPPED — press s to start  (stale lock, pid 25289)' <<<"$td_stale_out")/$(grep -c '\[STOPPED\]' <<<"$td_stale_out")"
    td_err_out=$(COLUMNS=100 LINES=24 tui_draw '{"error":"board_data failed (gh/jq?)"}' 5 </dev/null)
    check "tui_draw: renders error JSON cleanly without failing" "1" \
        "$(grep -c 'board_data failed (gh/jq?)' <<<"$td_err_out")"
    UI_ROW_COUNT=2 UI_SEL_IDX=0 UI_HELP=0
    td_rc=0; tui_dispatch_key "DOWN" || td_rc=$?
    check "tui_dispatch_key DOWN: moves selection to index 1 (rc=3 local redraw)" "1/3" "$UI_SEL_IDX/$td_rc"
    td_rc=0; tui_dispatch_key "?" || td_rc=$?
    check "tui_dispatch_key ?: toggles help overlay (rc=3)" "1/3" "$UI_HELP/$td_rc"
    td_out=$(COLUMNS=100 LINES=24 tui_draw "$td_json" 5)
    check "tui_draw: help overlay shows keybindings" "1" "$(grep -c 'KEYBINDINGS' <<<"$td_out")"
    td_rc=0; tui_dispatch_key "q" || td_rc=$?
    check "tui_dispatch_key q: signals quit (rc=1)" "1" "$td_rc"
    td_rc=0; tui_dispatch_key "d" || td_rc=$?
    check "tui_dispatch_key d: signals detach (rc=2)" "2" "$td_rc"
    td_rc=0; tui_dispatch_key "L" || td_rc=$?
    check "tui_dispatch_key L: toggles full-screen LOG (rc=3)" "1/3" "$UI_LOG_FULL/$td_rc"
    local td_log_out
    td_log_out=$(COLUMNS=100 LINES=10 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["line-1","line-2","line-3","line-4","line-5","line-6","line-7","line-8","line-9","line-10"],"log_age_s":12}' 5 </dev/null)
    check "tui_draw: full-screen LOG shows freshness and tail, hides QUEUE" "1/0/1" \
        "$(grep -c 'LOG (last: 12s ago' <<<"$td_log_out")/$(grep -c 'QUEUE (' <<<"$td_log_out")/$(grep -c 'line-10' <<<"$td_log_out")"
    td_rc=0; tui_dispatch_key "g" || td_rc=$?
    td_log_out=$(COLUMNS=100 LINES=10 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["line-1","line-2","line-3","line-4","line-5","line-6","line-7","line-8","line-9","line-10"],"log_age_s":12}' 5 </dev/null)
    check "tui_draw: scrolling to top (g) shows oldest line-1 and hides line-10" "1/0" \
        "$(grep -c 'line-1 ' <<<"$td_log_out")/$(grep -c 'line-10' <<<"$td_log_out")"
    td_rc=0; tui_dispatch_key "G" || td_rc=$?
    check "tui_dispatch_key G: jumps back to tail (UI_LOG_SCROLL=0)" "0/3" "$UI_LOG_SCROLL/$td_rc"
    td_rc=0; tui_dispatch_key "ESC" || td_rc=$?
    check "tui_dispatch_key ESC: closes full-screen LOG (rc=3)" "0/3" "$UI_LOG_FULL/$td_rc"
    UI_SEL_PR="12"
    td_rc=0; tui_dispatch_key "ENTER" || td_rc=$?
    check "tui_dispatch_key ENTER: toggles PR detail view (rc=3)" "1/3" "$UI_DETAIL/$td_rc"
    local td_det_out
    td_det_out=$(COLUMNS=100 LINES=24 tui_draw "$td_json" 5 </dev/null)
    check "tui_draw: inline PR detail shows failing checks" "1/1/1" \
        "$(grep -c 'PR #12 DETAIL' <<<"$td_det_out")/$(grep -c 'ci/circleci: compiler-tests' <<<"$td_det_out")/$(grep -c 'actionlint' <<<"$td_det_out")"
    td_rc=0; tui_dispatch_key "ESC" || td_rc=$?
    check "tui_dispatch_key ESC: closes PR detail view (rc=3)" "0/3" "$UI_DETAIL/$td_rc"
    td_rc=0; tui_dispatch_key "!" || td_rc=$?
    check "tui_dispatch_key !: signals reload (rc=4)" "4" "$td_rc"
    UI_UPDATE_BLOB="deadbeef"
    td_log_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","now_local":"14:32:05","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows update badge in header when UI_UPDATE_BLOB is set" "1" "$(grep -c '\[update: !\]' <<<"$td_log_out")"
    local lead_exp="‹567890" lead_probe="‹"
    [ "${#lead_probe}" -gt 1 ] && lead_exp="<567890"
    check "tui_slice_pan: shifts right with leading indicator and ellipsizes" "$lead_exp" \
        "$(tui_slice_pan "01234567890" 10 5)"
    td_rc=0; tui_dispatch_key "w" || td_rc=$?
    check "tui_dispatch_key w: toggles wrap off (rc=3)" "0/0/3" "$UI_WRAP/$UI_PAN/$td_rc"
    td_rc=0; tui_dispatch_key "RIGHT" || td_rc=$?
    check "tui_dispatch_key RIGHT: pans +12 in nowrap mode (rc=3)" "0/12/3" "$UI_WRAP/$UI_PAN/$td_rc"
    local td_pan_out
    td_pan_out=$(COLUMNS=60 LINES=20 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":["01234567890123456789012345678901234567890123456789012345PAN_VISIBLE"]}' 5 </dev/null)
    check "tui_draw: shows [pan +12] badge and reveals panned tail" "1/1" \
        "$(grep -c '\[pan +12\]' <<<"$td_pan_out")/$(grep -c 'PAN_VISIBLE' <<<"$td_pan_out")"
    td_rc=0; tui_dispatch_key "LEFT" || td_rc=$?
    check "tui_dispatch_key LEFT: pans back to 0 (rc=3)" "0/3" "$UI_PAN/$td_rc"
    td_rc=0; tui_dispatch_key "w" || td_rc=$?
    check "tui_dispatch_key w: toggles wrap back on (rc=3)" "1/0/3" "$UI_WRAP/$UI_PAN/$td_rc"
    UI_SEL_IDX=0 UI_SEL_PR="" UI_ROW_COUNT=0 UI_MSG="" UI_HELP=0 UI_LOG_FULL=0 UI_WRAP=1 UI_PAN=0 UI_UPDATE_BLOB=""

    # bot_pid: empty with no lock, empty with stale lock, returns pid when alive
    local bpdir saved_bp_sd
    bpdir=$(mktemp -d)
    saved_bp_sd=$STATE_DIR
    STATE_DIR=$bpdir
    check "bot_pid: empty when no lock dir" "" "$(bot_pid)"
    mkdir -p "$bpdir/lock.d"
    echo "99999999" >"$bpdir/lock.d/pid"
    check "bot_pid: empty when lock pid is stale" "" "$(bot_pid)"
    echo "$$" >"$bpdir/lock.d/pid"
    check "bot_pid: returns live pid" "$$" "$(bot_pid)"
    STATE_DIR=$saved_bp_sd
    rm -rf "$bpdir"

    # log deduplication: when stderr is redirected to LOG_FILE, log() writes once (not twice)
    local lfile saved_lf saved_lsif
    lfile=$(mktemp)
    saved_lf=$LOG_FILE saved_lsif=$LOG_STDERR_IS_FILE
    (
        LOG_FILE=$lfile
        init_log_file
        log "dedup-check"
    ) 2>>"$lfile"
    check "log: writes once when stderr is redirected to LOG_FILE" "1" "$(grep -c 'dedup-check' "$lfile")"
    LOG_FILE=$lfile LOG_STDERR_IS_FILE=0
    log "separate-check" 2>/dev/null
    check "log: writes to LOG_FILE when stderr is separate" "1" "$(grep -c 'separate-check' "$lfile")"
    LOG_FILE=$saved_lf LOG_STDERR_IS_FILE=$saved_lsif
    rm -f "$lfile"

    # self-update plan: origin has a newer script than the running one
    local su saved_sd saved_clone saved_state
    su=$(mktemp -d)
    git -C "$su" init -q -b main work
    mkdir -p "$su/work/bin"
    printf '#!/bin/sh\necho v1\n' >"$su/work/bin/merge-bot.sh"
    $g -C "$su/work" add . && $g -C "$su/work" commit -qm v1
    git -C "$su" clone -q --bare work bare.git
    git -C "$su" clone -q bare.git clone
    git -C "$su" clone -q bare.git run
    # push v2 to the bare origin
    printf '#!/bin/sh\necho v2\n' >"$su/work/bin/merge-bot.sh"
    $g -C "$su/work" commit -qam v2
    git -C "$su/work" push -q "$su/bare.git" main
    saved_sd=$SCRIPT_DIR saved_clone=$CLONE saved_state=$STATE_DIR
    SCRIPT_DIR="$su/run/bin" CLONE="$su/clone" STATE_DIR="$su/state" LOG_FILE="$su/state.log"
    mkdir -p "$STATE_DIR"
    local plan
    plan=$(self_update_plan)
    check "self-update: detects newer script on origin/main" \
        "$(git -C "$su/bare.git" rev-parse main:bin/merge-bot.sh)" "$plan"
    # local uncommitted modifications -> no auto-update
    printf '#!/bin/sh\necho local\n' >"$su/run/bin/merge-bot.sh"
    check "self-update: skipped when running file has local modifications" "" "$(self_update_plan)"
    # running exactly origin/main's version -> no update
    git -C "$su/run" fetch -q origin main
    git -C "$su/run" reset -q --hard origin/main
    check "self-update: empty when running version matches origin/main" "" "$(self_update_plan)"
    # wrapper scenario (skjs): the script lives in repo A, but cwd/$CLONE is
    # repo B whose origin/main has a DIFFERENT bin/merge-bot.sh (the wrapper).
    # The plan must compare against the script's own repo (A), not $CLONE (B).
    git -C "$su" init -q -b main other
    mkdir -p "$su/other/bin"
    printf '#!/bin/sh\nexec ../skip/bin/merge-bot.sh "$@"\n' >"$su/other/bin/merge-bot.sh"
    $g -C "$su/other" add . && $g -C "$su/other" commit -qm wrapper
    git -C "$su" clone -q --bare other other.git
    git -C "$su/other" remote add origin "$su/other.git"
    CLONE="$su/other"
    check "self-update: ignores \$CLONE repo when script lives elsewhere (wrapper loop)" "" "$(self_update_plan)"
    # loop breaker: downloaded copy in state dir skips when MERGE_BOT_UPDATED_BLOB matches
    cp "$su/work/bin/merge-bot.sh" "$su/state/merge-bot.sh"
    SCRIPT_DIR="$su/state" CLONE="$su/other"
    MERGE_BOT_SOURCE_REPO="$su/run" MERGE_BOT_SOURCE_REL="bin/merge-bot.sh" \
        MERGE_BOT_UPDATED_BLOB="$(git -C "$su/bare.git" rev-parse main:bin/merge-bot.sh)"
    check "self-update: downloaded copy matching origin/main does not re-update" "" "$(self_update_plan)"
    # push v3 to bare origin -> downloaded copy in state dir CAN update again!
    printf '#!/bin/sh\necho v3\n' >"$su/work/bin/merge-bot.sh"
    $g -C "$su/work" commit -qam v3
    git -C "$su/work" push -q "$su/bare.git" main
    check "self-update: downloaded copy updates again when v3 lands on origin/main" \
        "$(git -C "$su/bare.git" rev-parse main:bin/merge-bot.sh)" "$(self_update_plan)"
    # without MERGE_BOT_SOURCE_REPO (e.g. legacy state dir copy), stays safe
    unset MERGE_BOT_SOURCE_REPO MERGE_BOT_SOURCE_REL MERGE_BOT_UPDATED_BLOB
    check "self-update: loop breaker when state dir has no source repo" "" "$(self_update_plan)"
    # self_update_exec_args: daemon always re-execs with run --headless
    local -a saved_sa=("${SELF_ARGS[@]+"${SELF_ARGS[@]}"}")
    local -a saved_sga=("${SELF_GLOBAL_ARGS[@]+"${SELF_GLOBAL_ARGS[@]}"}")
    local saved_ihr=$IN_HEADLESS_RUN
    SELF_GLOBAL_ARGS=(--dry-run --poll-seconds 30)
    SELF_ARGS=(--dry-run --poll-seconds 30 run)
    IN_HEADLESS_RUN=1
    self_update_exec_args
    check "self-update: daemon re-exec forces --headless" \
        "--dry-run --poll-seconds 30 run --headless" "${SELF_UPDATE_ARGS[*]}"
    IN_HEADLESS_RUN=0
    SELF_ARGS=(--dry-run process 42)
    self_update_exec_args
    check "self-update: non-daemon re-exec preserves SELF_ARGS" \
        "--dry-run process 42" "${SELF_UPDATE_ARGS[*]}"
    SELF_ARGS=("${saved_sa[@]+"${saved_sa[@]}"}")
    SELF_GLOBAL_ARGS=("${saved_sga[@]+"${saved_sga[@]}"}")
    IN_HEADLESS_RUN=$saved_ihr
    CLONE="$su/clone"
    SCRIPT_DIR=$saved_sd CLONE=$saved_clone STATE_DIR=$saved_state LOG_FILE="$tdir/selftest.log"
    rm -rf "$su"
    # clean_worktree_build_artifacts: removes untracked *.d/*.o and ignored files, keeps source files
    local cw_dir="$tdir/cw-test"
    git init -q -b main "$cw_dir"
    printf 'ignored.tmp\n' >"$cw_dir/.gitignore"
    printf 'int main(){}\n' >"$cw_dir/main.c"
    $g -C "$cw_dir" add .gitignore main.c && $g -C "$cw_dir" commit -qm init
    touch "$cw_dir/gc_heap.d" "$cw_dir/gc_heap.o" "$cw_dir/ignored.tmp" "$cw_dir/keep.sk"
    clean_worktree_build_artifacts "$cw_dir"
    check "clean_worktree_build_artifacts: removes .d/.o/ignored and keeps untracked .sk" \
        "?? keep.sk" "$(git -C "$cw_dir" status --porcelain)"
    rm -rf "$cw_dir"
    # gh_retry: retries transient HTTP 504 and succeeds; does not retry HTTP 404
    local gr_dir="$tdir/gh-retry-test" gr_out gr_rc
    mkdir -p "$gr_dir"
    cat >"$gr_dir/fake-gh" <<'FAKEGH'
#!/usr/bin/env bash
cfile=$1; mode=$2
n=$(cat "$cfile" 2>/dev/null || echo 0)
n=$((n + 1))
echo "$n" >"$cfile"
if [ "$mode" = "504" ] && [ "$n" -lt 3 ]; then
    echo "HTTP 504: 504 Gateway Timeout (https://api.github.com/graphql)" >&2
    exit 1
elif [ "$mode" = "404" ]; then
    echo "HTTP 404: Not Found" >&2
    exit 1
fi
echo '{"ok":true}'
FAKEGH
    chmod +x "$gr_dir/fake-gh"
    local saved_gh=$GH_BIN saved_gr=$GH_RETRIES saved_gs=$GH_RETRY_BASE_SLEEP
    GH_BIN="$gr_dir/fake-gh" GH_RETRIES=3 GH_RETRY_BASE_SLEEP=0
    gr_out=$(gh_retry "$gr_dir/c504" 504 2>/dev/null)
    check "gh_retry: retries HTTP 504 and succeeds on 3rd attempt" '{"ok":true}/3' "$gr_out/$(cat "$gr_dir/c504")"
    gr_rc=0
    gh_retry "$gr_dir/c404" 404 >/dev/null 2>&1 || gr_rc=$?
    check "gh_retry: does not retry HTTP 404" "1/1" "$gr_rc/$(cat "$gr_dir/c404")"
    GH_BIN=$saved_gh GH_RETRIES=$saved_gr GH_RETRY_BASE_SLEEP=$saved_gs
    rm -rf "$gr_dir"
    local pg_rc=0
    (REPO="SkipLabs/skip" pr_guard "" 99 >/dev/null 2>&1) || pg_rc=$?
    check "pr_guard: rejects empty JSON with rc 1 (not EXIT_NOT_READY)" "1" "$pg_rc"
    check "tui_effective_interval: active/idle/backoff/cap" "5/15/10/20/60" \
        "$(tui_effective_interval 5 0 0)/$(tui_effective_interval 5 0 1)/$(tui_effective_interval 5 1 0)/$(tui_effective_interval 5 2 0)/$(tui_effective_interval 5 5 0)"
    # prune_orphaned_worktrees: removes merged PR 102 worktree+ref, keeps open PR 101
    local po_dir="$tdir/prune-test"
    mkdir -p "$po_dir/state/work"
    git init -q -b main "$po_dir/repo"
    printf 'x\n' >"$po_dir/repo/f"
    $g -C "$po_dir/repo" add f && $g -C "$po_dir/repo" commit -qm init
    local po_sha
    po_sha=$(git -C "$po_dir/repo" rev-parse HEAD)
    git -C "$po_dir/repo" update-ref refs/remotes/mergebot/pr-101-head "$po_sha"
    git -C "$po_dir/repo" update-ref refs/remotes/mergebot/pr-102-head "$po_sha"
    git -C "$po_dir/repo" worktree add --quiet --detach "$po_dir/state/work/pr-101" "$po_sha"
    git -C "$po_dir/repo" worktree add --quiet --detach "$po_dir/state/work/pr-102" "$po_sha"
    cat >"$po_dir/fake-gh" <<'FAKEPO'
#!/usr/bin/env bash
case "$*" in
    *"pr list"*) echo "101" ;;
    *"pr view 102"*) echo "MERGED" ;;
    *"pr view 101"*) echo "OPEN" ;;
esac
FAKEPO
    chmod +x "$po_dir/fake-gh"
    local saved_cl=$CLONE saved_st=$STATE_DIR saved_gh2=$GH_BIN saved_repo=$REPO
    CLONE="$po_dir/repo" STATE_DIR="$po_dir/state" GH_BIN="$po_dir/fake-gh" REPO="SkipLabs/skip"
    prune_orphaned_worktrees --force
    check "prune_orphaned_worktrees: keeps open PR 101, removes merged PR 102" \
        "1/0/1/0" "$([ -d "$po_dir/state/work/pr-101" ] && echo 1 || echo 0)/$([ -d "$po_dir/state/work/pr-102" ] && echo 1 || echo 0)/$(git -C "$po_dir/repo" show-ref --verify --quiet refs/remotes/mergebot/pr-101-head && echo 1 || echo 0)/$(git -C "$po_dir/repo" show-ref --verify --quiet refs/remotes/mergebot/pr-102-head && echo 1 || echo 0)"
    CLONE=$saved_cl STATE_DIR=$saved_st GH_BIN=$saved_gh2 REPO=$saved_repo
    rm -rf "$po_dir"
    # notify_human: no-op when disabled, invokes custom command when enabled
    local nh_out="$tdir/notify.out" nh_cmd="$tdir/fake-notify.sh" saved_notify=$NOTIFY
    cat >"$nh_cmd" <<FAKENH
#!/usr/bin/env bash
printf '%s|%s\n' "\$1" "\$2" >"$nh_out"
FAKENH
    chmod +x "$nh_cmd"
    NOTIFY=0 MERGE_BOT_NOTIFY_CMD="$nh_cmd" notify_human "t" "m"
    check "notify_human: no-op when NOTIFY=0" "0" "$([ -f "$nh_out" ] && echo 1 || echo 0)"
    NOTIFY=1 MERGE_BOT_NOTIFY_CMD="$nh_cmd" notify_human "merge-bot" "PR #99 failed"
    check "notify_human: invokes MERGE_BOT_NOTIFY_CMD when NOTIFY=1" "merge-bot|PR #99 failed" "$(cat "$nh_out" 2>/dev/null || true)"
    NOTIFY=$saved_notify
    unset MERGE_BOT_NOTIFY_CMD
    rm -f "$nh_out" "$nh_cmd"
    # set_bot_action --keep-ts: preserves original epoch while updating text
    local sba_dir="$tdir/sba" saved_sd_sba=$STATE_DIR
    mkdir -p "$sba_dir"
    STATE_DIR="$sba_dir"
    printf '1700000000\tinitial action\n' >"$sba_dir/current-action"
    set_bot_action --keep-ts "waiting on PR #42 (3/5 checks · checked 12:34:56)"
    check "set_bot_action --keep-ts preserves start timestamp" \
        $'1700000000\twaiting on PR #42 (3/5 checks · checked 12:34:56)' "$(cat "$sba_dir/current-action")"
    # pause/resume: TUI key p toggles $STATE_DIR/paused and banner shows PAUSED
    local td_pause_out p_rc=0
    td_pause_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","paused":true,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders DAEMON PAUSED banner and [PAUSED] badge" "1/1" \
        "$(grep -c '⏸ DAEMON PAUSED' <<<"$td_pause_out")/$(grep -c '\[PAUSED\]' <<<"$td_pause_out")"
    tui_dispatch_key "p" || p_rc=$?
    check "tui_dispatch_key p: creates paused marker" "0/1" "$p_rc/$([ -f "$sba_dir/paused" ] && echo 1 || echo 0)"
    p_rc=0; tui_dispatch_key "p" || p_rc=$?
    check "tui_dispatch_key p: removes paused marker on second press" "0/0" "$p_rc/$([ -f "$sba_dir/paused" ] && echo 1 || echo 0)"
    # record_history + H history overlay + today_stats banner
    record_history 2116 "merged" "rebase" 185
    record_history 2055 "ci-failed" "red-after-fix" 420
    check "record_history: appends valid JSONL entries" "2/2116/ci-failed" \
        "$(wc -l <"$sba_dir/history.jsonl" | tr -d ' ')/$(head -n 1 "$sba_dir/history.jsonl" | jq -r .pr)/$(tail -n 1 "$sba_dir/history.jsonl" | jq -r .outcome)"
    local h_rc=0 td_hist_out
    tui_dispatch_key "H" || h_rc=$?
    td_hist_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","today_stats":{"merged":4,"failed":1},"history":[{"date":"2026-12-11","time":"11:05:00","pr":2116,"outcome":"merged","dur_s":185,"detail":"rebase"}],"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows today_stats on daemon banner and H history overlay" "3/1/1/1" \
        "$h_rc/$(grep -c 'today: 4 merged, 1 failed' <<<"$td_hist_out")/$(grep -c 'RECENT MERGE HISTORY' <<<"$td_hist_out")/$(grep -c '#2116.*merged.*3m5s' <<<"$td_hist_out")"
    h_rc=0; tui_dispatch_key "ESC" || h_rc=$?
    check "tui_dispatch_key ESC: closes history overlay" "0/3" "$UI_HISTORY/$h_rc"
    # JQ_BOT_DISABLED + UI_SKIPPED overlay
    local fx_bd bd_out td_sk_out
    fx_bd='[
      {"number": 71, "title": "bot disabled me", "isDraft": false, "autoMergeRequest": null, "labels": [], "mergeStateStatus": "BEHIND", "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: build", "state": "SUCCESS"}], "comments": [{"body": "**merge-bot:** disabled auto-merge due to conflict"}]},
      {"number": 72, "title": "still auto-merged", "isDraft": false, "autoMergeRequest": {"mergeMethod": "MERGE"}, "labels": [], "mergeStateStatus": "BEHIND", "statusCheckRollup": [], "comments": [{"body": "**merge-bot:** disabled auto-merge"}]},
      {"number": 73, "title": "no bot comment", "isDraft": false, "autoMergeRequest": null, "labels": [], "mergeStateStatus": "CLEAN", "statusCheckRollup": [], "comments": [{"body": "looks good"}]}
    ]'
    bd_out=$(jq -c --arg qlabel merge-queue "$JQ_BOT_DISABLED" <<<"$fx_bd")
    check "JQ_BOT_DISABLED: selects only open un-queued PRs with merge-bot disabled comment" "[71]" "$(jq -c '[.[].number]' <<<"$bd_out")"
    UI_SKIPPED=1 UI_SKIPPED_JSON="$bd_out" UI_SKIPPED_IDX=0
    td_sk_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"SkipLabs/skip","alive":"RUNNING (pid 1)","decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders BOT-DISABLED PRs overlay" "1/1" \
        "$(grep -c 'BOT-DISABLED PRs' <<<"$td_sk_out")/$(grep -c '▸ #71.*green.*BEHIND.*bot disabled me' <<<"$td_sk_out")"
    h_rc=0; tui_dispatch_key "ESC" || h_rc=$?
    check "tui_dispatch_key ESC: closes bot-disabled overlay" "0/3" "$UI_SKIPPED/$h_rc"
    UI_SKIPPED_JSON='[]'
    # JQ_DEPENDABOT + dependabot_already_nudged
    local fx_dep dep_out
    fx_dep='[
      {"number": 81, "title": "bump foo", "author": {"login": "app/dependabot"}, "isDraft": false, "headRefName": "dependabot/npm/foo", "headRefOid": "aaa111", "mergeStateStatus": "BEHIND", "autoMergeRequest": null, "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: build", "state": "SUCCESS"}], "comments": []},
      {"number": 82, "title": "bump bar", "author": {"login": "dependabot[bot]"}, "isDraft": false, "headRefName": "dependabot/npm/bar", "headRefOid": "bbb222", "mergeStateStatus": "BEHIND", "autoMergeRequest": {"mergeMethod": "REBASE"}, "statusCheckRollup": [], "comments": [{"body": "looks safe\n\n-- AI-generated review by Mistral Vibe; model version not pinned in this session."}]},
      {"number": 83, "title": "bump baz", "author": {"login": "app/dependabot"}, "isDraft": false, "headRefName": "dependabot/npm/baz", "headRefOid": "ccc333", "mergeStateStatus": "CLEAN", "autoMergeRequest": null, "statusCheckRollup": [], "comments": [{"body": "hold\n\n-- AI-generated review by Mistral Vibe"}]},
      {"number": 84, "title": "human pr", "author": {"login": "mbouaziz"}, "isDraft": false, "headRefName": "feat/x", "headRefOid": "ddd444", "mergeStateStatus": "BEHIND", "autoMergeRequest": null, "statusCheckRollup": [], "comments": []}
    ]'
    dep_out=$(jq -c --arg marker "$DEPENDABOT_REVIEW_MARKER" "$JQ_DEPENDABOT" <<<"$fx_dep")
    check "JQ_DEPENDABOT: classifies new/retry/other and ignores human PRs" "[81]/[82]/[83]" \
        "$(jq -c '[.new[].number]' <<<"$dep_out")/$(jq -c '[.retry[].number]' <<<"$dep_out")/$(jq -c '[.other[].number]' <<<"$dep_out")"
    dependabot_mark_nudged 82 "bbb222"
    check "dependabot_already_nudged: dedupes same pr:head_oid and allows new head" "0/1" \
        "$(dependabot_already_nudged 82 bbb222 && echo 0 || echo 1)/$(dependabot_already_nudged 82 bbb333 && echo 0 || echo 1)"
    local fx_depscan
    fx_depscan='[
      {"number": 91, "title": "dep behind", "baseRefName": "main", "headRefName": "dep/1", "body": "",
       "author": {"login": "app/dependabot"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [], "isDraft": false, "autoMergeRequest": {"mergeMethod": "REBASE"}, "maintainerCanModify": true,
       "mergeStateStatus": "BEHIND", "mergeable": "MERGEABLE", "headRefOid": "d91",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []},
      {"number": 92, "title": "dep clean", "baseRefName": "main", "headRefName": "dep/2", "body": "",
       "author": {"login": "app/dependabot"}, "headRepositoryOwner": {"login": "SkipLabs"}, "headRepository": {"name": "skip"},
       "labels": [], "isDraft": false, "autoMergeRequest": {"mergeMethod": "REBASE"}, "maintainerCanModify": true,
       "mergeStateStatus": "CLEAN", "mergeable": "MERGEABLE", "headRefOid": "d92",
       "statusCheckRollup": [{"__typename": "StatusContext", "context": "ci/circleci: setup", "state": "SUCCESS"}], "files": []}
    ]'
    check "JQ_SCAN: never hand-rebases behind Dependabot PRs (#91 skipped, clean #92 kept)" "[92]" \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_depscan" | jq -c '[.[].number]')"
    # UI_DEPENDABOT overlay + dependabot_open badge
    UI_DEPENDABOT=1 UI_DEP_JSON="$dep_out" UI_DEP_IDX=0
    local td_dep_out
    td_dep_out=$(COLUMNS=100 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"SkipLabs/skjs","alive":"RUNNING (pid 1)","dependabot_open":3,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows dependabot_open badge and DEPENDABOT PRs overlay" "1/1/1/1" \
        "$(grep -c 'dependabot: 3 (D)' <<<"$td_dep_out")/$(grep -c 'DEPENDABOT PRs' <<<"$td_dep_out")/$(grep -c '▸ NEW.*#81.*bump foo' <<<"$td_dep_out")/$(grep -c 'RETRY.*#82.*bump bar' <<<"$td_dep_out")"
    h_rc=0; tui_dispatch_key "ESC" || h_rc=$?
    check "tui_dispatch_key ESC: closes Dependabot overlay" "0/3" "$UI_DEPENDABOT/$h_rc"
    UI_DEP_JSON='{"new":[],"retry":[],"other":[]}'
    check "dependabot: merge method respects branch ruleset allowed_merge_methods over repo rebaseMergeAllowed" \
        "--merge/--rebase/--squash/--rebase/--merge" "$(
            printf '%s/%s/%s/%s/%s' \
                "$(dependabot_merge_method_from_rules true '[{"type":"pull_request","parameters":{"allowed_merge_methods":["merge"]}}]')" \
                "$(dependabot_merge_method_from_rules true '[{"type":"pull_request","parameters":{"allowed_merge_methods":["merge","rebase"]}}]')" \
                "$(dependabot_merge_method_from_rules true '[{"type":"pull_request","parameters":{"allowed_merge_methods":["squash"]}}]')" \
                "$(dependabot_merge_method_from_rules true '[]')" \
                "$(dependabot_merge_method_from_rules false '[]')"
        )"
    local lock_td lock_rc1=0 lock_rc2=0 lock_rc3=0
    lock_td=$(mktemp -d)
    cat >"$lock_td/package-lock.json" <<'EOF'
{
  "name": "wrong-worktree-dir",
  "lockfileVersion": 3,
  "packages": {
    "node_modules/foo": {
      "resolved": "https://packages.brightwind.net/npm/foo/-/foo-1.0.0.tgz"
    }
  }
}
EOF
    dependabot_check_locks --expect-name skip "$lock_td/package-lock.json" >/dev/null 2>&1 || lock_rc1=$?
    dependabot_check_locks --fix --expect-name skip "$lock_td/package-lock.json" >/dev/null 2>&1 || lock_rc2=$?
    dependabot_check_locks --expect-name skip "$lock_td/package-lock.json" >/dev/null 2>&1 || lock_rc3=$?
    check "dependabot_check_locks: detects name/mirror violations, fixes with --fix, and re-checks clean" \
        "1/0/0/skip/https://registry.npmjs.org/foo/-/foo-1.0.0.tgz" \
        "${lock_rc1}/${lock_rc2}/${lock_rc3}/$(jq -r '.name' "$lock_td/package-lock.json")/$(jq -r '.packages["node_modules/foo"].resolved' "$lock_td/package-lock.json")"
    rm -rf "$lock_td"

    # parse_fixer_verdict: OK, RETRIED, RETRY, NONTRIVIAL, and missing file
    local vf_td vf_rc
    vf_td=$(mktemp -d)
    printf 'OK\n' >"$vf_td/ok"
    vf_rc=0; parse_fixer_verdict "$vf_td/ok" "fallback" || vf_rc=$?
    check "parse_fixer_verdict: OK" "0/ok/" "$vf_rc/$FIXER_OUTCOME/$FIXER_REASON"
    printf 'RETRIED: skdb runner preemption (follow-up PR: https://github.com/mistralai/skip/pull/999)\n' >"$vf_td/retried"
    vf_rc=0; parse_fixer_verdict "$vf_td/retried" "fallback" || vf_rc=$?
    check "parse_fixer_verdict: RETRIED with reason and follow-up PR" \
        "0/retried/skdb runner preemption (follow-up PR: https://github.com/mistralai/skip/pull/999)" \
        "$vf_rc/$FIXER_OUTCOME/$FIXER_REASON"
    printf 'RETRY: transient npm ETIMEDOUT\n' >"$vf_td/retry"
    vf_rc=0; parse_fixer_verdict "$vf_td/retry" "fallback" || vf_rc=$?
    check "parse_fixer_verdict: RETRY" "0/retry/transient npm ETIMEDOUT" "$vf_rc/$FIXER_OUTCOME/$FIXER_REASON"
    printf 'NONTRIVIAL: needs design choice\n' >"$vf_td/nt"
    vf_rc=0; parse_fixer_verdict "$vf_td/nt" "fallback" || vf_rc=$?
    check "parse_fixer_verdict: NONTRIVIAL" "1/nontrivial/NONTRIVIAL: needs design choice" "$vf_rc/$FIXER_OUTCOME/$FIXER_REASON"
    vf_rc=0; parse_fixer_verdict "$vf_td/missing" "agent exit=2" || vf_rc=$?
    check "parse_fixer_verdict: missing file uses fallback" "1/nontrivial/agent exit=2" "$vf_rc/$FIXER_OUTCOME/$FIXER_REASON"
    rm -rf "$vf_td"

    # comment_ci_failed & comment_nontrivial: fixer message in blockquote, not inside code fence
    local cf_out cn_out
    cf_out=$(comment_ci_failed 42 "abc1234" "buildkite/skip" "NONTRIVIAL: failing test needs human choice")
    cn_out=$(comment_nontrivial 42 "src/foo.sk" "NONTRIVIAL: conflicting API signatures")
    check "comment_ci_failed: renders fixer outcome in blockquote outside code fence" "1/0/1" \
        "$(grep -c '^> NONTRIVIAL: failing test needs human choice$' <<<"$cf_out")/$(grep -c 'buildkite/skip.*NONTRIVIAL' <<<"$cf_out")/$(grep -c '^buildkite/skip$' <<<"$cf_out")"
    check "comment_nontrivial: renders fixer reason in blockquote" "1" \
        "$(grep -c '^> NONTRIVIAL: conflicting API signatures$' <<<"$cn_out")"

    # merge-queue label + red CI: considered by scan/pick/dash while auto-merge-only red stays ignored
    local fx_qred qred_scan qred_dash td_fixred_out
    fx_qred='[
      {"number":60,"title":"red auto-only","baseRefName":"main","headRefName":"b60","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h60","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE"}],"files":[{"path":"bin/merge-bot.sh"}]},
      {"number":61,"title":"red label behind","baseRefName":"main","headRefName":"b61","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[{"name":"merge-queue"}],"isDraft":false,"autoMergeRequest":null,"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h61","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE"}],"files":[{"path":"bin/merge-bot.sh"}]},
      {"number":62,"title":"red label up-to-date","baseRefName":"main","headRefName":"b62","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[{"name":"merge-queue"}],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BLOCKED","mergeable":"MERGEABLE","headRefOid":"h62","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"FAILURE"}],"files":[{"path":"README.md"}]},
      {"number":63,"title":"green auto behind","baseRefName":"main","headRefName":"b63","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h63","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS"}],"files":[{"path":"skiplang/compiler/src/foo.sk"}]}
    ]'
    qred_scan=$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' "$JQ_SCAN" <<<"$fx_qred")
    check "merge-queue red: scan includes labeled red PRs (#62, #61) after green (#63) and excludes auto-only red (#60)" \
        "[63,62,61]" "$(jq -c '[.[].number]' <<<"$qred_scan")"
    check "merge-queue red: pick prefers green rebase (#63) over red merge-queue PRs" \
        '{"action":"rebase","pr":63,"est":480}' "$(jq -c "$JQ_PICK" <<<"$qred_scan")"
    check "merge-queue red: pick chooses fix-ci for up-to-date red PR (#62) instead of wait" \
        '{"action":"fix-ci","pr":62,"est":20,"hasQueueLabel":true,"ciState":"red"}' \
        "$(jq -c "$JQ_PICK" <<<"$(jq 'map(select(.number != 63))' <<<"$qred_scan")")"
    check "merge-queue red: pick chooses rebase with viaLabel for behind label-only red PR (#61)" \
        '{"action":"rebase","pr":61,"est":75,"hasQueueLabel":true,"ciState":"red","viaLabel":true}' \
        "$(jq -c "$JQ_PICK" <<<"$(jq 'map(select(.number == 61))' <<<"$qred_scan")")"
    qred_dash=$(jq --arg base main --arg qlabel merge-queue "$JQ_DASH" <<<"$fx_qred")
    check "merge-queue red: board puts labeled red in fix-red and auto-only red in ignored-red" \
        "63:rebase,62:fix-red,61:fix-red,60:ignored-red" \
        "$(jq -r '[.[] | "\(.number):\(.bucket)"] | join(",")' <<<"$qred_dash")"
    td_fixred_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-10T00:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 1)","decision":{"action":"fix-ci","pr":62,"est":30,"hasQueueLabel":true,"ciState":"red"},"dash":[{"number":62,"bucket":"fix-red","est":30,"mss":"BLOCKED","hasAuto":true,"hasLabel":true,"failed":["buildkite/skip"],"title":"red label up-to-date"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders FIX CI decision and fix-red bucket with failing check" "1/1" \
        "$(grep -c "next:    FIX CI #62 (red + 'merge-queue', est 30s)" <<<"$td_fixred_out")/$(grep -c '#62.*fix-red.*red: skip' <<<"$td_fixred_out")"

    # retry-red while daemon is running: ui_run_bg --allow-running + retry_red_enqueue_for_daemon
    local rr_dir rr_rc rr_calls
    rr_dir=$(mktemp -d)
    mkdir -p "$rr_dir/lock.d"
    echo "$$" >"$rr_dir/lock.d/pid"
    local saved_sd_rr=$STATE_DIR saved_lf_rr=$LOG_FILE
    STATE_DIR=$rr_dir
    LOG_FILE="$rr_dir/bot.log"
    UI_MSG=""
    rr_rc=0; ui_run_bg "process #1" process 1 || rr_rc=$?
    check "ui_run_bg: refuses without --allow-running when daemon is alive" "1/1" \
        "$rr_rc/$(grep -c 'Bot is running' <<<"$UI_MSG")"
    local rr_nohup_log="$rr_dir/nohup.calls"
    # shellcheck disable=SC2317,SC2329 # invoked by ui_run_bg below
    nohup() { printf '%s\n' "$*" >>"$rr_nohup_log"; }
    rr_rc=0; ui_run_bg --allow-running "retry-red" retry-red || rr_rc=$?
    wait "$!" 2>/dev/null || true
    unset -f nohup
    check "ui_run_bg: --allow-running queues while daemon is alive" "0/1/1" \
        "$rr_rc/$(grep -c 'Queuing retry-red for running bot' <<<"$UI_MSG")/$(grep -c 'retry-red' "$rr_nohup_log")"
    rr_calls="$rr_dir/ghw.calls"
    # shellcheck disable=SC2317,SC2329 # invoked by retry_red_enqueue_for_daemon below
    ghw() { printf '%s\n' "$*" >>"$rr_calls"; return 0; }
    DRY_RUN=0 retry_red_enqueue_for_daemon "$$" \
        '[{"number":71,"hasQueueLabel":false},{"number":72,"hasQueueLabel":true},{"number":73,"hasQueueLabel":false}]'
    unset -f ghw
    # Restore ghw from merge-bot.sh by checking call log (ghw is not used after this in selftest)
    check "retry_red_enqueue_for_daemon: adds merge-queue only to unlabeled red PRs" \
        "pr edit 71 --add-label merge-queue|pr edit 73 --add-label merge-queue" \
        "$(paste -sd '|' "$rr_calls")"
    check "retry_red_enqueue_for_daemon: logs both newly queued and already labeled PRs" "1/1" \
        "$(grep -c 'queued red PR(s).*#71 #73' "$LOG_FILE")/$(grep -c 'already carrying.*#72' "$LOG_FILE")"
    STATE_DIR=$saved_sd_rr
    LOG_FILE=$saved_lf_rr
    rm -rf "$rr_dir"

    # remote CAS leader lease: acquire, standby, renew, release, crash takeover, fencing, clock-skew guard
    local rl_dir rl_rc rl_oid_a1 rl_oid_a2 rl_oid_b saved_rl_clone saved_rl_sd saved_rl_id saved_rl_user saved_rl_host saved_rl_ttl saved_rl_run
    rl_dir=$(mktemp -d)
    git -C "$rl_dir" init -q --bare bare.git
    git -C "$rl_dir" clone -q bare.git clone-a 2>/dev/null
    git -C "$rl_dir" clone -q bare.git clone-b 2>/dev/null
    saved_rl_clone=$CLONE saved_rl_sd=$STATE_DIR saved_rl_id=$INSTANCE_ID saved_rl_user=$LEASE_USER saved_rl_host=$LEASE_HOST saved_rl_ttl=$LEASE_TTL saved_rl_run=${IN_HEADLESS_RUN:-0}
    mkdir -p "$rl_dir/state-a" "$rl_dir/state-b"

    # Bot A acquires empty remote lease
    CLONE="$rl_dir/clone-a" STATE_DIR="$rl_dir/state-a" INSTANCE_ID="alice@mac-a:1" LEASE_USER="alice" LEASE_HOST="mac-a" LEASE_TTL=180 LEASE_SEEN_OID="" LEASE_SEEN_AT=0 LEASE_LAST_CHANGED_AT=0
    rl_rc=0; remote_lease_try_acquire "rebasing PR #1" || rl_rc=$?
    rl_oid_a1=$(cat "$rl_dir/state-a/remote-lease-oid" 2>/dev/null || true)
    check "remote-lease: Bot A acquires empty lock atomically" "0/1" "$rl_rc/$([ -n "$rl_oid_a1" ] && echo 1 || echo 0)"

    # Bot B tries while Bot A is active -> standby (rc=1) + peer JSON populated
    CLONE="$rl_dir/clone-b" STATE_DIR="$rl_dir/state-b" INSTANCE_ID="bob@mac-b:2" LEASE_USER="bob" LEASE_HOST="mac-b" LEASE_TTL=180 LEASE_SEEN_OID="" LEASE_SEEN_AT=0 LEASE_LAST_CHANGED_AT=0
    rl_rc=0; remote_lease_try_acquire "starting" || rl_rc=$?
    check "remote-lease: Bot B enters standby while Bot A holds active lease" "1/alice/rebasing PR #1" \
        "$rl_rc/$(jq -r '.user // ""' "$rl_dir/state-b/remote-lease-peer.json" 2>/dev/null)/$(jq -r '.action // ""' "$rl_dir/state-b/remote-lease-peer.json" 2>/dev/null)"

    # Bot A renews -> OID advances; Bot A verify succeeds
    CLONE="$rl_dir/clone-a" STATE_DIR="$rl_dir/state-a" INSTANCE_ID="alice@mac-a:1" LEASE_USER="alice" LEASE_HOST="mac-a" LEASE_TTL=180
    rl_rc=0; remote_lease_renew "waiting for CI on PR #1" || rl_rc=$?
    rl_oid_a2=$(cat "$rl_dir/state-a/remote-lease-oid" 2>/dev/null || true)
    check "remote-lease: Bot A renew advances OID atomically" "0/1" "$rl_rc/$([ "$rl_oid_a2" != "$rl_oid_a1" ] && [ -n "$rl_oid_a2" ] && echo 1 || echo 0)"

    # Bot B cannot delete Bot A's lock even with A's stale OID
    CLONE="$rl_dir/clone-b" STATE_DIR="$rl_dir/state-b" INSTANCE_ID="bob@mac-b:2"
    printf '%s\n' "$rl_oid_a1" >"$rl_dir/state-b/remote-lease-oid"
    remote_lease_release
    CLONE="$rl_dir/clone-a" STATE_DIR="$rl_dir/state-a"
    rl_rc=0; remote_lease_verify || rl_rc=$?
    check "remote-lease: stale release by Bot B cannot remove Bot A's lease" "0" "$rl_rc"

    # Bot A releases cleanly -> Bot B immediately acquires
    remote_lease_release
    CLONE="$rl_dir/clone-b" STATE_DIR="$rl_dir/state-b" INSTANCE_ID="bob@mac-b:2" LEASE_USER="bob" LEASE_HOST="mac-b" LEASE_TTL=0 LEASE_SEEN_OID="" LEASE_SEEN_AT=0 LEASE_LAST_CHANGED_AT=0
    rl_rc=0; remote_lease_try_acquire "checking queue" || rl_rc=$?
    rl_oid_b=$(cat "$rl_dir/state-b/remote-lease-oid" 2>/dev/null || true)
    check "remote-lease: Bot B acquires immediately after Bot A clean release" "0/1" "$rl_rc/$([ -n "$rl_oid_b" ] && echo 1 || echo 0)"

    # Simulated crash (Bot B had LEASE_TTL=0 -> already expired): Bot A takes over atomically
    CLONE="$rl_dir/clone-a" STATE_DIR="$rl_dir/state-a" INSTANCE_ID="alice@mac-a:1" LEASE_USER="alice" LEASE_HOST="mac-a" LEASE_TTL=180 LEASE_SEEN_OID="" LEASE_SEEN_AT=0 LEASE_LAST_CHANGED_AT=0
    rl_rc=0; remote_lease_try_acquire "taking over" || rl_rc=$?
    check "remote-lease: Bot A atomically takes over expired lease after Bot B crash" "0" "$rl_rc"

    # Simulated split-brain: Bot B wakes up with stale OID -> verify + guard + renew all detect loss!
    CLONE="$rl_dir/clone-b" STATE_DIR="$rl_dir/state-b" INSTANCE_ID="bob@mac-b:2" IN_HEADLESS_RUN=1
    local rl_vrc=0 rl_grc=0 rl_rrc=0
    remote_lease_verify || rl_vrc=$?
    rm -f "$rl_dir/state-b/remote-lease-lost"
    printf '%s\n' "$rl_oid_b" >"$rl_dir/state-b/remote-lease-oid"
    remote_lease_guard "push PR #1" || rl_grc=$?
    rm -f "$rl_dir/state-b/remote-lease-lost"
    printf '%s\n' "$rl_oid_b" >"$rl_dir/state-b/remote-lease-oid"
    remote_lease_renew "still running" || rl_rrc=$?
    check "remote-lease: fencing detects takeover on verify/guard/renew (rc 1/16/1)" "1/${EXIT_LEASE_LOST}/1" "$rl_vrc/$rl_grc/$rl_rrc"

    # Clock-skew guard: bogus far-future expires_at still expires monotonically once unchanged for ttl + 30s
    LEASE_SEEN_OID="deadbeef" LEASE_SEEN_AT=$((SECONDS - 100)) LEASE_LAST_CHANGED_AT=0
    rl_rc=0; remote_lease_is_expired '{"oid":"deadbeef","expires_at":9999999999,"ttl_s":60}' || rl_rc=$?
    check "remote-lease: monotonic fallback expires stale OID despite far-future clock skew" "0" "$rl_rc"
    LEASE_SEEN_OID="deadbeef" LEASE_SEEN_AT=$SECONDS LEASE_LAST_CHANGED_AT=$SECONDS
    rl_rc=0; remote_lease_is_expired '{"oid":"deadbeef","expires_at":1,"ttl_s":60}' || rl_rc=$?
    check "remote-lease: recently advancing peer OID is treated as alive despite lagging clock" "1" "$rl_rc"

    CLONE=$saved_rl_clone STATE_DIR=$saved_rl_sd INSTANCE_ID=$saved_rl_id LEASE_USER=$saved_rl_user LEASE_HOST=$saved_rl_host LEASE_TTL=$saved_rl_ttl IN_HEADLESS_RUN=$saved_rl_run
    LEASE_SEEN_OID="" LEASE_SEEN_AT=0 LEASE_LAST_CHANGED_AT=0
    rm -rf "$rl_dir"

    # remote Dependabot nudge dedup marker detection
    local dn_comments dn_hit=0 dn_miss=0
    dn_comments='[{"body":"@dependabot rebase\n<!-- merge-bot:dependabot-nudge:abc123def456 -->"}]'
    dependabot_has_nudge_marker "$dn_comments" "abc123def456" || dn_hit=$?
    dependabot_has_nudge_marker "$dn_comments" "999999999999" || dn_miss=$?
    check "dependabot: remote nudge marker matches exact head_oid only" "0/1" "$dn_hit/$dn_miss"

    # JQ_DEPENDABOT_ALERTS: grouping by manifest, severity sorting, covered PR matching, unpatchable filtering
    local da_alerts da_prs da_res
    da_alerts='[
      {"number":14,"state":"open","dependency":{"manifest_path":"package-lock.json","scope":"runtime","package":{"ecosystem":"npm","name":"ws"}},"security_advisory":{"ghsa_id":"GHSA-37g9-w4hg-h9qr","severity":"high","summary":"ws DoS"},"security_vulnerability":{"severity":"high","vulnerable_version_range":"< 8.23.0","first_patched_version":{"identifier":"8.23.0"}}},
      {"number":1,"state":"open","dependency":{"manifest_path":"examples/a/package-lock.json","scope":"runtime","package":{"ecosystem":"npm","name":"cross-spawn"}},"security_advisory":{"ghsa_id":"GHSA-1111-2222-3333","severity":"critical","summary":"crit"},"security_vulnerability":{"severity":"critical","vulnerable_version_range":"< 7.1.1","first_patched_version":{"identifier":"7.1.1"}}},
      {"number":2,"state":"open","dependency":{"manifest_path":"examples/a/package-lock.json","scope":"runtime","package":{"ecosystem":"npm","name":"minimatch"}},"security_advisory":{"ghsa_id":"GHSA-4444-5555-6666","severity":"low","summary":"low"},"security_vulnerability":{"severity":"low","vulnerable_version_range":"< 11.0.10","first_patched_version":{"identifier":"11.0.10"}}},
      {"number":9,"state":"open","dependency":{"manifest_path":"examples/b/pnpm-lock.yaml","scope":"runtime","package":{"ecosystem":"npm","name":"semver"}},"security_advisory":{"ghsa_id":"GHSA-7777-8888-9999","severity":"medium","summary":"covered by marker"},"security_vulnerability":{"severity":"medium","vulnerable_version_range":"< 7.8.6","first_patched_version":{"identifier":"7.8.6"}}},
      {"number":10,"state":"open","dependency":{"manifest_path":"examples/c/package-lock.json","scope":"runtime","package":{"ecosystem":"npm","name":"foo"}},"security_advisory":{"ghsa_id":"GHSA-aaaa-bbbb-cccc","severity":"high","summary":"covered by ghsa"},"security_vulnerability":{"severity":"high","vulnerable_version_range":"< 2.0.0","first_patched_version":{"identifier":"2.0.0"}}},
      {"number":11,"state":"open","dependency":{"manifest_path":"examples/d/package-lock.json","scope":"runtime","package":{"ecosystem":"npm","name":"bar"}},"security_advisory":{"ghsa_id":"GHSA-dddd-eeee-ffff","severity":"medium","summary":"no patch yet"},"security_vulnerability":{"severity":"medium","vulnerable_version_range":">= 0","first_patched_version":null}}
    ]'
    da_prs='[
      {"number":250,"title":"chore(deps): bump examples/b","body":"Fixes alerts\n<!-- merge-bot:dependabot-alerts:examples/b/pnpm-lock.yaml -->","headRefName":"vibe/dependabot-b","is_dep":false,"files":["examples/b/pnpm-lock.yaml"]},
      {"number":251,"title":"fix GHSA-aaaa-bbbb-cccc","body":"","headRefName":"fix-foo","is_dep":false,"files":[]}
    ]'
    da_res=$(jq -c --argjson open_prs "$da_prs" "$JQ_DEPENDABOT_ALERTS" <<<"$da_alerts")
    check "JQ_DEPENDABOT_ALERTS: totals, manifest grouping, severity sort, covered & unpatchable split" \
        "6/3/examples/a/package-lock.json:critical:examples/a/package-lock.json:1,2|package-lock.json:high:package-lock.json:14/10:251,9:250/11" \
        "$(jq -r '"\(.total)/\(.uncovered_count)/\([.uncovered_groups[] | "\(.manifest):\(.max_severity):\(.key)"] | join("|"))/\([.covered[] | "\(.number):\(.covered_by)"] | join(","))/\([.unpatchable[].number] | join(","))"' <<<"$da_res")"

    # TUI Dependabot alerts header badge and D overlay rendering
    local td_alerts_only td_alerts_both td_alerts_overlay
    td_alerts_only=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","dependabot_open":0,"dependabot_alerts":14,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    td_alerts_both=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","dependabot_open":2,"dependabot_alerts":14,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    UI_DEPENDABOT=1
    UI_DEP_JSON='{"new":[],"retry":[],"other":[]}'
    UI_DEP_ALERTS_JSON="$da_res"
    td_alerts_overlay=$(COLUMNS=120 LINES=30 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","dependabot_open":0,"dependabot_alerts":6,"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    UI_DEPENDABOT=0
    UI_DEP_ALERTS_JSON='{"total":0,"uncovered_count":0,"uncovered_groups":[],"covered":[],"unpatchable":[]}'
    check "tui_draw: Dependabot alerts badge (alerts-only & PRs+alerts) and D overlay open alerts section" "1/1/1/1/1" \
        "$(grep -c 'dependabot: 14 alerts (D)' <<<"$td_alerts_only")/$(grep -c 'dependabot: 2 PRs, 14 alerts (D)' <<<"$td_alerts_both")/$(grep -c 'OPEN SECURITY ALERTS (6 open · 3 uncovered · 2 covered)' <<<"$td_alerts_overlay")/$(grep -c '\[CRITICAL\]  2 alert(s)  examples/a/package-lock.json' <<<"$td_alerts_overlay")/$(grep -c 'f: fix alerts' <<<"$td_alerts_overlay")"

    # dependabot_alert_slug, dependabot_parse_alert_verdict, and attempt dedupe
    local slug_root slug_nested slug_long_a slug_long_b
    slug_root=$(dependabot_alert_slug "package-lock.json")
    slug_nested=$(dependabot_alert_slug "examples/blogger/reactive_service/package-lock.json")
    slug_long_a=$(dependabot_alert_slug "a/very/deeply/nested/workspace/subdirectory/service-alpha/package-lock.json")
    slug_long_b=$(dependabot_alert_slug "a/very/deeply/nested/workspace/subdirectory/service-beta/package-lock.json")
    check "dependabot_alert_slug: deterministic, branch-safe, <=48 chars, collision-resistant on truncation" \
        "package-lock-json/1/1/1" \
        "$slug_root/$([ "${#slug_nested}" -le 48 ] && echo 1 || echo 0)/$([ "${#slug_long_a}" -le 48 ] && echo 1 || echo 0)/$([ "$slug_long_a" != "$slug_long_b" ] && echo 1 || echo 0)"
    local dav_dir
    dav_dir=$(mktemp -d)
    local saved_sd_dav=$STATE_DIR
    STATE_DIR=$dav_dir
    printf 'TRIVIAL_OK: chore(deps): bump ws to 8.23.0\n' >"$dav_dir/v1"
    dependabot_parse_alert_verdict "$dav_dir/v1"
    check "dependabot_parse_alert_verdict: TRIVIAL_OK with title" "TRIVIAL_OK|chore(deps): bump ws to 8.23.0" "$DEP_ALERT_VERDICT|$DEP_ALERT_DETAIL"
    printf 'NEEDS_REVIEW: chore(deps): major bump foo to 2.0.0\n' >"$dav_dir/v2"
    dependabot_parse_alert_verdict "$dav_dir/v2"
    check "dependabot_parse_alert_verdict: NEEDS_REVIEW with title" "NEEDS_REVIEW|chore(deps): major bump foo to 2.0.0" "$DEP_ALERT_VERDICT|$DEP_ALERT_DETAIL"
    printf 'HOLD: pnpm not installed\n' >"$dav_dir/v3"
    dependabot_parse_alert_verdict "$dav_dir/v3"
    check "dependabot_parse_alert_verdict: HOLD with reason" "HOLD|pnpm not installed" "$DEP_ALERT_VERDICT|$DEP_ALERT_DETAIL"
    dependabot_parse_alert_verdict "$dav_dir/missing"
    check "dependabot_parse_alert_verdict: missing file defaults to HOLD" "HOLD" "$DEP_ALERT_VERDICT"
    local att_before=0 att_after=0 att_new=0
    dependabot_alert_already_attempted "package-lock.json:14,15" || att_before=$?
    dependabot_mark_alert_attempted "package-lock.json:14,15"
    dependabot_alert_already_attempted "package-lock.json:14,15" || att_after=$?
    dependabot_alert_already_attempted "package-lock.json:14,15,16" || att_new=$?
    check "dependabot_alert_already_attempted: dedupes exact key and retries when alert set changes" "1/0/1" "$att_before/$att_after/$att_new"
    STATE_DIR=$saved_sd_dav
    rm -rf "$dav_dir"

    # TUI standby and leader banner rendering
    local td_standby_out td_leader_out
    td_standby_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","lease_role":"standby","current_action":"standby — active: alice@mac-a (waiting for CI on PR #2126 · TTL 2m10s)","decision":{"action":"idle"},"dash":[{"number":2126,"bucket":"ci-running","est":120,"mss":"BLOCKED","title":"peer active pr"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders STANDBY badge/banner and keeps peer PR visible in QUEUE" "1/1/1" \
        "$(grep -c '\[STANDBY\]' <<<"$td_standby_out")/$(grep -c '◎ DAEMON STANDBY' <<<"$td_standby_out")/$(grep -c '#2126.*ci-running' <<<"$td_standby_out")"
    td_leader_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-11T00:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","lease_role":"leader","decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: shows [leader] tag when holding remote lease" "1" "$(grep -c 'DAEMON RUNNING (pid 42) \[leader\]' <<<"$td_leader_out")"

    # MAIN_BROKEN verdict parsing and main-broken.json state helpers
    local mb_dir mb_rc
    mb_dir=$(mktemp -d)
    local saved_sd_mb=$STATE_DIR saved_lf_mb=$LOG_FILE
    STATE_DIR=$mb_dir
    LOG_FILE="$mb_dir/bot.log"
    printf 'MAIN_BROKEN: pr=#160 scope=sql/,skipruntime-ts/ broken skdb build on main\n' >"$mb_dir/v1"
    mb_rc=0; parse_fixer_verdict "$mb_dir/v1" "fallback" || mb_rc=$?
    check "parse_fixer_verdict: MAIN_BROKEN with pr=#N and scope=..." \
        "0/main-broken/160/sql/,skipruntime-ts/" \
        "$mb_rc/$FIXER_OUTCOME/$FIXER_FIX_PR/$FIXER_SCOPE"
    printf 'MAIN_BROKEN: https://github.com/mistralai/skip/pull/161 — fast-checks broken on main\n' >"$mb_dir/v2"
    mb_rc=0; parse_fixer_verdict "$mb_dir/v2" "fallback" || mb_rc=$?
    check "parse_fixer_verdict: MAIN_BROKEN extracts PR number from URL and defaults scope=*" \
        "0/main-broken/161/*" \
        "$mb_rc/$FIXER_OUTCOME/$FIXER_FIX_PR/$FIXER_SCOPE"
    printf 'MAIN_BROKEN: docker base image missing llvm-20 (no fix PR yet)\n' >"$mb_dir/v3"
    mb_rc=0; parse_fixer_verdict "$mb_dir/v3" "fallback" || mb_rc=$?
    check "parse_fixer_verdict: MAIN_BROKEN without PR leaves FIXER_FIX_PR empty" \
        "0/main-broken//*" \
        "$mb_rc/$FIXER_OUTCOME/$FIXER_FIX_PR/$FIXER_SCOPE"
    printf 'NONTRIVIAL: Buildkite fast-checks failed on .buildkite/test_generate_pipeline.sh, which is a pre-existing regression on main introduced by commit 7c82a226c (PR #210) and unrelated to PR #213.\n' >"$mb_dir/v4"
    mb_rc=0; parse_fixer_verdict "$mb_dir/v4" "fallback" || mb_rc=$?
    check "parse_fixer_verdict: promotes NONTRIVIAL diagnosing pre-existing broken main unrelated to PR" \
        "0/main-broken//*" \
        "$mb_rc/$FIXER_OUTCOME/$FIXER_FIX_PR/$FIXER_SCOPE"
    printf 'NONTRIVIAL: PR #12 has a semantic conflict with the new main refactor and breaks unit tests.\n' >"$mb_dir/v5"
    mb_rc=0; parse_fixer_verdict "$mb_dir/v5" "fallback" || mb_rc=$?
    check "parse_fixer_verdict: keeps genuine PR-specific NONTRIVIAL mentioning main as nontrivial" \
        "1/nontrivial//*" \
        "$mb_rc/$FIXER_OUTCOME/$FIXER_FIX_PR/$FIXER_SCOPE"
    check "main_broken_json: null when absent" "null" "$(main_broken_json)"
    set_main_broken "160" "sql/" "skdb broken on main" "155" "aaa111"
    set_main_broken "" "sql/" "skdb still broken" "156" ""
    check "set_main_broken: persists fix_pr, main_sha, scope, and merges retry_prs" \
        "160/aaa111/sql//[155,156]" \
        "$(main_broken_json | jq -r '"\(.fix_pr)/\(.main_sha)/\(.scope)/\(.retry_prs | tojson)"')"
    clear_main_broken
    check "clear_main_broken: removes state file" "null" "$(main_broken_json)"

    # main-broken gating in JQ_SCAN and JQ_DASH (fix_pr exempt, doc-only exempt under *, scoped prefixes)
    local fx_mb mb_star mb_all mb_scoped
    fx_mb='[
      {"number":160,"title":"fix main CI","baseRefName":"main","headRefName":"fix-main","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h160","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS"}],"files":[{"path":"sql/src/foo.sk"}]},
      {"number":161,"title":"doc tweak","baseRefName":"main","headRefName":"doc","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h161","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS"}],"files":[{"path":"README.md"}]},
      {"number":162,"title":"sql feature","baseRefName":"main","headRefName":"sql","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h162","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS"}],"files":[{"path":"sql/src/bar.sk"}]},
      {"number":163,"title":"bot script tweak","baseRefName":"main","headRefName":"bot","author":{"login":"a"},"headRepositoryOwner":{"login":"SkipLabs"},"headRepository":{"name":"skip"},"labels":[],"isDraft":false,"autoMergeRequest":{"mergeMethod":"MERGE"},"maintainerCanModify":true,"mergeStateStatus":"BEHIND","mergeable":"MERGEABLE","headRefOid":"h163","statusCheckRollup":[{"__typename":"StatusContext","context":"buildkite/skip","state":"SUCCESS"}],"files":[{"path":"bin/merge-bot.sh"}]}
    ]'
    mb_star='{"fix_pr":160,"scope":"*","reason":"broken main"}'
    mb_all='{"fix_pr":160,"scope":"all","reason":"setup broken"}'
    mb_scoped='{"fix_pr":160,"scope":"sql/,skipruntime-ts/","reason":"skdb broken"}'
    check "main-broken gate (scope=*): allows fix_pr (#160) and doc-only (#161), blocks code PRs (#162,#163)" \
        "[161,160]" \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' --argjson mb "$mb_star" "$JQ_SCAN" <<<"$fx_mb" | jq -c '[.[].number]')"
    check "main-broken gate (scope=all): allows only fix_pr (#160), blocks doc-only too" \
        "[160]" \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' --argjson mb "$mb_all" "$JQ_SCAN" <<<"$fx_mb" | jq -c '[.[].number]')"
    check "main-broken gate (scope=sql/): blocks #162, allows fix_pr (#160), doc (#161), unrelated code (#163)" \
        "[161,163,160]" \
        "$(jq --arg owner SkipLabs --arg base main --arg qlabel merge-queue --argjson skip '[]' --argjson mb "$mb_scoped" "$JQ_SCAN" <<<"$fx_mb" | jq -c '[.[].number]')"
    check "main-broken dash: places affected PRs in blocked-main bucket" \
        "160:rebase,161:rebase,162:blocked-main,163:blocked-main" \
        "$(jq --arg base main --arg qlabel merge-queue --argjson mb "$mb_star" "$JQ_DASH" <<<"$fx_mb" | jq -r '[.[] | "\(.number):\(.bucket)"] | sort | join(",")')"

    # comment_main_broken renders blockquote, fix PR link, and preserves auto-merge
    local cmb_out
    cmb_out=$(comment_main_broken 155 "abc1234" "buildkite/skip" "skdb broken on main" "160" "sql/")
    check "comment_main_broken: quotes reason, links fix PR #160, and notes auto-merge kept" "1/1/1" \
        "$(grep -c '^> skdb broken on main$' <<<"$cmb_out")/$(grep -c '#160' <<<"$cmb_out")/$(grep -c '\*\*not\*\* been disabled' <<<"$cmb_out")"

    # maybe_clear_main_broken: stays blocked while fix PR is OPEN, clears + re-queues held PR when MERGED
    local mb_calls="$mb_dir/ghw.calls"
    set_main_broken "160" "*" "broken main" "155" "aaa111"
    # shellcheck disable=SC2317,SC2329 # invoked by maybe_clear_main_broken below
    ghw() {
        if [ "$1" = "pr" ] && [ "$2" = "view" ] && [ "$3" = "160" ]; then
            echo "OPEN"
            return 0
        fi
        printf '%s\n' "$*" >>"$mb_calls"
        return 0
    }
    DRY_RUN=0 maybe_clear_main_broken
    check "maybe_clear_main_broken: stays blocked while fix PR is OPEN" "160" \
        "$(main_broken_json | jq -r '.fix_pr')"
    # shellcheck disable=SC2317,SC2329 # invoked by maybe_clear_main_broken below
    ghw() {
        if [ "$1" = "pr" ] && [ "$2" = "view" ] && [ "$3" = "160" ]; then
            echo "MERGED"
            return 0
        fi
        if [ "$1" = "pr" ] && [ "$2" = "view" ] && [ "$3" = "155" ]; then
            echo '{"state":"OPEN","autoMergeRequest":{"mergeMethod":"MERGE"},"labels":[]}'
            return 0
        fi
        printf '%s\n' "$*" >>"$mb_calls"
        return 0
    }
    DRY_RUN=0 maybe_clear_main_broken
    unset -f ghw
    check "maybe_clear_main_broken: clears gate and re-queues held PR #155 once fix PR merges" \
        "null|pr edit 155 --add-label merge-queue" \
        "$(main_broken_json)|$(cat "$mb_calls" 2>/dev/null || true)"

    # TUI main-broken banner, blocked-main row, and C keybinding
    local td_mb_out td_mb_nofix c_rc
    td_mb_out=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-17T14:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","main_broken":{"fix_pr":160,"scope":"sql/","reason":"skdb build broken on main"},"decision":{"action":"idle"},"dash":[{"number":162,"bucket":"blocked-main","est":300,"mss":"BEHIND","hasAuto":true,"hasLabel":false,"title":"sql feature"}],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: renders MAIN CI BROKEN banner and blocked-main row with wait #160" "1/1" \
        "$(grep -c 'MAIN CI BROKEN (scope=sql/ · fix PR #160 · C:clear): skdb build broken on main' <<<"$td_mb_out")/$(grep -c '#162.*blocked-main.*wait #160' <<<"$td_mb_out")"
    td_mb_nofix=$(COLUMNS=120 LINES=24 tui_draw '{"now":"2026-12-17T14:00:00Z","repo":"mistralai/skip","alive":"RUNNING (pid 42)","main_broken":{"fix_pr":null,"scope":"*","reason":"buildkite/skjs failed"},"decision":{"action":"idle"},"dash":[],"work":[],"log":[]}' 5 </dev/null)
    check "tui_draw: MAIN CI BROKEN banner shows M:fix-main hint when no fix PR yet" "1" \
        "$(grep -c 'MAIN CI BROKEN (scope=\* · M:fix-main · C:clear): buildkite/skjs failed' <<<"$td_mb_nofix")"

    # JQ_MAIN_CI_STATUS: red/pending/green/none and security-scanner exclusion
    local mci_red mci_pend mci_green mci_cr_red mci_none
    mci_red=$(jq -nc \
        --argjson st '{"sha":"9910a90cf","statuses":[{"context":"buildkite/skjs","state":"failure","description":"Build #240 failed","target_url":"https://buildkite.com/mistralai/skjs/builds/240"}]}' \
        --argjson cr '{"check_runs":[{"name":"Wiz SAST Scanner","status":"completed","conclusion":"success"},{"name":"GitGuardian Security Checks","status":"completed","conclusion":"success"}]}' \
        "$JQ_MAIN_CI_STATUS")
    mci_pend=$(jq -nc \
        --argjson st '{"sha":"aaa","statuses":[{"context":"buildkite/skjs","state":"pending","description":"Build #241 running","target_url":"https://buildkite.com/mistralai/skjs/builds/241"}]}' \
        --argjson cr '{"check_runs":[{"name":"Wiz SAST Scanner","status":"completed","conclusion":"failure"}]}' \
        "$JQ_MAIN_CI_STATUS")
    mci_green=$(jq -nc \
        --argjson st '{"sha":"bbb","statuses":[{"context":"buildkite/skip","state":"success","description":"Build #472 passed","target_url":"https://buildkite.com/mistralai/skip/builds/472"}]}' \
        --argjson cr '{"check_runs":[]}' \
        "$JQ_MAIN_CI_STATUS")
    mci_cr_red=$(jq -nc \
        --argjson st '{"sha":"ccc","statuses":[]}' \
        --argjson cr '{"check_runs":[{"name":"CI / tests","status":"completed","conclusion":"failure","html_url":"https://example.test/run/1","output":{"title":"unit tests failed"}}]}' \
        "$JQ_MAIN_CI_STATUS")
    mci_none=$(jq -nc --argjson st '{"sha":"ddd","statuses":[]}' --argjson cr '{"check_runs":[{"name":"Wiz SAST Scanner","status":"completed","conclusion":"success"}]}' "$JQ_MAIN_CI_STATUS")
    check "JQ_MAIN_CI_STATUS: classifies red, pending (ignoring Wiz), green, CheckRun failure, and none" \
        "red:1:buildkite/skjs|pending:0|green:1|red:1:CI / tests|none:0" \
        "$(jq -r '"\(.state):\(.failed|length):\(.failed[0].name // "")"' <<<"$mci_red")|$(jq -r '"\(.state):\(.failed|length)"' <<<"$mci_pend")|$(jq -r '"\(.state):\(.passed_count)"' <<<"$mci_green")|$(jq -r '"\(.state):\(.failed|length):\(.failed[0].name // "")"' <<<"$mci_cr_red")|$(jq -r '"\(.state):\(.passed_count)"' <<<"$mci_none")"

    # parse_main_fixer_verdict & main_fix_already_attempted dedupe
    printf 'FIXED: pr=#219 scope=sql/ fix skdb compile error\n' >"$mb_dir/mv1"
    parse_main_fixer_verdict "$mb_dir/mv1"
    check "parse_main_fixer_verdict: FIXED with pr=#N and scope" "fixed/219//sql/" \
        "$MAIN_FIXER_OUTCOME/$MAIN_FIXER_PR/$MAIN_FIXER_ISSUE/$MAIN_FIXER_SCOPE"
    printf 'RETRIED: build-amd64 transient network timeout\n' >"$mb_dir/mv2"
    parse_main_fixer_verdict "$mb_dir/mv2"
    check "parse_main_fixer_verdict: RETRIED" "retried/build-amd64 transient network timeout" \
        "$MAIN_FIXER_OUTCOME/$MAIN_FIXER_REASON"
    printf 'UNFIXABLE: issue=#220 scope=* upstream std removed runWithGcIntern\n' >"$mb_dir/mv3"
    parse_main_fixer_verdict "$mb_dir/mv3"
    check "parse_main_fixer_verdict: UNFIXABLE with issue=#K and scope" "unfixable//220/*" \
        "$MAIN_FIXER_OUTCOME/$MAIN_FIXER_PR/$MAIN_FIXER_ISSUE/$MAIN_FIXER_SCOPE"
    local mfa_a=0 mfa_b=0 mfa_c=0
    main_fix_already_attempted "9910a90cf" || mfa_a=$?
    mark_main_fix_attempted "9910a90cf"
    main_fix_already_attempted "9910a90cf" || mfa_b=$?
    main_fix_already_attempted "deadbeef0" || mfa_c=$?
    check "main_fix_already_attempted: dedupes per main_sha" "1/0/1" "$mfa_a/$mfa_b/$mfa_c"

    # maybe_clear_main_broken: clears source=main-ci when main turns green on same SHA, keeps source=pr-fixer
    set_main_broken "" "*" "main red" "" "same111" "main-ci"
    # shellcheck disable=SC2317,SC2329 # invoked by maybe_clear_main_broken below
    gha() { echo "same111"; }
    # shellcheck disable=SC2317,SC2329 # invoked by maybe_clear_main_broken below
    main_ci_status_json() { echo '{"sha":"same111","state":"green","failed":[],"pending":[],"passed_count":1}'; }
    DRY_RUN=0 maybe_clear_main_broken
    check "maybe_clear_main_broken: clears source=main-ci gate when main recovers to green on same SHA" \
        "null" "$(main_broken_json)"
    set_main_broken "" "*" "skip pr-fixer detected broken main" "" "same111" "pr-fixer"
    DRY_RUN=0 maybe_clear_main_broken
    unset -f gha main_ci_status_json
    check "maybe_clear_main_broken: keeps source=pr-fixer gate even if main status reports green on same SHA" \
        "pr-fixer" "$(main_broken_json | jq -r '.source')"
    clear_main_broken
    set_main_broken "160" "*" "broken main" "" "aaa111"
    c_rc=0; tui_dispatch_key "C" || c_rc=$?
    check "tui_dispatch_key C: clears main-broken gate" "0/null/1" \
        "$c_rc/$(main_broken_json)/$(grep -c 'Cleared main-broken gate' <<<"$UI_MSG")"
    check "DEFAULT_AGENT_CMD: passes --approval-policy auto-approve and --trust for headless runs" "1/1" \
        "$(grep -c -- '--approval-policy auto-approve' <<<"$DEFAULT_AGENT_CMD")/$(grep -c -- '--trust' <<<"$DEFAULT_AGENT_CMD")"

    STATE_DIR=$saved_sd_mb
    LOG_FILE=$saved_lf_mb
    rm -rf "$mb_dir"

    STATE_DIR=$saved_sd_sba
    rm -rf "$sba_dir"
    unset GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL
    PATH_EST_BODY=$saved_body
    build_jq_defs "$PATH_EST_BODY"
    build_jq_programs

    if [ "$fails" -gt 0 ]; then
        echo "selftest: $fails failure(s)"
        return 1
    fi
    echo "selftest: all passed"
    return 0
}


cmd_selftest

#!/usr/bin/env bash
# Set auto-merge on a PR, rebase method only. Never merges directly —
# merge-bot / GitHub auto-merge lands the PR once required checks are green.
set -euo pipefail
n=${1:?usage: auto_merge.sh PR_NUMBER}
gh pr merge "$n" --repo mistralai/skip --auto --rebase

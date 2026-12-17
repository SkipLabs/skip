#!/usr/bin/env bash
# Ask Dependabot to rebase its own PR (a true rebase — NOT update-branch,
# which would create a merge commit). Backtick-safe via gh api --input -.
set -euo pipefail
n=${1:?usage: nudge_rebase.sh PR_NUMBER}
python3 - "$n" <<'PYEOF'
import json, subprocess, sys
n = sys.argv[1]
r = subprocess.run(
    ["gh", "api", f"repos/mistralai/skip/issues/{n}/comments", "--input", "-"],
    input=json.dumps({"body": "@dependabot rebase"}),
    capture_output=True, text=True,
)
if r.returncode != 0:
    raise SystemExit(f"failed on PR {n}: {r.stderr.strip()}")
print(f"@dependabot rebase posted on PR {n}")
PYEOF

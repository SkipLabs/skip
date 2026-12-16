#!/usr/bin/env python3
"""Scan open Dependabot PRs on mistralai/skip and classify them for the watch.

Queues:
  NEW   = open, authored by app/dependabot, no review comment yet
  RETRY = open, reviewed (has the AI review comment), auto-merge enabled,
          mergeStateStatus BEHIND

Read-only. Usage:
  scan.py [--json] [--new-only | --retry-only]
"""

import json
import subprocess
import sys

REPO = "mistralai/skip"
MARKER = "AI-generated review by Mistral Vibe"


def gh(*args):
    r = subprocess.run(["gh", "api", *args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"gh {' '.join(args)} failed: {r.stderr.strip()}")
    return json.loads(r.stdout) if r.stdout.strip() else []


def main():
    as_json = "--json" in sys.argv
    new_only = "--new-only" in sys.argv
    retry_only = "--retry-only" in sys.argv

    prs = gh(
        f"repos/{REPO}/pulls?state=open&per_page=100",
        "-q",
        '[.[] | select(.user.login == "dependabot[bot]")] | .[] | '
        "{number, title, head: .head.ref, mergeStateStatus, auto_merge: (.auto_merge != null)}",
    )
    new, retry, other = [], [], []
    for p in prs:
        comments = gh(
            f"repos/{REPO}/issues/{p['number']}/comments?per_page=100",
            "--paginate",
            "-q",
            "[.[] | .body]",
        )
        reviewed = any(MARKER in (c or "") for c in comments)
        if not reviewed:
            new.append(p)
        elif p["auto_merge"] and p["mergeStateStatus"] == "BEHIND":
            retry.append(p)
        else:
            other.append({**p, "reviewed": True})

    if as_json:
        print(
            json.dumps({"new": new, "retry": retry, "other": other}, indent=2)
        )
        return
    if not new_only and not retry_only:
        print(f"NEW (need review): {len(new)}")
    for p in new:
        print(f"  NEW   #{p['number']} [{p['mergeStateStatus']}] {p['title']}")
    if not retry_only and not new_only:
        print(f"RETRY (reviewed, auto-merge, BEHIND): {len(retry)}")
    for p in retry:
        print(f"  RETRY #{p['number']} [{p['mergeStateStatus']}] {p['title']}")
    if not new_only and not retry_only:
        print(f"other open dependabot PRs: {len(other)}")
        for p in other:
            print(
                f"  OTHER #{p['number']} [{p['mergeStateStatus']}] "
                f"auto_merge={p['auto_merge']} {p['title']}"
            )


if __name__ == "__main__":
    main()

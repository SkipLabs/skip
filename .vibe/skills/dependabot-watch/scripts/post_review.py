#!/usr/bin/env python3
"""Post a review comment on a PR, appending the standard signature if missing.

Backtick-safe: the body goes to `gh api --input -` as JSON, never through a
shell-quoted --body flag.

Usage: post_review.py PR_NUMBER [body-file|-]   (default body source: stdin)
"""

import json
import subprocess
import sys

REPO = "mistralai/skip"
SIGNATURE = (
    "-- AI-generated review by Mistral Vibe; "
    "model version not pinned in this session."
)


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    n = sys.argv[1]
    src = sys.argv[2] if len(sys.argv) > 2 else "-"
    body = sys.stdin.read() if src == "-" else open(src).read()
    body = body.rstrip("\n")
    if SIGNATURE not in body:
        body += "\n\n" + SIGNATURE
    r = subprocess.run(
        ["gh", "api", f"repos/{REPO}/issues/{n}/comments", "--input", "-"],
        input=json.dumps({"body": body}),
        capture_output=True,
        text=True,
    )
    if r.returncode != 0:
        raise SystemExit(f"failed to comment on PR {n}: {r.stderr.strip()}")
    print(f"commented on PR {n}: {json.loads(r.stdout)['html_url']}")


if __name__ == "__main__":
    main()

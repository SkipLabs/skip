#!/usr/bin/env python3
"""Post Buildkite job-scoped annotations (`buildkite-agent annotate --scope job`).

Usage:
  bin/ci_bk_annotate.py job --exit-code <N> [--job-key <k>] [--job-label <l>]
      [--junit-dir <dir>] [--command <cmd>] [--log-file <glob> ...]
      [--artifact-hint <path> ...] [--dry-run]
  bin/ci_bk_annotate.py setup --pipeline <yaml> [--classification <str>]
      [--dry-run]
  bin/ci_bk_annotate.py --selftest

Gracefully no-ops when BUILDKITE is unset or `buildkite-agent` is unavailable,
and never returns a non-zero exit code on annotation delivery errors so that
an EXIT trap calling this helper cannot mask the real job exit status.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import glob
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any
import xml.etree.ElementTree as ET

MAX_CONTEXT_LEN = 100
MAX_FAILURES = 20
MAX_MSG_CHARS = 320
MAX_MSG_LINES = 6
MAX_LOG_FILES = 2
MAX_LOG_LINES = 30
MAX_LOG_CHARS = 3000
MAX_BODY_BYTES = 48 * 1024

ANSI_RE = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
XML_DECL_RE = re.compile(r"<\?xml\b[^>]*\?>", re.IGNORECASE)
ILLEGAL_XML_CHARS_RE = re.compile(r"[\x00-\x08\x0b\x0c\x0e-\x1f]")

STYLE_PRIORITY = {
    "error": 8,
    "warning": 5,
    "info": 3,
    "success": 3,
}


@dataclass
class TestFailure:
    suite: str
    name: str
    kind: str  # "failure" | "error"
    failure_type: str = ""
    message: str = ""
    location: str = ""
    source_file: str = ""


@dataclass
class JUnitFileSummary:
    filename: str
    total: int = 0
    passed: int = 0
    failures: int = 0
    errors: int = 0
    skipped: int = 0
    duration: float = 0.0
    failed_cases: list[TestFailure] = field(default_factory=list)


@dataclass
class JUnitSummary:
    files: list[JUnitFileSummary] = field(default_factory=list)
    total: int = 0
    passed: int = 0
    failures: int = 0
    errors: int = 0
    skipped: int = 0
    duration: float = 0.0
    failed_cases: list[TestFailure] = field(default_factory=list)


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text)


def neutralize_fences(text: str) -> str:
    return text.replace("```", "` ` `")


def sanitize_context(raw: str, shard: str | None = None) -> str:
    slug = re.sub(r"[^A-Za-z0-9._-]+", "-", raw.strip()).strip("-.")
    if not slug:
        slug = "job"
    prefix = "job-"
    suffix = f"-shard-{shard}" if shard else ""
    max_slug = MAX_CONTEXT_LEN - len(prefix) - len(suffix)
    if max_slug < 1:
        return f"job{suffix}"[:MAX_CONTEXT_LEN]
    return f"{prefix}{slug[:max_slug]}{suffix}"


def _safe_float(val: str | None) -> float:
    if not val:
        return 0.0
    try:
        return float(val)
    except ValueError:
        return 0.0


def _safe_int(val: str | None) -> int:
    if not val:
        return 0
    try:
        return int(val)
    except ValueError:
        return 0


def _short_message(raw: str) -> str:
    cleaned = strip_ansi(raw).replace("\r\n", "\n").replace("\r", "\n").strip()
    if not cleaned:
        return ""
    lines = [line.rstrip() for line in cleaned.splitlines()]
    # Drop leading/trailing empty lines.
    while lines and not lines[0]:
        lines.pop(0)
    while lines and not lines[-1]:
        lines.pop()
    truncated = False
    if len(lines) > MAX_MSG_LINES:
        lines = lines[:MAX_MSG_LINES]
        truncated = True
    joined = "\n".join(lines)
    if len(joined) > MAX_MSG_CHARS:
        joined = joined[: MAX_MSG_CHARS - 1].rstrip()
        truncated = True
    if truncated:
        joined = f"{joined}…"
    return neutralize_fences(joined)


def _extract_failure_msg(elem: ET.Element) -> tuple[str, str]:
    ftype = (elem.attrib.get("type") or "").strip()
    attr_msg = (elem.attrib.get("message") or "").strip()
    body = (elem.text or "").strip()
    if attr_msg and body and attr_msg not in body:
        msg = f"{attr_msg}\n{body}"
    else:
        msg = attr_msg or body
    return ftype, _short_message(msg)


def parse_junit_file(path: Path) -> JUnitFileSummary:
    summary = JUnitFileSummary(filename=path.name)
    try:
        raw = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        summary.total = 1
        summary.errors = 1
        summary.failed_cases.append(
            TestFailure(
                suite=path.name,
                name="(unreadable JUnit report)",
                kind="error",
                message=_short_message(str(exc)),
                source_file=path.name,
            )
        )
        return summary

    # sktest appends a fresh `<?xml ...?><testsuites>...</testsuites>` block
    # per test binary, so strip XML declarations and wrap in a synthetic root.
    cleaned = ILLEGAL_XML_CHARS_RE.sub("", XML_DECL_RE.sub("", raw)).strip()
    if not cleaned:
        return summary

    try:
        root = ET.fromstring(f"<_junit_root>{cleaned}</_junit_root>")
    except ET.ParseError as exc:
        summary.total = 1
        summary.errors = 1
        summary.failed_cases.append(
            TestFailure(
                suite=path.name,
                name="(malformed JUnit XML)",
                kind="error",
                message=_short_message(str(exc)),
                source_file=path.name,
            )
        )
        return summary

    testcase_time = 0.0
    testcases = list(root.iter("testcase"))
    for tc in testcases:
        summary.total += 1
        testcase_time += _safe_float(tc.attrib.get("time"))

        name = (tc.attrib.get("name") or "(unnamed)").strip()
        classname = (tc.attrib.get("classname") or "").strip()
        file_attr = (tc.attrib.get("file") or "").strip()
        line_attr = (tc.attrib.get("line") or "").strip()
        location = ""
        if file_attr and file_attr != "unknown":
            location = (
                f"{file_attr}:{line_attr}"
                if line_attr and line_attr != "-1"
                else file_attr
            )

        failures = tc.findall("failure")
        errors = tc.findall("error")
        skipped = tc.findall("skipped")

        if failures:
            summary.failures += 1
            ftype, msg = _extract_failure_msg(failures[0])
            summary.failed_cases.append(
                TestFailure(
                    suite=classname,
                    name=name,
                    kind="failure",
                    failure_type=ftype,
                    message=msg,
                    location=location,
                    source_file=path.name,
                )
            )
        elif errors:
            summary.errors += 1
            ftype, msg = _extract_failure_msg(errors[0])
            summary.failed_cases.append(
                TestFailure(
                    suite=classname,
                    name=name,
                    kind="error",
                    failure_type=ftype,
                    message=msg,
                    location=location,
                    source_file=path.name,
                )
            )
        elif skipped:
            summary.skipped += 1
        else:
            summary.passed += 1

    # Fallback for leaf <testsuite> elements that contain no <testcase> nodes
    # (for instance, a suite-level crash reporting errors="1").
    suite_time = 0.0
    for ts in root.iter("testsuite"):
        if ts.find(".//testcase") is not None:
            continue
        ts_tests = _safe_int(ts.attrib.get("tests"))
        ts_fail = _safe_int(ts.attrib.get("failures"))
        ts_err = _safe_int(ts.attrib.get("errors"))
        ts_skip = _safe_int(ts.attrib.get("skipped"))
        suite_time += _safe_float(ts.attrib.get("time"))
        if ts_tests or ts_fail or ts_err or ts_skip:
            summary.total += max(ts_tests, ts_fail + ts_err + ts_skip)
            summary.failures += ts_fail
            summary.errors += ts_err
            summary.skipped += ts_skip
            summary.passed += max(0, ts_tests - ts_fail - ts_err - ts_skip)
            if ts_fail or ts_err:
                summary.failed_cases.append(
                    TestFailure(
                        suite=(ts.attrib.get("name") or path.name).strip(),
                        name="(suite-level failure)",
                        kind="error" if ts_err else "failure",
                        source_file=path.name,
                    )
                )

    if testcase_time > 0:
        summary.duration = testcase_time
    elif suite_time > 0:
        summary.duration = suite_time
    else:
        top_time = sum(
            _safe_float(el.attrib.get("time"))
            for el in list(root)
            if el.tag in ("testsuites", "testsuite")
        )
        summary.duration = top_time

    return summary


def parse_junit_dir(junit_dir: Path) -> JUnitSummary | None:
    if not junit_dir.is_dir():
        return None
    xml_files = sorted(p for p in junit_dir.glob("*.xml") if p.is_file())
    if not xml_files:
        return None
    agg = JUnitSummary()
    for p in xml_files:
        fs = parse_junit_file(p)
        agg.files.append(fs)
        agg.total += fs.total
        agg.passed += fs.passed
        agg.failures += fs.failures
        agg.errors += fs.errors
        agg.skipped += fs.skipped
        agg.duration += fs.duration
        agg.failed_cases.extend(fs.failed_cases)
    return agg


def _format_duration(seconds: float) -> str:
    if seconds <= 0:
        return ""
    if seconds < 60:
        return f"{seconds:.1f}s"
    mins, secs = divmod(seconds, 60.0)
    return f"{int(mins)}m {secs:.1f}s"


def _tail_log_files(patterns: list[str]) -> list[tuple[str, str]]:
    candidates: list[Path] = []
    seen: set[Path] = set()
    for pat in patterns:
        matches = glob.glob(pat)
        for match in matches:
            p = Path(match)
            if p.is_file():
                try:
                    resolved = p.resolve()
                    if resolved not in seen and p.stat().st_size > 0:
                        seen.add(resolved)
                        candidates.append(p)
                except OSError:
                    continue

    candidates.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    results: list[tuple[str, str]] = []
    for p in candidates[:MAX_LOG_FILES]:
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        cleaned = strip_ansi(text).replace("\r\n", "\n").replace("\r", "\n")
        lines = [line.rstrip() for line in cleaned.splitlines()]
        while lines and not lines[-1]:
            lines.pop()
        if not lines:
            continue
        tail = "\n".join(lines[-MAX_LOG_LINES:])
        if len(tail) > MAX_LOG_CHARS:
            tail = "…\n" + tail[-MAX_LOG_CHARS:]
        results.append((str(p), neutralize_fences(tail)))
    return results


def _cap_body(body: str) -> str:
    encoded = body.encode("utf-8")
    if len(encoded) <= MAX_BODY_BYTES:
        return body
    suffix = "\n\n_(Annotation truncated to fit size limit.)_\n"
    budget = MAX_BODY_BYTES - len(suffix.encode("utf-8"))
    trimmed = encoded[:budget].decode("utf-8", errors="ignore").rstrip()
    return trimmed + suffix


def _shard_label(env: dict[str, str]) -> tuple[str | None, str]:
    count_str = env.get("BUILDKITE_PARALLEL_JOB_COUNT", "")
    index_str = env.get("BUILDKITE_PARALLEL_JOB", "")
    try:
        count = int(count_str)
        index = int(index_str)
    except ValueError:
        return None, ""
    if count > 1:
        return str(index), f" (shard {index + 1}/{count})"
    return None, ""


def build_job_annotation(
    *,
    exit_code: int,
    job_key: str,
    job_label: str,
    junit_dir: Path | None = None,
    command: str | None = None,
    log_files: list[str] | None = None,
    artifact_hints: list[str] | None = None,
    env: dict[str, str] | None = None,
) -> dict[str, Any]:
    env_map = env if env is not None else dict(os.environ)
    shard_id, shard_text = _shard_label(env_map)
    context = sanitize_context(job_key or job_label or "job", shard=shard_id)
    title_label = (job_label or job_key or "Job").strip()

    junit = parse_junit_dir(junit_dir) if junit_dir else None

    if junit is not None and junit.total > 0:
        fail_total = junit.failures + junit.errors
        failed = fail_total > 0 or exit_code != 0
        style = "error" if failed else "success"
        parts = [f"{junit.passed} passed"]
        if fail_total:
            parts.append(f"{fail_total} failed")
        if junit.skipped:
            parts.append(f"{junit.skipped} skipped")
        parts.append(f"{junit.total} total")
        dur = _format_duration(junit.duration)
        dur_str = f" in {dur}" if dur else ""

        lines: list[str] = []
        if failed:
            if fail_total:
                heading = f"### {title_label}{shard_text} — {fail_total} test failure(s)"
            else:
                heading = (
                    f"### {title_label}{shard_text} — Failed (exit {exit_code})"
                )
            lines.append(heading)
            lines.append("")
            lines.append(f"Summary: {', '.join(parts)}{dur_str}.")
            if exit_code != 0 and fail_total:
                lines.append(f"Exit code: `{exit_code}`.")
        else:
            lines.append(
                f"### {title_label}{shard_text} — {junit.passed} passed"
                + (f", {junit.skipped} skipped" if junit.skipped else "")
                + dur_str
            )

        if len(junit.files) > 1:
            lines.append("")
            lines.append("| Report | Passed | Failed | Skipped | Total |")
            lines.append("| --- | ---: | ---: | ---: | ---: |")
            for fs in junit.files:
                fs_fail = fs.failures + fs.errors
                lines.append(
                    f"| `{fs.filename}` | {fs.passed} | {fs_fail} | "
                    f"{fs.skipped} | {fs.total} |"
                )

        if junit.failed_cases:
            lines.append("")
            lines.append("#### Failures")
            for case in junit.failed_cases[:MAX_FAILURES]:
                if case.suite and case.suite != case.name:
                    ident = f"`{case.suite}` :: `{case.name}`"
                else:
                    ident = f"`{case.name}`"
                loc = f" ({case.location})" if case.location else ""
                ftype = f" — `{case.failure_type}`" if case.failure_type else ""
                lines.append(f"- {ident}{loc}{ftype}")
                if case.message:
                    lines.append("")
                    lines.append("  ```text")
                    for mline in case.message.splitlines():
                        lines.append(f"  {mline}")
                    lines.append("  ```")
            remaining = len(junit.failed_cases) - MAX_FAILURES
            if remaining > 0:
                lines.append("")
                lines.append(
                    f"_…and {remaining} more failure(s); inspect uploaded JUnit XML artifacts for the full list._"
                )

        if failed:
            if command:
                lines.append("")
                lines.append(f"Command: `{command}`")
            tails = _tail_log_files(log_files or [])
            for path_str, tail in tails:
                lines.append("")
                lines.append(
                    f"<details><summary>Log tail: <code>{path_str}</code></summary>"
                )
                lines.append("")
                lines.append("```text")
                lines.append(tail)
                lines.append("```")
                lines.append("</details>")
            if artifact_hints:
                hints = ", ".join(f"`{h}`" for h in artifact_hints)
                lines.append("")
                lines.append(f"Artifacts: {hints}")

        return {
            "skip": False,
            "scope": "job",
            "style": style,
            "context": context,
            "priority": STYLE_PRIORITY[style],
            "body": _cap_body("\n".join(lines) + "\n"),
        }

    # Non-JUnit job (or JUnit file was not produced before failure).
    if exit_code == 0:
        return {
            "skip": True,
            "scope": "job",
            "style": "success",
            "context": context,
            "priority": STYLE_PRIORITY["success"],
            "body": "",
        }

    lines = [
        f"### {title_label}{shard_text} — Failed (exit {exit_code})",
        "",
    ]
    if command:
        lines.append(f"- **Command:** `{command}`")
    if junit_dir:
        if junit is None:
            lines.append(
                f"- **JUnit reports:** none produced under `{junit_dir}` before failure"
            )
        else:
            lines.append(
                f"- **JUnit reports:** 0 testcases recorded under `{junit_dir}`"
            )
    if artifact_hints:
        hints = ", ".join(f"`{h}`" for h in artifact_hints)
        lines.append(f"- **Artifacts:** {hints}")

    tails = _tail_log_files(log_files or [])
    for path_str, tail in tails:
        lines.append("")
        lines.append(
            f"<details><summary>Log tail: <code>{path_str}</code></summary>"
        )
        lines.append("")
        lines.append("```text")
        lines.append(tail)
        lines.append("```")
        lines.append("</details>")

    return {
        "skip": False,
        "scope": "job",
        "style": "error",
        "context": context,
        "priority": STYLE_PRIORITY["error"],
        "body": _cap_body("\n".join(lines) + "\n"),
    }


def _load_pipeline_steps(pipeline_path: Path) -> list[dict[str, Any]]:
    text = pipeline_path.read_text(encoding="utf-8", errors="replace")
    try:
        import yaml

        doc = yaml.safe_load(text) or {}
        if isinstance(doc, dict) and isinstance(doc.get("steps"), list):
            return [s for s in doc["steps"] if isinstance(s, dict)]
        return []
    except Exception:
        # Minimal fallback if PyYAML is unavailable.
        steps: list[dict[str, Any]] = []
        current: dict[str, Any] | None = None
        for line in text.splitlines():
            m_label = re.match(r"^\s*-\s+label:\s*(.+)$", line)
            if m_label:
                current = {"label": m_label.group(1).strip().strip("\"'")}
                steps.append(current)
                continue
            if current is not None:
                m_key = re.match(r"^\s+key:\s*(\S+)", line)
                if m_key:
                    current["key"] = m_key.group(1).strip("\"'")
                m_rc = re.match(r"^\s+resource_class:\s*(\S+)", line)
                if m_rc:
                    current.setdefault("agents", {})["resource_class"] = (
                        m_rc.group(1).strip("\"'")
                    )
        return steps


def build_setup_annotation(
    *,
    pipeline_path: Path,
    classification: str | None = None,
    env: dict[str, str] | None = None,
) -> dict[str, Any]:
    env_map = env if env is not None else dict(os.environ)
    steps = _load_pipeline_steps(pipeline_path)
    context = sanitize_context("setup")
    branch = env_map.get("BUILDKITE_BRANCH", "")
    pr = env_map.get("BUILDKITE_PULL_REQUEST", "")
    is_pr = pr not in ("", "false")

    if not steps:
        lines = ["### Pipeline setup — No CI steps needed", ""]
        if classification:
            lines.append(f"Change classification: `{classification}`.")
        elif branch == "main" and not is_pr:
            lines.append(
                "Push to `main`: PR CI already validated the merge candidate."
            )
        else:
            lines.append(
                "No build or test steps matched the diff for this change."
            )
        return {
            "skip": False,
            "scope": "job",
            "style": "info",
            "context": context,
            "priority": STYLE_PRIORITY["info"],
            "body": _cap_body("\n".join(lines) + "\n"),
        }

    candidate = any(
        "ci_install_candidate_toolchain.sh" in str(s.get("command", ""))
        for s in steps
    )
    meta_bits: list[str] = []
    if classification:
        meta_bits.append(f"classification: `{classification}`")
    if candidate:
        meta_bits.append("candidate toolchain: `true`")
    meta_suffix = f" ({', '.join(meta_bits)})" if meta_bits else ""

    lines = [
        f"### Pipeline setup — {len(steps)} step(s) scheduled{meta_suffix}",
        "",
        "| Step | Resource | Shards | Depends on |",
        "| --- | --- | ---: | --- |",
    ]
    for s in steps:
        key = str(s.get("key") or s.get("label") or "(unnamed)")
        rc = str((s.get("agents") or {}).get("resource_class") or "—")
        shards = int(s.get("parallelism") or 1)
        deps_raw = s.get("depends_on") or []
        if isinstance(deps_raw, str):
            deps_raw = [deps_raw]
        deps = ", ".join(f"`{d}`" for d in deps_raw) if deps_raw else "—"
        lines.append(f"| `{key}` | `{rc}` | {shards} | {deps} |")

    return {
        "skip": False,
        "scope": "job",
        "style": "info",
        "context": context,
        "priority": STYLE_PRIORITY["info"],
        "body": _cap_body("\n".join(lines) + "\n"),
    }


def post_annotation(payload: dict[str, Any], *, dry_run: bool = False) -> int:
    if dry_run:
        print(json.dumps(payload, indent=2, sort_keys=True))
        return 0
    if payload.get("skip"):
        return 0
    if not os.environ.get("BUILDKITE"):
        return 0
    agent = shutil.which("buildkite-agent")
    if not agent:
        return 0

    cmd = [
        agent,
        "annotate",
        "--scope",
        str(payload["scope"]),
        "--style",
        str(payload["style"]),
        "--context",
        str(payload["context"]),
        "--priority",
        str(payload["priority"]),
    ]
    try:
        subprocess.run(
            cmd,
            input=str(payload["body"]),
            text=True,
            check=True,
            timeout=30,
        )
    except (subprocess.SubprocessError, OSError) as exc:
        print(
            f"ci_bk_annotate: warning: failed to post annotation: {exc}",
            file=sys.stderr,
        )
    return 0


def run_selftest() -> int:
    # 1. Context sanitization and 100-char ceiling.
    long_ctx = sanitize_context("x" * 150, shard="1")
    assert len(long_ctx) <= MAX_CONTEXT_LEN, long_ctx
    assert long_ctx.startswith("job-") and long_ctx.endswith("-shard-1")
    assert sanitize_context("fast-checks") == "job-fast-checks"
    assert sanitize_context("check: weird / chars!") == "job-check-weird-chars"

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)

        # 2. Concatenated multi-doc sktest JUnit XML (all passing).
        pass_dir = tmp / "junit_pass"
        pass_dir.mkdir()
        (pass_dir / "skc.xml").write_text(
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<testsuites tests="2" failures="0" errors="0" time="1.5">\n'
            '  <testsuite name="SuiteA" tests="2" failures="0" errors="0" time="1.5">\n'
            '    <testcase name="t1" classname="SuiteA" time="0.5"/>\n'
            '    <testcase name="t2" classname="SuiteA" time="1.0"/>\n'
            "  </testsuite>\n"
            "</testsuites>\n"
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<testsuites tests="1" failures="0" errors="0" time="0.25">\n'
            '  <testsuite name="SuiteB" tests="1" failures="0" errors="0" time="0.25">\n'
            '    <testcase name="t3" classname="SuiteB" time="0.25"/>\n'
            "  </testsuite>\n"
            "</testsuites>\n",
            encoding="utf-8",
        )
        res_pass = build_job_annotation(
            exit_code=0,
            job_key="compiler-tests",
            job_label=":test_tube: compiler-tests",
            junit_dir=pass_dir,
            env={},
        )
        assert res_pass["skip"] is False
        assert res_pass["scope"] == "job"
        assert res_pass["style"] == "success"
        assert res_pass["context"] == "job-compiler-tests"
        assert "3 passed" in res_pass["body"]
        assert "1.8s" in res_pass["body"]

        # 2b. Passing JUnit XML but non-zero exit code -> style error.
        res_post_crash = build_job_annotation(
            exit_code=137,
            job_key="compiler-tests",
            job_label=":test_tube: compiler-tests",
            junit_dir=pass_dir,
            env={},
        )
        assert res_post_crash["style"] == "error"
        assert "Failed (exit 137)" in res_post_crash["body"]
        assert "3 passed" in res_post_crash["body"]

        # 2c. Malformed XML does not crash and surfaces as an error.
        bad_dir = tmp / "junit_bad"
        bad_dir.mkdir()
        (bad_dir / "broken.xml").write_text(
            "<testsuite><testcase>", encoding="utf-8"
        )
        res_bad = build_job_annotation(
            exit_code=1,
            job_key="skdb-wasm",
            job_label="skdb-wasm",
            junit_dir=bad_dir,
            env={},
        )
        assert res_bad["style"] == "error"
        assert "malformed JUnit XML" in res_bad["body"]

        # 3. Failing JUnit XML with failure, error, skipped, ANSI & backticks.
        fail_dir = tmp / "junit_fail"
        fail_dir.mkdir()
        (fail_dir / "skipruntime.xml").write_text(
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<testsuite name="mocha" tests="4" failures="1" errors="1" skipped="1" time="3.2">\n'
            '  <testcase name="passes" classname="core" time="0.1"/>\n'
            '  <testcase name="is skipped" classname="core" time="0.0"><skipped/></testcase>\n'
            '  <testcase name="fails cleanly" classname="core" file="test.ts" line="42" time="1.1">\n'
            '    <failure type="AssertionError" message="\x1b[31mexpected 1 to equal 2\x1b[0m">```boom```</failure>\n'
            "  </testcase>\n"
            '  <testcase name="throws error" classname="core" time="2.0">\n'
            '    <error type="RuntimeError">crash detail</error>\n'
            "  </testcase>\n"
            "</testsuite>\n",
            encoding="utf-8",
        )
        res_fail = build_job_annotation(
            exit_code=1,
            job_key="skipruntime",
            job_label=":zap: skipruntime",
            junit_dir=fail_dir,
            command="make test-skipruntime-ts",
            artifact_hints=["test-results/*.xml"],
            env={},
        )
        assert res_fail["style"] == "error"
        assert res_fail["priority"] == STYLE_PRIORITY["error"]
        assert "2 test failure(s)" in res_fail["body"]
        assert "1 passed, 2 failed, 1 skipped, 4 total" in res_fail["body"]
        assert "`core` :: `fails cleanly` (test.ts:42)" in res_fail["body"]
        assert "\x1b[" not in res_fail["body"]
        assert "` ` `boom` ` `" in res_fail["body"]
        assert "throws error" in res_fail["body"]

        # 4. Non-JUnit passing job skips annotation (no noise).
        res_quiet = build_job_annotation(
            exit_code=0,
            job_key="fast-checks",
            job_label=":lint-roller: fast-checks",
            command="make check-fmt && make check-sh",
            env={},
        )
        assert res_quiet["skip"] is True

        # 5. Non-JUnit failing job with shard + log tail + artifact hint.
        log_path = tmp / "command.log"
        log_path.write_text(
            "line 1\n\x1b[31mERROR: mismatch in backend test\x1b[0m\n```bad```\n",
            encoding="utf-8",
        )
        res_non_junit = build_job_annotation(
            exit_code=2,
            job_key="backend-regressions",
            job_label=":microscope: backend-regressions",
            command="bin/ci_backend_regressions.sh",
            log_files=[str(log_path)],
            artifact_hints=[".buildkite-artifacts/backend-regressions/**/*"],
            env={
                "BUILDKITE_PARALLEL_JOB": "1",
                "BUILDKITE_PARALLEL_JOB_COUNT": "2",
            },
        )
        assert res_non_junit["skip"] is False
        assert res_non_junit["style"] == "error"
        assert res_non_junit["context"] == "job-backend-regressions-shard-1"
        assert "shard 2/2" in res_non_junit["body"]
        assert "Failed (exit 2)" in res_non_junit["body"]
        assert "ERROR: mismatch in backend test" in res_non_junit["body"]
        assert "\x1b[" not in res_non_junit["body"]
        assert "` ` `bad` ` `" in res_non_junit["body"]

        # 6. Setup annotations (empty vs scheduled).
        empty_yml = tmp / "empty.yml"
        empty_yml.write_text("steps: []\n", encoding="utf-8")
        res_empty = build_setup_annotation(
            pipeline_path=empty_yml,
            classification="docs-only",
            env={"BUILDKITE_BRANCH": "feat", "BUILDKITE_PULL_REQUEST": "7"},
        )
        assert res_empty["style"] == "info"
        assert res_empty["context"] == "job-setup"
        assert "No CI steps needed" in res_empty["body"]
        assert "`docs-only`" in res_empty["body"]

        sched_yml = tmp / "sched.yml"
        sched_yml.write_text(
            "steps:\n"
            '  - label: ":lint-roller: fast-checks"\n'
            "    key: fast-checks\n"
            "    agents:\n"
            "      resource_class: x86-4x8gi\n"
            '  - label: ":test_tube: compiler-tests"\n'
            "    key: compiler-tests\n"
            "    depends_on:\n"
            "      - compiler\n"
            "    parallelism: 2\n"
            "    agents:\n"
            "      resource_class: cpu-16x48gi\n"
            "    command: |\n"
            "      bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0\n",
            encoding="utf-8",
        )
        res_sched = build_setup_annotation(pipeline_path=sched_yml, env={})
        assert res_sched["style"] == "info"
        assert "2 step(s) scheduled" in res_sched["body"]
        assert "candidate toolchain: `true`" in res_sched["body"]
        assert "`fast-checks`" in res_sched["body"]
        assert "`compiler-tests`" in res_sched["body"]

        # 7. Graceful no-op when BUILDKITE is unset; live stub verifies exact CLI
        #    flags and non-masking exit status when buildkite-agent fails.
        stub_dir = tmp / "bin"
        stub_dir.mkdir()
        record_args = tmp / "bk_args.txt"
        record_body = tmp / "bk_body.txt"
        stub = stub_dir / "buildkite-agent"
        stub.write_text(
            "#!/bin/sh\n"
            f'printf "%s\\n" "$@" > "{record_args}"\n'
            f'cat > "{record_body}"\n'
            'exit "${STUB_BK_EXIT:-0}"\n',
            encoding="utf-8",
        )
        stub.chmod(0o755)

        script = Path(__file__).resolve()
        base_env = {
            **os.environ,
            "PATH": f"{stub_dir}:{os.environ.get('PATH', '')}",
        }
        base_env.pop("BUILDKITE", None)

        # Outside Buildkite -> stub must NOT be invoked.
        subprocess.run(
            [
                sys.executable,
                str(script),
                "job",
                "--exit-code",
                "1",
                "--job-key",
                "fast-checks",
            ],
            env=base_env,
            check=True,
        )
        assert not record_args.exists()

        # Inside Buildkite -> stub invoked with --scope job and stdin body.
        bk_env = {**base_env, "BUILDKITE": "true"}
        subprocess.run(
            [
                sys.executable,
                str(script),
                "job",
                "--exit-code",
                "1",
                "--job-key",
                "fast-checks",
                "--job-label",
                ":lint-roller: fast-checks",
                "--command",
                "make check-fmt",
            ],
            env=bk_env,
            check=True,
        )
        recorded = record_args.read_text(encoding="utf-8").splitlines()
        assert recorded == [
            "annotate",
            "--scope",
            "job",
            "--style",
            "error",
            "--context",
            "job-fast-checks",
            "--priority",
            "8",
        ], recorded
        assert "Failed (exit 1)" in record_body.read_text(encoding="utf-8")

        # Even if buildkite-agent itself exits non-zero, helper returns 0 and
        # bash EXIT trap preserves the exact real exit code (0, 1, 42).
        for want_rc in (0, 1, 42):
            trap_script = (
                "set -euo pipefail\n"
                "_bk_on_exit() {\n"
                "  local _rc=$?\n"
                f'  "{sys.executable}" "{script}" job --exit-code "$_rc" '
                "--job-key test-trap || true\n"
                '  exit "$_rc"\n'
                "}\n"
                "trap _bk_on_exit EXIT\n"
                f"exit {want_rc}\n"
            )
            proc = subprocess.run(
                ["bash", "-c", trap_script],
                env={**bk_env, "STUB_BK_EXIT": "1"},
                capture_output=True,
                text=True,
            )
            assert (
                proc.returncode == want_rc
            ), f"expected exit {want_rc}, got {proc.returncode}"

    print("ci_bk_annotate.py: selftest passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="Run built-in unit tests and exit",
    )
    subparsers = parser.add_subparsers(dest="mode")

    job_p = subparsers.add_parser(
        "job", help="Annotate a finished Buildkite job"
    )
    job_p.add_argument("--exit-code", type=int, required=True)
    job_p.add_argument(
        "--job-key",
        default=os.environ.get("BUILDKITE_STEP_KEY", ""),
    )
    job_p.add_argument(
        "--job-label",
        default=os.environ.get("BUILDKITE_LABEL", ""),
    )
    job_p.add_argument("--junit-dir", type=Path, default=None)
    job_p.add_argument("--command", default=None)
    job_p.add_argument("--log-file", action="append", default=[])
    job_p.add_argument("--artifact-hint", action="append", default=[])
    job_p.add_argument("--dry-run", action="store_true")

    setup_p = subparsers.add_parser(
        "setup", help="Annotate the dynamic pipeline setup step"
    )
    setup_p.add_argument("--pipeline", type=Path, required=True)
    setup_p.add_argument("--classification", default=None)
    setup_p.add_argument("--dry-run", action="store_true")

    args = parser.parse_args(argv)
    if args.selftest:
        return run_selftest()
    if args.mode == "job":
        payload = build_job_annotation(
            exit_code=args.exit_code,
            job_key=args.job_key,
            job_label=args.job_label,
            junit_dir=args.junit_dir,
            command=args.command,
            log_files=args.log_file,
            artifact_hints=args.artifact_hint,
        )
        return post_annotation(payload, dry_run=args.dry_run)
    if args.mode == "setup":
        payload = build_setup_annotation(
            pipeline_path=args.pipeline,
            classification=args.classification,
        )
        return post_annotation(payload, dry_run=args.dry_run)

    parser.print_help(sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())

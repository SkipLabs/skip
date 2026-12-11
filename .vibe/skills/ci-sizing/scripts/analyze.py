#!/usr/bin/env python3
"""Offline analysis helpers for CI machine sizing and parallelization.

Pure Python 3 standard library module used by `collect.py`. Handles:
- CircleCI resource-class catalog & name normalization (x86 gen1/gen2, ARM gen2)
- Git remote -> CircleCI slug parsing
- Repo CI config inspection (`ci/spec.py` and `.circleci/config.yml`)
- CircleCI v3 CPU/RAM timeseries and `incremental_profile.py` artifact summaries
- Workflow DAG critical-path reconstruction
- Evidence-based sizing, upsizing, ARM, and parallelization signal flags
"""

from __future__ import annotations

import ast
import json
import math
from pathlib import Path
import re
from datetime import datetime
from typing import Any

MIB = 1024 * 1024
GIB = 1024 * 1024 * 1024

FALLBACK_DOCKER_CATALOG: dict[str, dict[str, Any]] = {
    "small": {"cpu": 1, "ram_mb": 2048, "credits_per_min": 5, "arch": "x86"},
    "small.gen2": {
        "cpu": 1,
        "ram_mb": 2048,
        "credits_per_min": 6,
        "arch": "x86",
    },
    "medium": {"cpu": 2, "ram_mb": 4096, "credits_per_min": 10, "arch": "x86"},
    "medium.gen2": {
        "cpu": 2,
        "ram_mb": 4096,
        "credits_per_min": 12,
        "arch": "x86",
    },
    "medium+": {"cpu": 3, "ram_mb": 6144, "credits_per_min": 15, "arch": "x86"},
    "medium+.gen2": {
        "cpu": 3,
        "ram_mb": 6144,
        "credits_per_min": 18,
        "arch": "x86",
    },
    "large": {"cpu": 4, "ram_mb": 8192, "credits_per_min": 20, "arch": "x86"},
    "large.gen2": {
        "cpu": 4,
        "ram_mb": 8192,
        "credits_per_min": 24,
        "arch": "x86",
    },
    "xlarge": {"cpu": 8, "ram_mb": 16384, "credits_per_min": 40, "arch": "x86"},
    "xlarge.gen2": {
        "cpu": 8,
        "ram_mb": 16384,
        "credits_per_min": 48,
        "arch": "x86",
    },
    "2xlarge": {
        "cpu": 16,
        "ram_mb": 32768,
        "credits_per_min": 80,
        "arch": "x86",
    },
    "2xlarge.gen2": {
        "cpu": 16,
        "ram_mb": 32768,
        "credits_per_min": 96,
        "arch": "x86",
    },
    "2xlarge+": {
        "cpu": 20,
        "ram_mb": 40960,
        "credits_per_min": 100,
        "arch": "x86",
    },
    "2xlarge+.gen2": {
        "cpu": 20,
        "ram_mb": 40960,
        "credits_per_min": 120,
        "arch": "x86",
    },
    "arm.medium": {
        "cpu": 2,
        "ram_mb": 8192,
        "credits_per_min": 13,
        "arch": "arm",
    },
    "arm.medium.gen2": {
        "cpu": 2,
        "ram_mb": 8192,
        "credits_per_min": 6,
        "arch": "arm",
    },
    "arm.large": {
        "cpu": 4,
        "ram_mb": 16384,
        "credits_per_min": 26,
        "arch": "arm",
    },
    "arm.large.gen2": {
        "cpu": 4,
        "ram_mb": 16384,
        "credits_per_min": 12,
        "arch": "arm",
    },
    "arm.xlarge": {
        "cpu": 8,
        "ram_mb": 32768,
        "credits_per_min": 52,
        "arch": "arm",
    },
    "arm.xlarge.gen2": {
        "cpu": 8,
        "ram_mb": 32768,
        "credits_per_min": 24,
        "arch": "arm",
    },
    "arm.2xlarge": {
        "cpu": 16,
        "ram_mb": 65536,
        "credits_per_min": 104,
        "arch": "arm",
    },
    "arm.2xlarge.gen2": {
        "cpu": 16,
        "ram_mb": 65536,
        "credits_per_min": 48,
        "arch": "arm",
    },
}

X86_GEN2_LADDER = [
    "small.gen2",
    "medium.gen2",
    "medium+.gen2",
    "large.gen2",
    "xlarge.gen2",
    "2xlarge.gen2",
    "2xlarge+.gen2",
]

ARM_GEN2_LADDER = [
    "arm.medium.gen2",
    "arm.large.gen2",
    "arm.xlarge.gen2",
    "arm.2xlarge.gen2",
]

# CircleCI plan ceilings for Docker executors.
# Performance plans cap at xlarge.gen2 (8c/16G) and arm.xlarge.gen2 (8c/32G);
# 2xlarge / 2xlarge+ / arm.2xlarge require Scale/Custom plans.
PLAN_CEILINGS: dict[str, dict[str, str]] = {
    "free": {"x86": "medium", "arm": "arm.medium"},
    "performance": {"x86": "xlarge.gen2", "arm": "arm.xlarge.gen2"},
    "scale": {"x86": "2xlarge+.gen2", "arm": "arm.2xlarge.gen2"},
}


def normalize_resource_class(name: str | None) -> str | None:
    """Normalize CircleCI picard names (e.g. `large-gen2` -> `large.gen2`)."""
    if not name:
        return None
    s = name.strip().lower()
    s = re.sub(r"-(gen[0-9]+)$", r".\1", s)
    s = re.sub(r"^arm-", "arm.", s)
    return s


def parse_remote_to_circleci_slug(url: str) -> str | None:
    """Convert a git remote URL into a CircleCI project slug (`gh/Org/Repo`)."""
    u = url.strip()
    if u.endswith(".git"):
        u = u[:-4]
    m = re.match(r"^https?://(?:[^@]+@)?([^/]+)/([^/]+/[^/]+)$", u)
    if not m:
        m = re.match(
            r"^(?:ssh://)?(?:[^@]+@)?([^:/]+)[:/]([^/]+/[^/]+)$",
            u,
        )
    if not m:
        return None
    host = m.group(1).lower()
    path = m.group(2).strip("/")
    if host == "github.com":
        return f"gh/{path}"
    if host == "bitbucket.org":
        return f"bb/{path}"
    return None


def percentile(values: list[float], p: float) -> float | None:
    if not values:
        return None
    xs = sorted(values)
    if len(xs) == 1:
        return float(xs[0])
    idx = (len(xs) - 1) * p
    lo = math.floor(idx)
    hi = math.ceil(idx)
    if lo == hi:
        return float(xs[lo])
    return float(xs[lo] + (xs[hi] - xs[lo]) * (idx - lo))


def parse_iso_ts(ts: str | None) -> datetime | None:
    if not ts:
        return None
    s = ts.strip()
    if s.endswith("Z"):
        s = s[:-1] + "+00:00"
    try:
        return datetime.fromisoformat(s)
    except ValueError:
        return None


def recommended_skip_capacity_gb(ram_mb: int) -> int:
    """Leave ~25% RAM headroom for OS/tooling on CircleCI gen2 cgroups."""
    return max(1, int(math.floor((ram_mb / 1024.0) * 0.75)))


def recommended_rss_guard_gib(ram_mb: int) -> int:
    """Leave ~2 GiB headroom below container RAM (or 75% on small classes)."""
    ram_gb = ram_mb / 1024.0
    if ram_gb <= 4:
        return max(1, int(math.floor(ram_gb * 0.75)))
    if ram_gb <= 8:
        return max(1, int(math.floor(ram_gb - 1.5)))
    return max(1, int(math.floor(ram_gb - 2.0)))


def parse_circleci_cli_yml(text: str) -> str | None:
    """Extract the top-level `token:` value from `~/.circleci/cli.yml`."""
    for raw in text.splitlines():
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if raw.startswith((" ", "\t")):
            continue
        if stripped.startswith("token:"):
            val = stripped.split(":", 1)[1].strip()
            if val and val[0] in ("'", '"') and len(val) >= 2:
                q = val[0]
                end = val.find(q, 1)
                val = val[1:end] if end != -1 else val.strip(q)
            else:
                val = val.split("#", 1)[0].strip()
            if val and val.lower() not in ("null", "~", "none"):
                return val
    return None


def load_ci_spec_py(spec_path: Path) -> dict[str, Any]:
    """Safely parse literal top-level assignments from `ci/spec.py`."""
    tree = ast.parse(
        spec_path.read_text(encoding="utf-8"), filename=str(spec_path)
    )
    data: dict[str, Any] = {}
    for node in tree.body:
        if isinstance(node, ast.Expr) and isinstance(node.value, ast.Constant):
            continue
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            target = node.targets[0]
            if isinstance(target, ast.Name):
                data[target.id] = ast.literal_eval(node.value)
    return data


def lookup_catalog_spec(
    catalog: dict[str, dict[str, dict[str, Any]]],
    executor: str,
    rc_name: str | None,
) -> dict[str, Any]:
    """Resolve resource-class metadata across CircleCI executor aliases."""
    if not rc_name:
        return {}
    ex_order = [executor]
    if executor == "remotedocker":
        ex_order.extend(["linux", "docker"])
    elif executor != "docker":
        ex_order.append("docker")
    for ex in ex_order:
        spec = (catalog.get(ex) or {}).get(rc_name)
        if spec:
            return spec
    return {}


def parse_circleci_yaml_basic(text: str) -> dict[str, Any]:
    """Extract executors, jobs, and workflow name aliases without PyYAML."""
    executors: dict[str, dict[str, Any]] = {}
    jobs: dict[str, dict[str, Any]] = {}
    aliases: dict[str, str] = {}
    section: str | None = None
    cur_name: str | None = None
    cur_map: dict[str, dict[str, Any]] | None = None
    wf_job_def: str | None = None

    for raw in text.splitlines():
        line = raw.split("#", 1)[0].rstrip()
        if not line.strip():
            continue
        indent = len(line) - len(line.lstrip(" "))
        stripped = line.strip()
        if indent == 0:
            if stripped == "executors:":
                section, cur_map, cur_name = "executors", executors, None
            elif stripped == "jobs:":
                section, cur_map, cur_name = "jobs", jobs, None
            elif stripped == "workflows:":
                section, cur_map, cur_name, wf_job_def = (
                    "workflows",
                    None,
                    None,
                    None,
                )
            else:
                section, cur_map, cur_name = None, None, None
            continue
        if section == "workflows":
            if (
                indent == 6
                and stripped.startswith("- ")
                and stripped.endswith(":")
            ):
                wf_job_def = stripped[2:-1].strip()
            elif indent == 10 and wf_job_def and stripped.startswith("name:"):
                alias = stripped.split(":", 1)[1].strip().strip("'\"")
                if alias:
                    aliases[wf_job_def] = alias
            elif indent <= 6:
                wf_job_def = None
            continue
        if cur_map is None:
            continue
        if indent == 2 and stripped.endswith(":"):
            cur_name = stripped[:-1].strip()
            cur_map[cur_name] = {}
            continue
        if cur_name is None:
            continue
        if indent == 4:
            if stripped.startswith("resource_class:"):
                val = stripped.split(":", 1)[1].strip().strip("'\"")
                cur_map[cur_name]["resource_class"] = normalize_resource_class(
                    val
                )
            elif stripped.startswith("executor:"):
                val = stripped.split(":", 1)[1].strip().strip("'\"")
                cur_map[cur_name]["executor"] = val
            elif stripped.startswith("parallelism:"):
                val = stripped.split(":", 1)[1].strip()
                if val.isdigit():
                    cur_map[cur_name]["shards"] = int(val)
        elif indent >= 6 and stripped.startswith("- image:"):
            val = stripped.split(":", 1)[1].strip().strip("'\"")
            cur_map[cur_name].setdefault("image", val)
        elif indent >= 6 and stripped.startswith("image:"):
            val = stripped.split(":", 1)[1].strip().strip("'\"")
            cur_map[cur_name].setdefault("image", val)

    for job in jobs.values():
        ex_name = job.get("executor")
        if ex_name and ex_name in executors:
            ex = executors[ex_name]
            job.setdefault("resource_class", ex.get("resource_class"))
            job.setdefault("image", ex.get("image"))
        job.setdefault("shards", 1)

    for orig_name, alias in aliases.items():
        if orig_name in jobs and alias not in jobs:
            cfg = dict(jobs.pop(orig_name))
            cfg["defined_as"] = orig_name
            jobs[alias] = cfg

    return {"executors": executors, "jobs": jobs}


def inspect_repo_ci_config(repo_root: Path) -> dict[str, Any]:
    """Detect CI layout (`ci/spec.py` or `.circleci/config.yml`) and jobs."""
    info: dict[str, Any] = {
        "layout": "unknown",
        "has_buildkite": (repo_root / ".buildkite").is_dir(),
        "sizes": {},
        "jobs": {},
        "package_modes": {},
        "config_files": [],
    }
    spec_path = repo_root / "ci" / "spec.py"
    if spec_path.is_file():
        info["layout"] = "ci-spec-py"
        info["config_files"].append("ci/spec.py")
        spec = load_ci_spec_py(spec_path)
        sizes = spec.get("SIZES", {})
        info["sizes"] = sizes
        for name, job in spec.get("JOBS", {}).items():
            size_key = job.get("size")
            rc = (
                sizes.get(size_key, {}).get("circleci")
                if isinstance(size_key, str)
                else None
            )
            info["jobs"][name] = {
                "size_tier": size_key,
                "resource_class": normalize_resource_class(rc),
                "image": job.get("image"),
                "shards": job.get("shards", 1),
                "requires": job.get("requires", []),
                "remote_docker": bool(job.get("remote_docker", False)),
                "services": job.get("services", []),
                "env": job.get("env", {}),
                "artifacts": job.get("artifacts", []),
                "timeout_minutes": job.get("timeout_minutes"),
            }
        pkg_modes = spec.get("PACKAGE_MODES", {})
        info["package_modes"] = pkg_modes
        for mode_name, tpl in pkg_modes.items():
            base_tier = tpl.get("size")
            base_rc = (
                sizes.get(base_tier, {}).get("circleci")
                if isinstance(base_tier, str)
                else None
            )
            for pkg_dir, ov in tpl.get("overrides", {}).items():
                pkg_name = Path(pkg_dir).name
                tier = ov.get("size", base_tier)
                rc = (
                    sizes.get(tier, {}).get("circleci")
                    if isinstance(tier, str)
                    else base_rc
                )
                info["jobs"][pkg_name] = {
                    "size_tier": tier,
                    "resource_class": normalize_resource_class(rc),
                    "image": tpl.get("image"),
                    "shards": 1,
                    "test_jobs": ov.get(
                        "test_jobs", tpl.get("default_test_jobs")
                    ),
                    "package_dir": pkg_dir,
                    "package_mode": mode_name,
                    "candidate_compiler": bool(
                        ov.get("candidate_compiler", False)
                    ),
                }
        return info

    cci_path = repo_root / ".circleci" / "config.yml"
    if cci_path.is_file():
        info["layout"] = "circleci-yaml"
        info["config_files"].append(".circleci/config.yml")
        parsed = parse_circleci_yaml_basic(cci_path.read_text(encoding="utf-8"))
        info["executors"] = parsed["executors"]
        info["jobs"] = parsed["jobs"]
    return info


def summarize_v3_timeseries(
    payload: dict[str, Any],
    allocated_cpu: float | None,
    allocated_ram_mb: float | None,
) -> dict[str, Any] | None:
    """Summarize CircleCI v3 `/api/v3/jobs/{id}/resource-usage` samples."""
    attrs = (payload.get("data") or {}).get("attributes") or {}
    execs = attrs.get("parallel_executions") or []
    if not execs:
        return None

    all_cpu: list[float] = []
    all_ram_mb: list[float] = []
    max_streak_s = 0.0
    saturated_samples = 0
    total_cpu_samples = 0
    per_exec: list[dict[str, Any]] = []

    for ex in execs:
        interval_s = (ex.get("interval_ms") or 1000) / 1000.0
        cpus = [float(x) for x in (ex.get("cpu_cores") or []) if x is not None]
        mems = [
            float(x) / MIB
            for x in (ex.get("memory_bytes") or [])
            if x is not None
        ]
        all_cpu.extend(cpus)
        all_ram_mb.extend(mems)

        ex_streak_s = 0.0
        cur_streak = 0
        ex_sat = 0
        if allocated_cpu and allocated_cpu > 0:
            thresh = 0.85 * allocated_cpu
            for c in cpus:
                if c >= thresh:
                    ex_sat += 1
                    cur_streak += 1
                    ex_streak_s = max(ex_streak_s, cur_streak * interval_s)
                else:
                    cur_streak = 0
            saturated_samples += ex_sat
            total_cpu_samples += len(cpus)
            max_streak_s = max(max_streak_s, ex_streak_s)

        per_exec.append(
            {
                "execution": ex.get("execution"),
                "samples": len(cpus),
                "interval_s": interval_s,
                "cpu_avg": round(sum(cpus) / len(cpus), 3) if cpus else None,
                "cpu_p95": (
                    round(percentile(cpus, 0.95) or 0.0, 3) if cpus else None
                ),
                "cpu_max": round(max(cpus), 3) if cpus else None,
                "ram_avg_mb": round(sum(mems) / len(mems), 1) if mems else None,
                "ram_p95_mb": (
                    round(percentile(mems, 0.95) or 0.0, 1) if mems else None
                ),
                "ram_max_mb": round(max(mems), 1) if mems else None,
                "cpu_sat_pct": (
                    round(100.0 * ex_sat / len(cpus), 1)
                    if (cpus and allocated_cpu)
                    else None
                ),
                "max_sat_streak_s": round(ex_streak_s, 1),
            }
        )

    if not all_cpu and not all_ram_mb:
        return None

    ram_max = max(all_ram_mb) if all_ram_mb else None
    cpu_max = max(all_cpu) if all_cpu else None
    cpu_avg = (sum(all_cpu) / len(all_cpu)) if all_cpu else None
    ram_avg = (sum(all_ram_mb) / len(all_ram_mb)) if all_ram_mb else None

    return {
        "source": "circleci-v3-timeseries",
        "executions": len(execs),
        "samples": len(all_cpu),
        "cpu_avg": round(cpu_avg, 3) if cpu_avg is not None else None,
        "cpu_p50": (
            round(percentile(all_cpu, 0.50) or 0.0, 3) if all_cpu else None
        ),
        "cpu_p95": (
            round(percentile(all_cpu, 0.95) or 0.0, 3) if all_cpu else None
        ),
        "cpu_max": round(cpu_max, 3) if cpu_max is not None else None,
        "cpu_util_avg_pct": (
            round(100.0 * cpu_avg / allocated_cpu, 1)
            if (cpu_avg is not None and allocated_cpu)
            else None
        ),
        "cpu_util_peak_pct": (
            round(100.0 * cpu_max / allocated_cpu, 1)
            if (cpu_max is not None and allocated_cpu)
            else None
        ),
        "cpu_sat_pct": (
            round(100.0 * saturated_samples / total_cpu_samples, 1)
            if total_cpu_samples
            else None
        ),
        "cpu_max_sat_streak_s": round(max_streak_s, 1),
        "ram_avg_mb": round(ram_avg, 1) if ram_avg is not None else None,
        "ram_p50_mb": (
            round(percentile(all_ram_mb, 0.50) or 0.0, 1)
            if all_ram_mb
            else None
        ),
        "ram_p95_mb": (
            round(percentile(all_ram_mb, 0.95) or 0.0, 1)
            if all_ram_mb
            else None
        ),
        "ram_max_mb": round(ram_max, 1) if ram_max is not None else None,
        "ram_util_peak_pct": (
            round(100.0 * ram_max / allocated_ram_mb, 1)
            if (ram_max is not None and allocated_ram_mb)
            else None
        ),
        "per_execution": per_exec,
    }


def parse_incremental_profile_artifacts(
    run_jsons: list[dict[str, Any]],
    resources_lines: list[str],
) -> dict[str, Any] | None:
    """Summarize `incremental_profile.py` `run.json` + `resources.jsonl`."""
    if not run_jsons and not resources_lines:
        return None
    rss_samples_mb: list[float] = []
    for line in resources_lines:
        line = line.strip()
        if not line:
            continue
        try:
            rec = json.loads(line)
        except json.JSONDecodeError:
            continue
        s_rss = rec.get("summed_rss")
        if isinstance(s_rss, (int, float)):
            rss_samples_mb.append(float(s_rss) / MIB)

    peak_summed_rss_mb: float | None = None
    rss_limit_gib: float | None = None
    max_single_proc_mb: float | None = None
    run_seconds: list[float] = []
    for rj in run_jsons:
        pr = rj.get("sampled_peak_summed_rss")
        if isinstance(pr, (int, float)):
            mb = float(pr) / MIB
            peak_summed_rss_mb = (
                mb
                if peak_summed_rss_mb is None
                else max(peak_summed_rss_mb, mb)
            )
        lim = (rj.get("limits") or {}).get("rss_gib")
        if isinstance(lim, (int, float)):
            rss_limit_gib = float(lim)
        hw = rj.get("sampled_process_highwater") or {}
        if isinstance(hw, dict) and hw:
            vals = [v for v in hw.values() if isinstance(v, (int, float))]
            if vals:
                top_mb = float(max(vals)) / MIB
                max_single_proc_mb = (
                    top_mb
                    if max_single_proc_mb is None
                    else max(max_single_proc_mb, top_mb)
                )
        sec = rj.get("seconds")
        if isinstance(sec, (int, float)):
            run_seconds.append(float(sec))

    if peak_summed_rss_mb is None and rss_samples_mb:
        peak_summed_rss_mb = max(rss_samples_mb)

    return {
        "source": "incremental_profile.py",
        "shards_observed": len(run_jsons),
        "rss_limit_gib": rss_limit_gib,
        "ram_p50_mb": (
            round(percentile(rss_samples_mb, 0.50) or 0.0, 1)
            if rss_samples_mb
            else None
        ),
        "ram_p95_mb": (
            round(percentile(rss_samples_mb, 0.95) or 0.0, 1)
            if rss_samples_mb
            else None
        ),
        "ram_max_mb": (
            round(peak_summed_rss_mb, 1)
            if peak_summed_rss_mb is not None
            else None
        ),
        "max_single_proc_mb": (
            round(max_single_proc_mb, 1)
            if max_single_proc_mb is not None
            else None
        ),
        "shard_seconds": [round(s, 1) for s in run_seconds],
    }


def analyze_workflow_critical_path(
    jobs: list[dict[str, Any]],
) -> dict[str, Any] | None:
    """Reconstruct actual critical path of a completed CircleCI workflow."""
    valid = []
    by_id: dict[str, dict[str, Any]] = {}
    for j in jobs:
        st = parse_iso_ts(j.get("started_at"))
        en = parse_iso_ts(j.get("stopped_at"))
        if st is None or en is None:
            continue
        item = {
            "id": j.get("id"),
            "name": j.get("name"),
            "start": st,
            "end": en,
            "dur_s": max(0.0, (en - st).total_seconds()),
            "deps": j.get("dependencies") or [],
            "status": j.get("status"),
        }
        valid.append(item)
        if item["id"]:
            by_id[item["id"]] = item
    if not valid:
        return None

    wf_start = min(j["start"] for j in valid)
    wf_end = max(j["end"] for j in valid)
    total_s = max(0.0, (wf_end - wf_start).total_seconds())

    compute_jobs = [
        j for j in valid if j["dur_s"] >= 2.0 or j["name"] != "all-checks"
    ]
    if not compute_jobs:
        compute_jobs = valid

    cur = max(compute_jobs, key=lambda j: j["end"])
    chain: list[dict[str, Any]] = [cur]
    seen = {cur["id"]}
    while cur["deps"]:
        dep_objs = [
            by_id[d] for d in cur["deps"] if d in by_id and d not in seen
        ]
        if not dep_objs:
            break
        nxt = max(dep_objs, key=lambda j: j["end"])
        chain.append(nxt)
        seen.add(nxt["id"])
        cur = nxt
    chain.reverse()

    memo: dict[str, int] = {}

    def wave_of(jid: str) -> int:
        if jid in memo:
            return memo[jid]
        w = 0
        for d in by_id[jid]["deps"]:
            if d in by_id:
                w = max(w, wave_of(d) + 1)
        memo[jid] = w
        return w

    waves = {j["name"]: wave_of(j["id"]) for j in valid if j["id"]}

    return {
        "wall_s": round(total_s, 1),
        "job_count": len(valid),
        "critical_path": [
            {"name": j["name"], "dur_s": round(j["dur_s"], 1)} for j in chain
        ],
        "waves": waves,
    }


def evaluate_job_signals(
    job_name: str,
    *,
    rc_name: str | None,
    executor: str,
    catalog: dict[str, dict[str, dict[str, Any]]],
    p50_s: float | None,
    p95_s: float | None,
    parallelism: int,
    on_critical_path_ratio: float,
    cpu_avg: float | None,
    cpu_p95: float | None,
    cpu_max: float | None,
    cpu_sat_pct: float | None,
    cpu_sat_streak_s: float | None,
    ram_max_mb: float | None,
    ram_rss_max_mb: float | None = None,
    plan: str = "performance",
    image: str | None,
    remote_docker: bool,
    top_steps: list[dict[str, Any]],
    has_skip_capacity: bool,
    has_rss_guard: bool,
) -> list[dict[str, Any]]:
    """Produce structured, evidence-based sizing and parallelization signals."""
    del job_name, p95_s, cpu_p95, image
    signals: list[dict[str, Any]] = []
    docker_cat = catalog.get(executor, catalog.get("docker", {}))
    rc_spec = lookup_catalog_spec(catalog, executor, rc_name)
    alloc_cpu = rc_spec.get("cpu") if rc_spec else None
    alloc_ram_mb = rc_spec.get("ram_mb") if rc_spec else None
    credits_per_min = rc_spec.get("credits_per_min") if rc_spec else None
    is_critical = on_critical_path_ratio >= 0.3
    ceilings = PLAN_CEILINGS.get(plan, PLAN_CEILINGS["performance"])

    # Prefer real summed RSS (`incremental_profile.py`) over CircleCI cgroup
    # `memory_bytes`, which includes reclaimable Linux page cache.
    effective_ram_mb = (
        ram_rss_max_mb if ram_rss_max_mb is not None else ram_max_mb
    )
    ram_is_cgroup_only = ram_rss_max_mb is None and ram_max_mb is not None

    if cpu_avg is None and effective_ram_mb is None:
        signals.append(
            {
                "kind": "NO_CPU_RAM_TELEMETRY",
                "severity": "info",
                "reason": (
                    "No CPU/RAM samples available (configure a CircleCI "
                    "Personal API Token for v3 metrics, or inspect the job "
                    "Resources tab in CircleCI UI)."
                ),
            }
        )
    elif cpu_avg is None:
        signals.append(
            {
                "kind": "PARTIAL_TELEMETRY_RAM_ONLY",
                "severity": "info",
                "reason": (
                    "RAM peak measured from incremental_profile.py artifacts, "
                    "but CPU telemetry requires a CircleCI Personal API Token."
                ),
            }
        )

    if (
        executor == "docker"
        and rc_name
        and not rc_name.endswith(".gen2")
        and not rc_name.startswith("arm.")
        and plan != "free"
    ):
        gen2_name = f"{rc_name}.gen2"
        if gen2_name in docker_cat and (p50_s or 0) >= 60:
            g2 = docker_cat[gen2_name]
            signals.append(
                {
                    "kind": "GEN1_TO_GEN2",
                    "severity": "medium",
                    "target": gen2_name,
                    "reason": (
                        f"Uses gen1 `{rc_name}` ({credits_per_min} cr/min); "
                        f"`{gen2_name}` ({g2['credits_per_min']} cr/min, +20%) "
                        "is ~1.4x faster on typical workloads (net faster and "
                        "often credit-neutral). Remember gen2 enforces cgroup "
                        "virtual memory limits (check SKIP_CAPACITY)."
                    ),
                }
            )

    ram_pressure = (
        ram_rss_max_mb is not None
        and alloc_ram_mb
        and (ram_rss_max_mb / alloc_ram_mb) >= 0.80
    )
    cgroup_mem_high = (
        ram_is_cgroup_only
        and alloc_ram_mb
        and (ram_max_mb / alloc_ram_mb) >= 0.92
    )
    cpu_saturated = (
        (cpu_sat_pct is not None and cpu_sat_pct >= 30.0)
        or (cpu_sat_streak_s is not None and cpu_sat_streak_s >= 30.0)
        or (cpu_avg is not None and alloc_cpu and (cpu_avg / alloc_cpu) >= 0.70)
    )
    if (
        executor == "docker"
        and rc_name
        and (ram_pressure or (cpu_saturated and (p50_s or 0) >= 60))
    ):
        is_arm = rc_name.startswith("arm.")
        ladder = ARM_GEN2_LADDER if is_arm else X86_GEN2_LADDER
        ceil_name = ceilings["arm" if is_arm else "x86"]
        max_idx = (
            ladder.index(ceil_name) if ceil_name in ladder else len(ladder) - 1
        )
        norm_for_ladder = rc_name if rc_name in ladder else f"{rc_name}.gen2"
        if norm_for_ladder in ladder:
            idx = ladder.index(norm_for_ladder)
            reasons = []
            if ram_pressure and alloc_ram_mb and ram_rss_max_mb is not None:
                reasons.append(
                    f"peak RSS {ram_rss_max_mb/1024:.1f} GiB is "
                    f"{100*ram_rss_max_mb/alloc_ram_mb:.0f}% of "
                    f"{alloc_ram_mb/1024:.0f} GiB"
                )
            if cpu_saturated and alloc_cpu:
                if cpu_sat_pct is not None:
                    reasons.append(
                        f"CPU >=85% of {alloc_cpu} vCPU for "
                        f"{cpu_sat_pct:.0f}% of samples "
                        f"(max streak {cpu_sat_streak_s or 0:.0f}s)"
                    )
                elif cpu_avg is not None:
                    reasons.append(
                        f"avg CPU {cpu_avg:.1f}/{alloc_cpu} vCPU "
                        f"({100*cpu_avg/alloc_cpu:.0f}%)"
                    )
            if idx + 1 <= max_idx:
                nxt = ladder[idx + 1]
                nxt_spec = docker_cat.get(nxt)
                if nxt_spec:
                    extra = []
                    if has_skip_capacity:
                        cap = recommended_skip_capacity_gb(nxt_spec["ram_mb"])
                        extra.append(f"set SKIP_CAPACITY={cap}G")
                    if has_rss_guard:
                        guard = recommended_rss_guard_gib(nxt_spec["ram_mb"])
                        extra.append(f"raise --rss-gib to {guard}")
                    if is_critical:
                        extra.append("on workflow critical path")
                    signals.append(
                        {
                            "kind": "UPSIZE_CANDIDATE",
                            "severity": (
                                "high"
                                if (ram_pressure or is_critical)
                                else "medium"
                            ),
                            "target": nxt,
                            "target_cpu": nxt_spec["cpu"],
                            "target_ram_mb": nxt_spec["ram_mb"],
                            "target_credits_per_min": nxt_spec[
                                "credits_per_min"
                            ],
                            "reason": "; ".join(reasons)
                            + (
                                f" -> consider `{nxt}` "
                                f"({nxt_spec['cpu']} vCPU, "
                                f"{nxt_spec['ram_mb']//1024} GB, "
                                f"{nxt_spec['credits_per_min']} cr/min"
                                + ("; " + ", ".join(extra) if extra else "")
                                + "). Verify workload scales with extra cores."
                            ),
                        }
                    )
            else:
                signals.append(
                    {
                        "kind": "PLAN_CEILING_SHARD_CANDIDATE",
                        "severity": "high" if is_critical else "medium",
                        "reason": "; ".join(reasons)
                        + (
                            f", already at `{plan}` plan ceiling (`{ceil_name}`). "
                            "Scale horizontally via container sharding "
                            "(`parallelism` / `shards`) or job splitting"
                            + (
                                " (or `arm.xlarge.gen2` for 2x RAM / 50% "
                                "credits if multi-arch & arch-compatible)"
                                if not is_arm
                                else ""
                            )
                            + "."
                        ),
                    }
                )
    elif cgroup_mem_high and alloc_ram_mb and ram_max_mb is not None:
        signals.append(
            {
                "kind": "VERIFY_RSS_MEMORY",
                "severity": "low",
                "reason": (
                    f"CircleCI cgroup peak memory is {ram_max_mb/1024:.1f}/"
                    f"{alloc_ram_mb/1024:.0f} GiB "
                    f"({100*ram_max_mb/alloc_ram_mb:.0f}%), which includes "
                    "reclaimable Linux page cache; verify actual RSS or OOM "
                    "history before upsizing for RAM."
                ),
            }
        )

    if (
        executor == "docker"
        and rc_name
        and alloc_cpu
        and alloc_ram_mb
        and cpu_max is not None
        and effective_ram_mb is not None
    ):
        is_arm = rc_name.startswith("arm.")
        ladder = ARM_GEN2_LADDER if is_arm else X86_GEN2_LADDER
        norm_for_ladder = rc_name if rc_name in ladder else f"{rc_name}.gen2"
        if norm_for_ladder in ladder:
            idx = ladder.index(norm_for_ladder)
            best_smaller: str | None = None
            for cand in ladder[:idx]:
                cs = docker_cat.get(cand)
                if not cs:
                    continue
                if (
                    cpu_max <= 0.70 * cs["cpu"]
                    and effective_ram_mb <= 0.70 * cs["ram_mb"]
                ):
                    best_smaller = cand
                    break
            if best_smaller and not (is_critical and (p50_s or 0) >= 240):
                cs = docker_cat[best_smaller]
                note = (
                    f"Peak CPU {cpu_max:.2f}/{alloc_cpu} vCPU and peak RAM "
                    f"{effective_ram_mb/1024:.2f}/{alloc_ram_mb/1024:.0f} GiB "
                    f"fit comfortably in `{best_smaller}` "
                    f"({cs['cpu']} vCPU, {cs['ram_mb']//1024} GB, "
                    f"{cs['credits_per_min']} cr/min vs "
                    f"{credits_per_min} cr/min)."
                )
                if has_skip_capacity:
                    cap = recommended_skip_capacity_gb(cs["ram_mb"])
                    note += f" Adjust SKIP_CAPACITY={cap}G."
                signals.append(
                    {
                        "kind": "DOWNSIZE_CANDIDATE",
                        "severity": "medium",
                        "target": best_smaller,
                        "target_credits_per_min": cs["credits_per_min"],
                        "reason": note,
                    }
                )

    if (
        executor == "docker"
        and rc_name
        and not rc_name.startswith("arm.")
        and not remote_docker
        and alloc_cpu
        and alloc_cpu >= 2
        and (p50_s or 0) >= 90
        and plan != "free"
    ):
        arm_ceil = ceilings["arm"]
        arm_max_idx = (
            ARM_GEN2_LADDER.index(arm_ceil)
            if arm_ceil in ARM_GEN2_LADDER
            else len(ARM_GEN2_LADDER) - 1
        )
        arm_equiv = None
        for ac in ARM_GEN2_LADDER[: arm_max_idx + 1]:
            spec = docker_cat.get(ac)
            if spec and spec["cpu"] >= alloc_cpu:
                arm_equiv = (ac, spec)
                break
        if arm_equiv and credits_per_min:
            ac_name, ac_spec = arm_equiv
            if ac_spec["credits_per_min"] < credits_per_min:
                signals.append(
                    {
                        "kind": "ARM_GEN2_CANDIDATE",
                        "severity": "low",
                        "target": ac_name,
                        "target_credits_per_min": ac_spec["credits_per_min"],
                        "reason": (
                            f"`{ac_name}` offers {ac_spec['cpu']} vCPU / "
                            f"{ac_spec['ram_mb']//1024} GB for "
                            f"{ac_spec['credits_per_min']} cr/min vs "
                            f"{credits_per_min} cr/min on `{rc_name}` "
                            "(verify multi-arch image support, workspace arch "
                            "coupling, and x86-only assumptions first)."
                        ),
                    }
                )

    if (p50_s or 0) >= 180:
        if (
            cpu_avg is not None
            and alloc_cpu
            and alloc_cpu >= 4
            and (cpu_avg / alloc_cpu) < 0.45
        ):
            signals.append(
                {
                    "kind": "UNDERUTILIZED_PARALLELISM",
                    "severity": "high" if is_critical else "medium",
                    "reason": (
                        f"Long wall time (p50 {p50_s:.0f}s) with low avg CPU "
                        f"({cpu_avg:.1f}/{alloc_cpu} vCPU = "
                        f"{100*cpu_avg/alloc_cpu:.0f}%): inspect worker "
                        "concurrency knobs (SKTEST_JOBS, test_jobs, --jobs, "
                        "MAKEFLAGS, Playwright workers) or serial bottlenecks "
                        "before upsizing."
                    ),
                }
            )
        long_steps = [s for s in top_steps if (s.get("s") or 0) >= 60]
        if len(long_steps) >= 2:
            desc = ", ".join(
                f"{s['name']} ({s['s']:.0f}s)" for s in long_steps[:3]
            )
            signals.append(
                {
                    "kind": "SPLIT_OR_OVERLAP_STEPS",
                    "severity": "medium" if is_critical else "low",
                    "reason": (
                        f"Multiple long sequential steps in one job: {desc}. "
                        "Check if they are independent and can overlap in "
                        "background or split into parallel jobs."
                    ),
                }
            )
        if is_critical and (p50_s or 0) >= 240 and parallelism == 1:
            signals.append(
                {
                    "kind": "CRITICAL_PATH_SHARD_CANDIDATE",
                    "severity": "medium",
                    "reason": (
                        f"On workflow critical path "
                        f"({100*on_critical_path_ratio:.0f}% of sampled "
                        f"workflows) with p50 {p50_s:.0f}s and parallelism=1: "
                        "evaluate sharding across containers or splitting "
                        "independent phases."
                    ),
                }
            )

    return signals

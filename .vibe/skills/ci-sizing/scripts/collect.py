#!/usr/bin/env python3
"""Collect CircleCI job timings, critical paths, and CPU/RAM resource usage.

Repo-agnostic CLI (works with `ci/spec.py` repos like `SkipLabs/skip` and plain
`.circleci/config.yml` repos like `SkipLabs/skjs`). Python 3 stdlib only.

Usage:
  collect.py [--project gh/Org/Repo] [--window last-7-days] [--json]
  collect.py --catalog
  collect.py --selftest
"""

from __future__ import annotations

import argparse
from collections import defaultdict
from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import subprocess
import sys
from typing import Any
import urllib.error
import urllib.parse
import urllib.request

# Ensure sibling `analyze.py` is importable even when invoked via symlink.
_SCRIPT_DIR = Path(__file__).resolve().parent
if str(_SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(_SCRIPT_DIR))

from analyze import (  # noqa: E402
    FALLBACK_DOCKER_CATALOG,
    GIB,
    MIB,
    PLAN_CEILINGS,
    analyze_workflow_critical_path,
    evaluate_job_signals,
    inspect_repo_ci_config,
    lookup_catalog_spec,
    normalize_resource_class,
    parse_circleci_cli_yml,
    parse_circleci_yaml_basic,
    parse_incremental_profile_artifacts,
    parse_iso_ts,
    parse_remote_to_circleci_slug,
    percentile,
    recommended_rss_guard_gib,
    recommended_skip_capacity_gb,
    summarize_v3_timeseries,
)

WINDOW_DAYS = {
    "last-7-days": 7,
    "last-30-days": 30,
    "last-90-days": 90,
}


def resolve_circle_token(
    *, allow_fallback: bool = True
) -> tuple[str | None, str]:
    """Resolve CircleCI token from env, ~/.circleci/cli.yml, or macOS Keychain.

    Returns `(token, source_label)` without ever embedding the token in the
    source label.
    """
    for env_name in ("CIRCLE_TOKEN", "CIRCLECI_TOKEN"):
        val = (os.environ.get(env_name) or "").strip()
        if val:
            return val, f"env:{env_name}"

    if not allow_fallback:
        return None, "none"

    cli_yml = Path.home() / ".circleci" / "cli.yml"
    try:
        if cli_yml.is_file():
            tok = parse_circleci_cli_yml(cli_yml.read_text(encoding="utf-8"))
            if tok:
                return tok, "file:~/.circleci/cli.yml"
    except OSError:
        pass

    if sys.platform == "darwin":
        service = (
            os.environ.get("CIRCLE_KEYCHAIN_SERVICE") or "circleci-token"
        ).strip()
        user = os.environ.get("USER") or ""
        cmd = ["security", "find-generic-password", "-s", service, "-w"]
        if user:
            cmd[2:2] = ["-a", user]
        try:
            proc = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
            tok = proc.stdout.strip()
            if proc.returncode == 0 and tok:
                return tok, f"keychain:{service}"
        except (OSError, subprocess.SubprocessError):
            pass

    return None, "none"


def detect_repo_root(start: Path | None = None) -> Path:
    cwd = start or Path.cwd()
    try:
        out = subprocess.check_output(
            ["git", "rev-parse", "--show-toplevel"],
            cwd=str(cwd),
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        if out:
            return Path(out)
    except (subprocess.CalledProcessError, FileNotFoundError):
        pass
    return cwd.resolve()


def detect_circleci_slug(repo_root: Path) -> str | None:
    for remote in ("upstream", "origin"):
        try:
            url = subprocess.check_output(
                ["git", "remote", "get-url", remote],
                cwd=str(repo_root),
                stderr=subprocess.DEVNULL,
                text=True,
            ).strip()
        except (subprocess.CalledProcessError, FileNotFoundError):
            continue
        slug = parse_remote_to_circleci_slug(url)
        if slug:
            return slug
    return None


class CircleCIClient:
    def __init__(self, token: str | None = None, timeout: int = 20) -> None:
        self.token = token.strip() if token else None
        self.timeout = timeout
        self.warnings: list[str] = []

    def request_json(
        self,
        url: str,
        *,
        method: str = "GET",
        body: dict[str, Any] | None = None,
        auth_style: str = "v2",
    ) -> tuple[int, Any]:
        headers = {"Accept": "application/json"}
        data: bytes | None = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if self.token:
            if auth_style == "bearer":
                headers["Authorization"] = f"Bearer {self.token}"
            else:
                headers["Circle-Token"] = self.token
        req = urllib.request.Request(
            url, data=data, headers=headers, method=method
        )
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                raw = resp.read().decode("utf-8", errors="replace")
                return resp.status, json.loads(raw) if raw else None
        except urllib.error.HTTPError as exc:
            err_body = exc.read().decode("utf-8", errors="replace")[:300]
            return exc.code, err_body
        except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as e:
            return 0, str(e)

    def request_text(self, url: str) -> tuple[int, str]:
        headers = {}
        if self.token and url.startswith("https://circleci.com/"):
            headers["Circle-Token"] = self.token
        req = urllib.request.Request(url, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                return resp.status, resp.read().decode(
                    "utf-8", errors="replace"
                )
        except urllib.error.HTTPError as exc:
            return exc.code, ""
        except (urllib.error.URLError, TimeoutError) as e:
            return 0, str(e)

    def fetch_catalog(self) -> dict[str, dict[str, dict[str, Any]]]:
        """Fetch live CircleCI resource-class catalog."""
        catalog: dict[str, dict[str, dict[str, Any]]] = {
            "docker": {k: dict(v) for k, v in FALLBACK_DOCKER_CATALOG.items()},
            "linux": {},
        }
        st, payload = self.request_json(
            "https://circleci.com/api/v3/catalog/resource-classes",
            auth_style="bearer",
        )
        if st != 200 or not isinstance(payload, dict):
            self.warnings.append(
                f"Using fallback resource-class catalog (API returned {st})."
            )
            return catalog
        for item in payload.get("data", []):
            attrs = item.get("attributes") or {}
            executor = attrs.get("executor")
            rcs = attrs.get("resource_classes") or {}
            if not executor or not isinstance(rcs, dict):
                continue
            bucket = catalog.setdefault(executor, {})
            for rc_name, spec in rcs.items():
                if not isinstance(spec, dict):
                    continue
                arch = "arm" if rc_name.startswith("arm.") else "x86"
                bucket[rc_name] = {
                    "name": spec.get("name", rc_name),
                    "cpu": spec.get("cpu"),
                    "ram_mb": spec.get("ram_mb"),
                    "credits_per_min": spec.get("credits_per_min"),
                    "arch": arch,
                }
        return catalog


def collect_report(
    *,
    project_slug: str,
    repo_root: Path,
    workflows_filter: list[str] | None,
    window: str,
    branch: str | None,
    sample_pipelines: int,
    max_samples_per_job: int,
    token: str | None,
    token_source: str = "none",
    plan: str = "performance",
) -> dict[str, Any]:
    client = CircleCIClient(token=token)
    repo_cfg = inspect_repo_ci_config(repo_root)
    catalog = client.fetch_catalog()

    st_proj, proj_data = client.request_json(
        f"https://circleci.com/api/v2/project/{project_slug}"
    )
    project_id = (
        proj_data.get("id")
        if (st_proj == 200 and isinstance(proj_data, dict))
        else None
    )

    q_branch = (
        f"branch={urllib.parse.quote(branch)}"
        if branch
        else "all-branches=true"
    )
    st_wf, wf_data = client.request_json(
        f"https://circleci.com/api/v2/insights/{project_slug}/workflows"
        f"?{q_branch}&reporting-window={window}"
    )
    wf_items = (
        wf_data.get("items", [])
        if (st_wf == 200 and isinstance(wf_data, dict))
        else []
    )
    discovered_wfs = [w["name"] for w in wf_items if w.get("name")]
    if workflows_filter:
        target_wfs = workflows_filter
    else:
        non_setup = [w for w in discovered_wfs if w != "setup"]
        target_wfs = non_setup or discovered_wfs

    insights_by_job: dict[str, dict[str, Any]] = {}
    for wf_name in target_wfs:
        next_tok: str | None = None
        for _ in range(5):
            url = (
                f"https://circleci.com/api/v2/insights/{project_slug}"
                f"/workflows/{urllib.parse.quote(wf_name)}/jobs"
                f"?{q_branch}&reporting-window={window}"
            )
            if next_tok:
                url += f"&page-token={urllib.parse.quote(next_tok)}"
            st_j, j_data = client.request_json(url)
            if st_j != 200 or not isinstance(j_data, dict):
                break
            for it in j_data.get("items", []):
                name = it.get("name")
                if not name:
                    continue
                m = it.get("metrics") or {}
                dm = m.get("duration_metrics") or {}
                insights_by_job[name] = {
                    "workflow": wf_name,
                    "total_runs": m.get("total_runs", 0),
                    "successful_runs": m.get("successful_runs", 0),
                    "success_rate": m.get("success_rate"),
                    "p50_s": dm.get("median"),
                    "mean_s": dm.get("mean"),
                    "p95_s": dm.get("p95"),
                    "max_s": dm.get("max"),
                    "total_credits_used": m.get("total_credits_used"),
                    "median_credits_used": m.get("median_credits_used"),
                }
            next_tok = j_data.get("next_page_token")
            if not next_tok:
                break

    v3_usage_by_job: dict[str, dict[str, Any]] = {}
    v3_analysis_status = "skipped (no token)"
    if token and project_id:
        now = datetime.now(timezone.utc)
        days = WINDOW_DAYS.get(window, 7)
        start = now - timedelta(days=days)
        cursor: str | None = None
        for _ in range(10):
            page_obj: dict[str, Any] = {"limit": 20}
            if cursor:
                page_obj["cursor"] = cursor
            body: dict[str, Any] = {
                "analysis": "usage.job",
                "order_by": "avg_cpu_used desc",
                "page": page_obj,
                "scope": {
                    "from": start.strftime("%Y-%m-%dT%H:%M:%SZ"),
                    "to": now.strftime("%Y-%m-%dT%H:%M:%SZ"),
                    "project_ids": [project_id],
                },
            }
            st_u, u_data = client.request_json(
                "https://circleci.com/api/v3/analysis/usage",
                method="POST",
                body=body,
                auth_style="bearer",
            )
            if st_u == 200 and isinstance(u_data, dict):
                v3_analysis_status = "ok"
                for item in u_data.get("data", []):
                    attrs = item.get("attributes") or {}
                    name = attrs.get("name")
                    if name:
                        v3_usage_by_job[name] = attrs
                cursor = (u_data.get("page") or {}).get("next")
                if not cursor:
                    break
            else:
                v3_analysis_status = f"http {st_u}"
                client.warnings.append(
                    f"CircleCI v3 /analysis/usage returned {st_u}."
                )
                break

    pipe_url = f"https://circleci.com/api/v2/project/{project_slug}/pipeline"
    if branch:
        pipe_url += f"?branch={urllib.parse.quote(branch)}"
    st_p, p_data = client.request_json(pipe_url)
    pipelines = (
        p_data.get("items", [])[:sample_pipelines]
        if (st_p == 200 and isinstance(p_data, dict))
        else []
    )

    sampled_wf_dags: list[dict[str, Any]] = []
    job_runs: dict[str, list[dict[str, Any]]] = defaultdict(list)

    for p in pipelines:
        st_pw, pw_data = client.request_json(
            f"https://circleci.com/api/v2/pipeline/{p['id']}/workflow"
        )
        if st_pw != 200 or not isinstance(pw_data, dict):
            continue
        for wf in pw_data.get("items", []):
            if target_wfs and wf.get("name") not in target_wfs:
                continue
            st_wj, wj_data = client.request_json(
                f"https://circleci.com/api/v2/workflow/{wf['id']}/job"
            )
            if st_wj != 200 or not isinstance(wj_data, dict):
                continue
            jlist = wj_data.get("items", [])
            if wf.get("status") == "success" and len(jlist) >= 1:
                dag = analyze_workflow_critical_path(jlist)
                if dag and not (
                    dag["wall_s"] < 2.0
                    and all(
                        n["name"] == "all-checks" for n in dag["critical_path"]
                    )
                ):
                    dag["workflow_id"] = wf["id"]
                    dag["workflow_name"] = wf.get("name")
                    dag["branch"] = (p.get("vcs") or {}).get("branch")
                    sampled_wf_dags.append(dag)
            for j in jlist:
                name = j.get("name")
                if (
                    name
                    and j.get("status") == "success"
                    and j.get("job_number")
                    and len(job_runs[name]) < max_samples_per_job
                ):
                    job_runs[name].append(
                        {
                            "id": j.get("id"),
                            "job_number": j.get("job_number"),
                            "started_at": j.get("started_at"),
                            "stopped_at": j.get("stopped_at"),
                        }
                    )

    big_dags = [d for d in sampled_wf_dags if d["job_count"] >= 3]
    dag_pool = big_dags or sampled_wf_dags
    cp_counts: dict[str, int] = defaultdict(int)
    for d in dag_pool:
        for node in d["critical_path"]:
            cp_counts[node["name"]] += 1

    vcs_prefix, org_repo = (
        ("github", project_slug[3:])
        if project_slug.startswith("gh/")
        else ("bitbucket", project_slug[3:])
    )

    all_job_names = sorted(
        set(insights_by_job) | set(repo_cfg.get("jobs", {})) | set(job_runs)
    )
    all_job_names = [n for n in all_job_names if n != "all-checks"]

    jobs_out: list[dict[str, Any]] = []
    for name in all_job_names:
        ins = insights_by_job.get(name, {})
        cfg = repo_cfg.get("jobs", {}).get(name, {})
        runs = job_runs.get(name, [])

        observed_rc: str | None = cfg.get("resource_class")
        observed_executor = "docker"
        observed_cpu: int | None = None
        observed_ram_mb: int | None = None
        observed_parallelism = int(cfg.get("shards") or 1)
        step_totals: dict[str, list[float]] = defaultdict(list)
        queue_waits_s: list[float] = []
        v3_ts_samples: list[dict[str, Any]] = []
        prof_run_jsons: list[dict[str, Any]] = []
        prof_res_lines: list[str] = []

        for run in runs:
            bn = run["job_number"]
            st_b, b_data = client.request_json(
                f"https://circleci.com/api/v1.1/project/"
                f"{vcs_prefix}/{org_repo}/{bn}"
            )
            if st_b == 200 and isinstance(b_data, dict):
                pic = b_data.get("picard") or {}
                if pic.get("executor"):
                    observed_executor = pic["executor"]
                prc = pic.get("resource_class") or {}
                if prc.get("class"):
                    observed_rc = normalize_resource_class(prc["class"])
                if prc.get("cpu"):
                    observed_cpu = int(prc["cpu"])
                if prc.get("ram"):
                    observed_ram_mb = int(prc["ram"])
                par = b_data.get("parallel")
                if isinstance(par, int) and par >= 1:
                    observed_parallelism = par
                qt = parse_iso_ts(b_data.get("queued_at"))
                st_t = parse_iso_ts(b_data.get("start_time"))
                if qt and st_t:
                    queue_waits_s.append(max(0.0, (st_t - qt).total_seconds()))
                for step in b_data.get("steps") or []:
                    sname = step.get("name") or "unnamed"
                    acts = step.get("actions") or []
                    ms_vals = [
                        a.get("run_time_millis")
                        for a in acts
                        if isinstance(a.get("run_time_millis"), (int, float))
                    ]
                    if ms_vals:
                        step_totals[sname].append(max(ms_vals) / 1000.0)

            if run is runs[0]:
                st_a, arts = client.request_json(
                    f"https://circleci.com/api/v1.1/project/"
                    f"{vcs_prefix}/{org_repo}/{bn}/artifacts"
                )
                if st_a == 200 and isinstance(arts, list):
                    for art in arts:
                        apath = art.get("path") or ""
                        aurl = art.get("url") or ""
                        if not aurl:
                            continue
                        if apath.endswith("/run.json") or apath == "run.json":
                            st_f, txt = client.request_text(aurl)
                            if st_f == 200:
                                try:
                                    prof_run_jsons.append(json.loads(txt))
                                except json.JSONDecodeError:
                                    pass
                        elif (
                            apath.endswith("/resources.jsonl")
                            or apath == "resources.jsonl"
                        ):
                            st_f, txt = client.request_text(aurl)
                            if st_f == 200:
                                prof_res_lines.extend(txt.splitlines())

            if token and run.get("id"):
                st_ts, ts_data = client.request_json(
                    f"https://circleci.com/api/v3/jobs/{run['id']}"
                    "/resource-usage",
                    auth_style="bearer",
                )
                if st_ts == 200 and isinstance(ts_data, dict):
                    rc_cat = lookup_catalog_spec(
                        catalog, observed_executor, observed_rc
                    )
                    summ = summarize_v3_timeseries(
                        ts_data,
                        allocated_cpu=observed_cpu or rc_cat.get("cpu"),
                        allocated_ram_mb=observed_ram_mb
                        or rc_cat.get("ram_mb"),
                    )
                    if summ:
                        summ["job_number"] = bn
                        v3_ts_samples.append(summ)

        rc_cat = lookup_catalog_spec(catalog, observed_executor, observed_rc)
        alloc_cpu = observed_cpu or rc_cat.get("cpu")
        alloc_ram_mb = observed_ram_mb or rc_cat.get("ram_mb")
        credits_per_min = rc_cat.get("credits_per_min")

        v3_agg = v3_usage_by_job.get(name)
        prof_summary = parse_incremental_profile_artifacts(
            prof_run_jsons, prof_res_lines
        )

        cpu_avg = cpu_p95 = cpu_max = cpu_sat_pct = cpu_sat_streak_s = None
        ram_avg_mb = ram_max_mb = None
        telemetry_sources: list[str] = []

        if v3_ts_samples:
            telemetry_sources.append("circleci-v3-timeseries")
            avgs = [
                s["cpu_avg"] for s in v3_ts_samples if s["cpu_avg"] is not None
            ]
            p95s = [
                s["cpu_p95"] for s in v3_ts_samples if s["cpu_p95"] is not None
            ]
            maxs = [
                s["cpu_max"] for s in v3_ts_samples if s["cpu_max"] is not None
            ]
            sats = [
                s["cpu_sat_pct"]
                for s in v3_ts_samples
                if s["cpu_sat_pct"] is not None
            ]
            streaks = [s["cpu_max_sat_streak_s"] for s in v3_ts_samples]
            r_avgs = [
                s["ram_avg_mb"]
                for s in v3_ts_samples
                if s["ram_avg_mb"] is not None
            ]
            r_maxs = [
                s["ram_max_mb"]
                for s in v3_ts_samples
                if s["ram_max_mb"] is not None
            ]
            if avgs:
                cpu_avg = round(sum(avgs) / len(avgs), 3)
            if p95s:
                cpu_p95 = round(max(p95s), 3)
            if maxs:
                cpu_max = round(max(maxs), 3)
            if sats:
                cpu_sat_pct = round(sum(sats) / len(sats), 1)
            if streaks:
                cpu_sat_streak_s = round(max(streaks), 1)
            if r_avgs:
                ram_avg_mb = round(sum(r_avgs) / len(r_avgs), 1)
            if r_maxs:
                ram_max_mb = round(max(r_maxs), 1)

        if v3_agg:
            telemetry_sources.append("circleci-v3-analysis")
            if v3_agg.get("avg_cpu_used") is not None:
                cpu_avg = round(float(v3_agg["avg_cpu_used"]), 3)
            if v3_agg.get("peak_cpu_used") is not None:
                v3_peak_c = round(float(v3_agg["peak_cpu_used"]), 3)
                cpu_max = (
                    v3_peak_c if cpu_max is None else max(cpu_max, v3_peak_c)
                )
            if v3_agg.get("avg_memory_bytes") is not None:
                ram_avg_mb = round(float(v3_agg["avg_memory_bytes"]) / MIB, 1)
            if v3_agg.get("peak_memory_bytes") is not None:
                v3_peak_r = round(float(v3_agg["peak_memory_bytes"]) / MIB, 1)
                ram_max_mb = (
                    v3_peak_r
                    if ram_max_mb is None
                    else max(ram_max_mb, v3_peak_r)
                )

        if prof_summary:
            telemetry_sources.append("incremental_profile.py")
            if (
                ram_max_mb is None
                and prof_summary.get("ram_max_mb") is not None
            ):
                ram_max_mb = prof_summary["ram_max_mb"]

        top_steps = []
        for sname, vals in step_totals.items():
            if sname.startswith("Container "):
                continue
            med = percentile(vals, 0.50) or 0.0
            if med >= 5.0:
                top_steps.append({"name": sname, "s": round(med, 1)})
        top_steps.sort(key=lambda x: x["s"], reverse=True)
        top_steps = top_steps[:5]

        p50_s = ins.get("p50_s")
        p95_s = ins.get("p95_s")
        runs_n = ins.get("total_runs", 0)
        est_credits_per_run = (
            round((p50_s / 60.0) * credits_per_min * observed_parallelism, 1)
            if (p50_s is not None and credits_per_min is not None)
            else None
        )
        est_credits_window = (
            round(est_credits_per_run * runs_n)
            if est_credits_per_run is not None
            else None
        )
        cp_ratio = cp_counts[name] / len(dag_pool) if dag_pool else 0.0

        env_cfg = cfg.get("env") or {}
        has_skip_cap = "SKIP_CAPACITY" in env_cfg
        has_rss_guard = prof_summary is not None and (
            prof_summary.get("rss_limit_gib") is not None
        )

        prof_rss_max_mb = (
            prof_summary.get("ram_max_mb") if prof_summary else None
        )
        signals = evaluate_job_signals(
            name,
            rc_name=observed_rc,
            executor=observed_executor,
            catalog=catalog,
            p50_s=p50_s,
            p95_s=p95_s,
            parallelism=observed_parallelism,
            on_critical_path_ratio=cp_ratio,
            cpu_avg=cpu_avg,
            cpu_p95=cpu_p95,
            cpu_max=cpu_max,
            cpu_sat_pct=cpu_sat_pct,
            cpu_sat_streak_s=cpu_sat_streak_s,
            ram_max_mb=ram_max_mb,
            ram_rss_max_mb=prof_rss_max_mb,
            plan=plan,
            image=cfg.get("image"),
            remote_docker=bool(cfg.get("remote_docker", False)),
            top_steps=top_steps,
            has_skip_capacity=has_skip_cap,
            has_rss_guard=has_rss_guard,
        )

        jobs_out.append(
            {
                "name": name,
                "workflow": ins.get("workflow"),
                "config_size_tier": cfg.get("size_tier"),
                "resource_class": observed_rc,
                "executor": observed_executor,
                "alloc_cpu": alloc_cpu,
                "alloc_ram_mb": alloc_ram_mb,
                "credits_per_min": credits_per_min,
                "parallelism": observed_parallelism,
                "test_jobs": cfg.get("test_jobs"),
                "skip_capacity": env_cfg.get("SKIP_CAPACITY"),
                "runs_in_window": ins.get("total_runs", 0),
                "success_rate": ins.get("success_rate"),
                "p50_s": p50_s,
                "p95_s": p95_s,
                "est_credits_per_run": est_credits_per_run,
                "est_credits_window": est_credits_window,
                "critical_path_ratio": round(cp_ratio, 2),
                "queue_wait_p50_s": (
                    round(percentile(queue_waits_s, 0.50) or 0.0, 1)
                    if queue_waits_s
                    else None
                ),
                "telemetry_sources": telemetry_sources,
                "cpu_avg": cpu_avg,
                "cpu_p95": cpu_p95,
                "cpu_max": cpu_max,
                "cpu_sat_pct": cpu_sat_pct,
                "cpu_sat_streak_s": cpu_sat_streak_s,
                "ram_avg_mb": ram_avg_mb,
                "ram_max_mb": ram_max_mb,
                "incremental_profile": prof_summary,
                "top_steps": top_steps,
                "sampled_build_nums": [r["job_number"] for r in runs],
                "signals": signals,
            }
        )

    jobs_out.sort(
        key=lambda j: (
            -(j["critical_path_ratio"] or 0.0),
            -(j["p50_s"] or 0.0),
            j["name"],
        )
    )

    return {
        "generated_at": datetime.now(timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%SZ"
        ),
        "project_slug": project_slug,
        "project_id": project_id,
        "window": window,
        "branch": branch or "all-branches",
        "plan": plan,
        "workflows": target_wfs,
        "circle_token_present": bool(token),
        "circle_token_source": token_source,
        "v3_analysis_status": v3_analysis_status,
        "repo_config": {
            "layout": repo_cfg["layout"],
            "config_files": repo_cfg["config_files"],
            "has_buildkite": repo_cfg["has_buildkite"],
            "sizes": repo_cfg.get("sizes", {}),
        },
        "sampled_workflows": sampled_wf_dags[:10],
        "jobs": jobs_out,
        "warnings": client.warnings,
    }


def format_markdown(report: dict[str, Any]) -> str:
    lines: list[str] = []
    lines.append(
        f"# CI Sizing Report — `{report['project_slug']}` "
        f"({report['window']}, {report['branch']})"
    )
    lines.append("")
    lines.append(
        f"- **Config layout:** `{report['repo_config']['layout']}` "
        f"({', '.join(report['repo_config']['config_files']) or 'none'})"
        + (
            " + `.buildkite/` present"
            if report["repo_config"]["has_buildkite"]
            else ""
        )
    )
    lines.append(
        f"- **Workflows:** {', '.join(report['workflows']) or 'none'} "
        f"| **CircleCI plan:** `{report.get('plan', 'performance')}`"
    )
    tok_src = report.get("circle_token_source") or (
        "set" if report["circle_token_present"] else "none"
    )
    lines.append(
        f"- **CircleCI v3 CPU/RAM telemetry:** "
        f"{report['v3_analysis_status']} "
        f"(token: `{tok_src}`)"
    )
    for w in report["warnings"]:
        lines.append(f"- **Warning:** {w}")
    lines.append("")

    wfs = report.get("sampled_workflows") or []
    if wfs:
        lines.append("## Sampled Workflow Critical Paths")
        lines.append("")
        for wf in wfs[:5]:
            chain = " -> ".join(
                f"{n['name']} ({n['dur_s']:.0f}s)" for n in wf["critical_path"]
            )
            lines.append(
                f"- `{wf['workflow_name']}` ({wf.get('branch') or '?'}): "
                f"**{wf['wall_s']:.0f}s** total ({wf['job_count']} jobs) "
                f"— {chain}"
            )
        lines.append("")

    lines.append("## Jobs Summary")
    lines.append("")
    lines.append(
        "| Job | Class | vCPU/RAM | Shards | Runs | p50 / p95 | "
        "Est cr/run | Est cr/win | CP% | CPU avg/max (sat%) | Peak RAM | "
        "Flags |"
    )
    lines.append(
        "| --- | --- | --- | ---: | ---: | --- | ---: | ---: | ---: | "
        "--- | --- | --- |"
    )
    for j in report["jobs"]:
        rc = j["resource_class"] or "?"
        spec = (
            f"{j['alloc_cpu']}c/{j['alloc_ram_mb']//1024}G"
            if (j["alloc_cpu"] and j["alloc_ram_mb"])
            else "?"
        )
        dur = (
            f"{j['p50_s']}s / {j['p95_s']}s" if j["p50_s"] is not None else "-"
        )
        cr = (
            f"{j['est_credits_per_run']:.0f}"
            if j["est_credits_per_run"] is not None
            else "-"
        )
        cr_w = (
            f"{j['est_credits_window']:,}"
            if j.get("est_credits_window") is not None
            else "-"
        )
        cp = f"{int(round((j['critical_path_ratio'] or 0) * 100))}%"
        if j["cpu_avg"] is not None:
            sat = (
                f" ({j['cpu_sat_pct']:.0f}%)"
                if j["cpu_sat_pct"] is not None
                else ""
            )
            cpu_s = f"{j['cpu_avg']:.1f}/{j['cpu_max'] or 0:.1f}{sat}"
        else:
            cpu_s = "-"
        if j["ram_max_mb"] is not None:
            pct = (
                f" ({100*j['ram_max_mb']/j['alloc_ram_mb']:.0f}%)"
                if j["alloc_ram_mb"]
                else ""
            )
            ram_s = f"{j['ram_max_mb']/1024:.1f}G{pct}"
        else:
            ram_s = "-"
        flags = ", ".join(
            s["kind"]
            for s in j["signals"]
            if s["kind"] not in ("NO_CPU_RAM_TELEMETRY",)
        ) or ("no-telemetry" if not j["telemetry_sources"] else "ok")
        lines.append(
            f"| `{j['name']}` | `{rc}` | {spec} | {j['parallelism']} | "
            f"{j['runs_in_window']} | {dur} | {cr} | {cr_w} | {cp} | "
            f"{cpu_s} | {ram_s} | {flags} |"
        )
    lines.append("")

    step_rows = [
        j for j in report["jobs"] if (j["p50_s"] or 0) >= 120 and j["top_steps"]
    ]
    if step_rows:
        lines.append("## Top Steps (Jobs >= 120s)")
        lines.append("")
        for j in step_rows[:12]:
            steps_s = ", ".join(
                f"{s['name']} ({s['s']:.0f}s)" for s in j["top_steps"][:4]
            )
            lines.append(f"- **`{j['name']}`**: {steps_s}")
        lines.append("")

    findings = [
        (j, s)
        for j in report["jobs"]
        for s in j["signals"]
        if s["severity"] in ("high", "medium", "low")
    ]
    if findings:
        lines.append("## Signals & Opportunities")
        lines.append("")
        order = {"high": 0, "medium": 1, "low": 2}
        findings.sort(
            key=lambda pair: (order[pair[1]["severity"]], pair[0]["name"])
        )
        for j, s in findings:
            lines.append(
                f"- **[{s['severity'].upper()}] `{j['name']}` — "
                f"`{s['kind']}`**: {s['reason']}"
            )
        lines.append("")

    return "\n".join(lines)


def format_catalog(catalog: dict[str, dict[str, dict[str, Any]]]) -> str:
    lines = ["# CircleCI Resource-Class Catalog", ""]
    for executor in ("docker", "linux"):
        rcs = catalog.get(executor) or {}
        if not rcs:
            continue
        lines.append(f"## Executor: `{executor}`")
        lines.append("")
        lines.append(
            "| Class | Arch | vCPUs | RAM (GB) | Credits/min | "
            "SKIP_CAPACITY | --rss-gib |"
        )
        lines.append("| --- | --- | ---: | ---: | ---: | ---: | ---: |")
        for name, s in sorted(
            rcs.items(),
            key=lambda kv: (
                kv[1].get("arch", "z"),
                kv[1].get("cpu") or 0,
                kv[1].get("ram_mb") or 0,
                kv[0],
            ),
        ):
            ram_mb = s.get("ram_mb") or 0
            cap = f"{recommended_skip_capacity_gb(ram_mb)}G" if ram_mb else "-"
            guard = f"{recommended_rss_guard_gib(ram_mb)}" if ram_mb else "-"
            lines.append(
                f"| `{name}` | {s.get('arch', '?')} | {s.get('cpu', '?')} | "
                f"{ram_mb / 1024:.0f} | {s.get('credits_per_min', '?')} | "
                f"{cap} | {guard} |"
            )
        lines.append("")
    return "\n".join(lines)


def run_selftest() -> int:
    assert (
        parse_remote_to_circleci_slug("git@github.com:SkipLabs/skip.git")
        == "gh/SkipLabs/skip"
    )
    assert (
        parse_remote_to_circleci_slug("https://github.com/SkipLabs/skjs.git")
        == "gh/SkipLabs/skjs"
    )
    assert (
        parse_remote_to_circleci_slug(
            "https://x-access-token:tok@github.com/SkipLabs/skip"
        )
        == "gh/SkipLabs/skip"
    )
    assert (
        parse_remote_to_circleci_slug("ssh://git@bitbucket.org/org/repo.git")
        == "bb/org/repo"
    )

    assert normalize_resource_class("large-gen2") == "large.gen2"
    assert normalize_resource_class("xlarge-gen2") == "xlarge.gen2"
    assert normalize_resource_class("arm-2xlarge-gen2") == "arm.2xlarge.gen2"
    assert normalize_resource_class("medium") == "medium"

    assert recommended_skip_capacity_gb(4096) == 3
    assert recommended_skip_capacity_gb(8192) == 6
    assert recommended_skip_capacity_gb(16384) == 12
    assert recommended_skip_capacity_gb(32768) == 24
    assert recommended_skip_capacity_gb(40960) == 30
    assert recommended_rss_guard_gib(16384) == 14
    assert recommended_rss_guard_gib(32768) == 30

    sample_yml = """
version: 2.1
executors:
  skip-executor:
    docker:
      - image: skiplabs/skip:latest
    resource_class: large.gen2
jobs:
  build_and_test:
    executor: skip-executor
    parallelism: 2
workflows:
  build_and_test:
    jobs:
      - build_and_test:
          name: build
"""
    parsed = parse_circleci_yaml_basic(sample_yml)
    assert "build" in parsed["jobs"]
    assert "build_and_test" not in parsed["jobs"]
    assert parsed["jobs"]["build"]["resource_class"] == "large.gen2"
    assert parsed["jobs"]["build"]["image"] == "skiplabs/skip:latest"
    assert parsed["jobs"]["build"]["shards"] == 2
    assert parsed["jobs"]["build"]["defined_as"] == "build_and_test"

    rd_cat = {
        "linux": {
            "large.gen2": {"cpu": 4, "ram_mb": 16384, "credits_per_min": 36}
        },
        "docker": FALLBACK_DOCKER_CATALOG,
    }
    assert (
        lookup_catalog_spec(rd_cat, "remotedocker", "large.gen2")[
            "credits_per_min"
        ]
        == 36
    )

    assert (
        parse_circleci_cli_yml("host: https://circleci.com\ntoken: abc123\n")
        == "abc123"
    )
    assert (
        parse_circleci_cli_yml('token: "quoted-tok" # trailing\n')
        == "quoted-tok"
    )
    assert parse_circleci_cli_yml("token: 'single-tok'\n") == "single-tok"
    assert parse_circleci_cli_yml("nested:\n  token: ignore-me\n") is None
    assert parse_circleci_cli_yml("token: null\n") is None

    ts = summarize_v3_timeseries(
        {
            "data": {
                "attributes": {
                    "parallel_executions": [
                        {
                            "execution": 0,
                            "interval_ms": 10000,
                            "cpu_cores": [1.0, 7.2, 7.6, 7.8, 7.9, 2.0],
                            "memory_bytes": [
                                2 * GIB,
                                6 * GIB,
                                10 * GIB,
                                13 * GIB,
                                12 * GIB,
                                4 * GIB,
                            ],
                        }
                    ]
                }
            }
        },
        allocated_cpu=8,
        allocated_ram_mb=16384,
    )
    assert ts is not None
    assert ts["cpu_max"] == 7.9
    assert ts["cpu_max_sat_streak_s"] == 40.0
    assert ts["ram_max_mb"] == 13312.0

    prof = parse_incremental_profile_artifacts(
        [
            {
                "sampled_peak_summed_rss": 7 * GIB,
                "limits": {"rss_gib": 14.0},
                "sampled_process_highwater": {"10": 5 * GIB},
                "seconds": 300.5,
            }
        ],
        [
            json.dumps({"summed_rss": 2 * GIB}),
            json.dumps({"summed_rss": 6 * GIB}),
            json.dumps({"summed_rss": 7 * GIB}),
        ],
    )
    assert prof is not None
    assert prof["ram_max_mb"] == 7168.0
    assert prof["rss_limit_gib"] == 14.0

    dag = analyze_workflow_critical_path(
        [
            {
                "id": "a",
                "name": "compiler",
                "started_at": "2026-01-01T00:00:00Z",
                "stopped_at": "2026-01-01T00:10:00Z",
                "dependencies": [],
                "status": "success",
            },
            {
                "id": "b",
                "name": "compiler-tests",
                "started_at": "2026-01-01T00:10:00Z",
                "stopped_at": "2026-01-01T00:14:00Z",
                "dependencies": ["a"],
                "status": "success",
            },
            {
                "id": "c",
                "name": "skargo",
                "started_at": "2026-01-01T00:10:00Z",
                "stopped_at": "2026-01-01T00:15:30Z",
                "dependencies": ["a"],
                "status": "success",
            },
            {
                "id": "d",
                "name": "fast-checks",
                "started_at": "2026-01-01T00:00:00Z",
                "stopped_at": "2026-01-01T00:01:30Z",
                "dependencies": [],
                "status": "success",
            },
        ]
    )
    assert dag is not None
    assert [n["name"] for n in dag["critical_path"]] == ["compiler", "skargo"]
    assert dag["wall_s"] == 930.0

    cat = {"docker": FALLBACK_DOCKER_CATALOG}
    # On Scale plan, saturated xlarge.gen2 recommends 2xlarge.gen2
    sigs_up = evaluate_job_signals(
        "compiler",
        rc_name="xlarge.gen2",
        executor="docker",
        catalog=cat,
        p50_s=600,
        p95_s=750,
        parallelism=1,
        on_critical_path_ratio=1.0,
        cpu_avg=6.8,
        cpu_p95=7.9,
        cpu_max=8.0,
        cpu_sat_pct=65.0,
        cpu_sat_streak_s=180.0,
        ram_max_mb=13500.0,
        ram_rss_max_mb=13500.0,
        plan="scale",
        image="skiplabs/skip:latest",
        remote_docker=False,
        top_steps=[{"name": "Build stage1", "s": 580.0}],
        has_skip_capacity=True,
        has_rss_guard=True,
    )
    up_kinds = {s["kind"]: s for s in sigs_up}
    assert "UPSIZE_CANDIDATE" in up_kinds
    assert up_kinds["UPSIZE_CANDIDATE"]["target"] == "2xlarge.gen2"
    assert "SKIP_CAPACITY=24G" in up_kinds["UPSIZE_CANDIDATE"]["reason"]
    assert "--rss-gib to 30" in up_kinds["UPSIZE_CANDIDATE"]["reason"]

    # On Performance plan (default), saturated xlarge.gen2 hits plan ceiling -> shard
    sigs_ceil = evaluate_job_signals(
        "skargo",
        rc_name="xlarge.gen2",
        executor="docker",
        catalog=cat,
        p50_s=300,
        p95_s=360,
        parallelism=1,
        on_critical_path_ratio=1.0,
        cpu_avg=5.2,
        cpu_p95=8.0,
        cpu_max=8.1,
        cpu_sat_pct=60.0,
        cpu_sat_streak_s=225.0,
        ram_max_mb=16384.0,
        plan="performance",
        image="skiplabs/skip:latest",
        remote_docker=False,
        top_steps=[],
        has_skip_capacity=False,
        has_rss_guard=False,
    )
    ceil_kinds = {s["kind"] for s in sigs_ceil}
    assert "PLAN_CEILING_SHARD_CANDIDATE" in ceil_kinds
    assert "UPSIZE_CANDIDATE" not in ceil_kinds

    sigs_down = evaluate_job_signals(
        "lint",
        rc_name="large.gen2",
        executor="docker",
        catalog=cat,
        p50_s=70,
        p95_s=90,
        parallelism=1,
        on_critical_path_ratio=0.0,
        cpu_avg=0.6,
        cpu_p95=1.0,
        cpu_max=1.1,
        cpu_sat_pct=0.0,
        cpu_sat_streak_s=0.0,
        ram_max_mb=1800.0,
        image="skiplabs/skip:latest",
        remote_docker=False,
        top_steps=[],
        has_skip_capacity=False,
        has_rss_guard=False,
    )
    down_kinds = {s["kind"]: s for s in sigs_down}
    assert "DOWNSIZE_CANDIDATE" in down_kinds
    assert down_kinds["DOWNSIZE_CANDIDATE"]["target"] == "medium.gen2"

    sigs_par = evaluate_job_signals(
        "slow-serial",
        rc_name="xlarge.gen2",
        executor="docker",
        catalog=cat,
        p50_s=320,
        p95_s=400,
        parallelism=1,
        on_critical_path_ratio=0.8,
        cpu_avg=1.8,
        cpu_p95=2.5,
        cpu_max=3.0,
        cpu_sat_pct=0.0,
        cpu_sat_streak_s=0.0,
        ram_max_mb=4000.0,
        image="skiplabs/skip:latest",
        remote_docker=False,
        top_steps=[
            {"name": "Build", "s": 140.0},
            {"name": "Test", "s": 160.0},
        ],
        has_skip_capacity=False,
        has_rss_guard=False,
    )
    par_kinds = {s["kind"] for s in sigs_par}
    assert "UNDERUTILIZED_PARALLELISM" in par_kinds
    assert "SPLIT_OR_OVERLAP_STEPS" in par_kinds
    assert "CRITICAL_PATH_SHARD_CANDIDATE" in par_kinds

    print("ci-sizing collect.py selftest: OK")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Collect CircleCI job timings, critical paths, and CPU/RAM usage."
        )
    )
    parser.add_argument(
        "--project",
        help=(
            "CircleCI project slug (e.g. gh/SkipLabs/skip). "
            "Auto-detected from git remote."
        ),
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        help="Repository root for reading ci/spec.py or .circleci/config.yml.",
    )
    parser.add_argument(
        "--workflow",
        action="append",
        help="Filter to specific workflow name(s). Repeatable.",
    )
    parser.add_argument(
        "--window",
        choices=sorted(WINDOW_DAYS),
        default="last-7-days",
        help="Insights reporting window (default: last-7-days).",
    )
    parser.add_argument(
        "--branch",
        help="Restrict to a single branch (default: all branches).",
    )
    parser.add_argument(
        "--sample-pipelines",
        type=int,
        default=15,
        help=(
            "Recent pipelines to inspect for DAG critical paths & job samples "
            "(default: 15)."
        ),
    )
    parser.add_argument(
        "--max-samples-per-job",
        type=int,
        default=3,
        help="Max successful runs to sample per job (default: 3).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print JSON report to stdout instead of Markdown.",
    )
    parser.add_argument(
        "--out",
        type=Path,
        help="Also write the full JSON report to this path.",
    )
    parser.add_argument(
        "--catalog",
        action="store_true",
        help="Print live CircleCI resource-class catalog and exit.",
    )
    parser.add_argument(
        "--plan",
        choices=sorted(PLAN_CEILINGS),
        default="performance",
        help=(
            "CircleCI plan ceiling for recommendations (default: performance, "
            "which caps at xlarge.gen2 / arm.xlarge.gen2; use 'scale' to "
            "allow 2xlarge/2xlarge+)."
        ),
    )
    parser.add_argument(
        "--no-token-fallback",
        action="store_true",
        help=(
            "Do not read ~/.circleci/cli.yml or macOS Keychain when "
            "CIRCLE_TOKEN/CIRCLECI_TOKEN are unset."
        ),
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="Run built-in unit tests and exit.",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        return run_selftest()

    token, token_source = resolve_circle_token(
        allow_fallback=not args.no_token_fallback
    )

    if args.catalog:
        client = CircleCIClient(token=token)
        cat = client.fetch_catalog()
        if args.json:
            print(json.dumps(cat, indent=2))
        else:
            print(format_catalog(cat))
        return 0

    repo_root = (
        args.repo_root.resolve() if args.repo_root else detect_repo_root()
    )
    slug = args.project or detect_circleci_slug(repo_root)
    if not slug:
        print(
            "error: could not detect CircleCI project slug from git remote; "
            "pass --project gh/<Org>/<Repo>",
            file=sys.stderr,
        )
        return 2

    workflows_filter: list[str] | None = None
    if args.workflow:
        workflows_filter = []
        for entry in args.workflow:
            workflows_filter.extend(
                w.strip() for w in entry.split(",") if w.strip()
            )

    report = collect_report(
        project_slug=slug,
        repo_root=repo_root,
        workflows_filter=workflows_filter,
        window=args.window,
        branch=args.branch,
        sample_pipelines=args.sample_pipelines,
        max_samples_per_job=args.max_samples_per_job,
        token=token,
        token_source=token_source,
        plan=args.plan,
    )

    if args.out:
        args.out.write_text(
            json.dumps(report, indent=2) + "\n", encoding="utf-8"
        )

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(format_markdown(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

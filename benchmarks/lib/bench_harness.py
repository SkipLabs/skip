"""Shared harness for reproducible Skip benchmarks: stats, builders, A/B, compare."""

from __future__ import annotations

import datetime
import json
import math
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import (
    Any,
    Callable,
    Dict,
    Iterable,
    List,
    Optional,
    Sequence,
    Tuple,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
BENCH_ROOT = REPO_ROOT / "benchmarks"
DEFAULT_BUILD_DIR = BENCH_ROOT / ".build"


class SkipBenchmark(Exception):
    """Raised when optional benchmark prerequisites are missing."""


@dataclass
class MetricSpec:
    unit: str
    better: str = "lower"  # "lower" | "higher" | "info"
    regression_pct: float = 5.0


@dataclass
class MetricResult:
    value: float
    unit: str
    better: str = "lower"
    samples: List[float] = field(default_factory=list)
    mean: Optional[float] = None
    min: Optional[float] = None
    max: Optional[float] = None
    iqr: Optional[float] = None
    stddev: Optional[float] = None
    regression_pct: float = 5.0

    def to_dict(self) -> Dict[str, Any]:
        d: Dict[str, Any] = {
            "value": self.value,
            "unit": self.unit,
            "better": self.better,
            "regression_pct": self.regression_pct,
        }
        if self.samples:
            d["samples"] = self.samples
        if self.mean is not None:
            d["mean"] = self.mean
        if self.min is not None:
            d["min"] = self.min
        if self.max is not None:
            d["max"] = self.max
        if self.iqr is not None:
            d["iqr"] = self.iqr
        if self.stddev is not None:
            d["stddev"] = self.stddev
        return d

    @classmethod
    def from_samples(
        cls,
        samples: Sequence[float],
        unit: str,
        better: str = "lower",
        regression_pct: float = 5.0,
    ) -> "MetricResult":
        vals = [float(x) for x in samples]
        if not vals:
            return cls(
                value=0.0,
                unit=unit,
                better=better,
                regression_pct=regression_pct,
            )
        svals = sorted(vals)
        med = statistics.median(svals)
        mean = statistics.fmean(svals)
        q1 = _percentile(svals, 25.0)
        q3 = _percentile(svals, 75.0)
        sd = statistics.stdev(svals) if len(svals) >= 2 else 0.0
        return cls(
            value=med,
            unit=unit,
            better=better,
            samples=vals,
            mean=mean,
            min=svals[0],
            max=svals[-1],
            iqr=q3 - q1,
            stddev=sd,
            regression_pct=regression_pct,
        )

    @classmethod
    def single(
        cls,
        value: float,
        unit: str,
        better: str = "lower",
        regression_pct: float = 5.0,
    ) -> "MetricResult":
        return cls(
            value=float(value),
            unit=unit,
            better=better,
            samples=[float(value)],
            mean=float(value),
            min=float(value),
            max=float(value),
            iqr=0.0,
            stddev=0.0,
            regression_pct=regression_pct,
        )

    @classmethod
    def from_dict(cls, d: Dict[str, Any]) -> "MetricResult":
        return cls(
            value=float(d["value"]),
            unit=str(d["unit"]),
            better=str(d.get("better", "lower")),
            samples=[float(x) for x in d.get("samples", [])],
            mean=d.get("mean"),
            min=d.get("min"),
            max=d.get("max"),
            iqr=d.get("iqr"),
            stddev=d.get("stddev"),
            regression_pct=float(d.get("regression_pct", 5.0)),
        )


def _percentile(sorted_vals: Sequence[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    k = (len(sorted_vals) - 1) * (pct / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return sorted_vals[int(k)]
    return sorted_vals[f] * (c - k) + sorted_vals[c] * (k - f)


@dataclass
class RunConfig:
    repo_root: Path = REPO_ROOT
    build_dir: Path = DEFAULT_BUILD_DIR
    runs: int = 5
    warmup: int = 1
    quick: bool = False
    opt_level: str = "O2"
    toolchain_dir: Optional[Path] = None
    skip_mode: str = "default"  # "default" | "one-shot" | "no-gc"
    extra_skc_opts: List[str] = field(default_factory=list)
    verbose: bool = False


@dataclass
class Toolchain:
    clang: str
    clangxx: str
    wasm_ld: Optional[str]
    node: Optional[str]
    skc: Optional[Path]
    skargo: Optional[Path]
    skfmt: Optional[Path]
    env_path: str


def _first_executable(candidates: Iterable[str]) -> Optional[str]:
    for c in candidates:
        if not c:
            continue
        p = Path(c)
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
        found = shutil.which(c)
        if found:
            return found
    return None


def discover_toolchain(
    repo_root: Path = REPO_ROOT,
    toolchain_dir: Optional[Path] = None,
) -> Toolchain:
    llvm20 = Path("/opt/homebrew/opt/llvm@20/bin")
    path_parts: List[str] = []
    if toolchain_dir is not None:
        path_parts.append(str(toolchain_dir))
    if llvm20.is_dir():
        path_parts.append(str(llvm20))

    clang = (
        _first_executable(
            [
                os.environ.get("CC", ""),
                str(llvm20 / "clang"),
                "clang-20",
                "clang",
            ]
        )
        or "clang"
    )
    clangxx = (
        _first_executable(
            [
                os.environ.get("CXX", ""),
                str(llvm20 / "clang++"),
                "clang++-20",
                "clang++",
            ]
        )
        or "clang++"
    )
    wasm_ld = _first_executable(
        [
            os.environ.get("WASM_LD", ""),
            str(llvm20 / "wasm-ld"),
            "wasm-ld-20",
            "wasm-ld",
        ]
    )
    node = _first_executable(["node"])

    search_dirs: List[Path] = []
    if toolchain_dir is not None:
        search_dirs.append(toolchain_dir)
    search_dirs.extend(
        [
            repo_root / "skiplang" / "compiler" / "stage1" / "bin",
            repo_root / "skiplang" / "compiler" / "stage0" / "bin",
        ]
    )

    def find_skip_bin(name: str) -> Optional[Path]:
        for d in search_dirs:
            cand = d / name
            if cand.is_file() and os.access(cand, os.X_OK):
                return cand
        w = shutil.which(name)
        return Path(w) if w else None

    skc = find_skip_bin("skc")
    skargo = find_skip_bin("skargo")
    skfmt = find_skip_bin("skfmt")

    if skc is not None:
        skc_dir = str(skc.parent)
        if skc_dir not in path_parts:
            path_parts.insert(0, skc_dir)

    base_path = os.environ.get("PATH", "")
    env_path = os.pathsep.join(path_parts + [base_path])
    return Toolchain(
        clang=clang,
        clangxx=clangxx,
        wasm_ld=wasm_ld,
        node=node,
        skc=skc,
        skargo=skargo,
        skfmt=skfmt,
        env_path=env_path,
    )


def _cmd_line(cmd: Sequence[str], cwd: Optional[Path] = None) -> str:
    try:
        out = subprocess.check_output(
            cmd,
            cwd=str(cwd) if cwd else None,
            stderr=subprocess.STDOUT,
            text=True,
        )
        return out.strip().splitlines()[0] if out.strip() else ""
    except Exception:
        return ""


def collect_metadata(cfg: RunConfig, tc: Toolchain) -> Dict[str, Any]:
    cpu = platform.processor() or platform.machine()
    if platform.system() == "Darwin":
        brand = _cmd_line(["sysctl", "-n", "machdep.cpu.brand_string"])
        if brand:
            cpu = brand
    elif platform.system() == "Linux":
        try:
            for line in Path("/proc/cpuinfo").read_text().splitlines():
                if line.startswith("model name"):
                    cpu = line.split(":", 1)[1].strip()
                    break
        except Exception:
            pass

    git_sha = _cmd_line(
        ["git", "rev-parse", "--short=12", "HEAD"], cfg.repo_root
    )
    git_branch = _cmd_line(
        ["git", "rev-parse", "--abbrev-ref", "HEAD"], cfg.repo_root
    )
    dirty_out = _cmd_line(["git", "status", "--porcelain"], cfg.repo_root)
    clang_ver = _cmd_line([tc.clang, "--version"])
    skc_ver = _cmd_line([str(tc.skc), "--version"]) if tc.skc else ""

    return {
        "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "os": f"{platform.system()} {platform.release()}",
        "arch": platform.machine(),
        "cpu": cpu,
        "cores": os.cpu_count() or 1,
        "clang": clang_ver,
        "skc": skc_ver,
        "git_sha": git_sha,
        "git_branch": git_branch,
        "git_dirty": bool(dirty_out),
        "opt_level": cfg.opt_level,
        "skip_mode": cfg.skip_mode,
        "runs": cfg.runs,
        "warmup": cfg.warmup,
        "quick": cfg.quick,
    }


def run_timed_subprocess(
    cmd: Sequence[str],
    *,
    cwd: Optional[Path] = None,
    env: Optional[Dict[str, str]] = None,
    capture_gc_stats: bool = False,
) -> Dict[str, Any]:
    """Run a subprocess, capturing wall/user/sys time, peak RSS, and SK_GC_STATS."""
    run_env = os.environ.copy()
    if env:
        run_env.update(env)
    if capture_gc_stats:
        run_env["SK_GC_STATS"] = "1"

    system = platform.system()
    time_bin = "/usr/bin/time"
    wrapped = list(cmd)
    use_time_flag = None
    if Path(time_bin).is_file():
        if system == "Darwin":
            wrapped = [time_bin, "-l"] + wrapped
            use_time_flag = "darwin"
        elif system == "Linux":
            wrapped = [time_bin, "-v"] + wrapped
            use_time_flag = "linux"

    t0 = time.perf_counter()
    proc = subprocess.run(
        wrapped,
        cwd=str(cwd) if cwd else None,
        env=run_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    wall_s = time.perf_counter() - t0
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {proc.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{proc.stdout[-2000:]}\nSTDERR:\n{proc.stderr[-2000:]}"
        )

    user_s: Optional[float] = None
    sys_s: Optional[float] = None
    peak_rss_mb: Optional[float] = None

    stderr = proc.stderr
    if use_time_flag == "darwin":
        m_rss = re.search(
            r"^\s*(\d+)\s+maximum resident set size", stderr, re.M
        )
        if m_rss:
            peak_rss_mb = int(m_rss.group(1)) / (1024.0 * 1024.0)
        m_t = re.search(
            r"^\s*([\d.]+)\s+real\s+([\d.]+)\s+user\s+([\d.]+)\s+sys",
            stderr,
            re.M,
        )
        if m_t:
            user_s = float(m_t.group(2))
            sys_s = float(m_t.group(3))
    elif use_time_flag == "linux":
        m_rss = re.search(
            r"Maximum resident set size \(kbytes\):\s*(\d+)", stderr
        )
        if m_rss:
            peak_rss_mb = int(m_rss.group(1)) / 1024.0
        m_u = re.search(r"User time \(seconds\):\s*([\d.]+)", stderr)
        m_s = re.search(r"System time \(seconds\):\s*([\d.]+)", stderr)
        if m_u:
            user_s = float(m_u.group(1))
        if m_s:
            sys_s = float(m_s.group(1))

    gc_stats = parse_sk_gc_stats(stderr) if capture_gc_stats else {}

    return {
        "wall_s": wall_s,
        "user_s": user_s,
        "sys_s": sys_s,
        "peak_rss_mb": peak_rss_mb,
        "stdout": proc.stdout,
        "stderr": stderr,
        "gc_stats": gc_stats,
    }


def parse_sk_gc_stats(stderr: str) -> Dict[str, float]:
    """Parse ##GC_STATS## summary lines emitted by gc_heap.c on stderr."""
    out: Dict[str, float] = {}
    # Exact format from gc_heap.c:
    # ##GC_STATS## minor=13 (117.9ms) major=2 (13.0ms) blocks=1680
    #   (peak=1610, 100.6MB) large=15.1MB (peak=17.4MB) live=102.8MB
    #   (peak=64.2MB) promoted=110.5MB evac_objs=2383298 pinned_blks=90/6162
    #   alloc_slow=7410 remset_peak=7 reg_freed=1468 reg_evac=4 reg_merge=0
    #   reg_coll=0 (24.0ms)
    m_minor = re.search(r"\bminor=(\d+)\s*\(([\d.]+)ms\)", stderr)
    if m_minor:
        out["gc_minor_count"] = float(m_minor.group(1))
        out["gc_minor_ms"] = float(m_minor.group(2))

    m_major = re.search(r"\bmajor=(\d+)\s*\(([\d.]+)ms\)", stderr)
    if m_major:
        out["gc_major_count"] = float(m_major.group(1))
        out["gc_major_ms"] = float(m_major.group(2))

    m_live = re.search(r"\blive=[\d.]+MB\s*\(peak=([\d.]+)MB\)", stderr)
    if m_live:
        out["gc_peak_live_mb"] = float(m_live.group(1))

    m_evac = re.search(r"\bevac_objs=(\d+)", stderr)
    if m_evac:
        out["gc_evac_objs"] = float(m_evac.group(1))

    m_pin = re.search(r"\bpinned_blks=(\d+)/(\d+)", stderr)
    if m_pin and int(m_pin.group(2)) > 0:
        out["gc_pinned_pct"] = (
            100.0 * float(m_pin.group(1)) / float(m_pin.group(2))
        )

    m_rf = re.search(r"\breg_freed=(\d+)", stderr)
    if m_rf:
        out["gc_reg_freed_blocks"] = float(m_rf.group(1))

    m_re = re.search(
        r"\breg_evac=\d+\s+reg_merge=\d+\s+reg_coll=\d+\s*\(([\d.]+)ms\)",
        stderr,
    )
    if m_re:
        out["gc_reg_ms"] = float(m_re.group(1))

    if "gc_minor_ms" in out or "gc_major_ms" in out:
        out["gc_total_ms"] = (
            out.get("gc_minor_ms", 0.0)
            + out.get("gc_major_ms", 0.0)
            + out.get("gc_reg_ms", 0.0)
        )
    return out


# ---------------------------------------------------------------------------
# C runtime separate-TU builder (matches libskip_runtime64.a)
# ---------------------------------------------------------------------------

RUNTIME_C_FILES_COMMON = [
    "blake3.c",
    "copy.c",
    "free.c",
    "gc_heap.c",
    "hash.c",
    "hashtable.c",
    "intern.c",
    "memory.c",
    "native_eq.c",
    "obstack.c",
    "palloc.c",
    "runtime.c",
    "ryu/d2s.c",
    "ryu/s2d.c",
    "splitmix64.c",
    "stack.c",
    "stdlib.c",
    "string.c",
    "xoroshiro128plus.c",
    "xxh3.c",
    "xxhash64.c",
]


def _needs_rebuild(target: Path, deps: Sequence[Path]) -> bool:
    if not target.is_file():
        return True
    t_mtime = target.stat().st_mtime
    for d in deps:
        if d.is_file() and d.stat().st_mtime > t_mtime:
            return True
    return False


def build_c_runtime_objects(
    cfg: RunConfig,
    tc: Toolchain,
    c_files: Sequence[str],
    *,
    tag: str = "host",
) -> List[Path]:
    """Compile runtime C files as separate translation units into build_dir."""
    rt_dir = cfg.repo_root / "skiplang" / "prelude" / "runtime"
    obj_root = cfg.build_dir / f"runtime-o-{tag}-{cfg.opt_level}"
    obj_root.mkdir(parents=True, exist_ok=True)

    headers = list(rt_dir.glob("*.h")) + list((rt_dir / "ryu").glob("*.h"))
    objs: List[Path] = []
    cflags = [
        tc.clang,
        "-DSKIP64",
        f"-{cfg.opt_level}",
        f"-I{rt_dir}",
        "-ffunction-sections",
        "-fdata-sections",
        "-fstrict-flex-arrays=3",
        "-Wno-unused-function",
        "-Wno-c2x-extensions",
        "-c",
    ]
    for rel in c_files:
        src = rt_dir / rel
        obj = obj_root / (rel.replace("/", "_") + ".o")
        objs.append(obj)
        if _needs_rebuild(obj, [src] + headers):
            cmd = cflags + [str(src), "-o", str(obj)]
            if cfg.verbose:
                print(f"[build] {' '.join(cmd)}", file=sys.stderr)
            subprocess.run(cmd, check=True)
    return objs


def build_c_bench_binary(
    cfg: RunConfig,
    tc: Toolchain,
    driver_src: Path,
    runtime_c_files: Sequence[str],
    name: str,
    *,
    extra_cflags: Sequence[str] = (),
    extra_ldflags: Sequence[str] = (),
    tag: str = "host",
) -> Path:
    """Compile a C benchmark driver and link against separate runtime .o files."""
    objs = build_c_runtime_objects(cfg, tc, runtime_c_files, tag=tag)
    rt_dir = cfg.repo_root / "skiplang" / "prelude" / "runtime"
    bin_dir = cfg.build_dir / f"bin-{tag}-{cfg.opt_level}"
    bin_dir.mkdir(parents=True, exist_ok=True)

    driver_obj = bin_dir / f"{name}.o"
    common_hdr = BENCH_ROOT / "runtime" / "bench_common.h"
    driver_deps = [driver_src, common_hdr, rt_dir / "runtime.h"]
    if _needs_rebuild(driver_obj, driver_deps):
        cmd = (
            [
                tc.clang,
                "-DSKIP64",
                f"-{cfg.opt_level}",
                f"-I{rt_dir}",
                f"-I{BENCH_ROOT / 'runtime'}",
                "-Wall",
                "-Wextra",
                "-Wno-unused-parameter",
                "-ffunction-sections",
                "-fdata-sections",
                "-c",
            ]
            + list(extra_cflags)
            + [str(driver_src), "-o", str(driver_obj)]
        )
        if cfg.verbose:
            print(f"[build] {' '.join(cmd)}", file=sys.stderr)
        subprocess.run(cmd, check=True)

    out_bin = bin_dir / name
    if _needs_rebuild(out_bin, [driver_obj] + objs):
        dead_strip = (
            ["-Wl,-dead_strip"]
            if platform.system() == "Darwin"
            else ["-Wl,--gc-sections"]
        )
        cmd = (
            [tc.clang, f"-{cfg.opt_level}", str(driver_obj)]
            + [str(o) for o in objs]
            + dead_strip
            + ["-lpthread", "-lm"]
            + list(extra_ldflags)
            + ["-o", str(out_bin)]
        )
        if cfg.verbose:
            print(f"[link]  {' '.join(cmd)}", file=sys.stderr)
        subprocess.run(cmd, check=True)
    return out_bin


def build_wasm_bench_module(
    cfg: RunConfig,
    tc: Toolchain,
    driver_src: Path,
    name: str,
    exports: Sequence[str],
    *,
    initial_memory: int = 128 * 1024 * 1024,
    max_memory: int = 256 * 1024 * 1024,
    tag: str = "wasm",
) -> Path:
    """Compile a standalone Wasm32 runtime C benchmark to .wasm."""
    if not tc.wasm_ld:
        raise RuntimeError("wasm-ld not found (install LLVM 20 or set WASM_LD)")
    rt_dir = cfg.repo_root / "skiplang" / "prelude" / "runtime"
    out_dir = cfg.build_dir / f"wasm-{tag}-{cfg.opt_level}"
    out_dir.mkdir(parents=True, exist_ok=True)
    obj = out_dir / f"{name}.o"
    wasm = out_dir / f"{name}.wasm"
    deps = [driver_src] + list(rt_dir.glob("*.c")) + list(rt_dir.glob("*.h"))
    if _needs_rebuild(wasm, deps):
        c_cmd = [
            tc.clang,
            "--target=wasm32",
            "-DSKIP32",
            f"-{cfg.opt_level}",
            "-nostdlib",
            "-nostdlibinc",
            "-fno-builtin",
            "-Wno-c2x-extensions",
            f"-I{rt_dir}",
            "-c",
            str(driver_src),
            "-o",
            str(obj),
        ]
        if cfg.verbose:
            print(f"[build] {' '.join(c_cmd)}", file=sys.stderr)
        subprocess.run(c_cmd, check=True)
        ld_cmd = (
            [
                tc.wasm_ld,
                "--no-entry",
                f"--initial-memory={initial_memory}",
                f"--max-memory={max_memory}",
                "--allow-undefined",
            ]
            + [f"--export={e}" for e in exports]
            + [str(obj), "-o", str(wasm)]
        )
        if cfg.verbose:
            print(f"[link]  {' '.join(ld_cmd)}", file=sys.stderr)
        subprocess.run(ld_cmd, check=True)
    return wasm


# ---------------------------------------------------------------------------
# Skip (.sk) benchmark builder (uses scratch Skargo.toml under build_dir so no
# Skargo.toml is tracked under benchmarks/ and CI never schedules benchmarks)
# ---------------------------------------------------------------------------


def ensure_skip_toolchain(cfg: RunConfig, tc: Toolchain) -> Tuple[Path, Path]:
    if tc.skc and tc.skargo:
        return tc.skc, tc.skargo
    raise RuntimeError(
        "Skip toolchain (skc/skargo) not found.\n"
        "Build stage0 first: `mkdir -p skiplang/compiler/build && "
        "make -C skiplang/compiler STAGE=0` (or pass --toolchain <bin-dir>)."
    )


def build_skip_bench_binary(
    cfg: RunConfig,
    tc: Toolchain,
    sk_source: Path,
    pkg_name: str,
    *,
    deps: Optional[Dict[str, str]] = None,
    tag: str = "host",
) -> Path:
    """Build a standalone .sk benchmark via a scratch Skargo.toml in build_dir."""
    skc, skargo = ensure_skip_toolchain(cfg, tc)
    mode_tag = cfg.skip_mode
    if cfg.extra_skc_opts:
        safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", "_".join(cfg.extra_skc_opts))
        mode_tag = f"{mode_tag}_{safe}"

    pkg_dir = cfg.build_dir / f"sk-pkgs-{tag}" / f"{pkg_name}-{mode_tag}"
    src_dir = pkg_dir / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    target_dir = cfg.build_dir / f"sk-target-{tag}" / mode_tag

    std_path = (cfg.repo_root / "skiplang" / "prelude").resolve()
    dep_lines = [f'std = {{ path = "{std_path}" }}']
    if deps:
        for dname, rel in deps.items():
            dpath = (cfg.repo_root / rel).resolve()
            dep_lines.append(f'{dname} = {{ path = "{dpath}" }}')

    manifest = (
        "[package]\n"
        f'name = "{pkg_name}"\n'
        'version = "0.1.0"\n\n'
        "[dependencies]\n" + "\n".join(dep_lines) + "\n\n"
        "[[bin]]\n"
        f'name = "{pkg_name}"\n'
        'main = "main"\n'
    )
    manifest_path = pkg_dir / "Skargo.toml"
    if not manifest_path.is_file() or manifest_path.read_text() != manifest:
        manifest_path.write_text(manifest)

    dst_src = src_dir / "main.sk"
    src_text = sk_source.read_text()
    if not dst_src.is_file() or dst_src.read_text() != src_text:
        dst_src.write_text(src_text)

    out_bin = target_dir / "host" / "release" / pkg_name
    cmd = [
        str(skargo),
        "build",
        "--release",
        "--bin",
        pkg_name,
        "--manifest-path",
        str(manifest_path),
        "--target-dir",
        str(target_dir),
    ]
    if cfg.skip_mode == "one-shot":
        cmd.append("--one-shot")
    elif cfg.skip_mode == "no-gc":
        cmd.append("--skcopt=--no-gc")
    for opt in cfg.extra_skc_opts:
        cmd.append(f"--skcopt={opt}")

    env = os.environ.copy()
    env["PATH"] = tc.env_path
    if cfg.verbose:
        print(f"[skargo] {' '.join(cmd)}", file=sys.stderr)
    proc = subprocess.run(
        cmd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"skargo build failed for {pkg_name}:\n"
            f"CMD: {' '.join(cmd)}\n"
            f"STDOUT:\n{proc.stdout[-2000:]}\n"
            f"STDERR:\n{proc.stderr[-2000:]}"
        )
    if not out_bin.is_file():
        raise RuntimeError(f"Expected binary not found: {out_bin}")
    return out_bin


# ---------------------------------------------------------------------------
# JSON line protocol for C / Skip / Node microbenchmark drivers
# ---------------------------------------------------------------------------


def parse_json_metrics(stdout: str) -> Dict[str, MetricResult]:
    """Parse METRIC {...} JSON lines emitted by benchmark drivers."""
    raw_samples: Dict[str, List[float]] = {}
    meta: Dict[str, Tuple[str, str, float]] = {}
    for line in stdout.splitlines():
        line = line.strip()
        if not line.startswith("METRIC "):
            continue
        payload = json.loads(line[len("METRIC ") :])
        name = str(payload["name"])
        unit = str(payload.get("unit", "ms"))
        better = str(payload.get("better", "lower"))
        reg_pct = float(payload.get("regression_pct", 5.0))
        meta[name] = (unit, better, reg_pct)
        if "samples" in payload:
            raw_samples.setdefault(name, []).extend(
                float(x) for x in payload["samples"]
            )
        elif "value" in payload:
            raw_samples.setdefault(name, []).append(float(payload["value"]))
    results: Dict[str, MetricResult] = {}
    for name, vals in raw_samples.items():
        unit, better, reg_pct = meta[name]
        results[name] = MetricResult.from_samples(
            vals, unit=unit, better=better, regression_pct=reg_pct
        )
    return results


# ---------------------------------------------------------------------------
# Formatting & Before/After comparison
# ---------------------------------------------------------------------------


def format_value(val: float, unit: str) -> str:
    if unit in ("count", "slots", "fns", "pages", "blocks", "objs", "bytes"):
        if abs(val - round(val)) < 1e-6:
            return f"{int(round(val)):,}"
    if abs(val) >= 1000:
        return f"{val:,.1f}"
    if abs(val) >= 10:
        return f"{val:.2f}"
    if abs(val) >= 1:
        return f"{val:.3f}"
    return f"{val:.4f}"


def compare_results(
    before: Dict[str, Any],
    after: Dict[str, Any],
    *,
    threshold_override: Optional[float] = None,
) -> List[Dict[str, Any]]:
    rows: List[Dict[str, Any]] = []
    b_benches = before.get("benchmarks", {})
    a_benches = after.get("benchmarks", {})
    all_ids = sorted(set(b_benches.keys()) | set(a_benches.keys()))
    for bid in all_ids:
        bm = b_benches.get(bid, {}).get("metrics", {})
        am = a_benches.get(bid, {}).get("metrics", {})
        for mname in bm.keys() | am.keys():
            if mname not in bm or mname not in am:
                continue
            bv = float(bm[mname]["value"])
            av = float(am[mname]["value"])
            unit = str(am[mname].get("unit", bm[mname].get("unit", "")))
            better = str(
                am[mname].get("better", bm[mname].get("better", "lower"))
            )
            thresh = (
                threshold_override
                if threshold_override is not None
                else float(am[mname].get("regression_pct", 5.0))
            )
            if bv == 0.0:
                pct = 0.0 if av == 0.0 else float("inf")
                speedup = 1.0
            else:
                pct = ((av - bv) / abs(bv)) * 100.0
                if better == "higher":
                    speedup = av / bv if bv > 0 else 1.0
                else:
                    speedup = bv / av if av > 0 else float("inf")

            if better == "info":
                status = "info"
            elif better == "lower":
                if pct > thresh:
                    status = "REGRESSION"
                elif pct < -thresh:
                    status = "IMPROVED"
                else:
                    status = "same"
            else:  # higher is better
                if pct < -thresh:
                    status = "REGRESSION"
                elif pct > thresh:
                    status = "IMPROVED"
                else:
                    status = "same"

            rows.append(
                {
                    "benchmark": bid,
                    "metric": mname,
                    "unit": unit,
                    "better": better,
                    "before": bv,
                    "after": av,
                    "pct": pct,
                    "speedup": speedup,
                    "status": status,
                }
            )
    rows.sort(key=lambda r: (r["benchmark"], r["metric"]))
    return rows


def render_run_table(results: Dict[str, Any], *, markdown: bool = False) -> str:
    lines: List[str] = []
    meta = results.get("metadata", {})
    if markdown:
        lines.append(
            f"_Host: `{meta.get('os', '')}` `{meta.get('arch', '')}` "
            f"(`{meta.get('cpu', '')}`), commit `{meta.get('git_sha', '')}`, "
            f"`-{meta.get('opt_level', 'O2')}`, mode `{meta.get('skip_mode', 'default')}`_"
        )
        lines.append("")
        lines.append(
            "| Benchmark | Metric | Median | Mean | Min | Max | Unit |"
        )
        lines.append("| --- | --- | ---: | ---: | ---: | ---: | --- |")
        for bid, entry in sorted(results.get("benchmarks", {}).items()):
            if entry.get("status") == "skipped":
                lines.append(
                    f"| `{bid}` | _skipped_ | — | — | — | — | {entry.get('reason', '')} |"
                )
                continue
            for mname, m in entry.get("metrics", {}).items():
                u = m.get("unit", "")
                med = format_value(m["value"], u)
                mean = (
                    format_value(m["mean"], u)
                    if m.get("mean") is not None
                    else "—"
                )
                mn = (
                    format_value(m["min"], u)
                    if m.get("min") is not None
                    else "—"
                )
                mx = (
                    format_value(m["max"], u)
                    if m.get("max") is not None
                    else "—"
                )
                lines.append(
                    f"| `{bid}` | `{mname}` | **{med}** | {mean} | {mn} | {mx} | {u} |"
                )
        return "\n".join(lines)

    # Terminal table
    hdr = f"{'BENCHMARK':<38} {'METRIC':<22} {'MEDIAN':>12} {'MEAN':>12} {'IQR':>10} {'UNIT':<10}"
    lines.append(hdr)
    lines.append("-" * len(hdr))
    for bid, entry in sorted(results.get("benchmarks", {}).items()):
        if entry.get("status") == "skipped":
            lines.append(f"{bid:<38} SKIPPED ({entry.get('reason', '')})")
            continue
        first = True
        for mname, m in entry.get("metrics", {}).items():
            u = m.get("unit", "")
            med = format_value(m["value"], u)
            mean = (
                format_value(m["mean"], u) if m.get("mean") is not None else "-"
            )
            iqr = format_value(m["iqr"], u) if m.get("iqr") is not None else "-"
            label = bid if first else ""
            first = False
            lines.append(
                f"{label:<38} {mname:<22} {med:>12} {mean:>12} {iqr:>10} {u:<10}"
            )
    return "\n".join(lines)


def render_compare_table(
    rows: Sequence[Dict[str, Any]],
    *,
    before_label: str = "Before",
    after_label: str = "After",
    markdown: bool = False,
) -> str:
    lines: List[str] = []
    if markdown:
        lines.append(
            f"| Benchmark | Metric | {before_label} | {after_label} | Delta | Speedup | Status |"
        )
        lines.append("| --- | --- | ---: | ---: | ---: | ---: | --- |")
        for r in rows:
            u = r["unit"]
            bv = f"{format_value(r['before'], u)} {u}".strip()
            av = f"{format_value(r['after'], u)} {u}".strip()
            pct = f"{r['pct']:+.1f}%" if math.isfinite(r["pct"]) else "n/a"
            sp = (
                f"{r['speedup']:.2f}x"
                if math.isfinite(r["speedup"]) and r["better"] != "info"
                else "—"
            )
            st = r["status"]
            if st == "IMPROVED":
                st = "**IMPROVED**"
            elif st == "REGRESSION":
                st = "**REGRESSION**"
            lines.append(
                f"| `{r['benchmark']}` | `{r['metric']}` | {bv} | {av} | {pct} | {sp} | {st} |"
            )
        return "\n".join(lines)

    hdr = (
        f"{'BENCHMARK':<34} {'METRIC':<20} {before_label:>14} "
        f"{after_label:>14} {'DELTA':>9} {'SPEEDUP':>8} {'STATUS':<11}"
    )
    lines.append(hdr)
    lines.append("-" * len(hdr))
    for r in rows:
        u = r["unit"]
        bv = f"{format_value(r['before'], u)} {u}".strip()
        av = f"{format_value(r['after'], u)} {u}".strip()
        pct = f"{r['pct']:+.1f}%" if math.isfinite(r["pct"]) else "n/a"
        sp = (
            f"{r['speedup']:.2f}x"
            if math.isfinite(r["speedup"]) and r["better"] != "info"
            else "-"
        )
        lines.append(
            f"{r['benchmark']:<34} {r['metric']:<20} {bv:>14} "
            f"{av:>14} {pct:>9} {sp:>8} {r['status']:<11}"
        )
    return "\n".join(lines)


def save_json(path: Path, data: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2) + "\n")


def load_json(path: Path) -> Dict[str, Any]:
    return json.loads(path.read_text())


# ---------------------------------------------------------------------------
# Interleaved A/B worktree helper
# ---------------------------------------------------------------------------

_WORKTREE_REQUIRED_SUBMODULES = ("skiplang/prelude/libbacktrace",)


def _run_git(cmd: List[str]) -> subprocess.CompletedProcess:
    proc = subprocess.run(
        cmd,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        detail = proc.stderr.strip() or proc.stdout.strip()
        raise RuntimeError(
            f"{' '.join(cmd)} failed (exit {proc.returncode})"
            + (f": {detail}" if detail else "")
        )
    return proc


def _gitlink_sha(repo_dir: Path, rel_path: str) -> Optional[str]:
    proc = subprocess.run(
        ["git", "-C", str(repo_dir), "rev-parse", f"HEAD:{rel_path}"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        return None
    sha = proc.stdout.strip()
    return sha or None


def _submodule_head_sha(sub_dir: Path) -> Optional[str]:
    if not (sub_dir / ".git").exists():
        return None
    top = subprocess.run(
        ["git", "-C", str(sub_dir), "rev-parse", "--show-toplevel"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if top.returncode != 0:
        return None
    if Path(top.stdout.strip()).resolve() != sub_dir.resolve():
        return None
    proc = subprocess.run(
        ["git", "-C", str(sub_dir), "rev-parse", "HEAD"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        return None
    sha = proc.stdout.strip()
    return sha or None


def _is_git_repo_clean(repo_dir: Path) -> bool:
    proc = subprocess.run(
        ["git", "-C", str(repo_dir), "status", "--porcelain"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    return proc.returncode == 0 and not proc.stdout.strip()


def _populate_worktree_submodules(repo_root: Path, wt_path: Path) -> None:
    repo_root = repo_root.resolve()
    for rel in _WORKTREE_REQUIRED_SUBMODULES:
        dst = wt_path / rel
        if not dst.is_dir() or dst.is_symlink() or any(dst.iterdir()):
            continue
        src = (repo_root / rel).resolve()
        src_populated = src.is_dir() and any(src.iterdir())
        wt_sha = _gitlink_sha(wt_path, rel)
        src_sha = _submodule_head_sha(src) if src_populated else None
        if wt_sha is not None and src_sha == wt_sha and _is_git_repo_clean(src):
            dst.rmdir()
            dst.symlink_to(src)
            _run_git(
                [
                    "git",
                    "-C",
                    str(wt_path),
                    "update-index",
                    "--assume-unchanged",
                    "--",
                    rel,
                ]
            )
            continue
        cmd = ["git", "-C", str(wt_path), "submodule", "update", "--init"]
        if src_sha is not None:
            cmd.extend(["--reference", str(src)])
        cmd.extend(["--", rel])
        _run_git(cmd)


def _unlink_worktree_submodule_symlinks(wt_path: Path) -> None:
    for rel in _WORKTREE_REQUIRED_SUBMODULES:
        dst = wt_path / rel
        if dst.is_symlink():
            dst.unlink()
            dst.mkdir(exist_ok=True)


def materialize_worktree_submodule(
    wt_path: Path, rel_path: str, reference_repo: Optional[Path] = None
) -> None:
    """Ensure ``wt_path / rel_path`` is a real submodule checkout, not a symlink.

    Docker BuildKit cannot follow symlinks pointing outside the build context,
    so suites that pass a temporary worktree as a build context must replace
    symlinked submodules (and initialize absent ones) with real checkouts.
    """
    wt_path = wt_path.resolve()
    dst = wt_path / rel_path
    was_symlink = dst.is_symlink()
    orig_target: Optional[Path] = None
    ref_src: Optional[Path] = None

    if was_symlink:
        orig_target = Path(os.readlink(dst))
        resolved_target = dst.resolve()
        if _submodule_head_sha(resolved_target) is not None:
            ref_src = resolved_target
        dst.unlink()
        dst.mkdir(exist_ok=True)
        _run_git(
            [
                "git",
                "-C",
                str(wt_path),
                "update-index",
                "--no-assume-unchanged",
                "--",
                rel_path,
            ]
        )
    elif reference_repo is not None:
        candidate = (reference_repo.resolve() / rel_path).resolve()
        if (
            candidate != dst.resolve()
            and _submodule_head_sha(candidate) is not None
        ):
            ref_src = candidate

    cmd = ["git", "-C", str(wt_path), "submodule", "update", "--init"]
    if ref_src is not None:
        cmd.extend(["--reference", str(ref_src)])
    cmd.extend(["--", rel_path])
    try:
        _run_git(cmd)
    except BaseException:
        if was_symlink and orig_target is not None:
            try:
                if dst.is_dir() and not dst.is_symlink():
                    shutil.rmtree(dst, ignore_errors=True)
                if not dst.exists() and not dst.is_symlink():
                    dst.symlink_to(orig_target)
                    subprocess.run(
                        [
                            "git",
                            "-C",
                            str(wt_path),
                            "update-index",
                            "--assume-unchanged",
                            "--",
                            rel_path,
                        ],
                        check=False,
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                    )
            except OSError:
                pass
        raise


def create_temp_worktree(repo_root: Path, git_ref: str) -> Path:
    repo_root = repo_root.resolve()
    tmp_dir = Path(tempfile.mkdtemp(prefix="skip-bench-ab-"))
    wt_path = tmp_dir / "base"
    try:
        _run_git(
            [
                "git",
                "-C",
                str(repo_root),
                "worktree",
                "add",
                "--detach",
                str(wt_path),
                git_ref,
            ]
        )
        _populate_worktree_submodules(repo_root, wt_path)
    except BaseException:
        remove_temp_worktree(repo_root, wt_path)
        raise
    return wt_path


def remove_temp_worktree(repo_root: Path, wt_path: Path) -> None:
    repo_root = repo_root.resolve()
    removed = False
    try:
        _unlink_worktree_submodule_symlinks(wt_path)
        proc = subprocess.run(
            [
                "git",
                "-C",
                str(repo_root),
                "worktree",
                "remove",
                "--force",
                "--force",
                str(wt_path),
            ],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        removed = proc.returncode == 0
    finally:
        shutil.rmtree(wt_path.parent, ignore_errors=True)
        if not removed:
            subprocess.run(
                ["git", "-C", str(repo_root), "worktree", "prune"],
                check=False,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )

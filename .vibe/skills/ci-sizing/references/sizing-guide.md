# CI Sizing & Parallelization Reference Guide

Deep reference for `.vibe/skills/ci-sizing/SKILL.md`. Applies to `SkipLabs/skip`
(`ci/spec.py` -> CircleCI + Buildkite) and sibling repos such as `SkipLabs/skjs`
(`.circleci/config.yml`).

## 1. CircleCI Resource-Class Catalog

Always confirm live values with:

```bash
python3 scripts/collect.py --catalog
```

### Docker executor (x86 vs ARM, Gen1 vs Gen2)

| Class | Arch | Plan | vCPUs | RAM | Credits/min | Suggested `SKIP_CAPACITY` | Suggested `--rss-gib` |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| `small` / `small.gen2` | x86 | Free / Perf+ | 1 | 2 GB | 5 / 6 | `1G` | `1` |
| `medium` / `medium.gen2` | x86 | Free / Perf+ | 2 | 4 GB | 10 / 12 | `3G` | `3` |
| `medium+` / `medium+.gen2` | x86 | Perf+ | 3 | 6 GB | 15 / 18 | `4G` | `4` |
| `large` / `large.gen2` | x86 | Perf+ | 4 | 8 GB | 20 / 24 | `6G` | `6` |
| `xlarge` / `xlarge.gen2` | x86 | Perf+ (max) | 8 | 16 GB | 40 / 48 | `12G` | `14` |
| `2xlarge` / `2xlarge.gen2` | x86 | **Scale only** | 16 | 32 GB | 80 / 96 | `24G` | `30` |
| `2xlarge+` / `2xlarge+.gen2` | x86 | **Scale only** | 20 | 40 GB | 100 / 120 | `30G` | `38` |
| `arm.medium.gen2` | arm64 | Perf+ | 2 | 8 GB | 6 | `6G` | `6` |
| `arm.large.gen2` | arm64 | Perf+ | 4 | 16 GB | 12 | `12G` | `14` |
| `arm.xlarge.gen2` | arm64 | Perf+ (max) | 8 | 32 GB | 24 | `24G` | `30` |
| `arm.2xlarge.gen2` | arm64 | **Scale only** | 16 | 64 GB | 48 | `48G` | `62` |

Key facts that frequently trip people up:

- **CircleCI plan ceilings:** `SkipLabs` runs on the **Performance** plan, which
  caps Docker x86 at `xlarge.gen2` (8 vCPU / 16 GB) and Docker ARM at
  `arm.xlarge.gen2` (8 vCPU / 32 GB). `2xlarge` / `2xlarge+` / `arm.2xlarge`
  require a **Scale** or Custom plan (`collect.py --plan scale`). On Performance
  plans, scale CPU-saturated `xlarge.gen2` jobs horizontally via container
  sharding (`parallelism` / `shards`) or job splitting.
- **CircleCI v3 `memory_bytes` includes Linux page cache:** Disk-heavy builds
  and test suites naturally fill container memory up to 90–100% with
  reclaimable page cache. Always compare against real summed RSS (e.g.
  `incremental_profile.py` `sampled_peak_summed_rss`, which can be ~7 GiB while
  CircleCI reports 14–16 GiB) or actual OOM failures before upsizing for RAM
  alone.
- **`xlarge.gen2` is 8 vCPU / 16 GB**, not 16 vCPU / 32 GB (`2xlarge.gen2` is
  16 vCPU / 32 GB). Always check `picard.resource_class` or `--catalog`.
- **Workspace architecture coupling:** Any jobs that share compiled ELF
  binaries via CircleCI workspaces (`produces_workspace` / `consumes_workspace`
  / `candidate_toolchain`) must use the same CPU architecture (`x86` or
  `arm64`). Standalone jobs (e.g. `fast-checks`, `check-ts`) can pilot
  `arm.*.gen2` independently.
- **Remote Docker (`setup_remote_docker`) runs on Linux VM specs**, where
  `large.gen2` gets 4 vCPU / 16 GB at 36 credits/min (not 8 GB / 24 cr/min),
  and `small.gen2` is not supported for remote Docker (minimum `medium.gen2`).
- **Gen2 enforces cgroup virtual-memory limits.** Gen1 only enforced RSS, so
  lazy 16 GB `mmap`s succeeded on 4 GB gen1 containers. On gen2, Skip binaries
  with default `SKIP_CAPACITY=16G` fail immediately with
  `ERROR (MAP FAILED): Cannot allocate memory` unless `SKIP_CAPACITY` is set
  below container RAM (~75% leaves OS/tooling headroom).
- **ARM Gen2 economics:** `arm.<size>.gen2` costs **half** the credits/min of
  x86 `<size>.gen2` while giving **2x RAM** (`arm.xlarge.gen2` gives 8 vCPU /
  32 GB for 24 cr/min — half the cost and double the RAM of x86 `xlarge.gen2`,
  and available on Performance plans).
  Caveats:
  1. Primary image and all sidecar images must have `linux/arm64` manifests.
     (`skiplabs/skip:latest`, `skiplabs/skiplang:latest`,
     `skiplabs/skdb-base:latest` are built multi-arch via `docker-bake.hcl`,
     and `cimg/postgres`, `apache/kafka` publish arm64, but always verify any
     image or downloaded binary — e.g. Playwright browsers, Bun, prebuilt npm
     native addons — before migrating a job.)
  2. Never migrate jobs that specifically rehearse x86 release artifacts or
     depend on `remote_docker` without verifying ARM remote Docker support.
  3. Always benchmark single-thread performance on a PR: if a serial phase is
     slower on ARM, the wall-time regression on the critical path can outweigh
     the 50% credit discount.

## 2. Decision Thresholds & Heuristics

### When to upsize (within the plan ceiling)

Remember: on CircleCI **Performance** plans (including `SkipLabs`), `2xlarge`,
`2xlarge+`, and `arm.2xlarge` are **unavailable** — Docker classes cap at
`xlarge.gen2` (8c/16G) and `arm.xlarge.gen2` (8c/32G). Once a job is at the
plan ceiling, scale horizontally via container sharding (`parallelism` /
`shards`) or job splitting instead.

Consider upsizing (within the plan ceiling) when **any** of the following holds:

- **RAM pressure (OOM risk):** real peak RSS ≥ 80% of container RAM (or hitting
  `incremental_profile.py`'s `--rss-gib` guard). Note: if RAM is the only
  bottleneck and CPU is low, `arm.<same-cpu>.gen2` (2x RAM at 50% cost) can be
  a better fit than doubling x86 vCPUs.
- **Sustained CPU saturation on critical path or long jobs (≥ 2 min):**
  - CPU ≥ 85% of allocated vCPUs for ≥ 30% of samples, OR a continuous
    saturation streak ≥ 30s, OR avg CPU ≥ 70% of allocated vCPUs.
  - **Scaling check (mandatory):** verify the dominant step has enough parallel
    work to use the extra vCPUs (and check if a hardcoded worker limit like
    `JOBS=8`, `SKARGO_JOBS=4`, `SKTEST_JOBS=12`, `--jobs 8` needs raising too).
  - **Credit break-even:** moving `large.gen2` (24 cr/min) -> `xlarge.gen2`
    (48 cr/min) doubles per-minute cost; if wall time drops by 45–50%, total
    credits are nearly unchanged while critical-path latency is cut in half. On
    the critical path, even a 25–35% speedup can be worth modest extra credits
    if it brings the pipeline inside the 15–20 min CI budget.

### When to downsize

Consider downsizing when **all** of the following hold:

- Peak CPU ≤ 70% of the next-smaller class's vCPUs (not just average CPU — a
  bursty job might legitimately need the peak cores during its compile step).
- Peak RAM ≤ 70% of the next-smaller class's RAM (leaving ≥ 30% OOM headroom).
- Either the job is **off the critical path** (finishes well before the longest
  wave), OR the smaller class has the same single-thread speed (e.g. both gen2)
  and does not extend the critical path.

### When to migrate Gen1 -> Gen2

- Any job still on `small`, `medium`, `large`, `xlarge` running ≥ 60s.
- Gen2 is +20% credits/min and typically ~1.4x faster, giving ~15% lower total
  credits and ~25–30% shorter wall time.
- Remember to set `SKIP_CAPACITY` on any Skip-running job moving from gen1 to
  gen2 (e.g. `medium` -> `medium.gen2` needs `SKIP_CAPACITY=3G` if the job
  invokes `skc`/`skargo`/`skdb` binaries without overriding capacity).

### When NOT to upsize (parallelize first!)

- **Long job (≥ 3 min) with avg CPU < 45% of allocated vCPUs:** the job is
  either serial, I/O-bound (cache miss, Docker pull, npm install), or
  throttled by an explicit worker cap. Throwing a 16-core machine at a
  2-core-utilized job wastes 2x credits for ~0% speedup. Fix the concurrency
  bottleneck, caching, or job structure first.

## 3. Parallelization, Sharding & Splitting Checklist

When inspecting slow jobs, check these layers from cheapest to deepest:

1. **Under-set concurrency flags (config-only win):**
   - `ci/spec.py` `PACKAGE_MODES["tests"]["overrides"][*]["test_jobs"]` /
     `default_test_jobs` (passed as `SKTEST_JOBS`).
   - `bin/ci_compiler_tests.sh` (`SKTEST_JOBS`), `bin/ci_backend_regressions.sh`
     (`--jobs`), `skiplang/compiler/Makefile` (`JOBS` default `min(nproc, 8)`
     — note `JOBS` caps at 8 unless raised when moving `compiler` to 16 vCPU!).
   - `Makefile` `SKARGO_JOBS` (default `4` — caps parallel `skargo build` on
     `skdb` / `skdb-wasm` / `skipruntime`!).
   - Playwright workers (`sql/ts` / `playwright.config.*`), Mocha `--parallel`,
     `npm` / `make -j`, GNU `parallel` in `sql/test_sql.sh`.
   - **Memory safety check:** multiply `per-worker peak RSS × proposed workers`
     and confirm it stays well below container RAM (and `--rss-gib`).
   - **Compiler invariant (`skiplang/compiler/src/reactive/`):** keep
     `clang++` worker fan-out bounded (never unbounded `0`), and preserve
     `O(|dirty|)` incremental invariants.
2. **Overlapping independent steps in one job:**
   - Look at `Top Steps` in `collect.py`'s output. If a job runs two
     independent steps ≥ 60s sequentially, check whether the shorter one can
     run in background while the longer builds (see `bin/ci_compiler_build.sh`
     overlapping `skiplang/prelude/runtime/tests/run.sh` with `make STAGE=1`).
3. **Splitting independent work into parallel jobs:**
   - Example from history: `native-addon-unreleased` split out of `skipruntime`
     so the remote-Docker build runs alongside runtime tests.
   - Check `check-ts` (lint + typecheck + TScert + TS version matrix),
     `skdb` / `skdb-wasm`, and `skjs`'s monolithic `build` job for independent
     phases that can run concurrently (while preserving required check names on
     GitHub branch protection!).
4. **Container-level sharding (`parallelism` / `shards`):**
   - On critical-path test jobs ≥ 4 min with `parallelism=1` (e.g. `skargo`,
     `compiler-tests`, `skdb`, `skdb-wasm`, `skjs` `build`), evaluate splitting
     test suites across `N` containers (balancing by historical duration like
     `run_backend_tests.py --shard`).
   - Watch startup/build overhead: if a job spends 120s building before 180s of
     tests, sharding without sharing the built artifact via workspace duplicates
     120s × N of build cost. Prefer workspace reuse (or prebuilt cache) when
     sharding!
   - On already-sharded jobs (`backend-regressions`), compare shard run times in
     `run.json` (`shard_seconds` in `collect.py --json`). If max/min shard
     ratio > 1.25, refresh `EXPECTED_SECONDS` in
     `skiplang/compiler/tools/run_backend_tests.py` or split oversized test
     modules.
5. **Monolithic test files / suites:**
   - Even with `SKTEST_JOBS=12`, a single slow `@test` function or suite caps
     wall time (Amdahl's law). Check JUnit XML / test logs for outliers taking
     > 30% of the test phase and flag them for splitting.

## 4. Obtaining CPU & RAM Telemetry

### Preferred: CircleCI Personal API Token (CircleCI v3 API)

Create a Personal API Token in CircleCI (*User Settings -> Personal API
Tokens*). `collect.py` resolves it automatically in order:

1. `CIRCLE_TOKEN` or `CIRCLECI_TOKEN` environment variable
2. `~/.circleci/cli.yml` (`token:` field, as written by `circleci setup`)
3. macOS Keychain generic password `circleci-token` (override service name with
   `CIRCLE_KEYCHAIN_SERVICE`):
   ```bash
   # Store once (prompts securely without echoing to shell history):
   security add-generic-password -a "$USER" -s circleci-token -w
   ```

Pass `--no-token-fallback` to skip `~/.circleci/cli.yml` and Keychain lookups.
`collect.py` never prints or writes the token value; it only records the source
label (e.g. `keychain:circleci-token`) in the report.

`collect.py` uses `Authorization: Bearer <token>` for:
- `POST /api/v3/analysis/usage` (`analysis: "usage.job"`) — window-wide avg/peak
  CPU & RAM and utilization per job.
- `GET /api/v3/jobs/{job_uuid}/resource-usage` — per-execution timeseries used
  to compute CPU saturation percentage and sustained saturation streaks.

### Fallback when `CIRCLE_TOKEN` is unavailable

- **Compiler jobs (`compiler`, `compiler-tests`, `backend-regressions`)**:
  `collect.py` automatically downloads public `incremental_profile.py`
  artifacts (`run.json`, `resources.jsonl`) for exact peak/p95 summed RSS and
  single-process highwater marks.
- **Other jobs**: open a recent green run in the CircleCI web UI -> **Resources**
  tab (shows max/avg CPU % and RAM % over time), or run CircleCI's Usage Export
  from *Plan -> Usage*, and supply those numbers alongside `collect.py`'s
  duration/step/critical-path report.

## 5. Repo-Specific Rules (`ci/spec.py` & Buildkite)

In repos using `ci/spec.py` + `ci/render.py` (such as `SkipLabs/skip`):

1. **Adding new size tiers to `SIZES` in `ci/spec.py`:**
   ```python
   "arm-large": {
       "circleci": "arm.large.gen2",
       "buildkite_rc_env": "BUILDKITE_RC_ARM_LARGE",
   },
   "arm-xlarge": {
       "circleci": "arm.xlarge.gen2",
       "buildkite_rc_env": "BUILDKITE_RC_ARM_XLARGE",
   },
   ```
   (Only add `"2xlarge"` / `"2xlarge+"` on CircleCI Scale/Custom orgs; they are
   unavailable on Performance plans.)
   Every tier must define `buildkite_rc_env` (and CircleCI `circleci` when used
   by CircleCI jobs) so `ci/render.py` renders valid Buildkite pipelines even
   when `BUILDKITE_RC_*` env vars are unset in the bootstrap.
2. **Tests to run after any `ci/spec.py` or `bin/ci_*.sh` change:**
   - `python3 ci/test_render.py`
   - `.circleci/test_generate_config.sh`
   - `.buildkite/test_generate_pipeline.sh`
   - `make check-sh`
   - Format check (`black --line-length 80` on `ci/spec.py`).
3. **CI time budget (`HACKING.md`):**
   - Full pipeline wall time (first job start to last job end on a PR touching
     all jobs) target: **under 15–20 minutes**.
   - Always report critical-path delta (before vs after) and credit delta in
     the PR description.
4. **Buildkite telemetry (future work):**
   - When Buildkite job/cluster telemetry or Kubernetes Prometheus metrics
     become accessible, collect pod CPU throttling (`container_cpu_cfs_throttled_periods_total`),
     CPU usage cores, and working-set memory (`container_memory_working_set_bytes`)
     per Buildkite step key, and feed them into the same right-sizing criteria
     to tune `BUILDKITE_RC_*` cluster mappings alongside CircleCI classes.

---
name: ci-sizing
description: >-
  Audit CI job resource usage (CPU, RAM, durations, credits, critical path) to
  right-size machine classes (downsize over-provisioned jobs, migrate gen1 to
  gen2 or ARM gen2, or upsize saturated jobs up to the org's CircleCI plan
  ceiling — e.g. xlarge.gen2 / arm.xlarge.gen2 on Performance) and uncover
  parallelization, sharding, and job-splitting opportunities. Load when the
  user asks to adapt or tune CI machine sizes, analyze CI RAM/CPU usage, cut CI
  wall time or credit spend, evaluate bigger CI runners, or find CI
  parallelization opportunities.
---

# ci-sizing

Evidence-driven audit and tuning workflow for CI machine sizing and
parallelization. Works out of the box on repos using a unified `ci/spec.py`
(such as `SkipLabs/skip`) as well as plain `.circleci/config.yml` repos (such
as `SkipLabs/skjs`).

## Report-only vs implement-and-PR

Decide from the user's prompt and session context whether to stop at a report or
apply changes:

- **User explicitly asks to apply/migrate/open a PR** (e.g. "right-size CI and
  open a PR", "move `check-ts` to `large.gen2` and shard `skargo`"): run the
  audit, implement the justified changes in a dedicated worktree/branch,
  validate locally, and open a PR (never merge).
- **User asks to analyze/check/audit, or intent is unclear**: produce a ranked
  **report only** (no edits), then explicitly suggest which clear wins could be
  applied in a follow-up PR and offer to open it.

## Locating the helper script (including symlinked reuse)

The telemetry collector lives next to this skill's real `SKILL.md`:

```bash
# In SkipLabs/skip:
COLLECT=.vibe/skills/ci-sizing/scripts/collect.py
# In a sibling repo (e.g. skjs) that symlinks SKILL.md from ../skip:
COLLECT="$(dirname "$(realpath .vibe/skills/ci-sizing/SKILL.md)")/scripts/collect.py"
```

Run `python3 "$COLLECT" --selftest` if you modify the script.

## Step 1 — Collect telemetry & CI config

Run the collector from the target repository root:

```bash
python3 "$COLLECT" --window last-7-days --out /tmp/ci-sizing-report.json
```

Useful options:

- `--project gh/<Org>/<Repo>` — override auto-detected git remote slug.
- `--plan free|performance|scale` — CircleCI plan ceiling for upsize
  recommendations (default: `performance`, which caps Docker at `xlarge.gen2` /
  `arm.xlarge.gen2` — `SkipLabs` is on Performance; pass `--plan scale` only on
  Scale/Custom orgs that allow `2xlarge` / `2xlarge+`).
- `--window last-7-days|last-30-days|last-90-days` — wider window for infrequent
  jobs (e.g. `check-examples`, `check-ts`, package builds).
- `--branch main` — restrict to one branch (default is all branches, which is
  usually what you want when PRs run the full suite).
- `--sample-pipelines 25 --max-samples-per-job 3` — sample more pipelines to
  catch rarer jobs and measure p95 step/resource stability.
- `--catalog` — print the live CircleCI Docker + Linux VM resource-class table
  (vCPUs, RAM, credits/min, recommended `SKIP_CAPACITY` and `--rss-gib`).

### Telemetry coverage & `CIRCLE_TOKEN`

The collector merges every available source automatically:

1. **Public (no token needed on public GitHub repos):**
   - Live CircleCI v3 resource-class catalog (`/api/v3/catalog/resource-classes`)
   - CircleCI v2 Insights job durations (`p50`, `p95`, `max`), run counts, and
     success rates across all workflows
   - Workflow DAG critical-path reconstruction and wave depth
   - CircleCI v1.1 `picard.resource_class` (actual dispatched vCPUs, RAM,
     executor), parallelism, queue wait, and per-step wall times
   - Public `incremental_profile.py` artifacts (`run.json`, `resources.jsonl`)
     when a job uploads them (gives real summed peak/p95 RSS and guard margin)
2. **Full CPU & RAM timeseries (when a CircleCI Personal API Token is available):**
   `collect.py` looks up the token automatically in this order (never printing
   or saving the secret; pass `--no-token-fallback` to disable file/Keychain
   lookups):
   1. `CIRCLE_TOKEN` or `CIRCLECI_TOKEN` environment variable
   2. `~/.circleci/cli.yml` (`token:` field from CircleCI CLI)
   3. macOS Keychain generic password `circleci-token` (override service name
      with `CIRCLE_KEYCHAIN_SERVICE`; store once via
      `security add-generic-password -a "$USER" -s circleci-token -w`)
   With a token, it fetches:
   - CircleCI v3 aggregated usage (`POST /api/v3/analysis/usage`,
     `analysis: "usage.job"`) — `avg_cpu_used`, `peak_cpu_used`,
     `avg_memory_bytes`, `peak_memory_bytes`, utilization ratios
   - CircleCI v3 per-job timeseries (`GET /api/v3/jobs/{id}/resource-usage`) —
     per-execution CPU & RAM samples, `% samples >= 85% CPU`, and longest
     sustained CPU saturation streak

**Never fabricate CPU or RAM numbers.** If no token is found and a job has no
`incremental_profile.py` artifact, mark its CPU/RAM usage as unmeasured, base
observations only on durations/steps/code inspection, and tell the user that
storing a CircleCI Personal API Token (env, `~/.circleci/cli.yml`, or macOS
Keychain `circleci-token`) or pasting CircleCI UI *Job -> Resources* stats will
unlock exact CPU/RAM sizing.

## Step 2 — Inspect the code behind top jobs

Metrics alone cannot distinguish "saturated because work scales with cores" from
"idle because a script hardcodes `--jobs 2` or runs steps serially." For every
critical-path job and every high-credit or flagged job, read its actual CI
command/script (`ci/spec.py` + `bin/ci_*.sh`, `.circleci/config.yml`,
`Makefile`, test runner scripts) and check:

1. **Concurrency knobs vs allocated vCPUs**:
   - `SKTEST_JOBS`, `test_jobs`, `SKARGO_JOBS`, `JOBS` (`make -j`),
     `run_backend_tests.py --jobs`, Playwright `--workers`, Mocha/Jest/Bun
     workers, GNU `parallel` jobs, `clang++` / `lld` / Docker buildx threads.
   - Check memory per worker (`peak_rss / active_workers`) before raising
     concurrency so workers don't OOM the container.
2. **Serial phases inside a long job**:
   - Are independent checks/builds running back-to-back? Can one run in the
     background (like `ci_compiler_build.sh` overlapping runtime tests with
     `make STAGE=1`) or split into a parallel CI job (like
     `native-addon-unreleased` split out of `skipruntime`)?
3. **Sharding across containers (`parallelism` / `shards`)**:
   - On critical-path jobs ≥ 4 min with `parallelism=1`, can tests be sharded
     across 2+ containers?
   - On already-sharded jobs (e.g. `backend-regressions`), compare per-shard
     durations in `run.json` / CircleCI step times — skew > 20% means weights
     (e.g. `EXPECTED_SECONDS`) need refreshing or a monolithic test file needs
     splitting.
4. **Scaling ceiling before upsizing**:
   - Check the org's CircleCI plan ceiling first (`SkipLabs` is on Performance,
     where `2xlarge`, `2xlarge+`, and `arm.2xlarge` are **unavailable** — max
     Docker classes are `xlarge.gen2` 8c/16G and `arm.xlarge.gen2` 8c/32G).
   - Before upsizing any job (e.g. `medium.gen2` -> `large.gen2` or
     `large.gen2` -> `xlarge.gen2`, or `2xlarge.gen2` on Scale plans), verify
     the dominant step actually has enough parallel units of work (or is
     RAM-bound). Moving a 1–2 thread bottleneck to 8 vCPUs doubles credit cost
     for little speedup.

Read `references/sizing-guide.md` for the full decision thresholds, CircleCI
x86/ARM/VM tables, Buildkite tier alignment rules, and Skip/skjs invariants.

## Step 3 — Evaluate all four optimization levers

For each candidate job, evaluate:

1. **Right-size down (cost savings):** Peak CPU ≤ 70% and peak RAM ≤ 70% of a
   smaller class, and either off the critical path or wall-time impact is
   negligible.
2. **Migrate gen1 -> gen2 (`small`/`medium`/`large`/`xlarge` -> `*.gen2`):**
   Gen2 is ~1.4x faster at +20% credits/min (often net faster *and* cheaper).
   Watch the gen2 cgroup virtual-memory limit (`SKIP_CAPACITY` for Skip
   binaries!).
3. **Evaluate ARM gen2 (`arm.{medium,large,xlarge}.gen2` on Performance; `arm.2xlarge.gen2` on Scale only):**
   ARM gen2 Docker classes provide **2x RAM at 50% of x86 gen2 credits/min**
   (e.g., `arm.xlarge.gen2` is 8 vCPU / 32 GB for 24 cr/min — half the cost and
   double the RAM of x86 `xlarge.gen2`, available on Performance plans). Before
   recommending ARM for a job:
   - Verify every container image (primary + sidecars) publishes `linux/arm64`
     manifests (e.g. `docker manifest inspect` or `docker-bake.hcl`).
   - Exclude `remote_docker` jobs (CircleCI ARM Docker doesn't support standard
     x86 remote Docker) and any job testing x86-specific binaries, prebuilt
     npm native addons without arm64 wheels, or x86-only tools.
   - Recommend benchmarking one job or PR first to confirm single-thread speed
     matches or beats x86 for that workload.
4. **Upsize to bigger machines (within the org's CircleCI plan ceiling):**
   - Check the org's plan first (`SkipLabs` uses **Performance**, which caps
     Docker x86 at `xlarge.gen2` 8c/16G and Docker ARM at `arm.xlarge.gen2`
     8c/32G; `2xlarge` / `2xlarge+` require Scale/Custom plans).
   - Justified when real peak RSS ≥ 80% of container RAM (note: CircleCI v3
     `memory_bytes` includes reclaimable Linux page cache — prefer
     `incremental_profile.py` RSS when available, and verify OOM history before
     upsizing solely for cgroup memory), OR sustained CPU saturation (≥ 85% of
     allocated vCPUs for ≥ 30% of runtime or ≥ 30s continuous streak) on a
     critical-path or long job whose workload scales with more cores.
   - When a CPU-saturated job is **already at the plan ceiling** (e.g.
     `xlarge.gen2` on Performance), scale horizontally via **container sharding
     (`parallelism` / `shards`)** or job splitting rather than proposing an
     unavailable class.
   - Estimate both wall-time savings (especially vs the repo's CI time budget,
     e.g. < 15–20 min in `HACKING.md`) and net credit delta.

## Step 4 — Report format

Present a concise, decision-ready report:

1. **Executive summary**: current pipeline critical path & wall time, weekly
   credit hotspots, telemetry coverage (note if `CIRCLE_TOKEN` was absent).
2. **Ranked recommendations table**:
   - Columns: Priority, Job, Change (current -> proposed), Category
     (`Upsize` / `Downsize` / `Gen2` / `ARM` / `Parallelize` / `Shard`),
     Evidence (CPU/RAM/duration/step data), Expected wall-time & critical-path
     impact, Expected credit impact, Risk/invariants to update.
3. **Deeper parallelization / structural opportunities**: code-level splits
   (splitting monolithic test suites, overlapping serial steps, refreshing shard
   weights) separated from pure config tweaks.
4. **Next step** (in report-only mode): propose a concrete commit plan and ask
   whether to open a PR for the chosen items.

## Step 5 — Applying changes (when requested)

When implementing sizing or parallelization edits:

1. **Work in a git worktree** on a dedicated branch; never edit the main
   checkout or push directly to `main`.
2. **Keep repo-specific invariants in sync** (see `references/sizing-guide.md`):
   - In `ci/spec.py` repos: add any new logical tiers (e.g. `"arm-medium"`,
     `"arm-large"`, `"arm-xlarge"`; `"2xlarge"` / `"2xlarge+"` only on Scale
     plans) to `SIZES` with matching `buildkite_rc_env`
     (`BUILDKITE_RC_ARM_XLARGE`, etc.) so Buildkite rendering never breaks.
   - Update `SKIP_CAPACITY` (~75% of container RAM) and `incremental_profile.py`
     `--rss-gib` (~RAM − 2 GiB) whenever a Skip job's container RAM changes.
   - Update worker counts (`SKTEST_JOBS`, `test_jobs`, `--jobs`, `JOBS`,
     Playwright workers) together with vCPU changes so extra cores are actually
     used (or reduced when downsizing so RSS stays bounded).
   - Respect `ci/spec.py` comments (keep accurate vCPU/RAM numbers: note that
     `large.gen2` is 4 vCPU / 8 GB, `xlarge.gen2` is 8 vCPU / 16 GB,
     `2xlarge.gen2` is 16 vCPU / 32 GB, `2xlarge+.gen2` is 20 vCPU / 40 GB).
3. **Split logical changes into reviewable commits** (e.g., new `SIZES` tiers,
   critical-path upsize + worker tuning, gen1->gen2 or downsizing, test/step
   parallelization).
4. **Validate before pushing**:
   - In `SkipLabs/skip`: `python3 ci/test_render.py`,
     `.circleci/test_generate_config.sh`,
     `.buildkite/test_generate_pipeline.sh`, `make check-sh`, and format checks.
   - In plain `.circleci/config.yml` repos (e.g. `skjs`): validate YAML syntax
     and run `make check-sh` / `make check-fmt` if present.
5. **Open a PR** (never merge) with before/after table, telemetry source, and
   explicit plan to verify actual PR CI wall-time & CPU/RAM metrics once CI
   runs.

## Buildkite (current support & future telemetry)

- **Config alignment (active today):** When editing `ci/spec.py`, always keep
  `SIZES[*]["buildkite_rc_env"]` consistent for every tier and verify
  `.buildkite/test_generate_pipeline.sh`.
- **Runtime telemetry (future extension):** Buildkite job diagnostics and
  Kubernetes pod CPU/RAM metrics (via Buildkite connector or Prometheus/Grafana
  when configured for the target cluster) are not yet automated in `collect.py`.
  If Buildkite metrics are available in a session, compare pod CPU throttling
  and working-set memory against the same sizing rules before changing
  `BUILDKITE_RC_*` tier assignments.

## Reusing this skill in another repo (e.g. `skjs`)

Following the same symlink pattern as `merge-bot`, a sibling repo next to a
`skip` checkout can reuse this skill verbatim without copying it:

```bash
mkdir -p .vibe/skills/ci-sizing
ln -s ../../../../skip/.vibe/skills/ci-sizing/SKILL.md \
  .vibe/skills/ci-sizing/SKILL.md
```

`collect.py` auto-detects the repo's git remote (`gh/SkipLabs/skjs`), workflow
names, and `.circleci/config.yml` executors/jobs/aliases automatically.

## Reference

- `references/sizing-guide.md` — resource-class catalog math, sizing thresholds,
  parallelization checklist, Skip/skjs invariants, and Buildkite notes.
- `scripts/collect.py` — CircleCI v1.1/v2/v3 + `incremental_profile.py`
  collector (`--help`, `--catalog`, `--selftest`).
- `scripts/analyze.py` — offline config parser, timeseries/artifact summarizer,
  DAG critical-path analyzer, and signal engine.

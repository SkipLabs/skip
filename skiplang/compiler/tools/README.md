# Incremental backend checks

Build a compiler and its matching standard library first (`make STAGE=1` in
`skiplang/compiler`). From that directory, run the Python regression suite with:

```sh
python3 tools/incremental_profile.py run \
  --root /tmp/skip-backend-checks --label backend-tests \
  -- python3 tools/run_backend_tests.py \
  --compiler stage1/bin/skc \
  --sysroot stage1/target/host/release/deps \
  --legacy-compiler stage0/bin/skc \
  --scratch /tmp/skip-backend-checks/tmp
```

Use a new label for each run. The monitor refuses to overwrite existing evidence,
checks available space every ten seconds, and terminates the process group if it
exceeds 100 GiB of scratch space, 48 GiB of summed RSS, or its timeout. It reserves
64 GiB of free disk space. Set lower limits for a smaller machine. The fixtures
delete their temporary caches when they finish; the monitor retains the command
log, resource samples and result summary under `runs/<label>/`.

The compiler CI jobs use a 14 GiB RSS guard within their 16 GB allocation. The
`compiler` job monitors the stage1 build and `compiler-tests` the language
suite, preserving the logs as artifacts so resource-limit failures identify the
command that exceeded them.

## Sharding in CI

Buildkite's `backend-regressions` job splits the test modules across
`parallelism` containers. The count is the `shards` field of that job in
`.buildkite/generate_pipeline.py` (`backend-regressions` `shards`) (default 2);
change it only there. Each container runs
`run_backend_tests.py --shard "$BUILDKITE_PARALLEL_JOB/$BUILDKITE_PARALLEL_JOB_COUNT"`
with `--jobs 16` and a 20 GiB RSS guard, and stores its evidence under
`.buildkite-artifacts/backend-regressions/regressions-<index>/`.

`--shard INDEX/TOTAL` assigns modules longest first to the least-loaded shard,
using the `EXPECTED_SECONDS` table in `run_backend_tests.py`. The split is
deterministic and every module runs in exactly one shard. Within a shard,
modules above `MIN_SPLIT_SECONDS` fan out to individual `unittest` test methods
(classes defining `setUpClass` / `tearDownClass` stay intact) across `--jobs`
workers, each with its own `TMPDIR`, so a shard's wall time is bounded by its
slowest individual test (~40–60 s) rather than its slowest whole module (~305 s).
`test_reactive_backend` and `test_reactive_backend_opt` likewise partition
`tests/reactive/codegen/run.sh` into balanced fixture and CLI batches using
`run.sh --list` and `REACTIVE_TESTS` (verified against drift by
`test_run_backend_tests.py`). A module missing from the table, such as a new
test file, still runs: it is weighted as a median module and the shard's log
names it. To refresh the table, copy the summed per-module times from the
"Modules by elapsed time" block at the end of each shard's `command.log`
artifact.

The runner supplies compiler wrappers with explicit library paths for all
executable tests. Individual modules can also be run with `python3 -m unittest`;
their docstrings name the required environment variables. Running discovery
without those variables exercises only the harness tests and **skips compiler
regressions**. It is not a substitute for the command above.

The suite checks emitted executable output after edits, deletions, restoration,
policy changes and failed updates. It also checks invalidation boundaries,
archive compatibility, vtables, closures, class-family transactions, variance
indexing, optimizer projections, native artifact workers and bounded retention.
Each test selects its own optional compiler policies. The runner does not enable
an experimental optimization globally.

The ordinary compiler language suite remains `skargo test`. Use the repository's
`bin/run-sktest.sh` wrapper in CI to preserve failed-suite reruns and JUnit output.
Standalone native and Wasm runtime checks are documented in
[`../../prelude/runtime/tests/README.md`](../../prelude/runtime/tests/README.md).

# Measurements

`skargo check --release` keeps incremental frontend databases, including for
dependencies. `skargo build --release` uses `skc --one-shot` and leaves those
databases alone. Artifact fingerprints still skip unchanged builds. Release
native builds also separate vtable data from the LLVM function module to avoid
LLVM's large, densely connected reference graph.

The one-shot compiler hands explicit state between disposable phases: archive
decoding, type checking, archive writing or outer IR, specialization, IR
assembly, optimization, lowering, LLVM graph construction, emission and linking.
It releases the graph before invoking the native toolchain. Region checkpoints
mark live pages, free dead pages, and evacuate sparse survivors one page at a
time; dense pages stay in place. A compact forwarding table lets evacuation
free old pages before fixing references, avoiding a second complete live graph.
Archive escaping scratch is reclaimed separately for each source.

Direct `skc --release` invocations retain their existing behavior. Use
`--one-shot` explicitly for the disposable pipeline; it rejects `--init`,
`--data` and `--batch`. `--check` takes precedence and stays incremental.
The `test_release_pipeline` backend module checks code generation, archive
environment preservation, errors, linking, and region lifetimes. Skargo's
incremental integration tests cover checks interleaved with release builds.

Measure a fresh target directory, and include native compiler/linker children
in the peak RSS. A run terminated by a memory guard establishes a lower bound,
not a completed build's peak. `SKSTORE_PROFILE=1` includes `region_collect`
spans so collection time is separate from phase work.

`incremental_profile.py` and `incremental_profile_wrap.c` record phase intervals,
native compiler invocations, memory and disk use. Clang and linking are separate
from Skip compiler phases. For parallel Clang, report wall-clock coverage and
the sum of invocation times separately; their sum is not update latency.

`create_incremental_fixture.py`, `replay_incremental_fixture.py`,
`replay_incremental_branch.py` and `replay_incremental_corpus.py` exercise fixed
edit sequences. `llvm_artifact_diff.py` compares emitted artifacts.
`persistent_census.c` inspects retained state using the exact host executable,
whose GNU build-id must match the cache header. Never reopen a cache with an
incompatible host or bypass its format and constant-identity guards.

Keep raw caches and compiler binaries outside the checkout. Export bounded
summaries, toolchain/source identities and correctness results before deleting
an experiment's caches. The original exploratory records are retained on the
[`codex/incremental-backend-progress-20261103` backup branch](https://github.com/SkipLabs/skip/tree/c480092af62bdcb92ee502c30f9f81ba9b39e496/skiplang/docs/experiments).

## Differential IR verification harness (issue #91)

`ir_verification.py` is the normalizing oracle + T1/T2 comparator suite for
the libLLVM migration: both sides go through parse->print with the same
pinned LLVM tools (`llvm-as` | `llvm-dis` over stdin pipes, so `ModuleID` /
`source_filename` stay path-independent) plus quote-aware sequential metadata
renumbering; `llvm-as` verifies on parse. The oracle is idempotent on real skc
output. T1 comparators: `opt -passes=verify` on each raw side, identical
symbol sets (name, linkage, type), per-function opcode histograms. T2:
bounded normalized per-function textual diff. Unlike
`llvm_artifact_diff.py` (byte-exact, no normalization), this harness
normalizes before comparing. No libLLVM Skip bindings exist (#93), so the
oracle shells out to the pinned LLVM tools; locate them with `LLVM_BIN`,
PATH, or `/usr/lib/llvm-20/bin` (same order as `tests/reactive/codegen/run.sh`).

`test_ir_verification.py` runs in the `backend-regressions` CI job via
`run_backend_tests.py` discovery: pure comparator/oracle tests (including a
negative test proving an injected one-instruction change is caught), skc-gated
tests of the hidden `--backend={text,llvm,both}` selector, and the CI corpus
— every `tests/Native/*.sk` compiled twice with `--backend=text` asserting
byte-identical normalized output, plus a bounded generated scale program as
the proxy for the issue's "one skc self-build" item (a full self-build twice
would add tens of minutes to the critical path). The corpus is split into
`CORPUS_BATCH_COUNT` round-robin batch methods (one per method, attached via
`_attach_corpus_batches`) so discovery fans it across the runner's `--jobs`
workers instead of serializing it in a single method; within a batch files
compile serially. Corpus bound: `SKC_IR_CORPUS_LIMIT` (default 0 = all
files). Set `SKC_IR_SAMPLE=<file.ll>` locally to also prove oracle
idempotence on a real skc-generated module.

# Skip Reproducible Benchmarks

Fine-grained, reproducible benchmarks for reproducing numbers cited on PRs
(October 2026 onward) and catching performance, memory, binary-size, and
codegen regressions before merging.

Benchmarks are **not run on CI** (no `Skargo.toml` is tracked under
`benchmarks/`; `make check-sh` / `fast-checks` only runs fast stdlib catalog
and harness checks: `benchmarks/run.py list`, `benchmarks/test_harness.py`, and
`bin/ci_benchmarks.py selftest`). They are designed so any contributor can find
and run the exact subset relevant to a diff in seconds, either as saved
before/after JSON snapshots or via counterbalanced interleaved A/B runs.

## Quick start

```bash
# 1. Discover benchmarks for your current branch diff (vs origin/main)
./benchmarks/run.py for-diff

# 2. Run only the benchmarks matching your current diff
./benchmarks/run.py run --for-diff --markdown

# 3. Interleaved A/B comparison against a base ref (PR-ready Markdown table with 95% CI & Mann-Whitney U)
./benchmarks/run.py ab --base origin/main --for-diff --markdown
./benchmarks/run.py ab --base origin/main --ab-build-stage1 compiler/skc-check-skargo --markdown

# 4. Save a baseline, make edits, then compare
./benchmarks/run.py run --suite runtime-obstack --save /tmp/before.json
# ... edit code ...
./benchmarks/run.py run --suite runtime-obstack --save /tmp/after.json
./benchmarks/run.py compare /tmp/before.json /tmp/after.json --min-effect 2.0 --markdown

# 5. Bisect a regression across commits
./benchmarks/run.py bisect --good <good-sha> --bad HEAD runtime-gc/minor-evac-dag --metric us_per_gc --threshold 10

# 6. Find benchmarks by changed file path, PR number, suite, or keyword
./benchmarks/run.py list --path skiplang/prelude/runtime/gc_heap.c
./benchmarks/run.py list --pr 2081
./benchmarks/run.py list --suite skstore
./benchmarks/run.py list --search vtable

# 7. Run harness unit tests
python3 benchmarks/test_harness.py -v
```

### Useful flags

| Flag | Purpose |
| --- | --- |
| `--runs N` / `--warmup W` | Timed iterations (default `5`) and warmup iterations (default `1`) |
| `--quick` | Fast smoke run (`1` timed run, `0` warmups, reduced inner iterations) |
| `--opt-level O0\|O2\|O3` | Clang optimization level for C/Wasm runtime benchmarks (default `O2`) |
| `--skip-mode default\|one-shot` | Compiler mode for `.sk` benchmarks (`default` = incremental reactive) |
| `--skcopt <flag>` | Extra flag forwarded to `skc` (repeatable, e.g. `--skcopt=--mcpu=native`) |
| `--toolchain <dir>` | Directory containing `skc`/`skargo`/`skfmt` (default: `stage1/bin`, `stage0/bin`, `PATH`) |
| `--base-toolchain <dir>` | Toolchain directory for baseline A in `ab` mode (compare two compiler stages) |
| `--ab-build-stage1` | Build & SHA-cache `stage1` toolchains (`benchmarks/.build/toolchains/<sha>`) for `ab` / `bisect` |
| `--rusage` | Capture per-round child `rusage` counters (user/sys ms, minor/major page faults, context switches) |
| `--perf-stat` | Capture Linux `perf stat` hardware counters (instructions, cycles, branches, misses) when `perf` is available |
| `--build-skdb-wasm` / `--build-skipruntime` | Auto-build `sql/ts` or `skipruntime-ts` when optional JS/Wasm benchmark artifacts are missing |
| `--markdown` | Print PR-ready GitHub-flavored Markdown tables |
| `--threshold <pct>` | Override regression/improvement percentage threshold |
| `--min-effect <pct>` | Minimum percent effect floor below which deltas are treated as noise (default `0.0`) |
| `--alpha <p>` | Significance level for Mann-Whitney U and bootstrap CI when `n >= 3` (default `0.05`) |
| `--ignore-metadata-warnings` | Suppress host/flag mismatch warnings in `compare` / `run --compare` |
| `--fail-on-regression` | Exit with code `2` if any metric regresses past threshold |
| `--include-heavy` | Include heavy macrobenchmarks (e.g. `compiler/skc-self-compile`) |

### Statistical rigor & metadata checks

- When both baseline and candidate have `>= 3` samples per metric, `compare` and `ab` compute a **two-sided Mann-Whitney U test** and a deterministic **bootstrap 95% CI** on the median percentage delta. Changes exceeding the threshold that are not statistically significant (`p >= alpha` or CI straddling `0%`) are reported as `noisy` instead of false-positive regressions.
- Every saved JSON captures host OS/arch/CPU, Linux CPU governor, clang/`skc` versions, git SHA/dirty state, and execution flags (`--opt-level`, `--skip-mode`, `--skcopt`, `--quick`). `compare` automatically warns when two files were collected under mismatched environments or flags.

### Prerequisites

- **C runtime suites** (`runtime-gc`, `runtime-obstack`, `runtime-graph`): Clang
  20 (or `CC=<clang>`). Compiled as **separate translation units** matching
  `libskip_runtime64.a` so cross-TU call costs reflect real builds.
- **Wasm runtime** (`runtime-graph/wasm-intern`): `wasm-ld` (LLVM 20) + `node`.
- **Skip / SKStore / Compiler suites** (`prelude`, `skstore`, `compiler`):
  built `skc` + `skargo` + `skfmt` (`mkdir -p skiplang/compiler/build && gmake -C skiplang/compiler STAGE=0` or `STAGE=1`, or installed in `PATH`).
- **SKDB Wasm OJS** (`skdb/wasm-ojs-*`): `cd sql/ts && npm run build` (gracefully
  skipped if not built yet).
- **Docker CI suite** (`docker/*`): Docker daemon + `docker buildx` + `jq`
  (gracefully skipped if Docker is unavailable). `docker/ci-image-sizes` and
  `docker/ci-rebuild-scenarios` are marked `heavy=True` (`--include-heavy` or
  explicit ID).

## Finding the right benchmark for your change

Use `./benchmarks/run.py for-diff` to auto-select benchmarks from `git diff`,
or consult the path lookup table below:

| Changed area / files | Suites & benchmarks | What is measured |
| --- | --- | --- |
| `skiplang/prelude/runtime/gc_heap.c` | `--suite runtime-gc`, `compiler/skfmt-repo` | Minor/major/parallel GC pause, evac, write barrier, `@gc` regions, obstack stack scan, pin/clear, `calloc`, worker transfer, RSS |
| `skiplang/prelude/runtime/obstack.c`, `copy.c` | `--suite runtime-obstack` | Small alloc latency & **memory footprint / page count**, warm page pool churn, `sk_get_obstack_idx` (64 & 512 pages), `SKIP_copy_with_pages` multi-page throughput |
| `skiplang/prelude/runtime/{intern,free,native_eq,hash,xxhash64,xxh3,blake3,palloc,string}.c`, `ryu/` | `--suite runtime-graph` | `SKIP_intern_shared` (native & Wasm32), `sk_free_root`, `SKIP_isEq` (strings, sparse graph, 20-level diamond DAG), 64/128-bit hashes, Ryu `toFloat`/`toString`, `palloc` compaction & dedup bytes |
| `skiplang/prelude/preamble/preamble{64,32}.ll` | `runtime-obstack/alloc-small-*`, `prelude/string-*`, `compiler/wasm-lto-size-and-time` | Inline alloc/string fast paths, Wasm LTO binary size |
| `skiplang/prelude/src/{core,stdlib}/` | `--suite prelude` | `String.byteSize`/`getByte`/`==`, `Sequence::join`, `Array` fills & `mapToArray`, `Float.negate`, `UnorderedMap` high-bit hashing, `SortedSet`/`SortedMap` zero-alloc no-op, `Persistent.RadixTreeVector`, `Iterator` pipelines |
| `skiplang/skbigint/`, `skiplang/skjson/` | `prelude/skbigint-arith`, `prelude/skjson-parse-encode` | BigInt mul/divMod/decimal + RSS, `CJFields::create` + decode/encode |
| `skiplang/prelude/src/skstore/` | `--suite skstore` | `EagerDir` batched point-read init + RSS, `FixedDir` lookups & unchanged writes, `FixpointDir` cold + incremental waves, `MHandle` vs `LHandle`, `TLazyDir` churn, `parallelMap` |
| `skiplang/compiler/src/backend/{CSE,Inline,Emit}.sk` | `prelude/array-bounds-loop`, `prelude/int-conversions`, `prelude/float-negate`, `prelude/string-*`, `compiler/skc-vtable-and-ir-metrics` | Loop runtime + deterministic `throwOutOfBounds` counts in IR |
| `skiplang/compiler/src/backend/{Specialize,Hierarchy,Emit}.sk`, `src/frontend/skip{Naming,Typing,MakeOuterIst}.sk`, `Iterator.sk` | `compiler/skc-vtable-and-ir-metrics`, `compiler/static-never-audit`, `compiler/skc-package-ir-and-size`, `prelude/iterator-pipeline`, `prelude/closure-eta-wrapper`, `compiler/skc-self-compile` | Deterministic LLVM IR size/lines, monomorphized/`noreturn`/`::Closure` defines, `@sk.vtable.*` size, total & `Iterator` vtable slots, eta-reduction wrapper overhead, static `never` adoption, multi-package binary/Wasm sizes |
| `skiplang/compiler/src/{driver,backend,frontend,format,declbuild}/` | `compiler/skc-compile-skargo-*`, `compiler/skc-check-skargo`, `compiler/wasm-lto-size-and-time`, `compiler/skc-self-compile`, `compiler/skfmt-repo` | Cold vs 1-line incremental wall time, peak RSS, `state.db` size, binary/Wasm size, `SK_GC_STATS` breakdown |
| `skiplang/skargo/src/`, `skiplang/compiler/Makefile`, `bin/bump_bootstrap.sh` | `compiler/skargo-shared-target-dir`, `compiler/skargo-no-link` | Shared `--target-dir` build-script reuse (`cli` → `prelude` → `cli`), `--no-thinlto` & `--no-link` (`--emit=llvm-ir-units`) IR-only wall-time savings |
| `sql/src/`, `sql/ts/src/skdb_skdb.ts` | `--suite skdb` | Wasm OJS `FLOAT` (raw f64) & `INT64` (raw i64) row marshalling, native bulk insert + `GROUP BY` + reactive view + RSS |
| `Dockerfile`, `skiplang/Dockerfile`, `sql/**/Dockerfile`, `docker-bake.hcl`, `.dockerignore`, `bin/apt-install.sh`, `bin/ci_docker_publish.sh` | `docker/ci-context-size`, `docker/ci-image-sizes`, `docker/ci-rebuild-scenarios` | Effective BuildKit context size (`.dockerignore`), content & unpacked sizes across all 5 CI images, warm incremental rebuild wall times (`prelude`, `sql`, `init-sql`, `server-dev`) |

## Suites & PR coverage index (October 2026 onward)

Every benchmark carries its PR numbers (`./benchmarks/run.py list --pr <N>`).

| PR(s) | Topic | Benchmark ID(s) | Key Metrics |
| --- | --- | --- | --- |
| #1287, #1288, #1714 | Ryu `String.toFloat` & `Float.toString` | `runtime-graph/float-parse-format`, `runtime-graph/ryu-detail`, `skdb/wasm-ojs-float` | `to_float_ns`, `to_string_ns`, `{s2d,d2s}_{common,int,subnormal,sci}_ns`, `s2d_long_ns` |
| #1585 | SKStore dependency storage overhead | `skstore/eager-init-point-reads`, `compiler/skc-self-compile` | `peak_rss_mb`, `init_*_ms` |
| #1684 | Skip page alloc on empty obstack region | `runtime-obstack/page-churn` | `us_per_cycle`, `peak_rss_mb` |
| #1703, #1707, #1715 | Compact source lookups, `mapToArray`, `toArray` | `skstore/fixed-source-lookups`, `prelude/array-fill-uninit` | `lookup_ms`, `unchanged_write_ms`, `peak_rss_mb` |
| #1716, #1719 | Single-pass `Sequence::join` + `llvm.memcpy` | `prelude/sequence-join` | `vector_join_ms`, `array_join_ms` |
| #1720, #1722 | SKDB Wasm OJS raw `f64` & `i64` marshalling | `skdb/wasm-ojs-float`, `skdb/wasm-ojs-int64` | `select_float_ms`, `select_int64_ms`, `us_per_row` |
| #1730, #2060 | Bounds-check elimination & boolean branch folding | `prelude/array-bounds-loop`, `compiler/skc-vtable-and-ir-metrics` | `range_loop_ms`, `signed_guard_ms`, `throw_oob_calls` |
| #1731, #1740 | Pure-Skip `skbigint` (31-bit `UInt32` limbs) | `prelude/skbigint-arith`, `compiler/wasm-lto-size-and-time` | `mul_ms`, `divmod_ms`, `decimal_roundtrip_ms`, `peak_rss_mb`, `rel_wasm_kb` |
| #1764 | `MHandle` memoizing lazy handle | `skstore/mhandle-unchanged` | `mhandle_update_ms` vs `lhandle_update_ms` |
| #1766, #1776 | Zero-alloc no-op `SortedSet#set` / `SortedMap#setWith` | `prelude/sorted-noop-set` | `sorted_set_noop_ms`, `sorted_map_noop_ms`, `phys_eq_preserved`, `peak_rss_mb` |
| #1848, #1851, #1879, #1932 | Rapidhash, XXHash64, XXH3-128, Blake3-128, `hash128` | `runtime-graph/hash-string`, `runtime-graph/hash-graph` | `ns/op` across 28 B / 1 KB strings & 64-node graphs |
| #1849, #1850 | `Map` `finalizeHash` high-bit mixing, `Hashable.combine` | `prelude/hashable-map-highbits` | `map_highbits_ms`, `hash_combine_ms` |
| #1866, #1867, #1868 | Intrinsics: `Float.negate`, `String.byteSize`, `String.getByte` | `prelude/float-negate`, `prelude/string-bytesize`, `prelude/string-getbyte` | `time_ms`, `ns_per_op`, `getbyte_ms`, `utf8_iter_ms` |
| #1890 | Integer & 128-bit conversion peepholes | `prelude/int-conversions` | `time_ms`, `ns_per_op` |
| #1912, #1918 | Wasm32 cross-language LTO (`wasm-ld`) & `allocsize(0)` | `compiler/wasm-lto-size-and-time` | `dev_wall_s`, `dev_wasm_kb`, `rel_wall_s`, `rel_wasm_kb` |
| #1969, #2098 | `palloc` compaction, `msync` range, noscan leaf dedup | `runtime-graph/palloc-compact` | `compact_ms`, `noop_check_us`, `live_after_mb`, `punched_mb` |
| #1979, #2010 | `never` bottom type adoption & `@no_return` removal | `compiler/skc-vtable-and-ir-metrics`, `compiler/static-never-audit`, `compiler/skc-package-ir-and-size` | `defined_fns`, `generic_defined_fns`, `noreturn_defined_fns`, `ir_lines`, `*_binary_kb`, `no_return_annotations`, `unbound_generic_diverging` |
| #1980 | `skjson` redundant key sort removal | `prelude/skjson-parse-encode` | `cjfields_create_ms`, `decode_encode_ms` |
| #1988 | Batched `EagerDir` dependency reads | `skstore/eager-init-point-reads`, `compiler/skc-check-skargo` | `init_1m_5r_ms`, `init_3m_16r_ms`, `cold_rss_mb` |
| #1992, #2084 | `skargo` build-script fingerprint & cdylib dedup | `compiler/skargo-shared-target-dir` | `cold_cli_s`, `prelude_root_s`, `rebuild_cli_s` |
| #1993 | `ConcatIterator` replacing generator | `prelude/iterator-pipeline` | `time_ms` |
| #2008, #2017, #2021 | Reactive incremental backend, `--one-shot`, peak RSS & `FixpointDir` linear cold builds | `compiler/skc-compile-skargo-{dev,release}`, `skstore/fixpoint-cold-and-inc`, `compiler/skc-self-compile` | `cold_wall_s`, `edit_wall_s`, `cold_rss_mb`, `state_db_mb`, `binary_kb` |
| #2035, #2036, #2045, #2057, #2066, #2070, #2081, #2089, #2092, #2093 | Hybrid generational Immix GC: minor/major/parallel GC, write barrier, `@gc` regions, obstack-region scan, pins, `calloc`, worker transfer, thread/block pools | `--suite runtime-gc`, `runtime-graph/wasm-intern`, `compiler/skfmt-repo`, `skstore/parallel-map`, `skdb/native-query-and-insert` | `time_ms`, `ns/op`, `ms/gc`, `gc_minor_ms`, `gc_major_ms`, `peak_rss_mb`, `intern_*_ms` |
| #2040, #2048 | Base-class & unoverridden `overridable` devirtualization | `compiler/skc-vtable-and-ir-metrics`, `prelude/iterator-pipeline`, `compiler/skc-self-compile` | `ir_mb`, `vtables_kb`, `defined_fns`, `vtable_slots`, `iterator_vtable_slots`, `iterator_map_fns` |
| #2087 | `TLazyDir.evictKeys` & lazy churn | `skstore/lazy-evict-keys`, `skstore/lazy-update-churn` | `evict_dead_ms`, `unevicted_update_ms`, `post_evict_update_ms`, `evict_chain_ms`, `cold_reads_ms`, `update_churn_ms`, `peak_rss_mb` |
| #2090 | `Persistent.RadixTreeVector` `copyNode` & `values()` | `prelude/radix-tree-vector` | `push_ms`, `set_ms`, `clone_tail_set_ms`, `pop_ms`, `values_iter_ms`, `values_iter_ns_per_elem`, `values_count` |
| #2091 | Obstack small-alloc footprint, iterative `sk_get_obstack_idx`, `SKIP_copy_with_pages` | `--suite runtime-obstack` | `ns_per_op`, `footprint_mb`, `page_count`, `mobjs_s` |
| #2096 | C runtime graph walkers (`copy`/`intern`/`free`/`native_eq`/`hash`) & SKStore env caching | `--suite runtime-graph`, `runtime-obstack/copy-*`, `skstore/lazy-update-churn` | `ns/op`, `time_us` (diamond DAG O(N)), `update_churn_ms` |
| #2099 | `SKIP64` obstack warm page pool, inline alloc & string fast paths | `runtime-obstack/page-churn`, `runtime-obstack/alloc-small-*`, `prelude/string-*` | `us_per_cycle`, `ns_per_op`, `time_ms` |
| #2101 | Reactive codegen optimizations (uninit arrays, alloc coalescing, `--mcpu`) | `prelude/array-fill-uninit`, `compiler/skc-vtable-and-ir-metrics` | `time_ms`, `peak_rss_mb`, `ir_mb` |
| #181 | OuterIst eta-reduction & implicit `(-> never)` function value coercion | `prelude/closure-eta-wrapper`, `compiler/skc-vtable-and-ir-metrics`, `compiler/skc-package-ir-and-size` | `wrapper_ms`, `direct_ms`, `wrapper_to_direct_ratio`, `closure_defined_fns`, `*_closure_fns` |
| #2094, #2121 | `docker-publish` build, caching, slim CI images & `skdb-builder` efficiency | `docker/ci-context-size`, `docker/ci-image-sizes`, `docker/ci-rebuild-scenarios` | `context_mib`, `total_content_mb`, `total_unpacked_mb`, `*_wall_s` |
| #2103 | `@tagged_int` 1-word tagged immediate classes (63-bit single & 61-bit 4-variant) | `prelude/tagged-int` | `{boxed,tagged}_{single,multi}_{alloc,match,vcall}_ms`, `{boxed,tagged}_multi_{mixed,random}_match_ms`, `{boxed,tagged}_multi_map_ms`, `{boxed,tagged}_{native_eq,region_copy,gc_pause}_ms`, `{boxed,tagged}_{peak_rss,gc_peak_live}_mb`, `{boxed,tagged}_gc_evac_objs` |
| #154 | Narrow `KTaggedInt` (`i8`/`i16`/`i32` + integer `Option` sentinels), explicit `@tagged_int("N")` bounds, closed all-tagged base dispatch, and `!range` load metadata | `prelude/tagged-int-narrow`, `prelude/tagged-int-workloads` | `{boxed,tagged64,narrow}_{opt_array,pair_opt}_{alloc,scan}_ms`, `{boxed,tagged64,narrow}_closed_{match,vcall}_ms`, `{boxed,tagged64,narrow}_{ast_{build,eval,rewrite},token_{lex,scan},skstore_{cold,incr,lookup}}_ms`, `{boxed,tagged64,narrow}_{peak_rss,gc_peak_live}_mb` |

## Adding a new benchmark

1. Add a microbenchmark case to the closest driver under `benchmarks/{runtime,prelude,skstore,skdb}/` (or a new driver file) that prints one or more `METRIC {"name":...,"value":...,"unit":...,"better":"lower"|"higher"|"info","regression_pct":5.0}` lines.
2. Register a `BenchmarkDef` in the matching `benchmarks/lib/suite_*.py` module with accurate `source_paths` globs (so `for-diff` discovers it) and `prs` numbers.
3. Verify with `./benchmarks/run.py run <your-bench-id> --quick` and `./benchmarks/run.py ab --base origin/main <your-bench-id>`.
4. Never commit a `Skargo.toml` under `benchmarks/` (the runner generates scratch manifests under `benchmarks/.build/`, keeping CI unaffected).
5. Adding or editing a benchmark workload (`suite_*.py`, `*.c`, `*.sk`, `*.mjs`) does **not** require unit tests — verify locally with `--quick` (or apply the `run-benchmarks` PR label). Changes to harness plumbing (`benchmarks/lib/{bench_harness,catalog}.py`, `benchmarks/run.py`, `bin/ci_benchmarks.py`) should keep `benchmarks/test_harness.py` / `bin/ci_benchmarks.py selftest` up to date.

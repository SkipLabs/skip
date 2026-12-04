# Specialization reproducers and measurements

Supporting material for
[`src/reactive/SPECIALIZATION.md`](../../../src/reactive/SPECIALIZATION.md).
Not wired into any test runner yet.

The programs use the `.sk.in` extension on purpose: skargo compiles every
`tests/**/*.sk` into the test binary, and two of them make the current
specializer loop forever.

## Programs

| File | Case | Current `skc` |
|---|---|---|
| `ok.sk.in` | `depth<T>` calls itself with the same `T` | compiles (3 s) |
| `chain.sk.in` | Finite chain `d0<T> -> d1<Array<T>> -> d2<Array<Array<T>>>` | compiles (specialization 55 ms) |
| `poly_fun.sk.in` | `depth<T>` calls `depth<Array<T>>` | **never ends** in `release/specialize` |
| `poly_class.sk.in` | `Nest<T>` with child `Deeper(inner: Nest<Array<T>>)` | **never ends** in `release/specialize` |

Reproduce (always with a timeout):

```sh
SYS=skiplang/compiler/stage1/target/host/release/deps
cp poly_fun.sk.in /tmp/poly_fun.sk
SKC_TIME_PHASES=1 timeout 120 skiplang/compiler/stage1/bin/skc \
  --sysroot $SYS --one-shot --stop-after-specialization -O0 \
  --export-function-as main=skip_main -o /tmp/poly_fun.bin /tmp/poly_fun.sk
```

Expected target behavior: `ok` and `chain` compile; `poly_fun` and
`poly_class` fail with a compile error showing the instantiation cycle.

## Measurement scripts

All three read files produced by the current compiler on `skargo` (see
SPECIALIZATION.md section 3).

| Script | Input | Output |
|---|---|---|
| `measure/instantiations.py` | `FUNCTION_IR:` lines extracted from a `--debug-skstore` log | instantiations, callables, ratio, histogram, top callables |
| `measure/type_args.py` | same | share of instantiations whose type arguments are reference types only |
| `measure/identical_bodies.py` | one or more `.ll` files (`--emit llvm-ir`) | functions still identical once callee names are ignored (upper bound) |

How the inputs were produced (from `skiplang/skargo`, with
`SKARGO_PKG_NAME`, `SKARGO_PKG_VERSION`, `GIT_COMMIT_HASH` and
`SKARGO_MANIFEST_DIR` set, and the `toml`, `cli`, `semver` sklibs of
`stage1/target/host/release/deps` passed with `-l name=path -L deps`):

```sh
# FUNCTION_IR traces: the raw log is about 6 GB, extract and delete it
skc --sysroot $SYS --debug-skstore --init /tmp/m/state.db -O0 $LIBS \
  --export-function-as Skargo.main=skip_main --emit llvm-ir -o /tmp/m/skargo \
  $(find src -name '*.sk' | sort) > /tmp/m/debug.log 2>&1
grep -a '^FUNCTION_IR: ' /tmp/m/debug.log | sed 's/ id=[0-9]*$//' > fir.txt

# .ll without skc optimizations, merge statistics printed by --debug
skc --sysroot $SYS --one-shot --debug -O0 --no-inline --no-ipa --no-dce \
  --no-peephole --no-control --no-regpromote $LIBS \
  --export-function-as Skargo.main=skip_main --emit llvm-ir -o noopt.ll ...

python3 measure/instantiations.py fir.txt
python3 measure/type_args.py fir.txt
python3 measure/identical_bodies.py noopt.ll
```

Notes:

- If the environment sets `LD_LIBRARY_PATH` to an older `libstdc++`, `skc`
  fails to start (`GLIBCXX_3.4.32 not found`); unset it.
- `skc -O<n>` only changes the clang optimization level: the emitted `.ll` is
  identical at `-O0` and `-O2`.

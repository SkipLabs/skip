# DWARF prototypes

Hand-written LLVM IR used to choose the DWARF encodings described in
[`src/reactive/DWARF.md`](../../../src/reactive/DWARF.md). They are not yet
wired into any test runner; they should become the first cases of
`tools/run_backend_tests.py`.

Each `.ll` defines `f`, called from `harness.c`, which lays out data like the
runtime does (`sk_array_t`, `sk_string_t`, class instance). Run
`./run.sh [OUT_DIR] [gdb|lldb|both]` to rebuild them at `-O0` and `-O2` and
print what each debugger shows.

## Files

| File | Content | Variables |
|---|---|---|
| `harness.c` | Calls `f(arr, str, 7, 1.5, obj)` with `Array<Int>` `{10, 20, 30}`, `String` `"hello"`, `Foo<Int>` `{x = 42, y = 2.5}` | |
| `valid_array_object.ll` | Array length as an artificial variable, `ArrayHeader<Int>` at `p - 16`, class `Foo<Int>` | `arr`, `arrh`, `__arr_len`, `obj` |
| `valid_array_object_fake_use.ll` | Same, plus `llvm.fake.use` on `arr` and `obj` before `ret` (what `-fextend-variable-liveness` emits) | same |
| `valid_fragments_only.ll` | Scalarized value class `Pair` in two fragments, nothing else | `p` |
| `valid_fragments_string_object.ll` | `Pair` fragments, `String` as a UTF-8 `Char` pointer, `Foo<Int>` | `p`, `s`, `obj` |
| `forbidden_dynamic_count_in_memory.ll` | Array with `DW_AT_count` computed from the object address, variable in memory (`#dbg_declare`); `String` as a UTF-8 pointer | `arr`, `s`, `arrh` |
| `forbidden_dynamic_count_in_register.ll` | Same forbidden array, variable in a register (`#dbg_value`); also `Pair`, `String` pointer, `Foo<Int>` | `arr`, `s`, `p`, `obj` |
| `forbidden_string_type_and_dynamic_count.ll` | Forbidden array plus `DW_TAG_string_type` | `arr`, `s`, `p`, `obj` |

## Observed results

LLVM 20.1.8, lldb 20, system gdb, aarch64 Linux. All files pass
`llvm-dwarfdump --verify`. Results below come from `run.sh` in both
debuggers.

| File | gdb `-O0` | lldb `-O0` |
|---|---|---|
| `valid_array_object` | `{10, 20, 30}`, `3`, `{x = 42, y = 2.5}`, `43` | same |
| `valid_array_object_fake_use` | same | same |
| `valid_fragments_only` | `{a = 7, b = 1.5}` | same |
| `valid_fragments_string_object` | `{a = 7, b = 1.5}`, `"hello"`, `{x = 42, y = 2.5}` | same (`u8"hello"`) |
| `forbidden_dynamic_count_in_memory` | `arr`: `Cannot access memory at address 0xfffffffffffffff4`; `s` correct | `arr`: `long[6]` of garbage, no error |
| `forbidden_dynamic_count_in_register` | **crash**: `Recursive internal problem.` | `arr`: `extracting data from value failed`; `p`, `s`, `*obj` correct |
| `forbidden_string_type_and_dynamic_count` | **crash**: `Recursive internal problem.` | `unhandled type tag DW_TAG_string_type`; `arr` and `s` fail |

| File | gdb `-O2` | lldb `-O2` |
|---|---|---|
| `valid_array_object` | `*arr = {10}` (**wrong**), `arrh->length`: `Cannot access memory at address 0x0`, `obj` optimized out | `*arr = {}`, `arrh` and `obj` optimized out |
| `valid_array_object_fake_use` | `*arr = {10, 20, 30}` (other lines not reported) | `{10, 20, 30}`, `3`, `{x = 42, y = 2.5}`, `43` |
| `valid_fragments_only` | `{a = 7, b = 1.5}` | same |
| `valid_fragments_string_object` | `{a = 7, b = 1.5}`, `"hello"`, `{x = 42, y = 2.5}` | same |
| `forbidden_dynamic_count_in_memory` | same as `-O0` | same as `-O0` |
| `forbidden_*_register`, `forbidden_string_*` | **crash** | same as `-O0` |

## What `-O2` showed

In `valid_array_object`, `f` never uses `arr` or `obj`. At `-O2`, `f` is two
instructions, and LLVM drops every location that is not a plain register:
`DBG_VALUE $noreg` for `arrh`, `__arr_len` and `obj` right after instruction
selection, while `arr` keeps `W0` then an entry value. So the derived
variables lose their location, but the array type still references
`__arr_len`:

- gdb then reads garbage for the bound and shows one element. **This is a
  wrong value, not "optimized out"**, the outcome DWARF.md forbids.
- lldb shows an empty array, which is at least not misleading.

As soon as the pointer is live (`valid_array_object_fake_use`, or any code
that actually uses `arr`), the derived variables get proper locations
(`DW_OP_breg0 W0-16`, `DW_OP_breg0 W0-12, DW_OP_deref_size 4`). With
`llvm.fake.use` both debuggers print `*arr = {10, 20, 30}` at `-O2`, and lldb
also shows the header, `Foo<Int>` and the expression. `llvm.fake.use` adds no
instruction here.

## Notes

- `run.sh` passes `settings set target.disable-aslr false` to lldb; without
  it, containers refuse `personality()`.
- `.ll` files name `t.sk` in directory `.`; `run.sh` creates an empty `t.sk`
  in the output directory so debuggers stop complaining about missing source.
- Build products go to the output directory (default `/tmp/skc-dwarf`), never
  into this source tree.

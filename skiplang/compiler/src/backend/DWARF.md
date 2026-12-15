# DWARF debug information for the Skip backend

Design notes for complete DWARF emission in the rewritten `skc` backend.
Status: **implemented in `src/reactive/Emit.sk` for native targets**
(parameters, locals, lexical blocks; see LOWERING.md, section 9, for the
encodings used). WebAssembly is not done.

## 1. Goal

Today `skc` emits line tables only. The goal is full debug information that
works in **both gdb and lldb**, on native targets and on WebAssembly, without
requiring debugger-side Python scripts for the common cases.

"Complete" means a user can, in either debugger:

- set breakpoints by file and line, including in inlined code;
- see a correct call stack with real function signatures;
- list and print parameters and local variables, including value classes that
  the optimizer scalarized;
- print objects of generic classes with their exact instantiation
  (`Foo<Int>`), their fields, `Array`, `String`, `Option`, tuples, closures;
- inspect coroutine (generator) state;
- evaluate simple expressions (`obj->x + 1`).

## 2. Current state

Emission lives in `../AsmOutput.sk` (`diFile`, `diSubprogram`,
`diRawLocation`, `diLocation`, around lines 1760-1960).

| Emitted today | Missing |
|---|---|
| `DICompileUnit` (`DW_LANG_C_plus_plus`, `emissionKind: LineTablesOnly`, DWARF 4) | `FullDebug` emission |
| `DIFile` | `DILocalVariable` and `#dbg_value` / `#dbg_declare`: no variable is visible |
| `DISubprogram` with an empty type (`!DISubroutineType(types: !{})`) | Real signatures |
| `DILocation`, including `inlinedAt` (already correct for inlining) | Any `DIType`: basic types, classes, pointers, arrays |

The hard part is not emitting metadata: **the IR carries no variables**.
`skipRenameLocals.sk` renames locals and scalarization splits value classes
into several SSA values, so source-level variable information is lost before
the backend starts.

## 3. Runtime memory layout (what DWARF must describe)

All offsets below must be generated from the runtime definitions, never
hard-coded. See section 7.

| Object | Definition | Layout relative to the object pointer `p` |
|---|---|---|
| Class instance | `sk_class_inst_t` (`prelude/runtime/runtime.h`) | vtable pointer at `p - ptrSize`, fields from `p` at the bit offsets in `SClass.layout` (`../Layout.sk`) |
| Array | `sk_array_t` | 64-bit: `[pad u32][length u32][vtable]` then data, so length at `p - 12`, header start at `p - 16`. 32-bit: `[length u32][vtable u32]`, length at `p - 8` |
| String | `sk_string_t` | 64-bit: `[hash u32][size u32]` then UTF-8 data, size at `p - 4`. 32-bit: size at `p - 8`. Data is NUL-terminated (`sk_string_alloc`) |
| GC type | `SKIP_gc_type_t`, vtable slot 1 | produced by `createGCType` (`../vtable.sk`) |
| Frozen bit | `kFrozenMask = 256` in the vtable address | see `vtableLogicalToPhysicalBitOffset` (`../vtable.sk`) |

Strings are told apart from other objects by bit 1 of the word at
`p - ptrSize` (`prelude/runtime/string.c`).

## 4. Validated encodings

Each encoding below was compiled with LLVM 20.1.8 (`llc`), linked against a
small C harness reproducing the runtime layout, checked with
`llvm-dwarfdump --verify`, and **run in gdb and lldb 20** on aarch64 Linux at
`-O0`.

| Skip construct | Encoding | gdb | lldb |
|---|---|---|---|
| Generic class `Foo<Int>` | One `DW_TAG_structure_type` per `SClass`, named with the specialized name, `DW_TAG_member` at layout offsets | OK `{x = 42, y = 2.5}` | OK |
| Scalarized value class | One `DILocalVariable` of the struct type, one `#dbg_value` per scalar with `DW_OP_LLVM_fragment` | OK `{a = 7, b = 1.5}` | OK |
| `String` | `DW_TAG_pointer_type` named `String` to a `Char` base type (`DW_ATE_UTF`, 8 bits) | OK `"hello"` | OK `u8"hello"` |
| `Array<T>` | Pointer to `T[]` whose `DISubrange(count:)` references an **artificial variable**; that variable gets a `#dbg_value` computed from the array pointer (see below) | OK `{10, 20, 30}` | OK |
| Array header | `ArrayHeader<T>` struct (`_pad`, `length`, `_vtable`, `data[]`) through an artificial pointer variable located at `p - 16` | OK `length = 3` | OK |
| Expressions | Same types | OK `obj->x + 1 = 43` | OK |

### Value class split into fragments

```llvm
  #dbg_value(i64 %a,    !p, !DIExpression(DW_OP_LLVM_fragment, 0, 64),  !loc)
  #dbg_value(double %b, !p, !DIExpression(DW_OP_LLVM_fragment, 64, 64), !loc)

!p    = !DILocalVariable(name: "p", scope: !fn, file: !f, line: 1, type: !Pair)
!Pair = !DICompositeType(tag: DW_TAG_structure_type, name: "Pair", size: 128,
                         elements: !{!a, !b})
```

The variable is reassembled even when its pieces live in an integer and a
floating-point register (`DW_OP_piece`).

### Array length as an artificial variable

The length is computed **by the debugger** from the array pointer. No
instruction is added to the program.

```llvm
  #dbg_value(ptr %arr, !arr, !DIExpression(), !loc)
  #dbg_value(ptr %arr, !len, !DIExpression(DW_OP_constu, 12, DW_OP_minus,
                                           DW_OP_deref_size, 4,
                                           DW_OP_stack_value), !loc)

!len = !DILocalVariable(name: "__arr_len", scope: !fn, file: !f, line: 1,
                        type: !Int, flags: DIFlagArtificial)
!sub = !DISubrange(count: !len)
!ty  = !DICompositeType(tag: DW_TAG_array_type, name: "Array<Int>",
                        baseType: !Int, elements: !{!sub})
!arr = !DILocalVariable(name: "arr", arg: 1, scope: !fn, file: !f, line: 1,
                        type: !ptr_to_ty)
```

Consequence: every variable of type `Array<T>` needs a companion artificial
length variable, and every `#dbg_value` of the array must be mirrored for its
length. This is the same scheme DWARF already uses for C variable-length
arrays.

**Optimized code caveat.** When the array pointer is dead (never used by the
code), LLVM at `-O2` drops the location of the length variable but keeps the
array type pointing at it. gdb then prints a **wrong** element count (`{10}`
instead of `{10, 20, 30}`); lldb prints `{}`. Two ways out:

- **validated**: keep the pointer alive for the debugger with
  `llvm.fake.use` (what clang's `-fextend-variable-liveness` emits). At `-O2`
  both gdb and lldb then print `{10, 20, 30}`, and the prototype gains no
  instruction. In real code it extends register pressure, so it belongs to a
  debug-friendly optimization level (`-Og`), not to release builds;
- **not prototyped**: emit the array type only where the length has a
  location, falling back to a pointer to the element type otherwise. This is
  what release builds need, since they must never show a wrong count.

## 5. Forbidden encodings

These are accepted by `llc` **and** by `llvm-dwarfdump --verify`, yet break in
real debuggers. The DWARF generator must reject them in code, not only by
convention.

| Encoding | gdb | lldb |
|---|---|---|
| `DW_TAG_array_type` with `DW_AT_data_location` and `DW_AT_count` computed from `DW_OP_push_object_address` | Variable in memory: `Cannot access memory at address 0xfffffffffffffff4` (object address taken as 0). Variable in a register: **gdb crashes** (`Recursive internal problem.`) | Wrong size, garbage elements, no error |
| `DW_TAG_string_type` with `DW_AT_string_length` | Not isolated (the crashing binary also contained the array above) | `unhandled type tag DW_TAG_string_type` |

The silent wrong size in lldb and the gdb crash are the reason the test suite
must run real debuggers (section 9).

## 6. Full coverage plan

| Area | DWARF content | Source in `skc` |
|---|---|---|
| Units | One `DW_TAG_compile_unit` per emitted module, `FullDebug`, DWARF 5. Language `DW_LANG_C99` until Skip has its own code (avoids C++-specific debugger behavior) | stable module partition |
| Lines | `DILocation` on every instruction, `inlinedAt` | exists |
| Functions | `DISubprogram` with real signature and `linkageName`; methods as members of their class | `FunPos`, `funType` |
| Parameters and locals | `DILocalVariable` (`arg:` for parameters), `DILexicalBlock` scopes | **new IR data**, section 7 |
| Basic types | `Int`, `Int8/16/32` (`DW_ATE_signed`), `Float` (`DW_ATE_float`), `Bool` (`DW_ATE_boolean`), `Char` (`DW_ATE_UTF`), `void` | `../types.sk` |
| Classes | `DW_TAG_structure_type` per `SClass`, members at `SClass.layout` offsets | `../Layout.sk` |
| Vtable | Artificial `_vtable` member at `-ptrSize`, frozen bit described | `../vtable.sk` |
| Inheritance | `DW_TAG_inheritance` for each supertype | `SClass.supertypes` |
| `children =` hierarchies | `DW_TAG_variant_part` discriminated by vtable | `SClass`, `TypeSwitch` |
| `Option` | Sentinel style (null, `ptr - 1`, ...) or flag style | `OptionStyle` (`../specialize.sk`) |
| Value classes | Struct type, fragments when scalarized | `scalarize` |
| Tuples | Struct `(i0, i1, ...)` | same |
| Closures | Struct of the captured environment plus a code pointer | lambda `SClass` |
| Coroutines | Locals described as fields of the state object: `DIExpression(DW_OP_deref, DW_OP_plus_uconst, off)`; `resumeState` exposed | `../coroutine.sk` |
| Globals and constants | `DIGlobalVariable` | `../const.sk` |
| Skip modules | `DW_TAG_namespace` | `module X;` |
| Dynamic type | Not expressible in DWARF for a non-C++ language; see section 8 | vtable to `SKIP_gc_type_t` |

## 7. Requirements on the rewritten backend

1. **Variables in the IR.** Add a `DebugValue(var, value, fragment)`
   instruction and `DebugVar` records (name, type, scope), created during
   OuterIst to IR conversion, before renaming and scalarization.
2. **Every pass preserves `DebugValue`**, checked by `../verify.sk`:
   - a `DebugValue` never keeps a value alive;
   - when DCE removes a value, the `DebugValue` becomes undefined (`poison`),
     it is not dropped;
   - inlining rewrites scopes and `inlinedAt`;
   - `regpromote`, scalarization and coroutine lowering rewrite locations.
3. **Types come from the same data as code generation.** `Layout`,
   `OptionStyle` and vtable layout are data consumed both by codegen and by
   the DWARF generator, so the two cannot diverge. Runtime offsets
   (`sk_array_t`, `sk_string_t`, vtable pointer) are derived from a single
   definition shared with the runtime. During prototyping, wrong offsets were
   accepted by `llc` and by the verifier and were only caught in a debugger.
4. **Incrementality.**
   - Each `DIType` is a pure function of its `SClass`, with a stable name;
     a module only contains the types it uses. Duplicates across modules are
     removed at link time with type units (`-fdebug-types-section`).
   - The IR keeps **symbolic positions** (`SourcePositions.Symbol`, already
     used by the optimizer) and resolves them only at emission. Adding a line
     at the top of a file re-emits the affected modules, without re-running
     specialization or optimization.
   - Large binaries can use split DWARF (`-gsplit-dwarf`, `llvm-dwp`).
5. **WebAssembly.** Same DWARF; `llc` writes it into wasm custom sections.
   Release wasm is linked with `-S` (see `getLinkArgs` in `../compile.sk`),
   which strips DWARF; `--debug` builds keep it. Browser side: Chrome DevTools
   with the C/C++ DevTools Support (DWARF) extension. No wasm-specific work in
   `skc`.

## 8. Beyond DWARF: dynamic types and pretty printing

DWARF alone covers most needs. Two optional layers, in order:

1. **Runtime debug functions**, callable from both debuggers without any
   script: `call sk_debug_print(x)` in gdb, `expr sk_debug_print(x)` in lldb.
   The runtime already knows the representation (name in `SKIP_gc_type_t` when
   `m_hasName`, `m_refMask`, string tagging). Requires a live process, not a
   core dump.
2. **Embedded formatters**, only if richer display is wanted (`Map`,
   `Vector`, automatic dynamic type): gdb auto-loads scripts from the
   `.debug_gdb_scripts` section (as Rust does); lldb has summary strings that
   need no Python. Such scripts should be **generated by `skc`** from the same
   tables as the DWARF, never maintained by hand.

A per-`SClass` type descriptor in the vtable (stable identity, specialized
name, instantiated supertypes) would serve the debuggers, a built-in
`instanceof` on generic types, and serialization at the same time.

## 9. Testing

| Check | Tool |
|---|---|
| Validity | `llvm-dwarfdump --verify` on every object in CI |
| Coverage | `llvm-dwarfdump --statistics`: share of variables with a location, bytes covered; CI threshold to catch regressions |
| Real behavior | Reference Skip programs run under `gdb -batch -ex ...` **and** `lldb -b -o ...`, output compared to an expected result **per debugger** |
| Optimized code | Same suite at `-O0` and `-O2`. At `-O2` a value may be "optimized out"; it must never be wrong, and the debugger must never crash |

Practical notes:

- Name test binaries by optimization level and check which one runs. A
  prototype binary silently overwritten by its `-O2` build once led to a wrong
  conclusion.
- At `-O2` the two debuggers display a lost array length differently: gdb
  shows one element (a wrong value), lldb none. Hence the per-debugger
  expectations, and the caveat in section 4.
- When gdb crashes, its output may contain binary data; filter it with
  `grep -a`.
- In containers, lldb needs `settings set target.disable-aslr false`
  (otherwise `personality set failed: Operation not permitted`); gdb only
  warns.
- gdb prints `.debug_names not created by gdb; ignoring` for LLVM-produced
  indexes. Harmless; for large binaries such as `skc`, add a gdb index
  (`gdb-add-index`).
- Agent tooling may deny running gdb by default because it is interactive;
  tests must always invoke it with `-batch`.

The hand-written prototypes used to validate sections 4 and 5 (`.ll` files, C
harness, `run.sh` driving both debuggers) live in
[`../../tests/reactive/dwarf/`](../../tests/reactive/dwarf/README.md). They
should become the first cases of `../../tools/run_backend_tests.py`.

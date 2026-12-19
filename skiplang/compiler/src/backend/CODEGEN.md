# Code generation in the new backend

Design of `Layout.sk` (classes) and `Emit.sk` (LLVM IR) in `src/backend`.
Nothing from the existing backend is reused (`src/Layout.sk`, `src/vtable.sk`,
`src/lower.sk`, `src/AsmOutput.sk`...). The only external contracts are the
C runtime (`prelude/runtime`) and its LLVM preamble
(`prelude/preamble/preamble64.ll`).

## 1. Runtime contract

| Contract | Where | Consequence for the generated code |
|---|---|---|
| `main` is in the runtime | `runtime64_specific.cpp` | Define `skip_main` (the exported Skip `main`) and `SKIP_initializeSkip` (runs the const initializers) |
| Allocation | `SKIP_Obstack_alloc(i64)`, `SKIP_Obstack_calloc(i64)` | Objects and arrays are allocated with their header |
| Object header | `sk_class_inst_t` | One word before the object: the vtable pointer |
| Array header | `sk_array_t` | `[pad u32][length u32][vtable]` before the data on 64 bits |
| String | `sk_string_t` | `[hash u32][size u32]` then UTF-8 bytes and a NUL; bit 1 of the hash set |
| GC type | `SKIP_gc_type_t`, `runtime.c` | Slot 1 (byte offset 8) of every vtable points to it |
| Exceptions | `SKIP_throw`, `@_ZTIN4skip13SkipExceptionE` | `landingpad ... catch` on the Skip type info; the Skip exception object is at byte 8 of the C++ exception |
| Natives | `@cpp_extern`, `@cpp_runtime` | Declared, called by symbol: the annotation's parameter, else `SKIP_` + mangled name |
| Constants | `sk_persist_consts`, `SKIP_intern` | Const values are interned before being stored in globals |

## 2. Classes (`Layout.sk`)

Computed per class met by the traversal, from its canonical type only:

| Kind | Layout |
|---|---|
| Concrete class | Scalarized fields (`ReactiveShapes`) in declaration order, each at the next offset aligned to its size, after the layout of the supertype with the most fields. Size rounded to 8 |
| Base class, trait | Same rule; used to read fields through a supertype |
| `Array<T>` | One element slot: pointers first, then by decreasing size |
| `String` | Runtime representation, no vtable |
| Value class | Same packing, used only by the debug info |

Every supertype's fields are checked to be at the same offset in the
subclass. Fields inherited from several unrelated supertypes (the existing
compiler's graph coloring) are rejected with a compile error rather than
miscompiled.

The GC mask (one bit per pointer-sized word holding a GC pointer) and the
sorted ancestor names come from the same data.

## 3. Runtime data of a concrete class (`Emit.sk`, class chunks)

```
vtable    = { ptr call, ptr gcType, ptr ancestors, i64 identityHash, [N x ptr] methods }
ancestors = { i64 n, [n x i64 nameHash] }                    sorted
gcType    = SKIP_gc_type_t { refsHint, kind, 0, hasName = 1, metaSize,
                             0, userByteSize, identityHash, refMask[],
                             identity }
```

The identity of a class at runtime is its generic class (`Array`, not
`Array<Int>`), or the full specialization for a closure class
(`ClassLayout.typeIdentity`), as in the existing backend
(`vtable.sk`, `createVTableBuilders`): `native_eq` and `SKIP_hash` compare
GC type pointers, so equal `Array<A>` and `Array<Base>` values must have
the same GC type. Its symbol is its contents (`sk.gctype.<identity>.<kind and
size>.<mask>`), `linkonce_odr` in the class unit: one GC type per identity
and shape, at every optimization level.

| Slot | Why |
|---|---|
| `call` (offset 0) | The runtime calls closures through it (`SKIP_etry`, `SKIP_call0`). The traversal always compiles `call` for a live closure class |
| `gcType` (offset 8) | Runtime contract (`get_gc_type`) |
| `ancestors` (offset 16) | Non-final type switches: `sk_backend_has_ancestor(obj, hash(class name))` |
| `identityHash` (offset 24) | Final type switches: `switch i64` on FNV-1a of the generic class name |
| `methods[slot]` (offset 32 + `slot*8`) | Virtual calls: single load at the selector's colored slot |

Selectors are `method<targs>`, assigned a slot index per connected component of
`(classes, selectors != "call")` (`computeVTableSlots`), published as one
SKStore row per selector (`emit/vtableSlots`): unrelated hierarchies are
colored independently and functions only depend on the selectors they call.

## 4. Functions (`Emit.sk`, function chunks)

- One chunk per function. It reads its own IR, the **signatures** of its
  callees (symbol, scalar types, kind) and the layouts of the classes it
  touches; never another body.
- Symbols: `sk.<FunId>` (quoted, structural); natives
  `SKIP_<mangled name>` or their annotation parameter; exports their
  exported name. Everything else is `internal`.
- Multiple results are an LLVM struct; `i1`/`i8`/`i16` parameters and
  results are `zeroext`, as the runtime expects.
- Intrinsics (`@intrinsic` natives) are expanded at the call site; an
  internal wrapper exists for method tables only.
- Constants: `<name>..computeConst` gets a global per scalar, a flag and
  `sk.constinit.<name>` (lazy, interns pointers). `SKIP_initializeSkip` calls
  every initializer and sets `@"sk.consts.initialized"`. Trivial
  computeConst bodies that evaluate purely to literals are folded directly at
  `GetConst` sites (`emit/constValues`); remaining `GetConst` reads guard the
  `sk.constinit` call with the shared `@"sk.consts.initialized"` flag.
- Exceptions: `invoke`, `landingpad ... catch @_ZTIN4skip13SkipExceptionE`,
  Skip exception at offset 8 of the C++ exception.
- Generators and async functions: an abort with a message, reported in the
  summary.

## 5. Text chunks and linking (`Text.sk`, `Link.sk`)

Chunks cannot number metadata globally. They use placeholders:
`PLocal(n)` for their own nodes (subprogram, variables, locations) and
`PShared(key)` for shared nodes (files, types), defined by a stable key.
The link phase groups the chunks by unit and builds one LLVM module per unit:
it concatenates the unit's chunks in key order, numbers their metadata,
removes declarations already in the preamble and adds the support functions.
Each module is compiled to an object, and the objects are linked by
`clang++` with the runtime archives. From -O2, the objects are ThinLTO
bitcode (`-flto=thin`): the link imports and inlines functions across
units, with a cache in `<output>.objs/thinlto-cache`, so that after an
edit only the units whose imports changed are optimized again. The link
optimizes at -O3 at least (`kThinLTOLinkLevel`): it decides the inlining
across units. Everything
but the final link runs in the SKStore graph (`ReactiveLink.graph`):

| Directory | Key | Content |
|---|---|---|
| `link/links` | chunk (`ChunkKey`: a class or a function) | Names only: defined and referenced symbols, root, constants, unit |
| `link/bySymbol` | symbol (`SID`) | Defining chunk's `ChunkLinks` |
| `link/kept-closure` | symbol (`LinkKeepKey`) | Incremental `SKStore.FixpointDir` of chunks reachable from exported roots |
| `link/kept` | unit | Kept symbol entries grouped by unit (1-to-1 reactive map from `kept-closure`) |
| `link/constInits` | constant name | Kept constant initializers for the support unit |
| `link/byUnit` | unit | The chunks of the unit |
| `link/texts` | unit | Module text and emission notes |
| `link/objects` | unit | Object path and revision (`parallelMap`: clang runs in the workers) |

An edit inside a body changes its chunk, not its names: `kept` is unchanged,
and only the text and object of the edited unit are computed again. The
configuration the units read (`link/config`: preamble, directory, clang
command) leaves out `--verbose`. Objects are external side effects: before
the update, a unit whose object is missing gets a new row in `link/refresh`,
which its compilation reads (as `AsmArtifacts.refreshArtifactInputs`). The
executable is linked again only when `link/objects` or the configuration
changed, or when it is missing.

| Unit | Chunks |
|---|---|
| A source file | The functions defined in it, generic instances included |
| `<classes-0>` .. `<classes-31>` | The tables of generic/builtin classes (GC type, methods, ancestors, vtable), sharded by class identity hash; non-generic classes live in their source file's unit so editing them never invalidates ThinLTO caches of unrelated modules |
| Support | `SKIP_initializeSkip`, builtins without a source file |

Every module repeats the preamble (its `define`s become `linkonce_odr`) and
the support code (`linkonce_odr hidden`). Symbols are `hidden`: visible to
the other objects of the executable only. Functions and class tables are
defined once and declared where used; string literals and objects without
fields are `linkonce_odr hidden`, copied in each module that uses them. Each
module has its own debug compile unit, with the shared nodes it uses.

At -O1 and above, every function and global gets its own section
(`-ffunction-sections -fdata-sections`) and the link uses lld with identical
code and data folding and section garbage collection (`--icf=all
--ignore-data-address-equality --gc-sections`), the counterpart of the
existing backend's `mergeIdenticalAsmDefs`. Functions are specialized per
type in both backends (the existing specializer gives each instantiation
one superposition), so many have the same code: one `Array::size` per
element type, 126 in skargo. On skargo at -O2, `.text` goes from 789 KB to
606 KB (388 KB with the existing backend). Copies stay distinct when they
refer to classes whose method tables differ (`Array<String>` has methods
`Array<Int>` does not), or to each other in a cycle: lld does not see two
copies equal when each refers to the other, `mergeIdenticalAsmDefs` does.
Not at -O0: folded functions share an address, which makes backtraces
misleading.

The modules live in `<output>.objs/` (`<unit>-<hash>.ll`, `.o`). The
compilations run on `parallelMap` threads (default `kCompileWorkers = 8` per
`skc` invocation to bound peak RSS on high-core hosts; override with
`SKC_COMPILE_WORKERS`, clamped to `1..64`). After an edit of
`main` in `tests/reactive/codegen/features` (`-O0`), only the module of the
edited file is assembled and compiled again (20 ms) and the link takes
40 ms: the edit takes 0.17 s in total (0.28 s when the 51 modules were
assembled outside the graph, 0.46 s with `--no-incremental-backend`).
`parallelMap` creates its threads on each call; a pool of threads may be
needed later. A cold build compiles every module: the
preamble and shared metadata repeated in 51 modules cost about 0.2 s more
than a single module, with four compilations in parallel.

## 6. DWARF

Follows [DWARF.md](DWARF.md):

| Item | Encoding |
|---|---|
| Unit | DWARF 5, `FullDebug`, `DW_LANG_C99`, one unit for now |
| Function | `DISubprogram` with linkage name and real signature |
| Line table | One `DILocation` per instruction, symbolic positions resolved at emission (`SourcePositions.Table::readSymbols`); code from another file goes through a `DILexicalBlockFile` |
| Scalar parameter | `DILocalVariable` + `#dbg_value` |
| Value class parameter | One variable of the struct type, one fragment per scalar |
| `Array<T>` parameter | Pointer to `T[]` with count = artificial variable computed from the pointer |
| Object parameter | Pointer to the laid out structure |
| `String` | Pointer to UTF-8 `char` |

Local variables of the source are not in the GIR (only parameters keep their
names): describing them needs the `DebugValue` instruction of DWARF.md,
section 7.

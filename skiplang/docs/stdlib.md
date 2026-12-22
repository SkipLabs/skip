# Skiplang Standard Library (`std`) Reference

Dense, source-verified reference for `std` (`skiplang/prelude/src/`) and first-party packages under `skiplang/`.

Companion docs:
- [language.md](language.md) — core language grammar, types, mutability, patterns, macros
- [modifiers-and-annotations.md](modifiers-and-annotations.md) — modifier & `@annotation` details
- [tooling-and-ffi.md](tooling-and-ffi.md) — `skargo`, `sktest`, `skfmt`, `skc`, C/Wasm FFI
- [SKStore.md](SKStore.md) — reactive directory store & incremental efficiency

---

## 1. Quick-Hit Gotchas

- **No `UMap` / `USet` in `std`**: the unordered hash collections are **`UnorderedMap`** and **`UnorderedSet`** (`UMap` is compiler-internal).
- **Never build an `Array` with `.append()` in a loop** (O(n²)): push into a `mutable Vector` and finish with `.collect(Array)` (or `.toArray()`).
- **`uses Orderable, Equality` conflicts on `==`**: both traits define `==`. Override `fun ==(other: MyClass): Bool` explicitly; `!=` is inherited from `Equality`.
- **`Hashable.hash()` is NOT `readonly`**: it requires an immutable receiver. Global `hash<T>(v: T): Int` (64-bit `SKIP_hash`) and `hash128<T>(v: T): UInt128` (128-bit `SKIP_hash128`) work on any value. For 128-bit byte/string hashing identical across `native64` and `wasm32`, use `XXH3` (fast non-cryptographic `XXH3_128bits`: `hash128String`, `combine128`) for internal identity or `Blake3` (cryptographic BLAKE3-128: `hash128String`, `combine128`) for untrusted external inputs and persisted content IDs. For full 256-bit cryptographic digests use `Sha256` (FIPS 180-4 SHA-256, pure Skip, identical across `native64`/`wasm32`: `hash(bytes)` → 32-byte digest, `hashHex(bytes)` / `hashString(str)` → 64 lowercase hex chars; `hashString` hashes the string's UTF-8 encoding).
- **`String` has no `[]` indexing**: `s.length()` is O(n) Unicode scalar count; byte size is `String.byteSize(s): UInt32` or `s.bytes().size()`. `toInt()`/`toFloat()` crash on invalid input — use `toIntOption()` / `toFloatOption()`.
- **Iterator consumption**: `.values()`/`.items()`/`.keys()` return a single-use `mutable Iterator`. Materialize with `.collect(Array)`, `.collect(Vector)`, `.collect(Map)`, `.collect(List)`, `.collect(SortedMap)`, or `.toArray()`.
- **`print_error(s)` already appends `\n`** (as does `print_error_ln(v)` for any `Show` value). Use `print_error_raw(s)` for no newline.
- **No `Regex` engine in `std`**: `RegexImplementation.sk` in prelude is empty; use the first-party `skregex` package (`module SKRegex`) instead.

---

## 2. Core Primitives & Language Types

### Primitives (`skiplang/prelude/src/core/primitives/`, `stdlib/int/`)

| Type | Kind & Traits | Key Methods & Notes |
| --- | --- | --- |
| `Void` (`void`) | `native value class` (`Orderable`, `Hashable`, `Show`) | Literal `void`; `toString()` -> `"void"`. |
| `Bool` | `native value class` (`Hashable`, `Orderable`, `Show`) | `!`, `==`, `!=`, `<`, `>`, `<=`, `>=`, `toString()`. |
| `Int` | 64-bit signed `native value class` (`Number`, `Integral`) | `Int::min`, `Int::max`; `/` & `%` throw `DivisionByZeroException`; bitwise: `and`, `or`, `xor`, `not`, `shl`, `shr`, `ushr`; unsigned compare: `ult`/`ugt`/`ule`/`uge`; `clz`, `ctz`, `popcount`, `toFloat()`, `toStringHex()`, `toStringBinary()`, `chr(): Char`. |
| `UInt64` | 64-bit unsigned `value class` (`Orderable`, `Show`, `Hashable`, `XXHashable`) | `UInt64::zero`, `UInt64::one`, `UInt64::min`, `UInt64::max`; `fromInt`/`truncate` (raw 64-bit), `create` (throws `InvalidIntegralCastError` on `< 0`), `fromString`/`fromStringOption`, `toInt()`, `toFloat()`. Wrapping `+`/`-`/`*`, unsigned `/` & `%` (throw `DivisionByZeroException`), unsigned comparisons, bitwise `and`/`or`/`xor`/`not`/`shl`/`shr`/`ushr`, `clz`/`ctz`/`popcount`, `toString()`, `toStringHex()`, `toStringBinary()`. Does not use `Integral` (which widens to signed `Int`). |
| `Int128` / `UInt128` | 128-bit signed (`native value class`) / unsigned (`value class`) (`Orderable`, `Hashable`, `Show`) | Native LLVM `i128` (8-byte aligned in Skip objects on 64-bit, 4-byte on `wasm32`; disallowed in `@cpp_export`). Construction & conversions: `fromInt(Int)` (sign-extend, `Int128`), `fromUInt64(UInt64)` (zero-extend), `fromHalves(lo: UInt64, hi: Int)` (`Int128`) / `fromHalves(lo: UInt64, hi: UInt64)` (`UInt128`), `toUInt128()`/`fromUInt128()`, `toInt128()`/`fromInt128()`, `lo(): UInt64`, `hi(): Int` (`Int128`) / `hi(): UInt64` (`UInt128`), `toUInt64(): UInt64`, `toInt(): Int`. Constants are static methods (`zero()`, `one()`, `min()`, `max()`). Full 128-bit `+`, `-`, `*`, `/`, `%` (`min() / -1` wraps to `min()`, `min() % -1` returns `0`), `udiv`/`urem` (`Int128`), `negate()` (`Int128`), bitwise `and`/`or`/`xor`/`not`/`shl`/`shr`/`ushr`, signed compares (`<`, `>`, `<=`, `>=`; unsigned on `UInt128`) and `ult`/`ugt`/`ule`/`uge` (`Int128`), `clz`/`ctz`/`popcount`, `toString()`, `toStringHex()`, `toStringBinary()`. |
| `Int8`/`16`/`32`, `UInt8`/`16`/`32` | `Integral` (`min`, `max`; `UInt8`/`UInt32` have `zero`) | `::create(n)` (checked, throws `InvalidIntegralCastError`) vs `::truncate(n)` (wrapping). **All arithmetic/bitwise ops widen to 64-bit `Int`**. |
| `Float` | 64-bit IEEE 754 `native value class` (`Number`) | `Float::inf`, `Float::nan`, `isNaN()`, `toBits(): Int`, `Float::fromBits(bits: Int): Float`, `toInt()` (UB on NaN/inf/overflow), `isEqual(other)` (bitwise: `NaN` equals `NaN`, `-0.0 != 0.0`), `==` (IEEE 754), `compare` (`NaN` is `GT()`). |
| `Char` | Unicode scalar `native value class` (`Hashable`, `Orderable`, `Show`, `Equality`) | `code(): Int`, `Char::fromCode(Int)`, `Char::isValidCharCodePoint(Int)`, `utf8Encode()`, `capitalize()`/`uncapitalize()` (ASCII only), `repeat(n)`. Helper module `Chars`: `isDigit`, `isHexDigit`, `isWhitespace`, `isPrintableAscii`. |
| `String` | Immutable UTF-8 `native class` (`Hashable`, `Show`, `Orderable`, `AsBytes`) | `String::fromChars`, `String::fromUtf8`, `String::tabulate`; `+` accepts any `readonly Show`; `length()` (O(n)), `String.byteSize(s)`, `isEmpty`, `startsWith`, `endsWith`, `stripPrefix`, `stripSuffix`, `contains`, `replace`, `split(delim, maxCount?)`, `splitFirst`/`splitLast`, `trim`/`trimLeft`/`trimRight`, `uppercase()`/`lowercase()` (ASCII only), `toIntOption()`, `toFloatOption()`, `chars()`, `utf8()`, `bytes()`, `getIter()`, `values()`. |
| `Bytes` / `MutableBytes` | `extends Sequence<UInt8>` (`Show`) | `size()`, `get(i)`, `slice(start, end?)`, `toArray()`, `ptr(): Unsafe.Ptr<UInt8>`. `Bytes.Cursor` / `Bytes.MutableCursor` implement `IO.Read`/`IO.Write`/`IO.Seek`. |
| `Tuple2`..`Tuple10` | `value class` (conditional `Show`, `Hashable`, `Orderable`, `Equality`, `XXHashable`) | Syntax `(a, b)`; fields `.i0`..`.i9`; `.values()` when all elements share a supertype. |
| `Ref<+T>` | `mutable class Ref<+T>(mutable value: T)` | `get()`, `set(v)`. Note: immutable `Ref(42)` const-folds to a shared constant; use `mutable Ref(42)` for distinct mutable boxes. |
| `Box<T>` | `class Box<T>(value: T)` | Heap-boxed reference wrapper (useful across FFI); `unbox(): T`. |
| `Class<+T>` | `native base class` (`Concrete` \| `Base`) | Runtime class token used by `iter.collect(Array)` and `class(expr)`. |

### Language Types (`skiplang/prelude/src/core/`)

- **`Option<+T>` (`?T`)** — `Some(value: T) | None()`. Conditional `Show`, `Hashable`, `Orderable`, `Equality`; `IntoIterator<T>`.
  - Methods: `isSome()`, `isNone()`, `default(fallback)`, `fromSome(msg?)` (crashes on `None`), `map(f)`, `flatMap(f)`, `maybe(nothing, just)`, `test(pred)`, `each(f)`. Supports postfix `?` propagation.
- **`Result<+T, +E>`** — `Success(value: T) | Failure(error: E)`. Conditional `Show`, `Hashable`, `Orderable`, `Equality`.
  - Methods: `Result::guard(() -> expr)` (catches `Exception` into `Result<T, Exception>`), `isSuccess()`, `isFailure()`, `fromSuccess()`, `fromFailure()`, `maybeSuccess()`, `maybeFailure()`, `map(f)`, `flatMap(f)`. Supports postfix `?` propagation.
- **`Order`** — `LT() | EQ() | GT()`, with `isLT`/`isLTE`/`isEQ`/`isGT`/`isGTE`.
- **`InclusiveOr<+A, +B>`** — `Left(A) | Right(B) | Both(A, B)` (returned by `Iterator.zipSorted`).
- **`Range(start: Int, end: Int)`** — half-open `[start, end)`, `extends Sequence<Int>`. `Range::create{start, length}`, `size()`, `inRange(i)`, `values()`, `reversedValues()`, `sumInt()`.
- **`Exception`** — `base class Exception uses HasClassName` with overridable `getMessage(): String`, `cause(): ?Exception`, `backtrace(): ?Backtrace`, and `format(includeBacktrace: Bool = true): String` (renders `Type: message`, optional backtrace, and recursive `Caused by:` chain). `format` is `untracked`, so Skip callers must also be `untracked`.
  - Built-ins: `WrappedException(msg, inner, trace?)`, `OutOfBounds()`, `Duplicate()`, `KeyNotFound()`, `ContainerChanged()`, `InvalidCast`, `RuntimeError(msg)`, `CRuntimeError(code)` (human-readable runtime error descriptions), `EndOfFile()`, `DivisionByZeroException()`, `InvariantViolation(msg)`.
  - **`Backtrace` & `StackFrame`**: `Backtrace::capture(skipFrames = 0)` captures raw PCs on native targets; `frames(full = false): Array<StackFrame>` and `format(full = false): String` symbolize via `libbacktrace` (`pcinfo` -> `syminfo` -> `dladdr`) with Skip/C++ demangling. `exceptionBacktrace(exn): ?Backtrace` returns `exn.backtrace()` or the runtime-captured throw-site trace (preserved across re-throws, `withRegion`, and `parallelMap`). These inspection APIs are `untracked`; the tracked `Show.toString()` adapter crosses explicitly and is `@debug` to prevent CSE of host-dependent formatting. Throw-site capture is on by default in `dev` and off in `release` (`-DSKIP_RELEASE`); override at runtime with `SKIP_BACKTRACE=0|1|full`.
- **`Parallel`** — `Parallel.tabulate<T>(count: Int, f: Int ~> T): mutable Array<T>` (and `Array.parallelMap`).

```skip
fun parsePositive(s: String): Result<Int, String> {
  s.toIntOption() match {
  | Some(v) if (v > 0) -> Success(v)
  | _ -> Failure(`invalid positive int: ${s}`)
  }
}

fun parsePositiveSum(items: Array<String>): Result<Int, String> {
  total = 0;
  for (s in items) {
    n = parsePositive(s)?;
    !total = total + n;
  };
  Success(total)
}
```

---

## 3. Core Traits & Macro Deriving

| Trait | Required Method(s) | Auto-Derived Macro Default? | Notes |
| --- | --- | --- | --- |
| `Equality` | — | Yes (`macro readonly fun ==(other: inst): Bool`, plus `!=`) | Structural field-by-field via `#forEachField`. Override `fun ==(other: BaseClass): Bool` on base classes when custom equality is needed. |
| `Orderable` | — | Yes (`macro readonly fun compare(other: inst): Order`, `<`, `>`, `<=`, `>=`, `==`) | `extends Equality, HasClassName`. Compares class names across subclasses, then fields. Conflicts with explicit `uses Equality` on `==`. |
| `Hashable` | — | Yes (`macro fun hash(): Int`) | Combines `#thisClassName.hash()` with `#forEachField`. **Not `readonly`**. |
| `XXHashable` | — | Yes (`macro fun xxhash(): XXHash`) | Deterministic 64-bit hash (`XXHash(value: UInt64)` using `Orderable`, `Show`, `Hashable`, with `toInt()`, `toString()`, `toStringHex()`). Implemented for primitives, `Option`, `Array`, `Vector`, `Map` (order-independent), tuples. Module `XXHash64` exposes `xxHash64(data: UInt64, seed: UInt64 = UInt64::zero): UInt64`, `xxHash64String(data: String, seed: UInt64 = UInt64::zero): UInt64` (standard XXH64 in C), and `combine(seed: UInt64, value: UInt64): UInt64`. |
| `Show` | `readonly fun toString(): String` | **No** | Required for string interpolation `` `${x}` `` and `print_string(x)`. |
| `HasClassName` | — | Yes (`macro readonly fun getClassName(): String`) | Inherited by `Orderable` and `Exception`. Returns unspecialized class name. |
| `HasTypeName` | — | Yes (`macro readonly fun getTypeName(): String`) | Uses `typeName<this>()` to return the canonical specialized type name (e.g. `"Box<Int>"`) via O(1) virtual dispatch. |
| `IntoIterator<+T>` | `readonly fun iterator(): mutable Iterator<T>` | No | — |
| `FromIterator<+T>` | `@base_required static fun createFromIterator<I: mutable Iterator<T>>(I): inst` | No | Enables `iter.collect(MyCollection)` for concrete classes and base classes. |

There is no `Inspectable` trait: `inspect<T>(x: T): Inspect` is a compiler intrinsic that calls a class's `fun inspect(): Inspect` if defined, or auto-generates a structural representation. Similarly, `typeName<T>(): String` is a specialization-time intrinsic returning the canonical specialized type name of `T` as a static `String` literal (`Class<C>` for a concrete class `C` normalizes to `"Concrete<C>"`, matching parametric calls).

```skip
value class Point(x: Int, y: Int) uses Orderable, Hashable, Show {
  fun toString(): String {
    `(${this.x}, ${this.y})`
  }
}
```

---

## 4. Iterators, Sequences & Collections

### `Iterator<+T>` & `Sequence<+T>`

- **`mutable base class Iterator<+T>`**:
  - Core: `next(): ?T`, `sizeHint(): SizeHint`, `collect(Class<C>)`, `toArray(): Array<T>`, `Iterator::concatAll(readonly Array<mutable Iterator<T>>)`.
  - `value class SizeHint(lower: Int, upper: ?Int)`: lower and optional upper bounds on remaining items (`SizeHint::exact(n)`, `atLeast(n)`, `atMost(n)`, `between(lower, upper)`, `unknown()`, and `exactSize(): ?Int`).
  - Lazy combinators: `map`, `flatMap`, `flatten`, `concat` (`ConcatIterator`, preserves `sizeHint` & `each`), `filter`, `filterNone`, `filterMap`, `unique`, `zip`, `zipLongest`, `zipWith`, `zipSorted`, `zipSortedBy`, `drop`, `dropWhile`, `take`, `takeWhile`, `enumerated()`.
  - Consumers: `each`, `eachWithIndex`, `find`, `findMap`, `all`, `any`, `reduce(f, init)`, `min{default}`.
- **`mutable base class Sequence<+T> uses IntoIterator<T>`**:
  - Provides `size()`, `isEmpty()`, `values()`, `collect(C)`, `toArray()`, `map`, `mapWithIndex`, `mapAcc`, `flatMap`, `filter`, `filterNone`, `zip`, `zipWith`, `unzip`, `reversed`, `sorted`, `sortedBy`, `isSorted`, `find`, `findMap`, `findIndex`, `all`, `any`, `reduce`, `sumInt`, `sumFloat`, `min`, `minBy`, `max`, `maxBy`, `join`, `first`.

### Concrete Collections Comparison

| Collection | Ordering / Backing | Complexity | Mutable & Conversion Notes |
| --- | --- | --- | --- |
| `Array<+T>` | Fixed contiguous array | O(1) index; O(n) `clone`/`chill`/`append` | `Array[1, 2]`, `mutable Array::mfill(n, v)`, `Array::fillBy(n, i -> ...)`. Extends `Sequence<T>` (not `IndexedSequence`). Has `concat` (accepts any `readonly Sequence`), `zip`, `slice` (supports negative indices), `sort`/`sortBy`, `parallelMap`. |
| `Vector<+T>` | Growable contiguous array | O(1) index, amort. O(1) `push`/`pop`; O(n) `insert`/`delete` | `Vector[1, 2]`, `mutable Vector[]`. `MutableIndexedSequence`, `FromIterator`. Fail-fast iterator check (`ContainerChanged`). Prefer for building sequences, then `.chill()` or `.collect(Array)`. |
| `Map<+K, +V>` | Insertion-ordered Robin Hood hash table (`K: Hashable & Equality`) | O(1) lookup/update/amort. insert | `Map["a" => 1]`, `mutable Map[]`. `MutableKeyedSequence`, `FromIterator<(K, V)>`. Methods: `get`/`[k]`, `maybeGet`, `set`/`![k] = v`, `add` (throws `Duplicate`), `maybeSet`, `getOrAdd`, `setWith`, `remove`, `maybeRemove`, `items()`, `keys()`, `values()`. |
| `UnorderedMap<+K, +V>` | Unordered Robin Hood hash table | O(1) lookup/update/amort. insert (faster & smaller than `Map`) | Same `MutableKeyedSequence` API as `Map`. |
| `Set<+T>` | Insertion-ordered hash set (`T: Hashable & Equality`) | O(1) lookup/amort. insert | `Set[1, 2]`, `mutable Set[]`. `UniqueSequence`, `FromIterator`. `contains`, `add`, `insert`, `remove`, `maybeRemove`, `union`, `intersection`, `difference`, `subtract`. |
| `UnorderedSet<+T>` | Unordered hash set | O(1) lookup/amort. insert | Same `UniqueSequence` API as `Set`. |
| `SortedMap<+K, +V>` | Persistent balanced BST (`K: Orderable`) | O(log n) `get`/`set`/`remove`/`min`/`max` | Purely persistent (`set`/`remove` return a new `SortedMap`); `uses IntoIterator<(K, V)>, FromIterator<(K, V)>`. Has `itemsAfter(start)`, `minimum()`, `maximum()`, `merge`, `mergeWith`, and O(n) `SortedMap::createFromSortedDistinct`. |
| `SortedSet<+T>` | Persistent balanced BST (`T: Orderable`) | O(log n) ops | Purely persistent; `uses IntoIterator<T>, FromIterator<T>`. `add`, `set`, `remove`, `min`, `max`, and O(n) `SortedSet::createFromSortedDistinct`. |
| `List<+T>` | Singly linked list (`Nil() \| Cons(head, tail)`) | O(1) cons/head/tail; O(n) `size()` | `List[1, 2]`. Extends `Sequence<T>`, `uses FromIterator<T>`. |
| `Queue<+T>` | Persistent two-list FIFO queue | Amort. O(1) `push`/`pop` | `Queue::empty()`, `push(x)`, `pop(): ?(this, T)`. |
| `Persistent.RadixTreeVector<+T>` | 32-way persistent radix tree | O(log₃₂ n) ops; **O(1) `clone()` and `chill()`** | Implements `MutableIndexedSequence<T>`. |
| `Rope<+T>` (`skstore/Rope.sk`) | Tree rope (`Nil \| Union \| Cons`) | O(1) `+` / `union` / `append` | Immutable; `values()`, `toArray()`. |

```skip
fun wordCounts(words: Array<String>): Map<String, Int> {
  counts = mutable Map<String, Int>[];
  for (w in words) {
    counts![w] = counts.maybeGet(w).default(0) + 1;
  };
  counts.chill()
}

fun topKeys(m: Map<String, Int>, minCount: Int): Array<String> {
  m.items()
    .filter(kv -> kv.i1 >= minCount)
    .map(kv -> kv.i0)
    .collect(Array)
}
```

---

## 5. Global Functions, I/O, Filesystem, Processes & JSON

### Global Functions (`System.sk`, `Debug.sk`, `Util.sk`)

- **Assertions & exits**: `invariant(cond, msg = "assert")`, `invariant_violation(msg): never`, `assert(cond)`, `exit(code): never`, `skipExit(code): never`.
- **Stdout / stderr**: `print_string(v)` (appends `\n`), `print_raw(s)`, `print_newline()`, `print_error(s)` (appends `\n`), `print_error_ln(v)` (appends `\n`), `print_error_raw(s)`, `flushStdout()`. For stdin, use `IO.stdin()` and `IO.BufferedReader(IO.stdin())` (`BufferedReader.read_line()` returns `Result<String, IO.Error>`, preserves the trailing `\n`, and returns `Success("")` on EOF).
- **Debug**: `debug(x)`, `debug_json(x)`, `inspect(x): Inspect`, `print_stack_trace()`.
- **Utilities**: `min(a, b)`, `max(a, b)`, `id(x)`, `ignore(x)`, `intern(x)`, `localGC()`.
- **Low-level identity**: `Runtime.phys_eq(a, b): Bool`, `native_eq(a, b): Int` (`0` means equal).

### Filesystem, Path, Environment & Processes

| Module | Key APIs |
| --- | --- |
| `FileSystem` | `readTextFile`/`tryReadTextFile`, `writeTextFile`/`tryWriteTextFile`, `appendTextFile`/`tryAppendTextFile`, `exists`, `isDirectory`, `readDirectory`/`tryReadDirectory`, `readFilesRecursive(dir, filter?, dirFilter?): Vector<String>`, `findNearestFile(dir, filename): ?String`, `stat`/`lstat`/`fstat` (`FileStat` with `mode`/`size`/`mtime`/`atime`/`ctime`/`dev`/`ino`), `mkdir`, `mkdirAll`, `rename{from, to}`, `removeFile`, `removeDir`, `removeDirAll`, `mkdtemp(prefix?)`, `realpath(path): ?String`, `getLastModificationTime(path): Int`. `lstat`, `fstat`, `removeDirAll`, and `tryAppendTextFile` are `untracked`. |
| `Path` | `join(p1, p2, p3 = "")` (max 3 args), `resolve(p1, p2?, p3?)`, `dirname`, `basename`, `extname`, `split`, `normalize`, `isAbsolute`, `isRelative`, `relativeTo{path, base}`. |
| `Environ` | `args(): mutable Iterator<String>`, `vars()`, `varOpt(name): ?String`, `var(name)` (throws `Environ.VarError`), `set_var`, `remove_var`, `current_exe()`, `current_dir()`, `set_current_dir`, `temp_dir()`. |
| `System` | `System.subprocess(args, stdout?, stderr?)`, `System.popen{args, env?, clear_env?, stdout?, stderr?, cwd?}: Result<System.CompletedProcess, IO.Error>`. |
| `IO` | `IO.stdin()`/`stdout()`/`stderr()`, `IO.File` (`open`/`tryOpen`), `IO.BufferedReader`, `IO.OpenOptions`, `IO.Error`, `IO.copy`, traits `IO.Read`/`Write`/`Seek`/`BufRead`/`IsTerminal`. `IO.File::tryOpen` is `untracked`. |
| `Posix` | Low-level syscalls (`open`/`tryOpen`, `close`, `read`, `write`, `pipe`, `dup2`, `execvp`, `spawnp`/`spawnpEx`, `Popen::create`/`Popen::spawn` with `Stdio` redirection + `detach` + portable `cwd`, `waitpid`, `poll(pollfds, timeoutMs?)`, `getpid`, `kill`/`tryKill`/`processExists`, `watchSignal`/`unwatchSignal`/`ignoreSignal`/`takeSignal`/`peekSignal`, `mkdir`/`rename`/`unlink`/`rmdir`/`mkdtemp`/`tryMkdtemp`, `isatty`, `mkstemp`). |
| Other `stdlib/other/` | `Math`, `Random` (`Random.next()`, `class Random` Xoroshiro128+), `Time` (`time`, `time_ms`, `time_ns`, `sleep_ms`, `strftime`, `strftimeUtc`, `local_tz_offset`, `local_tz_name`), `Base64`, `Sha256` (`hash`, `hashHex`, `hashString` — FIPS 180-4 SHA-256), `Ksuid`, `DirectedGraph`, `IndentedWriter`, `TermColor`, `Logger`. |

### Parsing & Prelude `JSON` / `Serialization`

- **Parsing (`stdlib/parsing/`)**: `Position` (0-based `line()`/`column()`), `TextRange{start, end}`, `mutable Lexer.LexingPosition` (`create`, `peek`, `peekChar`, `next`, `advance`, `saveState`, `getRange`, `getText`).
- **`JSON` (`stdlib/serialization/JSON.sk`)**:
  - AST: `JSON.Value` (`JSON.Null()`, `JSON.Bool(Bool)`, `JSON.IntNumber(Int)`, `JSON.FloatNumber(Float)`, `JSON.String(String)`, `JSON.Array(Vector<JSON.Value>)`, `JSON.Object(Map<String, JSON.Value>)`).
  - Literals: `JSON.Object["k" => JSON.IntNumber(1)]`, `JSON.Array[JSON.Null()]`.
  - Parse/encode: `JSON.decode(str): JSON.Value`, `val.encode(): String`, `val.print(space = 2)`.
  - Typed accessors: `expectObject`/`Array`/`Int`/`Float`/`String`/`Bool`; `obj.getString(k)` / `obj.maybeGetString(k)`.
  - **Gotcha**: `JSON.Object` throws `InvalidJSONError` on duplicate keys.
  - Typed serde: `JSON.serialize(v, serializer)` / `JSON.deserialize(s, serializer)` using `T::meta` (`Void::meta`, `Bool::meta`, `Int::meta`, `Float::meta`, `String::meta`, `Char::meta`, `Int8`..`Int32::meta`, `UInt8`..`UInt64::meta`, `Option::meta`, `Result::meta`, `Box::meta`, `Array::meta`, `Vector::meta`, `Set::meta`, `Map::meta`, plus `Serialization.BytesSerializer`, `Tuple2Serializer`, `Tuple3Serializer`).
- **`Binary` (`stdlib/serialization/BinarySerializer.sk`)**:
  - Compact self-delimited wire format (`Binary.serialize(v, serializer): Result<Array<UInt8>, Serialization.SerializationError>`, `Binary.deserialize(bytes, serializer)`) with zigzag+ULEB128 ints, fixed 8-byte IEEE 754 LE floats (preserving `-0.0`, `Infinity`, `NaN`), UTF-8 strings, nested `Option<Option<T>>`, records, tuples, and variants; throws typed `Binary.UnexpectedEOFError` / `UnexpectedTagError` / `TrailingDataError` / `VarintOverflowError` / `MaxDepthExceededError`.
- **Polymorphic & macro-derived `Serialization` (`stdlib/serialization/PolySerializer.sk`)**:
  - `mutable Serialization.PolyRegistry<Base>` (`mcreate`, `mcreateIndexed` / `mcreateIndexedRegistry<Base: HasTypeName>()`, `register(ser){tag = typeName<T>()}`, `registerAlias{alias, target}`, `build(): PolySerializer<Base>`).
  - `Serialization.PolySerializer<Base>` (extends `BoxedSerializer<Base>`, implements `Serializer<Base>`): $O(1)$ encode via `HasTypeName` (with `is T _` fallback for non-`HasTypeName` bases), $O(1)$ tag/alias decode, `deserializeAs<Expected>(reader)` and `narrow<Expected>()` (no `Unsafe.unsafeCast`), typed errors (`DuplicateTagError`, `DuplicateTypeError`, `UnregisteredTypeError`, `UnknownTagError`, `TypeMismatchError`, `UnknownAliasTargetError`).
  - `Serialization.LazySerializer<T>(() ~> ...)` for recursive hierarchies (pair with a top-level `const` serializer for $O(1)$ recursive dispatch).
  - `Serialization.Serializable` (auto-derives `serializeTo` via `#forEachField`) & `Serialization.Serde` + `Serialization.SerdeSerializer(MyClass)` + `Serialization.readRecord0`..`readRecord4` helpers; pairs cleanly with `#forEachConcreteChild(Base, #Child)` + `#forEachFunction` for hybrid auto-registration.
- **Testing in prelude (`stdlib/testing/`)**: `Assert.sk` (`assertEqual`, `assertTrue`, `assertThrows`, …) and `QuickCheck` (`QuickCheck.assert(gen, prop)`). Prefer `sktest` (`@test`, `SKTest.expectEq`) for package test suites — see [tooling-and-ffi.md](tooling-and-ffi.md).

---

## 6. First-Party Packages (`skiplang/`)

Add to `Skargo.toml` via `{ path = "../<pkg>" }`:

| Package | Module | Purpose & Key Gotchas |
| --- | --- | --- |
| `sktest` | `SKTest` | Standard unit test harness (`@test`, `expectEq`/`expectNe`/`expectTrue`/`expectFalse`/`expectThrow`, parallel runner, JUnit XML). |
| `skapi` | `Skapi` | Reactive service builder (`ServiceBuilder`, `ReactiveService`, `ServiceRuntime`) exposing unified CLI, HTTP/JSON, JSON-RPC 2.0, Protobuf 3 spec, live incremental SSE (`reactiveStream`, `subscribeStream`, `dispatchHttpStream`), OpenAPI 3.1.0, configurable `RequestLimits` (path/query/body/SSE/header bounds), opt-in `strictParams`, async job lifecycle helpers (`startJob`/`completeJob`/`failJob`/`cancelJob`/`listJobs`/`pruneJobs`), and stateless JSON/HTTP/RPC ABI envelope helpers (`abiCallRuntimeJson`, `abiDispatchRuntimeHttp`, `abiDispatchRuntimeJsonRpc`, `abiOpenApiServiceJson`, `abiProtoSpecService`). |
| `skauth` | `SKAuth` | Pure-Skip authentication & signing primitives built on `std`'s `Sha256`: constant-time comparison (`constantTimeEq`/`constantTimeEqString`), RFC 2104 HMAC-SHA256 (`hmacSha256`/`hmacSha256Hex`/`verifyHmacSha256`), RFC 5869 HKDF-SHA256 (`hkdfExtract`/`hkdfExpand`/`hkdfSha256`), `sha256=<hex>` webhook helpers (`signWebhookSha256`/`verifyWebhookSha256`), Base64url (`base64UrlEncode`/`base64UrlDecode`), and RFC 7519 HS256 JWTs (`jwtSignHs256`/`jwtVerifyHs256`/`jwtDecodeUnverified`, `JwtClaims`, `JwtValidation`, explicitly rejecting `alg: "none"`). **Out of scope**: asymmetric JWT algorithms (`RS256`, `ES256`, `EdDSA`) and JWE encryption. |
| `skjson` | `SKJSON` | Compact, `Orderable`, schema-typed `CJSON` for SKStore/SQL (`SKJSON.decode(s, internFields)`, `toJSON()`, `toType()`, `flatten`, `pathMatch`). |
| `skbigint` | `SKBigInt` | Pure-Skip arbitrary-precision `BigInt` / `UBigInt` (`fromInt`, `fromUInt64`, `fromString`, `fromStringRadix`, `toInt`, `toUInt64`, `add`, `sub`, `mul`, `div`, `mod`, `divMod`, `pow`, `gcd`). **Uses named methods (`add`/`sub`/…), not `+`/`-` operators.** |
| `skcompress` | `SKCompress` | Pure-Skip RFC 1951 DEFLATE (`deflateCompress`/`deflateDecompress`, full stored/fixed/dynamic Huffman encode & decode), RFC 1952 multi-member gzip (`gzipCompress`/`gzipDecompress`/`gzipDecompressMembers`), RFC 1950 zlib (`zlibCompress`/`zlibDecompress`), fast **LZ4** block & size-prefixed codec (`lz4CompressBlock`/`lz4DecompressBlock`, `lz4CompressSized`/`lz4DecompressSized`, `Lz4BlockFile` for `.db`/`SKStore` memory savings), IEEE `crc32` / `adler32`, FastCDC (`fastCdcSplit`), incremental `ChunkedGzip` (`Orderable` `CompressedChunk`, `updateChunk`/`syncChunks`/`syncFastCdc` reuse cutoff, random-access `decompressChunk`, standard `gunzip`-compatible output), and reactive `SKStore` helpers (`RawBytesFile`, `CompressedChunkFile`, `reactiveGzipDir`, `assembleReactiveGzip`). **Out of scope**: preset zlib dictionaries (`FDICT`). |
| `skdate` | `SKDate` | Calendar/date/time/timezone (`Date`, `Time`, `Calendar`, `TimeZone`, `SKDate.utc`, `format`, `parseFullDate`). |
| `skcsv` | `SKCsv` | Pure-Skip RFC 4180 CSV/TSV parser & writer (`CsvConfig`/`CsvConfig::tsv`, `Row`, `Table`, `parseRows`/`parseTable`, `writeRow`/`writeRows`/`writeTable`, `Orderable` streaming `StreamReader` `feed`/`finish`, and incremental `ChunkedCsv` with structural boundary cutoff on `updateChunk`). **Out of scope**: type inference / schema coercion (fields are decoded as raw `String`s). |
| `skglob` | `SKGlob` | Pure-Skip linear-time glob & `.gitignore` matcher (`Glob::compile`/`mustCompile`/`isMatch` supporting `*`, `**`, `**/`, `?`, `[a-z]`/`[!a-z]`/`[^a-z]`, nested `{a,b}` braces, `\` escapes; `GlobSet`; `GitIgnore::parse`/`isIgnored`/`matchRule`; and nested `IgnoreStack`). All types are immutable & `Orderable`. **Out of scope**: filesystem walking (pair with `FileSystem.readFilesRecursive`) and case-insensitive glob matching. |
| `skregex` | `SKRegex` | Pure-Skip linear-time Thompson NFA / PikeVM regex engine (`Regex::compile`/`mustCompile`/`escape`, named groups `(?P<name>...)`/`(?<name>...)`, POSIX classes `[[:alpha:]]`, verbose `(?x)`, anchor/prefix prefilter, `isMatch`, `find`, single-pass `matches` -> `MatchSet` with `replaceFirst`/`replaceN`/`replaceAll`/`replaceAllWith`/`replaceSome`/`split`/`splitN`, multi-pattern `RegexSet`, streaming `start`/`feed`/`finish` with `Orderable` `NfaState`, and cross-chunk incremental `ChunkedMatcher` with NFA cutoff on `updateChunk`/`insertChunk`/`removeChunk`). **Out of scope**: backreferences (`\1`), lookaround (`(?=...)`/`(?<=...)`), Unicode property categories (`\p{...}`), and non-ASCII case folding (`(?i)` and POSIX classes are ASCII-only). |
| `skurl` | `SKUrl` | Pure-Skip RFC 3986 URL/URI parser & builder (`Url::parse`/`mustParse`, `Host` `Domain`/`Ipv4`/`Ipv6`, `resolve` §5.2 relative references + `removeDotSegments`, `normalize`, `origin`/`authority`/`pathSegments`, `QueryParams` `parse`/`get`/`getAll`/`set`/`append`/`remove`, `percentEncode`/`percentDecode`/`formEncode`/`formDecode` with UTF-8 validation). **Out of scope**: IDNA/Punycode internationalized domain names and WHATWG browser-quirk IPv4 shorthands (e.g. hex/octal IPv4). |
| `cli` | `Cli` | Builder CLI parser (`Cli.Command`, `Cli.Arg::string/int/bool`, `.help()`, `.runtimeArgs()`, `.parseArgs()`). |
| `tui` | `Tui` | Full-screen terminal UI helpers (`Tui.Screen`/`withScreen`, `Tui.size`, `Tui.InputReader`/`pollEvent`/`Key`/`Event`, `Tui.Style`/`Color`, `Tui.stripAnsi`/`sanitizeLogLine`, `Tui.displayWidth`/`fit`/`hline`/`Frame`). Terminal-I/O functions and methods are `untracked`; Skip callers must also be `untracked` (layout/style helpers remain tracked). |
| `toml` | `TOML` | TOML v1.0.0 decoder (`TOML.decode(s): TOML.Table`, `expect*`, `get*`/`maybeGet*`). Decoder-only. |
| `semver` | `Semver` | SemVer 2.0 `Version` & `VersionReq` (`Version::fromString`, `VersionReq::fromString`, `matches`). Use `compare_precedence` (ignores build metadata) rather than `compare`. |
| `cc` / `pkg-config` | `Cc` / `PkgConfig` | Build-script (`build.sk`) helpers for compiling C/C++ libraries and probing system packages. |

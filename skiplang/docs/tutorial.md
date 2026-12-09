# Skiplang Tutorial

This tutorial introduces Skip from first principles to reactive incremental pipelines. Every code example below is valid Skip compiled with `skc`.

---

## 1. Bindings, Expressions & Control Flow

Skip is **expression-oriented**: blocks, `if`/`else`, `match`, and `try`/`catch` all evaluate to values.

- Bind a local variable with `x = expr` (there is no `let`/`var`/`val` keyword).
- Reassign an existing local explicitly with `!x = expr`.
- Separate expressions in a block with `;` (even after `if`, `match`, `for`, or `while`). The last expression is the block's value; `void` is the unit value.
- Unused local variables and positional parameters are compile errors — prefix intentionally unused names with `_`.

```skip
fun factorial(n: Int): Int {
  acc = 1;
  for (i in Range(1, n + 1)) {
    !acc = acc * i
  };
  acc
}

fun describe(n: Int): String {
  sign = if (n < 0) "negative" else if (n == 0) "zero" else "positive";
  `${n} is ${sign}, 5! = ${factorial(5)}`
}

fun main(): void {
  print_string(describe(42))
}
```

### Infinite loops and early exit

Skip rejects `while (true)` at compile time — use `loop { ... }` with `break value`:

```skip
fun firstPowerOfTwoAtLeast(target: Int): Int {
  v = 1;
  loop {
    if (v >= target) break v;
    !v = v * 2
  }
}
```

---

## 2. Functions & Mixed Parameters

Functions use `fun` (all top-level items are public unless marked `private`). Parameters can be **positional** `(...)`, **named** `{...}`, or **mixed** `(positional){named}` — the idiomatic way to combine primary inputs with self-documenting options:

```skip
fun formatGreeting(
  name: String,
){
  excited: Bool = false,
  prefix: String = "Hello",
}: String {
  punct = if (excited) "!" else ".";
  `${prefix}, ${name}${punct}`
}

fun main(): void {
  print_string(formatGreeting("Skip"));
  print_string(formatGreeting("Skip"){excited => true, prefix => "Welcome"})
}
```

---

## 3. Classes, Value Classes & Algebraic Data Types

### Concrete classes & functional updates (`with`)

Classes are immutable (`frozen`) by default. Positional constructors use `(...)`; named-field constructors use `{...}` and support shallow functional copies via `with`:

```skip
class User{name: String, age: Int, active: Bool = true} {
  fun birthday(): User {
    this with {age => this.age + 1}
  }
}

fun main(): void {
  u = User{name => "Ada", age => 30};
  u2 = u.birthday();
  print_string(`${u.name}: ${u.age} -> ${u2.age}`)
}
```

### Value classes (zero heap allocation)

Mark small, immutable wrapper or record types as `value class` so the compiler stores them unboxed inline (in registers or flat inside arrays):

```skip
value class Point(x: Float, y: Float) {
  fun distanceSq(other: Point): Float {
    dx = this.x - other.x;
    dy = this.y - other.y;
    dx * dx + dy * dy
  }
}
```

### Algebraic Data Types (`base class` + `children =`)

Sum types (ADTs) are declared with `base class` and `children =`:

```skip
base class Expr {
  children =
  | Lit(value: Int)
  | Add(left: Expr, right: Expr)
  | Mul(left: Expr, right: Expr)
  | Neg(inner: Expr)

  fun eval(): Int
  | Lit(v) -> v
  | Add(l, r) -> l.eval() + r.eval()
  | Mul(l, r) -> l.eval() * r.eval()
  | Neg(x) -> -x.eval()
}

fun main(): void {
  e = Add(Lit(2), Mul(Lit(3), Neg(Lit(4))));
  print_string(e.eval().toString()) // -10
}
```

Notice the shorthand method body `fun eval(): Int | Lit(v) -> ...`, which matches directly on `this`.

### Multiple inheritance for variant subsets

A concrete class can extend multiple `base class`es (and `extension class` can attach existing variants to a narrower `base class`), letting the type system express variant subsets statically without runtime assertions:

```skip
base class Token {
  children =
  | TInt(n: Int)
  | TStr(s: String)
  | TEof()
}

base class ValueToken extends Token
extension class TInt extends ValueToken
extension class TStr extends ValueToken

fun renderValue(tok: ValueToken): String {
  // Exhaustive without handling TEof()!
  tok match {
  | TInt(n) -> n.toString()
  | TStr(s) -> s
  }
}
```

---

## 4. Exhaustive Pattern Matching

`match` is checked for both **exhaustiveness** (missing cases are compile errors) and **reachability** (dead arms are compile errors).

Key pattern features:
- **Destructuring** positional (`Add(l, r)`) and named (`User{name, age}`) fields
- **Nested or-patterns**: `Some(1 | 2)` or `Add(Lit(0), x) | Add(x, Lit(0))`
- **As-bindings**: `node @ Add(_, _)`
- **Guards**: `if (cond)`
- **Type tests and casts**: `x is MyClass _`, `x as MyClass _`, and first-class generic runtime type tests (`x is T`, `x as T`, `typeName<T>()`)

```skip
base class Shape {
  children =
  | Circle(radius: Float)
  | Rect{width: Float, height: Float}
  | Empty()
}

fun classify(s: Shape): String {
  s match {
  | Empty() -> "empty"
  | Circle(r) if (r <= 0.0) -> "degenerate circle"
  | Circle(r) -> `circle(r=${r})`
  | Rect{width => w, height => h} if (w == h) -> `square(${w})`
  | Rect{width => w, height => h} -> `rect(${w}x${h})`
  }
}
```

See [Pattern Matching](patterns.md) for the full specification.

---

## 5. Mutability & Purity (`frozen`, `mutable`, `readonly`, `~>` vs `->`)

Skip's mutability discipline is what enables safe memoization, parallelism, and reactive invalidation:

| Capability | Meaning |
| --- | --- |
| `T` *(default)* | **Deeply immutable (`frozen`)** — safe to share across threads, memoize, and persist in SKStore. |
| `mutable T` | Can mutate `mutable` fields via `obj.!field = value` and call `mutable fun` methods. |
| `readonly T` | Read-only view — accepts **either** `frozen` or `mutable` values; can only call `readonly fun` methods. |

```skip
mutable class Counter(mutable value: Int = 0) {
  mutable fun inc(by: Int = 1): void {
    this.!value = this.value + by
  }

  readonly fun get(): Int {
    this.value
  }
}

fun readBoth(c: readonly Counter): Int {
  c.get()
}

fun main(): void {
  mc = mutable Counter();
  mc.inc(5);
  mc.inc(3);
  frozenCounter: Counter = Counter(mc.get());
  print_string(`${readBoth(mc)}, ${readBoth(frozenCounter)}`) // 8, 8
}
```

### Pure (`~>`) vs impure (`->`) lambdas

- `x -> expr`: general lambda; may capture and mutate local variables or `mutable` objects.
- `x ~> expr`: **pure** lambda; cannot capture mutable state. Required by `SKStore` mappers and safe to cache or run in parallel.

```skip
fun applyPure(x: Int, f: Int ~> Int): Int {
  f(x)
}

fun main(): void {
  factor = 10; // frozen local — safe to capture in `~>`
  print_string(applyPure(4, n ~> n * factor).toString()) // 40
}
```

---

## 6. Traits, Generics, Variance & Deriving

### Traits and automatic deriving (`uses`)

Classes implement traits with `uses`. Built-in traits `Equality`, `Orderable` (which already provides `==` via `compare`), `Hashable`, and `Show` can be derived automatically for classes whose fields implement them:

```skip
class Task{
  id: Int,
  title: String,
} uses Orderable, Hashable, Show {
  fun toString(): String {
    `#${this.id}: ${this.title}`
  }
}

fun main(): void {
  a = Task{id => 1, title => "Write docs"};
  b = Task{id => 2, title => "Ship release"};
  print_string(`${a} < ${b}: ${a < b}`)
}
```

### Generics and declaration-site variance

Use `+T` for covariant type parameters (producers like `Option<+T>`, `Array<+T>`) and `-T` for contravariant ones. Omit the sign for invariant parameters (like `mutable Vector<T>`).

```skip
class Cell<+T>(value: T) {
  fun map<U>(f: T -> U): Cell<U> {
    Cell(f(this.value))
  }
}
```

---

## 7. Collections, Iterators, Pipes & Generators

Collection literals always include the collection type name (`Array[...]`, `mutable Vector[...]`, `Map["k" => v]`, `UnorderedMap[...]`).

```skip
fun sumAll(arr: Array<Int>): Int {
  arr.foldl((acc, x) -> acc + x, 0)
}

fun main(): void {
  nums = Array[1, 2, 3, 4, 5, 6];
  evensSquared = nums
    .values()
    .filter(x -> x % 2 == 0)
    .map(x -> x * x)
    .collect(Array);
  print_string(evensSquared.toString()); // Array[4, 16, 36]

  // Pipe operator `|>` passes the left side as the argument to the right side:
  total = evensSquared |> sumAll;
  print_string(`sum = ${total}`) // sum = 56
}
```

### Lazy generators (`yield`)

Any function returning `mutable Iterator<T>` can `yield` values lazily:

```skip
fun fibonacci(limit: Int): mutable Iterator<Int> {
  a = 0;
  b = 1;
  for (_ in Range(0, limit)) {
    yield a;
    next = a + b;
    !a = b;
    !b = next
  }
}

fun main(): void {
  print_string(fibonacci(8).collect(Array).toString())
  // Array[0, 1, 1, 2, 3, 5, 8, 13]
}
```

---

## 8. Error Handling: `Option`, `Result`, `?`, and Exceptions

Prefer `Option<T>` (`Some(v)` / `None()`, shorthand `?T`) and `Result<T, E>` (`Success(v)` / `Failure(e)`) for expected errors. The postfix `?` operator propagates `None()` / `Failure(e)` out of the enclosing function:

```skip
fun parsePositive(s: String): Result<Int, String> {
  s.toIntOption() match {
  | Some(n) if (n > 0) -> Success(n)
  | Some(n) -> Failure(`expected positive int, got ${n}`)
  | None() -> Failure(`not an integer: "${s}"`)
  }
}

fun sumTwo(a: String, b: String): Result<Int, String> {
  x = parsePositive(a)?;
  y = parsePositive(b)?;
  Success(x + y)
}

fun main(): void {
  for (res in Array[sumTwo("10", "32"), sumTwo("10", "-5"), sumTwo("hi", "1")]) {
    res match {
    | Success(v) -> print_string(`ok: ${v}`)
    | Failure(e) -> print_string(`err: ${e}`)
    }
  }
}
```

For unexpected failures, Skip also supports typed exceptions (`extends Exception`), `throw`, and `try { ... } catch { ... }`. Note that `try`/`catch` is an expression — return a value from each branch rather than using `return`/`break`/`continue` directly inside `try` or `catch`.

---

## 9. Your First Reactive Pipeline with `SKStore`

`SKStore` is Skip's built-in incremental computation engine. You declare:
1. **Input directories** (`ctx.mkdir(...)`) holding typed `Key -> File` entries, and
2. **Derived directories** (`.map(...)`, `.mapReduce(...)`, `LHandle::create`, `MHandle::create`) computed by pure `~>` callbacks.

When an input key changes and you call `ctx.update()`, `SKStore` tracks exact key-level dependencies and recomputes **only** the affected rows:

```skip
fun main(): void {
  ctx = SKStore.Context::mcreate{};

  // 1. Input directory: item ID -> price in cents
  prices = ctx.mkdir(
    SKStore.SID::keyType,
    SKStore.IntFile::type,
    SKStore.DirName::create("/prices/"),
    Array[
      (SKStore.SID("apple"), SKStore.IntFile(120)),
      (SKStore.SID("coffee"), SKStore.IntFile(450)),
    ],
  );

  // 2. Derived eager directory: item ID -> formatted price with 10% tax
  withTax = prices.map(
    SKStore.SID::keyType,
    SKStore.StringFile::type,
    ctx,
    SKStore.DirName::create("/with_tax/"),
    (_ctx, writer, key, values) ~> {
      cents = values.first.value;
      taxed = cents + cents / 10;
      writer.set(key, SKStore.StringFile(`${key.value}: ${taxed}c`))
    },
  );

  ctx.update();
  print_string(withTax.get(ctx, SKStore.SID("apple")).value);
  print_string(withTax.get(ctx, SKStore.SID("coffee")).value);

  // 3. Update only "apple" — "coffee" is not recomputed!
  prices.writeArray(ctx, SKStore.SID("apple"), Array[SKStore.IntFile(200)]);
  ctx.update();
  print_string(withTax.get(ctx, SKStore.SID("apple")).value);
  print_string(withTax.get(ctx, SKStore.SID("coffee")).value)
}
```

Output:

```text
apple: 132c
coffee: 495c
apple: 220c
coffee: 495c
```

See the [SKStore Tutorial](skstore-tutorial.md) for a step-by-step walkthrough (`getArrayFilter`, `mapReduce`, `LHandle`/`MHandle`, `runWithGc`), and the [SKStore Guide](SKStore.md) for `FixpointDir`, `parallelMap`, and incremental performance rules.

---

## 10. Testing with `SKTest`

Place tests under `tests/` inside a `module` and mark each test function with `@test`:

```skip
module alias T = SKTest;
module TutorialTest;

@test
fun testMath(): void {
  T.expectEq(2 + 2, 4);
  T.expectTrue(10 > 3);
  T.expectThrow(() -> invariant_violation("expected failure"));
}

module end;
```

Run them with `skargo test` (or `skargo test TutorialTest` to filter).

---

## Where to Go Next

- [Core Language Reference](language.md) — complete grammar, operators, type rules, and macros
- [Modifiers & Annotations](modifiers-and-annotations.md) — `overridable`, `deferred`, `untracked`, `@gc`, `@export`, `@cpp_extern`, and more
- [Standard Library Reference](stdlib.md) — collections, I/O, JSON, filesystem, and first-party packages
- [SKStore Guide](SKStore.md) — building high-throughput incremental reactive systems
- [Hybrid Local GC](local-gc.md) — how Skip's generational GC and `@gc` region scopes manage memory
- [Tooling, FFI & Wasm](tooling-and-ffi.md) — `skargo`, `skc`, C/C++ interop, and WebAssembly

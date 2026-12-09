# SKStore Tutorial: Reactive Incremental Pipelines

**SKStore** (`module SKStore`, built into `std`) is Skip's reactive incremental computation engine. You describe *what* to compute as a graph of typed directories and pure functions (`~>`). When inputs change, SKStore automatically recomputes **only** the affected entries, in topological order, with zero glitches and automatic early-cutoff whenever outputs don't change.

This tutorial builds up SKStore step by step with runnable examples. For the full API reference and incremental efficiency rules, see the [SKStore Guide](SKStore.md).

---

## 1. Mental Model: Directories, Keys, Files & Handles

An `SKStore.Context` holds a tree of **directories**, each identified by a `SKStore.DirName` (always starting and ending with `/`, e.g. `/users/`):

- **Keys** extend `SKStore.Key` (built-ins: `SKStore.IID(Int)`, `SKStore.SID(String)`, `SKStore.UnitID::singleton`).
- **Values** extend `SKStore.File` (built-ins: `IntFile`, `StringFile`, `BoolFile`, `VoidFile`, or your own frozen `class ... extends SKStore.File`).
- Every key maps to an **`Array<V>`** (multi-value by design; an empty array `Array[]` means the key is absent).
- You interact with directories through **typed handles**:
  - `EHandle<K, V>` — **eager** materialized directory (inputs via `ctx.mkdir(...)`, derived via `.map(...)`, `.mapReduce(...)`, `EHandle::multiMap(...)`).
  - `LHandle<K, +V>` — **lazy** on-demand directory (computed only when read; auto-evicted when unused).
  - `MHandle<K, +V>` — **memoizing lazy** directory (lazy on first read, eagerly recomputed on dependency changes with equality cutoff).

---

## 2. Input Directories & `.map()`

Start with an input directory (`ctx.mkdir`) and derive a transformed directory with `.map`. Mappers are pure closures (`~>`) that receive `(ctx, writer, key, values)` where `values` is a single-use `NonEmptyIterator<V>`.

```skip
class ProductFile(name: String, priceCents: Int) extends SKStore.File

fun main(): void {
  ctx = SKStore.Context::mcreate{};

  // 1. Input directory: product ID -> ProductFile
  products = ctx.mkdir(
    SKStore.SID::keyType,
    ProductFile::type,
    SKStore.DirName::create("/products/"),
    Array[
      (SKStore.SID("mug"), ProductFile("Skip Mug", 1500)),
      (SKStore.SID("tee"), ProductFile("Skip T-Shirt", 2500)),
    ],
  );

  // 2. Derived directory: product ID -> formatted label
  labels = products.map(
    SKStore.SID::keyType,
    SKStore.StringFile::type,
    ctx,
    SKStore.DirName::create("/labels/"),
    (_ctx, writer, id, values) ~> {
      p = values.first;
      writer.set(id, SKStore.StringFile(`${p.name} ($${p.priceCents / 100})`))
    },
  );

  ctx.update();
  print_string(labels.get(ctx, SKStore.SID("mug")).value);
  print_string(labels.get(ctx, SKStore.SID("tee")).value);

  // 3. Edit only "mug": SKStore recomputes only "mug", never "tee"
  products.writeArray(
    ctx,
    SKStore.SID("mug"),
    Array[ProductFile("Skip Mug", 1800)],
  );
  ctx.update();
  print_string(labels.get(ctx, SKStore.SID("mug")).value);

  // 4. Delete "tee" by writing Array[]
  products.writeArray(ctx, SKStore.SID("tee"), Array[]);
  ctx.update();
  print_string(`tee present: ${labels.maybeGet(ctx, SKStore.SID("tee")).isSome()}`)
}
```

Output:

```text
Skip Mug ($15)
Skip T-Shirt ($25)
Skip Mug ($18)
tee present: false
```

---

## 3. Reactive Joins & Field-Level Cutoff (`getArrayFilter`)

Inside a `.map` callback, calling `otherHandle.getArray(ctx, key)` or `otherHandle.maybeGet(ctx, key)` automatically registers a **fine-grained dependency** on that exact key.

If a large `File` has frequently changing fields that a downstream mapper doesn't care about, use `getArrayFilter` to project only the fields you read — unrelated edits won't re-trigger the mapper:

```skip
class ProfileFile(name: String, lastActiveTick: Int) extends SKStore.File

fun main(): void {
  ctx = SKStore.Context::mcreate{};

  profiles = ctx.mkdir(
    SKStore.IID::keyType,
    ProfileFile::type,
    SKStore.DirName::create("/profiles/"),
    Array[(SKStore.IID(1), ProfileFile("Ada", 1))],
  );

  watched = ctx.mkdir(
    SKStore.IID::keyType,
    SKStore.VoidFile::type,
    SKStore.DirName::create("/watched/"),
    Array[(SKStore.IID(1), SKStore.VoidFile())],
  );

  // Only depends on `profile.name`, NOT `profile.lastActiveTick`!
  badges = watched.map(
    SKStore.IID::keyType,
    SKStore.StringFile::type,
    ctx,
    SKStore.DirName::create("/badges/"),
    (c, writer, uid, _vals) ~> {
      names = profiles.getArrayFilter(
        c,
        uid,
        p ~> SKStore.StringFile(p.name),
      );
      if (!names.isEmpty()) {
        writer.set(
          uid,
          SKStore.StringFile(`${names[0].value}@tick${c.getTick().value}`),
        )
      }
    },
  );

  ctx.update();
  print_string(badges.get(ctx, SKStore.IID(1)).value); // Ada@tick1

  // Update only `lastActiveTick`: `badges` does NOT recompute!
  profiles.writeArray(ctx, SKStore.IID(1), Array[ProfileFile("Ada", 99)]);
  ctx.update();
  print_string(badges.get(ctx, SKStore.IID(1)).value); // still Ada@tick1

  // Update `name`: `badges` recomputes!
  profiles.writeArray(ctx, SKStore.IID(1), Array[ProfileFile("Grace", 99)]);
  ctx.update();
  print_string(badges.get(ctx, SKStore.IID(1)).value) // Grace@tick3
}
```

---

## 4. Incremental Aggregations with `.mapReduce()`

When many keys contribute to a single summary key (sums, counts, min/max, group-by), use `.mapReduce()` with an `EReducer` instead of scanning all items in `.map()`. SKStore maintains the aggregate incrementally in $O(1)$ per changed row:

```skip
class OrderFile(category: String, amount: Int) extends SKStore.File

fun main(): void {
  ctx = SKStore.Context::mcreate{};

  orders = ctx.mkdir(
    SKStore.IID::keyType,
    OrderFile::type,
    SKStore.DirName::create("/orders/"),
    Array[
      (SKStore.IID(1), OrderFile("books", 30)),
      (SKStore.IID(2), OrderFile("books", 20)),
      (SKStore.IID(3), OrderFile("coffee", 12)),
    ],
  );

  // Sum amounts per category incrementally using the built-in sumReducer()
  totalsByCategory = orders.mapReduce(
    SKStore.SID::keyType,
    SKStore.IntFile::type,
    ctx,
    SKStore.DirName::create("/totals/"),
    (_ctx, writer, _orderId, values) ~> {
      order = values.first;
      writer.set(SKStore.SID(order.category), SKStore.IntFile(order.amount))
    },
    SKStore.sumReducer(),
  );

  ctx.update();
  print_string(`books=${totalsByCategory.get(ctx, SKStore.SID("books")).value}`);
  print_string(`coffee=${totalsByCategory.get(ctx, SKStore.SID("coffee")).value}`);

  // Update order #2 from 20 -> 45: only "books" updates in O(1)!
  orders.writeArray(ctx, SKStore.IID(2), Array[OrderFile("books", 45)]);
  ctx.update();
  print_string(`books=${totalsByCategory.get(ctx, SKStore.SID("books")).value}`)
}
```

Output:

```text
books=50
coffee=12
books=75
```

Built-in reducers include `SKStore.sumReducer()`, `SKStore.countReducer()`, `SKStore.minReducer()`, and `SKStore.maxReducer()`. You can also implement custom `EReducer<I, O>` classes for arbitrary incremental folds.

---

## 5. On-Demand & Memoizing Caches (`LHandle` & `MHandle`)

Use **`LHandle`** when only a small fraction of keys are ever queried (or for recursive demand-driven queries), and **`MHandle`** when you want an automatic equality-cutoff barrier in front of expensive downstream work:

```skip
fun main(): void {
  ctx = SKStore.Context::mcreate{};

  config = ctx.mkdir(
    SKStore.SID::keyType,
    SKStore.IntFile::type,
    SKStore.DirName::create("/config/"),
    Array[(SKStore.SID("tax_pct"), SKStore.IntFile(10))],
  );

  // LHandle: computed lazily only for requested keys, cached until invalidated
  quote = SKStore.LHandle::create(
    SKStore.IID::keyType,
    SKStore.IntFile::type,
    ctx,
    SKStore.DirName::create("/quote/"),
    (c, _self, amount) ~> {
      pct = config.get(c, SKStore.SID("tax_pct")).value;
      Array[SKStore.IntFile(amount.value + amount.value * pct / 100)]
    },
  );

  // MHandle: memoizes `isHighTax` and cuts off downstream if the Bool stays equal
  isHighTax = SKStore.MHandle::create(
    SKStore.UnitID::keyType,
    SKStore.BoolFile::type,
    ctx,
    SKStore.DirName::create("/high_tax/"),
    (c, _self, _unit) ~> {
      pct = config.get(c, SKStore.SID("tax_pct")).value;
      Array[SKStore.BoolFile(pct >= 20)]
    },
  );

  print_string(`quote(200) = ${quote.get(ctx, SKStore.IID(200)).value}`);
  print_string(`highTax = ${isHighTax.get(ctx, SKStore.UnitID::singleton).value}`);

  config.writeArray(ctx, SKStore.SID("tax_pct"), Array[SKStore.IntFile(25)]);
  ctx.update();

  print_string(`quote(200) = ${quote.get(ctx, SKStore.IID(200)).value}`);
  print_string(`highTax = ${isHighTax.get(ctx, SKStore.UnitID::singleton).value}`)
}
```

Output:

```text
quote(200) = 220
highTax = false
quote(200) = 250
highTax = true
```

---

## 6. Long-Running Services & Persistent State (`runWithGc`)

For services or tools that run many reactive transactions over time (and optionally persist state across restarts with `--init state.db` / `--data state.db`, backed by `state.db` + companion `state.db.blobs`), wrap your loop with **`SKStore.runWithGc`**. Each step receives a mutable `Context` and returns a `ContextOp` (`CContinue(...)` or `CStop(...)`). With Skip's default hybrid generational GC (`--gc`), transient scratch memory is collected automatically and each `runWithGc` step reclaims its temporary region in O(1) after commit; use `MemoryStrategy` / `DirStorage` (`DSPersisted`, `DSTransient`, `DSTransientHashed`) to keep large intermediate directories out of persistent storage:

```skip
fun main(): void {
  SKStore.runWithGc(SKStore.Context::create{}, ctx ~> {
    items = ctx.mkdir(
      SKStore.SID::keyType,
      SKStore.StringFile::type,
      SKStore.DirName::create("/items/"),
      Array[(SKStore.SID("hello"), SKStore.StringFile("world"))],
    );
    ctx.update();
    print_string(items.get(ctx, SKStore.SID("hello")).value);
    SKStore.CStop(None())
  })
}
```

---

## 7. Golden Rules Summary

Before scaling an SKStore pipeline to thousands of keys, keep these three rules in mind (see [SKStore.md](SKStore.md) for all 10):

1. **Point lookups, never full scans**: never call `dir.items(ctx)` inside a per-key `.map` — it depends on every key in `dir` and turns $N$ rows into $O(N^2)$ invalidations.
2. **Aggregate with `.mapReduce`**, not `.map` writing into a single key.
3. **Keep mapper closures stable**: capture lightweight `EHandle`s rather than changing data structures so `SKStore` can reuse directories across rebuilds.

---

## Next Steps

- Read the full [SKStore Guide](SKStore.md) for `FixpointDir`, `parallelMap`, `EagerFilter`, `MemoryStrategy` / `DirStorage`, `LazyDir` byte budgets, `dropDir`, subdirectories inside mappers, and transaction/diff APIs.
- Understand transient vs. persistent memory and `@gc` region scopes in [Hybrid Local GC](local-gc.md).
- Explore the [Core Language Reference](language.md) and [Tooling, FFI & Wasm](tooling-and-ffi.md).

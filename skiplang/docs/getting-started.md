# Getting Started with Skiplang

This guide walks you through installing the Skip toolchain, creating your first `skargo` project, building and running a native binary, writing a unit test, and compiling to WebAssembly.

---

## 1. Prerequisites

The Skip compiler (`skc`) requires **LLVM 20** (including `clang`, `lld`, and `wasm-ld` for WebAssembly targets) and **GNU Make 4.3+**.

### Linux (Debian / Ubuntu)

From a clone of `SkipLabs/skip`, you can install all build dependencies with:

```sh
./bin/apt-install.sh
```

Ensure LLVM 20 (`clang`, `lld`, `wasm-ld`) is on your `PATH`.

### macOS (Apple Silicon)

Install LLVM 20, `lld`, and GNU Make with Homebrew (macOS's default `make` 3.81 is too old for grouped targets):

```sh
brew install llvm@20 lld make
export PATH="$(brew --prefix make)/libexec/gnubin:$PATH:$(brew --prefix llvm@20)/bin"
```

---

## 2. Building & Installing the Toolchain

Clone `SkipLabs/skip` (with submodules for the bootstrap compiler) and build `skc`, `skargo`, `skfmt`, and `libstd.sklib`:

```sh
git clone --recursive https://github.com/SkipLabs/skip.git
cd skip/skiplang/compiler
make
```

Install the binaries and standard library into a prefix (for example `$HOME/.local`):

```sh
make install prefix="$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

Verify the installation:

```sh
skc --version
skargo --version
```

---

## 3. Your First `skargo` Project

Create a new package directory and initialize it with `skargo init`:

```sh
skargo init hello-skip
cd hello-skip
```

`skargo init` creates a `Skargo.toml` manifest and an empty `src/` directory. Update `Skargo.toml` to declare a binary target (`[[bin]]`) and the standard library (`std`) plus `sktest` for tests (pointing to your local `skip/skiplang/` checkout):

```toml
[package]
name = "hello-skip"
version = "0.1.0"

[[bin]]
name = "hello-skip"
main = "Hello.main"

[dependencies]
std = { path = "/path/to/skip/skiplang/prelude" }

[dev-dependencies]
sktest = { path = "/path/to/skip/skiplang/sktest" }
```

Create `src/Hello.sk`:

```skip
module Hello;

fun greet(name: String): String {
  `Hello, ${name}!`
}

fun main(): void {
  print_string(greet("Skip"))
}

module end;
```

Run it:

```sh
skargo run
```

Output:

```text
Hello, Skip!
```

---

## 4. Formatting, Checking, Testing & Release Builds

### Type-check without linking

```sh
skargo check
```

### Format source files

```sh
skargo fmt
```

(`skargo fmt` runs `skfmt -i` on all `*.sk` files in the package, skipping `target/`.)

### Write and run tests

Create `tests/HelloTest.sk` (test functions must live inside a `module` and carry `@test`):

```skip
module alias T = SKTest;
module HelloTest;

@test
fun testGreet(): void {
  T.expectEq(Hello.greet("World"), "Hello, World!");
  T.expectNe(Hello.greet("Skip"), "");
}

module end;
```

Run your test suite:

```sh
skargo test
```

Filter by suite or test name substring:

```sh
skargo test HelloTest
```

### Optimized release build

```sh
skargo build --release --out-dir ./bin
./bin/hello-skip
```

`dev` builds (`-O0`) and `release` builds (`--release -O2`) both use `skc`'s incremental reactive backend with the hybrid generational GC (`--gc`) enabled by default and per-unit `state.db` (+ companion `state.db.blobs`) caching under `target/.fingerprints/`, so subsequent edits recompile only affected functions and modules. For disposable CI builds where incremental state won't be reused, pass `--one-shot` to `skargo build` or `skargo test`.

---

## 5. Compiling Directly with `skc`

For single-file experiments without a `Skargo.toml`, you can invoke `skc` directly:

```sh
cat > quick.sk <<'EOF'
fun main(): void {
  print_string("Compiled directly with skc!")
}
EOF

skc -O2 -o quick quick.sk
./quick
```

---

## 6. Targeting WebAssembly (`wasm32-unknown-unknown`)

Every pure Skip package can be cross-compiled to WebAssembly with `--target wasm32-unknown-unknown`:

```sh
skargo build --target wasm32-unknown-unknown --release
```

See [Tooling, FFI & Wasm](tooling-and-ffi.md) for exporting functions with `@export("...")` and bridging strings/bytes/exceptions with TypeScript (`@skiplang/std`).

---

## 7. Editor Support

- **VS Code**: install the official [SkipLabs/vscode-skip](https://github.com/SkipLabs/vscode-skip) extension for syntax highlighting.
- **Tree-sitter**: the repository ships a maintained Tree-sitter grammar and highlight/tag queries in `skiplang/tree-sitter-skip/` for Neovim, Helix, Zed, and Emacs.

---

## Next Steps

- Walk through the language end-to-end in the [Language Tutorial](tutorial.md).
- Build reactive incremental pipelines step by step in the [SKStore Tutorial](skstore-tutorial.md) and [SKStore Guide](SKStore.md).
- Learn how Skip's default memory management works in [Hybrid Local GC](local-gc.md).
- Bookmark the [Core Language Reference](language.md) and [Standard Library Reference](stdlib.md).

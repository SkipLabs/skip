# Installation instructions

> **Mistral engineers (Docker / Blokhus):** you can skip local dependency setup and use the prebuilt multi-arch CI image `mistralaishared.azurecr.io/skip/ci:latest` directly on your laptop, Linux machine, or Blokhus sandbox — see [HACKING.md](HACKING.md#using-the-internal-ci-image-locally-and-on-blokhus).

## Skiplang tool chain

### Dependencies

You will need at least the following installed:

 * LLVM 20.
 * wasm-ld 20 (this is part of LLVM, but your distribution might split it into
   a separate package: your wasm-ld version must match your LLVM version).
 * typescript 5.7 or later.

On Debian/Ubuntu, you can use `./bin/apt-install.sh` to install these dependencies.

On macOS (Apple silicon), install LLVM 20, lld and GNU make with Homebrew. Put
LLVM's tools (`llvm-config`, `llvm-ar`, `llvm-ranlib`) on your `PATH` after the
system ones, so that Apple's clang stays the compiler, and GNU make before them:
the Makefiles need GNU make 4.3 or later (grouped targets), and Apple's `make`
is 3.81.

```sh
brew install llvm@20 lld make
export PATH="$(brew --prefix make)/libexec/gnubin:$PATH:$(brew --prefix llvm@20)/bin"
```

Executables are linked with lld because Apple's linker rejects the metadata
stored in `.sklib` archives.
 
### Building the toolchain

```sh
git clone --recursive https://github.com/mistralai/skip.git
cd skip
cd skiplang/compiler
make
```

> **Private submodule auth:** `skiplang/compiler/bootstrap` points to the private `mistralai/skiplang-bootstrap` repository. Ensure GitHub HTTPS (`gh auth setup-git`) or SSH credentials are configured before cloning.
>
> Migrating an existing `SkipLabs/skip` checkout, downstream repo (such as Mistigri), or feature branch? See [docs/migrating-from-skiplabs.md](docs/migrating-from-skiplabs.md).

### Installing the toolchain

```make install prefix=<installation_dir_prefix>```

`<installation_dir_prefix>/bin` and `<installation_dir_prefix>/lib` directories will be created.

Then make sure `<installation_dir_prefix>/bin` is available in `$PATH`.

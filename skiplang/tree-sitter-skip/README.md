# tree-sitter-skip

[Tree-sitter](https://tree-sitter.github.io/tree-sitter/) grammar for the [Skip](https://skiplabs.io) programming language, with syntax highlighting (`queries/highlights.scm`) and code navigation (`queries/tags.scm`) queries.

Generated files (`src/`, `bindings/`, `Cargo.toml`) are not tracked in git; regenerate them on demand with `tree-sitter-cli`.

## Usage & development

Install `tree-sitter-cli` (from `skiplang/tree-sitter-skip/`):

```bash
npm install
```

Regenerate the parser from `grammar.js`:

```bash
npx tree-sitter generate
```

Run the corpus, highlighting, and code-navigation tag tests:

```bash
npx tree-sitter test
```

Parse every valid `.sk` file in this repository to verify zero regressions:

```bash
git ls-files '../../*.sk' | grep -v 'invalid_tests/' | xargs npx tree-sitter parse --quiet --stat
```

Inspect extracted code-navigation tags on a Skip file:

```bash
printf '{"parser-directories":["%s"]}\n' "$(dirname "$PWD")" > /tmp/ts-config.json
npx tree-sitter tags --config-path /tmp/ts-config.json ../arparser/src/error.sk
```

## Publishing for GitHub code navigation

`queries/tags.scm` follows [GitHub code navigation](https://github.com/github/code-navigation) conventions (`@definition.{module,class,trait,type,function,method,constant,field}` and `@reference.call`). To generate the Rust crate bindings from `tree-sitter.json` and publish `tree-sitter-skip` to [crates.io](https://crates.io):

```bash
npx tree-sitter init --update
npx tree-sitter generate
cargo test
cargo publish
```

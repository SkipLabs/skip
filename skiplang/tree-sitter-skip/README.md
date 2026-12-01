# tree-sitter-skip

[Tree-sitter](https://tree-sitter.github.io/tree-sitter/) grammar for the [Skip](https://github.com/SkipLabs/skip) programming language, with syntax highlighting (`queries/highlights.scm`) and code navigation (`queries/tags.scm`) queries.

## Usage (Rust)

```rust
let code = r#"
fun greet(name: String): String {
  `Hello, ${name}!`
}
"#;
let mut parser = tree_sitter::Parser::new();
parser
    .set_language(&tree_sitter_skip::LANGUAGE.into())
    .expect("Error loading Skip parser");
let tree = parser.parse(code, None).unwrap();
assert!(!tree.root_node().has_error());
```

## Development

Generated files (`src/`, `bindings/`, `Cargo.toml`) are not tracked in git. From `skiplang/tree-sitter-skip/`:

```bash
npm install
npx tree-sitter generate
npx tree-sitter test
```

## Releasing

Publishing to [crates.io](https://crates.io/crates/tree-sitter-skip) is automated via crates.io Trusted Publishing (OIDC) in [`.github/workflows/tree-sitter-skip.yml`](../../.github/workflows/tree-sitter-skip.yml): bump `metadata.version` in `tree-sitter.json` (and `version` in `package.json`), merge to `main`, and push tag `tree-sitter-skip-vX.Y.Z`.

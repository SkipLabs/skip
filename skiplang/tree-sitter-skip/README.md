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

## Publishing to crates.io (GitHub code navigation)

`queries/tags.scm` follows [GitHub code navigation](https://github.com/github/code-navigation) conventions (`@definition.{module,class,trait,type,function,method,constant,field}` and `@reference.call`).

Publishing is automated by [`.github/workflows/tree-sitter-skip.yml`](../../.github/workflows/tree-sitter-skip.yml):

1. **First-time release (`0.1.0`)**: crates.io requires an API token before Trusted Publishing can be configured on a new crate:
   - Sign in to [crates.io](https://crates.io) with your GitHub account, verify your email, and create a `publish-new` + `publish-update` token under **Account Settings → API Tokens**.
   - Add it as a GitHub Actions secret named `CARGO_REGISTRY_TOKEN` in `SkipLabs/skip` (Settings → Secrets and variables → Actions).
   - Push the release tag `git tag tree-sitter-skip-v0.1.0 && git push origin tree-sitter-skip-v0.1.0` (or trigger the `tree-sitter-skip` workflow manually with `publish: true`).
2. **Switch to tokenless Trusted Publishing (recommended after `0.1.0`)**:
   - On `https://crates.io/crates/tree-sitter-skip/settings`, add a **Trusted Publisher** for GitHub Actions: owner `SkipLabs`, repository `skip`, workflow `tree-sitter-skip.yml`.
   - Delete the `CARGO_REGISTRY_TOKEN` secret from GitHub Actions and revoke the static token on crates.io — all future `tree-sitter-skip-v*` releases authenticate automatically via OIDC.
3. **Future releases**: bump `metadata.version` in `tree-sitter.json` (and `version` in `package.json`), merge to `main`, and push tag `tree-sitter-skip-vX.Y.Z`.

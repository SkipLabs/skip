# Review: `fix/gc-inline-alloc-zero-header` (Passe 4)

- **Branche** : `fix/gc-inline-alloc-zero-header`
- **Tip examiné** : `356b6a875` (22 commits de retard sur `upstream/main` `48325369f`)
- **Delta depuis la Passe 3 (`046d2c827` -> `356b6a875`)** : suppression de `! store i64 0, ptr %p, align 8` dans `skiplang/compiler/tests/reactive/codegen/escape-O2.ll-must`.
- **Vérification locale** :
  - `git log -p` sur `escape-O2.ll-must` confirme que `! store i64 0, ptr %p, align 8` avait été introduit par `c8f97637c` pour vérifier « absence of fast-path header zeroing », soit exactement le comportement intentionnellement inversé par ce correctif ; toutes les assertions d'escape analysis et de coalescing (`in sk.*: = N @SKIP_gc_alloc_*` / `set_alloc_bit*`) restent intactes.
  - `git merge-tree --write-tree upstream/main HEAD` échoue avec un conflit de fusion sur `skiplang/prelude/Skargo.toml` (`upstream/main` `48325369f` a monté `std` à `0.43.0` tandis que la branche modifie `0.42.0` -> `0.42.1`).
- **Verdict** : **`reviewed` (points à corriger)** — le code et la mise à jour d'`escape-O2.ll-must` sont sains, mais un rebase sur `upstream/main` avec résolution du bump `Skargo.toml` à `0.43.1` est requis avant intégration.

---

## Point validé (bloquant pour le merge)

### 1. [Haute — Conflit de fusion / semver] Conflit sur `skiplang/prelude/Skargo.toml` contre `upstream/main` (`48325369f`)
- **Localisation** : `skiplang/prelude/Skargo.toml:3` (et message de commit)
- **Modèles** : `azure_ai/claude-opus-5-5`, `vertex_ai/gemini-4-neon`, `mistral/mistral-large-4` (confirmé par `git merge-tree --write-tree upstream/main HEAD`)
- **Scénario d'échec** : `upstream/main` (`48325369f`) contient désormais `version = "0.43.0"` dans `skiplang/prelude/Skargo.toml`. Le commit `356b6a875` (basé sur `51472462e`) change `0.42.0` -> `0.42.1`, ce qui provoque un conflit de fusion et rétrograderait `std` si `0.42.1` était conservé.
- **Correctif proposé** :
  1. Rebaser `fix/gc-inline-alloc-zero-header` sur `upstream/main` (`48325369f`).
  2. Résoudre `skiplang/prelude/Skargo.toml` en passant `version = "0.43.0"` -> `version = "0.43.1"`.
  3. Mettre à jour la ligne correspondante du message de commit (`0.42.1` -> `0.43.1`).

---

## Points par modèle (Passe 4)

- **`azure_ai/claude-opus-5-5`** : suppression dans `escape-O2.ll-must` saine ; rebase sur `upstream/main` + bump `0.43.1` requis (**Point #1**).
- **`vertex_ai/gemini-4-neon`** : suppression dans `escape-O2.ll-must` saine ; conflit/version `Skargo.toml` `0.42.1` vs `0.43.0` bloquant (**Point #1**).
- **`mistral/mistral-large-4`** : suppression dans `escape-O2.ll-must` saine ; rebase sur `upstream/main` + bump `0.43.1` requis (**Point #1**).

/**
 * Copyright (c) SkipLabs, Inc.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "runtime.h"

// Default opt-in for C runtime CLI parsing (`--init`, `--data`, `--capacity`).
// Kept in its own archive member so any Skip program that exports
// `SKIP_disable_runtime_cli_args` (returning non-zero) overrides it cleanly on
// ELF, Mach-O, and ThinLTO without breaking downstream binaries (`skjs`,
// `mistigri`, etc.) that still rely on C runtime flag parsing.
__attribute__((weak)) int32_t SKIP_disable_runtime_cli_args(void) {
  return 0;
}

"""Reactive backend -O2 codegen suite via tests/reactive/codegen/run.sh."""

import os
import unittest

import test_reactive_backend as base


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN") and os.environ.get("SKC_SYSROOT_DIR"),
    "Set SKC_COMPILER_BIN and SKC_SYSROOT_DIR",
)
class ReactiveBackendOptTests(unittest.TestCase):
    def test_reactive_codegen_o2(self):
        base.run_reactive_codegen(self, "o2")


if __name__ == "__main__":
    unittest.main()

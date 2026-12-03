"""Reactive backend -O2 codegen suite via tests/reactive/codegen/run.sh."""

import os
import unittest

import test_reactive_backend as base


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN") and os.environ.get("SKC_SYSROOT_DIR"),
    "Set SKC_COMPILER_BIN and SKC_SYSROOT_DIR",
)
class ReactiveBackendOptTests(base.ReactiveBackendTests):
    def test_reactive_codegen_o0_and_cli(self):
        pass

    def test_reactive_codegen_o2(self):
        self.run_mode("o2")


if __name__ == "__main__":
    unittest.main()

"""Reactive backend -O2 codegen suite via tests/reactive/codegen/run.sh."""

import os
import unittest

import test_reactive_backend as base


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN") and os.environ.get("SKC_SYSROOT_DIR"),
    "Set SKC_COMPILER_BIN and SKC_SYSROOT_DIR",
)
class ReactiveBackendOptTests(unittest.TestCase):
    pass


base.attach_case_tests(ReactiveBackendOptTests, "o2", base.o2_case_groups())


if __name__ == "__main__":
    unittest.main()

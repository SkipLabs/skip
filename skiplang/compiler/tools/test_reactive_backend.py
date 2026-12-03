"""Reactive backend codegen suite via tests/reactive/codegen/run.sh."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent
RUN_SH = TOOLS.parent / "tests" / "reactive" / "codegen" / "run.sh"


def find_llvm_bin():
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin and (Path(env_bin) / "opt").exists():
        return env_bin
    for candidate in ("/usr/lib/llvm-20/bin",):
        if (Path(candidate) / "opt").exists():
            return candidate
    opt = shutil.which("opt")
    return str(Path(opt).resolve().parent) if opt else "/usr/lib/llvm-20/bin"


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN") and os.environ.get("SKC_SYSROOT_DIR"),
    "Set SKC_COMPILER_BIN and SKC_SYSROOT_DIR",
)
class ReactiveBackendTests(unittest.TestCase):
    def run_mode(self, mode):
        with tempfile.TemporaryDirectory(
            prefix=f"reactive-codegen-{mode}-"
        ) as tmp:
            root = Path(tmp)
            skc_dir = root / "skc_dir"
            skc_dir.mkdir()
            (skc_dir / "skc").symlink_to(os.environ["SKC_COMPILER_BIN"])
            (skc_dir / "deps").symlink_to(os.environ["SKC_SYSROOT_DIR"])
            out_dir = root / "out"
            env = dict(os.environ, LLVM_BIN=find_llvm_bin(), REACTIVE_MODE=mode)
            result = subprocess.run(
                ["bash", str(RUN_SH), str(skc_dir), str(out_dir)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=1200,
            )
            self.assertEqual(result.returncode, 0, result.stdout)

    def test_reactive_codegen_o0_and_cli(self):
        self.run_mode("o0")


if __name__ == "__main__":
    unittest.main()

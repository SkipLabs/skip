"""End-to-end cross-binary state.db hot reload regression test wrapper."""

import os
from pathlib import Path
import subprocess
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN") and os.environ.get("SKC_SYSROOT_DIR"),
    "Set SKC_COMPILER_BIN and SKC_SYSROOT_DIR (via run_backend_tests.py)",
)
class HotReloadE2ETests(unittest.TestCase):
    def _run_scenario(self, scenario: str) -> None:
        tools_dir = Path(__file__).resolve().parent
        script = (
            tools_dir.parent
            / "tests"
            / "reactive"
            / "codegen"
            / "test-hot-reload.sh"
        )
        sysroot = Path(os.environ["SKC_SYSROOT_DIR"])
        std_sklib = sysroot / "libstd.sklib"
        if not std_sklib.is_file():
            candidates = sorted(
                sysroot.glob("libstd-*.sklib"),
                key=lambda p: (p.stat().st_mtime_ns, p.name),
                reverse=True,
            )
            self.assertTrue(candidates, f"No libstd*.sklib found in {sysroot}")
            std_sklib = candidates[0]
        env = dict(
            os.environ,
            SKC=os.environ["SKC_COMPILER_BIN"],
            STD_SKLIB=str(std_sklib),
        )
        result = subprocess.run(
            ["bash", str(script), "--scenario", scenario],
            env=env,
            capture_output=True,
            text=True,
            timeout=360,
        )
        self.assertEqual(
            result.returncode,
            0,
            msg=(
                f"test-hot-reload.sh --scenario {scenario} failed "
                f"(rc={result.returncode}):\n"
                f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            ),
        )
        self.assertIn("state-db hot reload E2E: OK", result.stdout)

    def test_hot_reload_core(self):
        self._run_scenario("core")

    def test_hot_reload_advanced_o0_chain(self):
        self._run_scenario("adv-o0-chain")

    def test_hot_reload_advanced_o0_concurrent(self):
        self._run_scenario("adv-o0-conc")

    def test_hot_reload_advanced_o0_scc(self):
        self._run_scenario("adv-o0-scc")

    def test_hot_reload_advanced_o2(self):
        self._run_scenario("adv-o2")

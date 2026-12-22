"""End-to-end tests for the Skapi ReactiveGraphService CLI surface of skc."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN")
    or os.environ.get("SKC_FUNCTION_TEST_COMPILER"),
    "Set SKC_COMPILER_BIN or SKC_FUNCTION_TEST_COMPILER to an skc binary",
)
class SkcServiceTests(unittest.TestCase):
    def setUp(self):
        self.compiler = (
            os.environ.get("SKC_COMPILER_BIN")
            or os.environ["SKC_FUNCTION_TEST_COMPILER"]
        )
        self.sysroot = os.environ.get("SKC_SYSROOT_DIR") or os.environ.get(
            "SKC_FUNCTION_TEST_SYSROOT"
        )
        self.tmp = tempfile.TemporaryDirectory(prefix="skip-skc-service-")
        self.tmpdir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def sysroot_args(self):
        return ["--sysroot", self.sysroot] if self.sysroot else []

    def run_skc(self, *args):
        cmd = [self.compiler, *args]
        return subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            cwd=self.tmpdir,
            timeout=120,
        )

    def write_source(self, name, body):
        path = self.tmpdir / name
        path.write_text(body, encoding="utf-8")
        return path

    def test_version_and_status_subcommands(self):
        ver = self.run_skc("version")
        self.assertEqual(ver.returncode, 0, ver.stderr)
        ver_json = json.loads(ver.stdout)
        self.assertEqual(ver_json["name"], "skc")
        self.assertIn("skc ", ver_json["version"])

        status = self.run_skc("status")
        self.assertEqual(status.returncode, 0, status.stderr)
        status_json = json.loads(status.stdout)
        self.assertEqual(status_json["service"], "skc")
        self.assertFalse(status_json["oneShot"])
        self.assertIsNone(status_json["stateDb"])
        self.assertIsNone(status_json["slot"])

    def test_leading_global_service_flags(self):
        one_shot = self.run_skc("--one-shot", "status")
        self.assertEqual(one_shot.returncode, 0, one_shot.stderr)
        data = json.loads(one_shot.stdout)
        self.assertTrue(data["oneShot"])

        db_path = str(self.tmpdir / "svc.db")
        with_db = self.run_skc(
            "--state-db", db_path, "--slot", "unit", "status"
        )
        self.assertEqual(with_db.returncode, 0, with_db.stderr)
        data_db = json.loads(with_db.stdout)
        self.assertEqual(data_db["stateDb"], db_path)
        self.assertEqual(data_db["slot"], "unit")

        eq_db = self.run_skc(f"--state-db={db_path}", "status")
        self.assertEqual(eq_db.returncode, 0, eq_db.stderr)
        self.assertEqual(json.loads(eq_db.stdout)["stateDb"], db_path)

    def test_openapi_and_help(self):
        spec_proc = self.run_skc("openapi")
        self.assertEqual(spec_proc.returncode, 0, spec_proc.stderr)
        spec = json.loads(spec_proc.stdout)
        self.assertEqual(spec["openapi"], "3.1.0")
        self.assertEqual(spec["info"]["title"], "skc")
        for path in ("/version", "/status", "/check", "/build"):
            self.assertIn(path, spec["paths"])

        help_proc = self.run_skc("--help")
        self.assertEqual(help_proc.returncode, 0, help_proc.stderr)
        for sub in ("version", "status", "openapi", "check", "build"):
            self.assertIn(sub, help_proc.stdout)
        for flag in ("--plan", "--emit", "--sysroot", "--one-shot"):
            self.assertIn(flag, help_proc.stdout)

    def test_check_success_and_compile_error(self):
        good = self.write_source(
            "good.sk", 'fun main(): void { print_string("ok") }\n'
        )
        res = self.run_skc("check", *self.sysroot_args(), str(good))
        self.assertEqual(res.returncode, 0, res.stderr)
        payload = json.loads(res.stdout)
        self.assertEqual(payload["status"], "ok")
        self.assertTrue(payload["check"])
        self.assertNotIn("output", payload)
        self.assertNotIn("emit", payload)

        bad = self.write_source(
            "bad.sk", 'fun main(): void { x: Int = "no" }\n'
        )
        bad_res = self.run_skc("check", *self.sysroot_args(), str(bad))
        self.assertNotEqual(bad_res.returncode, 0)

    def test_build_executable_and_llvm_ir(self):
        src = self.write_source(
            "hello.sk", 'fun main(): void { print_string("hello-service") }\n'
        )
        out_bin = self.tmpdir / "hello_bin"
        res = self.run_skc(
            "build", *self.sysroot_args(), "-o", str(out_bin), str(src)
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        payload = json.loads(res.stdout)
        self.assertEqual(payload["status"], "ok")
        self.assertEqual(payload["output"], str(out_bin))
        self.assertEqual(payload["emit"], "link")
        self.assertFalse(payload["check"])

        run = subprocess.run(
            [str(out_bin)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=30,
        )
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout.strip(), "hello-service")

        out_ll = self.tmpdir / "hello.ll"
        ir_res = self.run_skc(
            "build",
            *self.sysroot_args(),
            "--emit",
            "llvm-ir",
            "-o",
            str(out_ll),
            str(src),
        )
        self.assertEqual(ir_res.returncode, 0, ir_res.stderr)
        self.assertTrue(out_ll.exists())

    def test_rejects_flag_injection_and_stdout_output(self):
        src = self.write_source(
            "ok.sk", 'fun main(): void { print_string("ok") }\n'
        )
        dash_out = self.run_skc("build", "-o", "-", str(src))
        self.assertNotEqual(dash_out.returncode, 0)

        bad_flag = self.run_skc("check", "--unknown-injected-flag", str(src))
        self.assertNotEqual(bad_flag.returncode, 0)

    def test_legacy_cli_backward_compatibility(self):
        ver = self.run_skc("--version")
        self.assertEqual(ver.returncode, 0, ver.stderr)
        self.assertTrue(ver.stdout.startswith("skc "))

        ver_short = self.run_skc("-V")
        self.assertEqual(ver_short.returncode, 0, ver_short.stderr)
        self.assertTrue(ver_short.stdout.startswith("skc "))

        src = self.write_source(
            "legacy.sk", 'fun main(): void { print_string("legacy") }\n'
        )
        chk = self.run_skc("--check", *self.sysroot_args(), str(src))
        self.assertEqual(chk.returncode, 0, chk.stderr)

    def test_compile_is_cli_only_not_in_openapi(self):
        spec_proc = self.run_skc("openapi")
        self.assertEqual(spec_proc.returncode, 0, spec_proc.stderr)
        spec = json.loads(spec_proc.stdout)
        self.assertNotIn("/compile", spec["paths"])

    def test_rejected_flag_combos_exit_2_without_creating_state_db(self):
        src = self.write_source(
            "ok.sk", 'fun main(): void { print_string("ok") }\n'
        )
        bad_db = self.tmpdir / "should_not_exist.db"
        res = self.run_skc("--state-db", str(bad_db), "--init", "img", str(src))
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertFalse(res.stderr.lstrip().startswith("{"))
        self.assertIn("--state-db", res.stderr)
        self.assertFalse(bad_db.exists())

    def test_version_short_circuits_without_opening_state_db(self):
        missing_db = self.tmpdir / "version_should_not_exist.db"
        res = self.run_skc("--state-db", str(missing_db), "-V")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue(res.stdout.startswith("skc "))
        self.assertFalse(missing_db.exists())

        bad_parent_db = self.tmpdir / "nonexistent_dir" / "x.db"
        res2 = self.run_skc("--state-db", str(bad_parent_db), "--version")
        self.assertEqual(res2.returncode, 0, res2.stderr)
        self.assertTrue(res2.stdout.startswith("skc "))

    def test_raw_cli_error_is_plain_text_not_json(self):
        res = self.run_skc("--opt-level")
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse(res.stderr.lstrip().startswith("{"))


if __name__ == "__main__":
    unittest.main()

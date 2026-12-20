#!/usr/bin/env python3
"""Tests for bin/skip-session.sh using a fake Vibe executable."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import uuid

LAUNCHER = Path(__file__).with_name("skip-session.sh")
FIXTURES = Path(__file__).parent / "tests" / "fixtures"
SESSION_ID = "123e4567-e89b-42d3-a456-426614174000"


class SkipSessionTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.bin_dir = self.root / "bin"
        self.bin_dir.mkdir()
        self.launcher = self.bin_dir / "skip-session.sh"
        shutil.copyfile(LAUNCHER, self.launcher)
        shutil.copyfile(
            LAUNCHER.with_name("skip-session-prompt.md"),
            self.bin_dir / "skip-session-prompt.md",
        )
        (self.root / ".git").write_text("gitdir: /nonexistent\n")
        self.log_path = self.root / "vibe.json"
        fake_vibe = self.bin_dir / "vibe"
        shutil.copyfile(FIXTURES / "fake_vibe.py", fake_vibe)
        fake_vibe.chmod(0o755)
        self.env = os.environ.copy()
        self.env["PATH"] = f"{self.bin_dir}{os.pathsep}{self.env['PATH']}"
        self.env["FAKE_VIBE_LOG"] = str(self.log_path)
        self.env["SKIP_SESSION_BRANCH"] = "test-session"
        for name in (
            "SKIP_SAFE_TIMEOUT",
            "SKIP_SAFE_IDLE_TIMEOUT",
            "SKIP_SAFE_LOCK",
            "SKIP_SAFE_LOCK_ROOT",
            "SKIP_SESSION_ID",
        ):
            self.env.pop(name, None)

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def run_launcher(self, *arguments: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", str(self.launcher), *arguments],
            env=self.env,
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )

    def read_call(self) -> dict[str, object]:
        return json.loads(self.log_path.read_text())

    def test_new_session_has_id_defaults_and_safety_prompt(self) -> None:
        result = self.run_launcher()
        self.assertEqual(result.returncode, 0, result.stderr)
        call = self.read_call()
        argv = call["argv"]
        env = call["env"]
        session_id = argv[argv.index("--session-id") + 1]
        self.assertEqual(str(uuid.UUID(session_id)), session_id)
        self.assertEqual(argv[argv.index("--worktree") + 1], "test-session")
        self.assertIn("safe Skip development session", argv[-1])
        self.assertEqual(env["SKIP_SESSION_ID"], session_id)
        self.assertEqual(env["SKIP_SAFE_TIMEOUT"], "1800")
        self.assertEqual(env["SKIP_SAFE_IDLE_TIMEOUT"], "300")
        self.assertEqual(env["SKIP_SAFE_LOCK"], "1")
        self.assertEqual(env["SKIP_SAFE_LOCK_ROOT"], str(self.root))
        self.assertIn(session_id, result.stderr)

    def test_headless_prompt_is_appended_to_safety_prompt(self) -> None:
        self.env["SKIP_SAFE_TIMEOUT"] = "12"
        self.env["SKIP_SAFE_IDLE_TIMEOUT"] = "3"
        self.env["SKIP_SAFE_LOCK"] = "0"
        result = self.run_launcher("-p", "Check the build", "--max-turns", "1")
        self.assertEqual(result.returncode, 0, result.stderr)
        call = self.read_call()
        argv = call["argv"]
        prompt = argv[argv.index("-p") + 1]
        self.assertIn("safe Skip development session", prompt)
        self.assertIn("Check the build", prompt)
        self.assertEqual(argv[-2:], ["--max-turns", "1"])
        self.assertEqual(call["env"]["SKIP_SAFE_TIMEOUT"], "12")
        self.assertEqual(call["env"]["SKIP_SAFE_IDLE_TIMEOUT"], "3")
        self.assertEqual(call["env"]["SKIP_SAFE_LOCK"], "0")

    def test_resume_reuses_id_without_seeding_prompt(self) -> None:
        result = self.run_launcher("--resume", SESSION_ID, "--max-turns", "1")
        self.assertEqual(result.returncode, 0, result.stderr)
        call = self.read_call()
        argv = call["argv"]
        self.assertEqual(argv[argv.index("--resume") + 1], SESSION_ID)
        self.assertNotIn("--session-id", argv)
        self.assertFalse(
            any("safe Skip development session" in arg for arg in argv)
        )
        self.assertEqual(call["env"]["SKIP_SESSION_ID"], SESSION_ID)

    def test_main_branch_is_rejected(self) -> None:
        self.env["SKIP_SESSION_BRANCH"] = "main"
        result = self.run_launcher()
        self.assertEqual(result.returncode, 2)
        self.assertIn("dedicated worktree", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_missing_resume_id_is_rejected(self) -> None:
        result = self.run_launcher("--resume")
        self.assertEqual(result.returncode, 2)
        self.assertIn("usage:", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_empty_headless_prompt_is_rejected(self) -> None:
        result = self.run_launcher("-p", "")
        self.assertEqual(result.returncode, 2)
        self.assertIn("non-empty prompt", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_misplaced_headless_flag_is_rejected(self) -> None:
        result = self.run_launcher("--max-turns", "1", "-p", "text")
        self.assertEqual(result.returncode, 2)
        self.assertIn("usage:", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_branch_with_slash_is_rejected(self) -> None:
        self.env["SKIP_SESSION_BRANCH"] = "vibe/test-session"
        result = self.run_launcher()
        self.assertEqual(result.returncode, 2)
        self.assertIn("one portable path segment", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_conflicting_resume_flag_after_prompt_is_rejected(self) -> None:
        result = self.run_launcher("-p", "text", "--resume", SESSION_ID)
        self.assertEqual(result.returncode, 2)
        self.assertIn("managed by the launcher", result.stderr)
        self.assertNotIn("Skip safe session ID:", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_empty_positional_with_resume_is_rejected(self) -> None:
        result = self.run_launcher("", "--resume", SESSION_ID)
        self.assertEqual(result.returncode, 2)
        self.assertIn("usage:", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_conflicting_session_id_on_resume_is_rejected(self) -> None:
        result = self.run_launcher(
            "--resume", SESSION_ID, "--session-id", str(uuid.uuid4())
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("managed by the launcher", result.stderr)
        self.assertFalse(self.log_path.exists())

    def test_plain_checkout_is_rejected(self) -> None:
        (self.root / ".git").unlink()
        (self.root / ".git").mkdir()
        result = self.run_launcher()
        self.assertEqual(result.returncode, 2)
        self.assertIn("linked git worktree", result.stderr)
        self.assertFalse(self.log_path.exists())


if __name__ == "__main__":
    unittest.main()

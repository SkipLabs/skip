#!/usr/bin/env python3
"""Tests for bin/safe-run.py; uses no real Docker containers."""

from __future__ import annotations

import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

WRAPPER = Path(__file__).with_name("safe-run.py")
FIXTURES = Path(__file__).parent / "tests" / "fixtures"
SPEC = importlib.util.spec_from_file_location("safe_run", WRAPPER)
assert SPEC is not None and SPEC.loader is not None
safe_run = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(safe_run)
PYTHON = sys.executable


def wrapper_env() -> dict[str, str]:
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["SKIP_SAFE_LOCK"] = "0"
    env.pop("SKIP_SAFE_TIMEOUT", None)
    env.pop("SKIP_SAFE_IDLE_TIMEOUT", None)
    env.pop("SKIP_SAFE_LOCK_ROOT", None)
    env.pop("SKIP_SESSION_ID", None)
    return env


def wrapper_command(arguments: list[str]) -> list[str]:
    return [PYTHON, str(WRAPPER), "--kill-grace", "0.1", *arguments]


def process_running(pid: int) -> bool:
    result = subprocess.run(
        ["ps", "-p", str(pid), "-o", "stat="],
        capture_output=True,
        text=True,
        check=False,
    )
    stat = result.stdout.strip()
    return bool(stat) and not stat.startswith("Z")


def wait_for_process_exit(pid: int) -> bool:
    deadline = time.monotonic() + 3.0
    while time.monotonic() < deadline:
        if not process_running(pid):
            return True
        time.sleep(0.05)
    return False


def stop_process(process: subprocess.Popen[str]) -> None:
    if process.poll() is None:
        process.terminate()
    try:
        process.communicate(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()


class SafeRunTests(unittest.TestCase):
    def run_wrapper(
        self,
        arguments: list[str],
        *,
        cwd: str | None = None,
        env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            wrapper_command(arguments),
            cwd=cwd,
            env=env or wrapper_env(),
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )

    def test_preserves_output_and_exit_status(self) -> None:
        code = (
            "import sys\n"
            "print('standard output')\n"
            "print('standard error', file=sys.stderr)\n"
            "sys.exit(7)\n"
        )
        result = self.run_wrapper(
            ["--timeout", "2", "--idle-timeout", "1", "--", PYTHON, "-c", code]
        )
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertIn("standard output", result.stdout)
        self.assertIn("standard error", result.stderr)

    def test_output_resets_idle_timeout(self) -> None:
        code = (
            "import time\n"
            "for index in range(5):\n"
            "    print(index, flush=True)\n"
            "    time.sleep(0.15)\n"
        )
        result = self.run_wrapper(
            [
                "--timeout",
                "3",
                "--idle-timeout",
                "0.3",
                "--",
                PYTHON,
                "-c",
                code,
            ]
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(result.stdout.splitlines()), 5)

    def test_idle_timeout_kills_the_whole_process_group(self) -> None:
        code = (
            "import subprocess,sys,time\n"
            "child = subprocess.Popen([sys.executable, '-c', "
            "'import time; time.sleep(60)'])\n"
            "print(child.pid, flush=True)\n"
            "time.sleep(60)\n"
        )
        process = subprocess.Popen(
            wrapper_command(
                [
                    "--timeout",
                    "5",
                    "--idle-timeout",
                    "0.2",
                    "--",
                    PYTHON,
                    "-c",
                    code,
                ]
            ),
            env=wrapper_env(),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.addCleanup(stop_process, process)
        assert process.stdout is not None
        first_line = process.stdout.readline()
        child_pid = int(first_line.strip())
        _out, stderr = process.communicate(timeout=8)
        self.assertEqual(process.returncode, 125, stderr)
        self.assertIn("no output for 0.2s", stderr)
        self.assertTrue(
            wait_for_process_exit(child_pid), f"child {child_pid} survives"
        )

    def test_total_timeout_applies_even_with_continuous_output(self) -> None:
        code = (
            "import subprocess,sys,time\n"
            "child = subprocess.Popen([sys.executable, '-c', "
            "'import time; time.sleep(60)'])\n"
            "print(child.pid, flush=True)\n"
            "while True:\n"
            "    print('tick', flush=True)\n"
            "    time.sleep(0.05)\n"
        )
        result = self.run_wrapper(
            [
                "--timeout",
                "0.35",
                "--idle-timeout",
                "1",
                "--",
                PYTHON,
                "-c",
                code,
            ]
        )
        self.assertEqual(result.returncode, 124, result.stderr)
        lines = result.stdout.splitlines()
        self.assertGreaterEqual(len(lines), 2)
        self.assertTrue(
            wait_for_process_exit(int(lines[0])), "grandchild survives"
        )
        self.assertIn("total timeout (0.35s) expired", result.stderr)

    def test_worktree_lock_rejects_a_concurrent_command(self) -> None:
        with (
            tempfile.TemporaryDirectory() as temporary,
            tempfile.TemporaryDirectory() as elsewhere,
        ):
            root = Path(temporary)
            (root / ".git").mkdir()
            env = wrapper_env()
            env["SKIP_SAFE_LOCK"] = "1"
            lock_args = ["--lock-root", temporary]
            first = subprocess.Popen(
                wrapper_command(
                    [
                        *lock_args,
                        "--timeout",
                        "3",
                        "--idle-timeout",
                        "0",
                        "--",
                        PYTHON,
                        "-c",
                        "import time; print('ready', flush=True); time.sleep(0.8)",
                    ]
                ),
                cwd=elsewhere,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            self.addCleanup(stop_process, first)
            assert first.stdout is not None
            self.assertEqual(first.stdout.readline().strip(), "ready")
            second = self.run_wrapper(
                [
                    *lock_args,
                    "--timeout",
                    "2",
                    "--idle-timeout",
                    "0",
                    "--",
                    PYTHON,
                    "-c",
                    "pass",
                ],
                cwd=elsewhere,
                env=env,
            )
            self.assertEqual(second.returncode, 75, second.stderr)
            self.assertIn("another wrapped command is active", second.stderr)
            _out, stderr = first.communicate(timeout=5)
            self.assertEqual(first.returncode, 0, stderr)
            third = self.run_wrapper(
                [
                    *lock_args,
                    "--timeout",
                    "2",
                    "--idle-timeout",
                    "0",
                    "--",
                    PYTHON,
                    "-c",
                    "pass",
                ],
                cwd=elsewhere,
                env=env,
            )
            self.assertEqual(third.returncode, 0, third.stderr)

    def test_docker_run_is_labeled_and_cleaned_up(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            binary_dir = root / "bin"
            binary_dir.mkdir()
            log_path = root / "docker.jsonl"
            fake_docker = binary_dir / "docker"
            shutil.copyfile(FIXTURES / "fake_docker.py", fake_docker)
            fake_docker.chmod(0o755)
            env = wrapper_env()
            env["FAKE_DOCKER_LOG"] = str(log_path)
            env["SKIP_SESSION_ID"] = "session-test"
            process = subprocess.Popen(
                wrapper_command(
                    [
                        "--timeout",
                        "30",
                        "--idle-timeout",
                        "30",
                        "--",
                        str(fake_docker),
                        "run",
                        "--rm",
                        "example-image",
                    ]
                ),
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            self.addCleanup(stop_process, process)
            assert process.stdout is not None
            self.assertEqual(
                process.stdout.readline().strip(), "container-started"
            )
            process.terminate()
            _out, stderr = process.communicate(timeout=8)
            self.assertEqual(process.returncode, 143, stderr)
            self.assertIn("received signal 15", stderr)
            calls = [
                json.loads(line) for line in log_path.read_text().splitlines()
            ]
            run_call = calls[0]
            self.assertEqual(run_call[0], "run")
            labels = [
                run_call[index + 1]
                for index, argument in enumerate(run_call)
                if argument == "--label"
            ]
            run_labels = [
                label
                for label in labels
                if label.startswith(safe_run.RUN_LABEL + "=")
            ]
            self.assertEqual(len(run_labels), 1)
            self.assertIn(f"{safe_run.SESSION_LABEL}=session-test", labels)
            run_id = run_labels[0].split("=", 1)[1]
            ps_call = next(call for call in calls if call[0] == "ps")
            self.assertIn(f"label={safe_run.RUN_LABEL}={run_id}", ps_call)
            rm_call = next(call for call in calls if call[0] == "rm")
            self.assertEqual(rm_call[:2], ["rm", "-f"])
            self.assertIn("fake-container-id", rm_call)

    def test_detached_docker_is_rejected_before_start(self) -> None:
        result = self.run_wrapper(
            [
                "--timeout",
                "2",
                "--idle-timeout",
                "1",
                "--",
                "docker",
                "run",
                "-d",
                "image",
            ]
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn(
            "detached Docker containers are not allowed", result.stderr
        )

    def test_docker_global_options_are_rejected_before_start(self) -> None:
        result = self.run_wrapper(
            [
                "--timeout",
                "2",
                "--idle-timeout",
                "1",
                "--",
                "docker",
                "--context",
                "colima",
                "run",
                "image",
            ]
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("global options", result.stderr)

    def test_detach_variants_and_post_image_arguments(self) -> None:
        for argument in (
            "-d=true",
            "--detach=true",
            "--detach=1",
            "-id",
            "-di",
        ):
            with self.subTest(argument=argument):
                with self.assertRaises(safe_run.UnsafeCommand):
                    safe_run.prepare_docker_argv(
                        ["docker", "run", argument, "image"], "run-id"
                    )
        prepared, is_docker = safe_run.prepare_docker_argv(
            ["docker", "run", "--rm", "image", "ls", "-d"], "run-id"
        )
        self.assertTrue(is_docker)
        self.assertEqual(prepared[-2:], ["ls", "-d"])
        prepared, is_docker = safe_run.prepare_docker_argv(
            ["docker", "run", "--detach=false", "image"], "run-id"
        )
        self.assertTrue(is_docker)

    def test_container_create_start_and_wrappers_are_rejected(self) -> None:
        commands = [
            ["docker", "create", "image"],
            ["docker", "start", "container-id"],
            ["docker", "compose", "up", "-d"],
            ["docker", "compose", "-f", "compose.yml", "up", "-d"],
            ["docker", "compose", "--profile", "ci", "up"],
            ["docker", "-c", "colima", "run", "image"],
            ["docker", "container", "start", "container-id"],
            ["docker", "container", "update", "container-id"],
            ["sudo", "docker", "run", "image"],
            ["env", "docker", "run", "image"],
            ["command", "docker", "run", "image"],
            ["nice", "docker", "run", "image"],
            ["xcrun", "docker", "run", "image"],
        ]
        for command in commands:
            with self.subTest(command=command):
                with self.assertRaises(safe_run.UnsafeCommand):
                    safe_run.prepare_docker_argv(command, "run-id")

    def test_read_only_docker_commands_pass_through(self) -> None:
        commands = [
            ["docker", "container", "ls"],
            ["docker", "logs", "run"],
            ["docker", "build", "--target", "run", "."],
            ["docker", "-c", "colima", "ps"],
            ["docker", "compose", "-f", "compose.yml", "ps"],
        ]
        for command in commands:
            with self.subTest(command=command):
                prepared, is_docker = safe_run.prepare_docker_argv(
                    command, "run-id"
                )
                self.assertFalse(is_docker)
                self.assertEqual(prepared, command)

    def test_container_run_form_is_labeled(self) -> None:
        prepared, is_docker = safe_run.prepare_docker_argv(
            ["docker", "container", "run", "--rm", "image"], "run-id"
        )
        self.assertTrue(is_docker)
        self.assertEqual(prepared[:3], ["docker", "container", "run"])
        self.assertIn("--label", prepared[3:])

    def test_label_collisions_and_restart_policies_are_rejected(self) -> None:
        commands = [
            [
                "docker",
                "run",
                "--label",
                f"{safe_run.RUN_LABEL}=other",
                "image",
            ],
            [
                "docker",
                "run",
                "--label",
                f"{safe_run.SESSION_LABEL}=other",
                "image",
            ],
            ["docker", "run", "--restart", "always", "image"],
            ["docker", "run", "--restart=unless-stopped", "image"],
        ]
        for command in commands:
            with self.subTest(command=command):
                with self.assertRaises(safe_run.UnsafeCommand):
                    safe_run.prepare_docker_argv(command, "run-id")
        prepared, is_docker = safe_run.prepare_docker_argv(
            ["docker", "run", "--restart", "no", "image"], "run-id"
        )
        self.assertTrue(is_docker)

    def test_docker_cleanup_retries_an_empty_container_list(self) -> None:
        empty = subprocess.CompletedProcess(["docker"], 0, stdout="", stderr="")
        found = subprocess.CompletedProcess(
            ["docker"], 0, stdout="container-id\n", stderr=""
        )
        removed = subprocess.CompletedProcess(
            ["docker"], 0, stdout="", stderr=""
        )
        with (
            mock.patch.object(
                safe_run.subprocess,
                "run",
                side_effect=[empty, found, removed],
            ) as run,
            mock.patch.object(safe_run.time, "sleep") as sleep,
        ):
            self.assertTrue(safe_run.cleanup_docker(["docker"], "run-id"))
        self.assertEqual(run.call_count, 3)
        sleep.assert_called_once_with(0.2)

    def test_non_finite_deadlines_are_rejected(self) -> None:
        for option, value in (("--timeout", "nan"), ("--idle-timeout", "inf")):
            with self.subTest(option=option, value=value):
                result = self.run_wrapper(
                    [option, value, "--", PYTHON, "-c", "pass"]
                )
                self.assertEqual(result.returncode, 2)
                self.assertIn("finite", result.stderr)


if __name__ == "__main__":
    unittest.main()

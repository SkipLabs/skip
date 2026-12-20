#!/usr/bin/env python3
"""Run one command with total and no-output deadlines.

The command gets its own process group. On every exit, remaining members of
that group are terminated; commands must not intentionally background work.
Direct `docker run` commands are labeled with a unique run ID and their
containers are removed on every exit. Detached containers and other Docker
forms that create or start containers are rejected. Shell-wrapped Docker cannot
be detected reliably and is forbidden by the safe-session policy.

A per-worktree flock prevents two wrapped commands from building in the same
checkout concurrently. Exit status is the command's status, or:
  1    output or cleanup failure
  2    unsafe command
  75   another wrapped command holds this worktree's lock
  124  total timeout expired
  125  no-output timeout expired
  126  command found but could not be started
  127  command not found
  128 + signal number
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import math
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time
import uuid

RUN_LABEL = "ai.mistral.vibe.skip-run"
SESSION_LABEL = "ai.mistral.vibe.skip-session"
LOCK_BUSY = 75
TOTAL_TIMEOUT = 124
IDLE_TIMEOUT = 125

DOCKER_GLOBAL_VALUE_OPTIONS = {
    "--config",
    "--context",
    "-c",
    "--host",
    "-H",
    "--log-level",
    "-l",
    "--tlscacert",
    "--tlscert",
    "--tlskey",
}
DOCKER_PASSTHROUGH_SUBCOMMANDS = {
    "ps",
    "ls",
    "logs",
    "inspect",
    "images",
    "version",
    "info",
    "build",
    "buildx",
    "compose",
    "container",
}
COMPOSE_VALUE_OPTIONS = {
    "-f",
    "--file",
    "-p",
    "--project-name",
    "--profile",
    "--env-file",
    "--project-directory",
}
COMPOSE_READ_ONLY_ACTIONS = {
    "ps",
    "ls",
    "logs",
    "config",
    "images",
    "top",
    "port",
    "version",
}
DOCKER_RUN_VALUE_OPTIONS = {
    "--add-host",
    "--annotation",
    "--attach",
    "-a",
    "--blkio-weight",
    "--blkio-weight-device",
    "--cap-add",
    "--cap-drop",
    "--cgroup-parent",
    "--cgroupns",
    "--cidfile",
    "--cpu-period",
    "--cpu-quota",
    "--cpu-rt-period",
    "--cpu-rt-runtime",
    "--cpu-shares",
    "-c",
    "--cpus",
    "--cpuset-cpus",
    "--cpuset-mems",
    "--device",
    "--device-cgroup-rule",
    "--device-read-bps",
    "--device-read-iops",
    "--device-write-bps",
    "--device-write-iops",
    "--dns",
    "--dns-option",
    "--dns-search",
    "--domainname",
    "--entrypoint",
    "--env",
    "-e",
    "--env-file",
    "--expose",
    "--gpus",
    "--group-add",
    "--health-cmd",
    "--health-interval",
    "--health-retries",
    "--health-start-period",
    "--health-start-interval",
    "--health-timeout",
    "--hostname",
    "-h",
    "--ip",
    "--ip6",
    "--ipc",
    "--isolation",
    "--kernel-memory",
    "--label",
    "-l",
    "--label-file",
    "--link",
    "--link-local-ip",
    "--log-driver",
    "--log-opt",
    "--mac-address",
    "--memory",
    "-m",
    "--memory-reservation",
    "--memory-swap",
    "--memory-swappiness",
    "--mount",
    "--name",
    "--network",
    "--net",
    "--network-alias",
    "--oom-score-adj",
    "--pid",
    "--pids-limit",
    "--platform",
    "--pod",
    "--publish",
    "-p",
    "--pull",
    "--restart",
    "--runtime",
    "--security-opt",
    "--shm-size",
    "--stop-signal",
    "--stop-timeout",
    "--storage-opt",
    "--sysctl",
    "--tmpfs",
    "--ulimit",
    "--user",
    "-u",
    "--userns",
    "--uts",
    "--volume",
    "-v",
    "--volume-driver",
    "--volumes-from",
    "--workdir",
    "-w",
}


class LockBusy(Exception):
    """Another wrapped command is active in this worktree."""


class UnsafeCommand(Exception):
    """The command cannot be cleaned up safely."""


def log(message: str) -> None:
    try:
        print(message, file=sys.stderr)
    except (BrokenPipeError, OSError):
        pass


def env_seconds(
    name: str, default: float, *, allow_zero: bool = False
) -> float:
    raw = os.environ.get(name)
    if raw is None:
        return default
    try:
        value = float(raw)
    except ValueError as error:
        raise ValueError(f"{name} must be a number, got {raw!r}") from error
    if not math.isfinite(value):
        raise ValueError(f"{name} must be finite, got {raw!r}")
    if value < 0 or (value == 0 and not allow_zero):
        requirement = "non-negative" if allow_zero else "greater than zero"
        raise ValueError(f"{name} must be {requirement}, got {raw!r}")
    return value


def env_flag(name: str, default: bool) -> bool:
    raw = os.environ.get(name)
    if raw is None:
        return default
    return raw.lower() not in {"0", "false", "no", "off"}


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--timeout", type=float, help="total seconds (default: 1800)"
    )
    parser.add_argument(
        "--idle-timeout",
        type=float,
        help="seconds without output; 0 disables (default: 300)",
    )
    parser.add_argument(
        "--kill-grace",
        type=float,
        default=5.0,
        help="seconds between SIGTERM and SIGKILL (default: 5)",
    )
    parser.add_argument(
        "--no-lock",
        action="store_true",
        help="disable the per-worktree lock (default: enabled)",
    )
    parser.add_argument(
        "--lock-root",
        help="checkout to lock (default: discover from cwd or SKIP_SAFE_LOCK_ROOT)",
    )
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    if args.command and args.command[0] == "--":
        args.command = args.command[1:]
    if not args.command:
        parser.error("a command is required after --")
    try:
        args.timeout = (
            env_seconds("SKIP_SAFE_TIMEOUT", 1800.0)
            if args.timeout is None
            else args.timeout
        )
        args.idle_timeout = (
            env_seconds("SKIP_SAFE_IDLE_TIMEOUT", 300.0, allow_zero=True)
            if args.idle_timeout is None
            else args.idle_timeout
        )
    except ValueError as error:
        parser.error(str(error))
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be finite and greater than zero")
    if not math.isfinite(args.idle_timeout) or args.idle_timeout < 0:
        parser.error("--idle-timeout must be finite and non-negative")
    if not math.isfinite(args.kill_grace) or args.kill_grace < 0:
        parser.error("--kill-grace must be finite and non-negative")
    args.lock = not args.no_lock and env_flag("SKIP_SAFE_LOCK", True)
    args.lock_root = args.lock_root or os.environ.get("SKIP_SAFE_LOCK_ROOT")
    return args


def checkout_root() -> Path:
    cwd = Path.cwd().resolve()
    for candidate in (cwd, *cwd.parents):
        if (candidate / ".git").exists():
            return candidate
    return cwd


class WorktreeLock:
    def __init__(self, enabled: bool, root: str | None = None) -> None:
        self.enabled = enabled
        self.root = Path(root).resolve() if root else checkout_root()
        self.file = None

    def __enter__(self) -> "WorktreeLock":
        if not self.enabled:
            return self
        digest = hashlib.sha256(str(self.root).encode()).hexdigest()[:20]
        lock_dir = Path(tempfile.gettempdir()) / "skip-safe-run-locks"
        lock_dir.mkdir(mode=0o700, exist_ok=True)
        self.file = open(lock_dir / f"{digest}.lock", "a+")
        try:
            fcntl.flock(self.file, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            self.file.close()
            self.file = None
            raise LockBusy(str(self.root)) from error
        return self

    def __exit__(self, *exc_info: object) -> None:
        if self.file is not None:
            fcntl.flock(self.file, fcntl.LOCK_UN)
            self.file.close()
            self.file = None


def docker_subcommand_index(argv: list[str]) -> int | None:
    index = 1
    while index < len(argv):
        argument = argv[index]
        if argument == "--":
            return index + 1 if index + 1 < len(argv) else None
        if not argument.startswith("-") or argument == "-":
            return index
        index += 2 if argument in DOCKER_GLOBAL_VALUE_OPTIONS else 1
    return None


def compose_action_index(argv: list[str], compose_index: int) -> int | None:
    index = compose_index + 1
    while index < len(argv):
        argument = argv[index]
        if argument == "--":
            return index + 1 if index + 1 < len(argv) else None
        if not argument.startswith("-") or argument == "-":
            return index
        index += 2 if argument in COMPOSE_VALUE_OPTIONS else 1
    return None


def docker_run_index(argv: list[str]) -> int | None:
    executable = Path(argv[0]).name
    if executable != "docker":
        if executable in {"sudo", "env", "command", "nice", "xcrun"} and any(
            Path(argument).name == "docker" for argument in argv[1:]
        ):
            raise UnsafeCommand("invoke Docker directly, not through a wrapper")
        return None
    subcommand_index = docker_subcommand_index(argv)
    if subcommand_index is None:
        return None
    subcommand = argv[subcommand_index]
    if subcommand == "run":
        if subcommand_index != 1:
            raise UnsafeCommand(
                "Docker global options before `run` are not supported; "
                "use direct `docker run`"
            )
        return subcommand_index
    if (
        subcommand_index != 1
        and subcommand not in DOCKER_PASSTHROUGH_SUBCOMMANDS
    ):
        raise UnsafeCommand("unsupported Docker global options")
    if subcommand in {"create", "start"}:
        raise UnsafeCommand(f"docker {subcommand} is not supported")
    if subcommand == "compose":
        action_index = compose_action_index(argv, subcommand_index)
        if action_index is not None:
            action = argv[action_index]
            if action not in COMPOSE_READ_ONLY_ACTIONS:
                raise UnsafeCommand(f"docker compose {action} is not supported")
    if subcommand == "container" and subcommand_index + 1 < len(argv):
        action = argv[subcommand_index + 1]
        if action == "run":
            if subcommand_index != 1:
                raise UnsafeCommand(
                    "Docker global options before `container run` are not supported"
                )
            return subcommand_index + 1
        if action in {"create", "start", "update"}:
            raise UnsafeCommand(f"docker container {action} is not supported")
    return None


def docker_options_end(argv: list[str], run_index: int) -> int:
    index = run_index + 1
    while index < len(argv):
        argument = argv[index]
        if argument == "--":
            return index + 1
        if not argument.startswith("-") or argument == "-":
            return index
        index += 2 if argument in DOCKER_RUN_VALUE_OPTIONS else 1
    return index


def is_detach_flag(argument: str) -> bool:
    flag, separator, value = argument.partition("=")
    if flag in {"-d", "--detach"}:
        return not separator or value.lower() in {
            "1",
            "true",
            "t",
            "yes",
            "y",
            "on",
        }
    if (
        not separator
        and argument.startswith("-")
        and not argument.startswith("--")
    ):
        cluster = argument[1:]
        return (
            len(cluster) > 1
            and "d" in cluster
            and all(letter in {"d", "i", "t"} for letter in cluster)
        )
    return False


def validate_docker_options(argv: list[str], start: int, end: int) -> None:
    options = argv[start:end]
    if any(is_detach_flag(argument) for argument in options):
        raise UnsafeCommand("detached Docker containers are not allowed")
    for argument in options:
        if f"{RUN_LABEL}=" in argument or f"{SESSION_LABEL}=" in argument:
            raise UnsafeCommand("user-supplied safe-run labels are not allowed")
    for index, argument in enumerate(options):
        if argument == "--restart" and index + 1 < len(options):
            value = options[index + 1]
        elif argument.startswith("--restart="):
            value = argument.split("=", 1)[1]
        else:
            continue
        if value != "no":
            raise UnsafeCommand("Docker restart policies are not supported")


def prepare_docker_argv(argv: list[str], run_id: str) -> tuple[list[str], bool]:
    run_index = docker_run_index(argv)
    if run_index is None:
        return argv, False
    options_end = docker_options_end(argv, run_index)
    validate_docker_options(argv, run_index + 1, options_end)
    labels = [f"{RUN_LABEL}={run_id}"]
    session_id = os.environ.get("SKIP_SESSION_ID")
    if session_id:
        labels.append(f"{SESSION_LABEL}={session_id}")
    insert_at = run_index + 1
    labeled = argv[:insert_at]
    for label in labels:
        labeled.extend(["--label", label])
    labeled.extend(argv[insert_at:])
    return labeled, True


def cleanup_docker(docker_argv: list[str], run_id: str) -> bool:
    docker = docker_argv[0]
    label_filter = f"label={RUN_LABEL}={run_id}"
    found = None
    last_error = ""
    for attempt in range(3):
        found = None
        try:
            candidate = subprocess.run(
                [docker, "ps", "-aq", "--filter", label_filter],
                capture_output=True,
                text=True,
                timeout=10,
                check=False,
            )
        except (OSError, subprocess.TimeoutExpired) as error:
            last_error = str(error)
        else:
            if candidate.returncode == 0:
                found = candidate
                if candidate.stdout.split() or attempt == 2:
                    break
            else:
                last_error = candidate.stderr.strip()
        if attempt < 2:
            time.sleep(0.2 * (attempt + 1))
    if found is None:
        log(f"safe-run: Docker cleanup could not list containers: {last_error}")
        return False
    container_ids = found.stdout.split()
    if not container_ids:
        return True
    try:
        removed = subprocess.run(
            [docker, "rm", "-f", *container_ids],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        log(f"safe-run: Docker cleanup could not remove containers: {error}")
        return False
    if removed.returncode != 0:
        log(f"safe-run: Docker cleanup remove failed: {removed.stderr.strip()}")
        return False
    log(f"safe-run: removed Docker container(s): {' '.join(container_ids)}")
    return True


def group_exists(pgid: int) -> bool:
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def signal_group(pgid: int, signum: int) -> None:
    try:
        os.killpg(pgid, signum)
    except ProcessLookupError:
        pass


def stop_process_group(process: subprocess.Popen[bytes], grace: float) -> None:
    pgid = process.pid
    if not group_exists(pgid):
        return
    signal_group(pgid, signal.SIGTERM)
    deadline = time.monotonic() + grace
    while time.monotonic() < deadline:
        if process.poll() is not None and not group_exists(pgid):
            return
        time.sleep(0.05)
    signal_group(pgid, signal.SIGKILL)
    if process.poll() is None:
        try:
            process.wait(timeout=max(1.0, grace))
        except subprocess.TimeoutExpired:
            log(f"safe-run: process group {pgid} did not exit after SIGKILL")
    if group_exists(pgid):
        log(f"safe-run: process group {pgid} still has surviving members")


def normalized_returncode(returncode: int) -> int:
    return 128 - returncode if returncode < 0 else returncode


def run_command(args: argparse.Namespace) -> int:
    run_id = uuid.uuid4().hex
    try:
        command, is_docker = prepare_docker_argv(args.command, run_id)
    except UnsafeCommand as error:
        log(f"safe-run: {error}")
        return 2

    with WorktreeLock(args.lock, args.lock_root):
        received_signal: list[int] = []
        output_errors: list[OSError] = []

        def record_signal(signum: int, _frame: object) -> None:
            received_signal.append(signum)

        # Install handlers before Popen and keep them through all cleanup.
        for signum in (
            signal.SIGINT,
            signal.SIGTERM,
            signal.SIGHUP,
            signal.SIGQUIT,
        ):
            signal.signal(signum, record_signal)
        if received_signal:
            return 128 + received_signal[-1]
        log(f"safe-run: run {run_id}")
        try:
            process = subprocess.Popen(
                command,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                bufsize=0,
                start_new_session=True,
            )
        except OSError as error:
            log(f"safe-run: could not start {command[0]!r}: {error}")
            return 127 if isinstance(error, FileNotFoundError) else 126

        threads: list[threading.Thread] = []
        reason = None
        docker_ok = True
        try:
            started = time.monotonic()
            last_output = started
            output_lock = threading.Lock()

            def pump(fd: int, destination: object) -> None:
                nonlocal last_output
                while True:
                    try:
                        chunk = os.read(fd, 65536)
                    except OSError:
                        return
                    if not chunk:
                        return
                    try:
                        buffer = getattr(destination, "buffer", destination)
                        buffer.write(chunk)
                        buffer.flush()
                    except (BrokenPipeError, OSError) as error:
                        output_errors.append(error)
                        return
                    with output_lock:
                        last_output = time.monotonic()

            threads = [
                threading.Thread(
                    target=pump,
                    args=(process.stdout.fileno(), sys.stdout),
                    daemon=True,
                ),
                threading.Thread(
                    target=pump,
                    args=(process.stderr.fileno(), sys.stderr),
                    daemon=True,
                ),
            ]
            for thread in threads:
                thread.start()

            while True:
                if received_signal:
                    reason = "signal"
                    break
                if output_errors:
                    reason = "output"
                    break
                returncode = process.poll()
                if returncode is not None:
                    break
                now = time.monotonic()
                if now - started >= args.timeout:
                    reason = "total"
                    break
                with output_lock:
                    idle_for = now - last_output
                if args.idle_timeout > 0 and idle_for >= args.idle_timeout:
                    reason = "idle"
                    break
                time.sleep(0.05)

            if reason is not None:
                if reason == "total":
                    message = f"total timeout ({args.timeout:g}s) expired"
                elif reason == "idle":
                    message = f"no output for {args.idle_timeout:g}s"
                elif reason == "output":
                    message = "output pipe closed"
                else:
                    message = f"received signal {received_signal[-1]}"
                log(
                    f"safe-run: {message}; killing process group and cleaning up"
                )
        finally:
            try:
                stop_process_group(process, args.kill_grace)
            finally:
                try:
                    for thread in threads:
                        thread.join(timeout=1.0)
                    if process.stdout is not None:
                        process.stdout.close()
                    if process.stderr is not None:
                        process.stderr.close()
                finally:
                    if is_docker:
                        docker_ok = cleanup_docker(command, run_id)

        if received_signal:
            return 128 + received_signal[-1]
        if reason == "total":
            return TOTAL_TIMEOUT
        if reason == "idle":
            return IDLE_TIMEOUT
        if reason == "output":
            return 1
        returncode = normalized_returncode(process.returncode)
        if returncode == 0 and not docker_ok:
            return 1
        return returncode


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    try:
        return run_command(args)
    except LockBusy as error:
        log(
            f"safe-run: another wrapped command is active in {error}; "
            "finish it or use --no-lock to override"
        )
        return LOCK_BUSY


if __name__ == "__main__":
    sys.exit(main())

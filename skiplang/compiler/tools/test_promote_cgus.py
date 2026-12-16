"""Unit tests for tools/promote_cgus.py."""

from __future__ import annotations

import gzip
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest
from unittest import mock

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import promote_cgus


def _write_executable(path: Path, body: str) -> Path:
    path.write_text(body)
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return path


class PromoteCgusTests(unittest.TestCase):
    def test_plan_buckets_lpt_deterministic(self) -> None:
        files = [
            ("d.ll", 10),
            ("b.ll", 50),
            ("a.ll", 50),
            ("c.ll", 40),
            ("e.ll", 30),
        ]
        # Descending size with lexicographical path tie-break:
        # a(50)->b0, b(50)->b1, c(40)->b2, e(30)->b2(70), d(10)->b0(60)
        buckets = promote_cgus.plan_buckets(files, 3)
        self.assertEqual(
            buckets,
            [
                ["a.ll", "d.ll"],
                ["b.ll"],
                ["c.ll", "e.ll"],
            ],
        )
        # Re-running with shuffled input produces identical buckets.
        self.assertEqual(
            promote_cgus.plan_buckets(list(reversed(files)), 3),
            buckets,
        )

    def test_plan_buckets_clamps_when_fewer_files_than_cgus(self) -> None:
        files = [("b.ll", 20), ("a.ll", 10)]
        buckets = promote_cgus.plan_buckets(files, 8)
        self.assertEqual(buckets, [["b.ll"], ["a.ll"]])

    def test_plan_buckets_zero_byte_files_never_leave_empty_buckets(
        self,
    ) -> None:
        self.assertEqual(
            promote_cgus.plan_buckets([("a.ll", 0), ("b.ll", 0)], 2),
            [["a.ll"], ["b.ll"]],
        )
        self.assertEqual(
            promote_cgus.plan_buckets(
                [("a.ll", 100), ("b.ll", 0), ("c.ll", 0)], 3
            ),
            [["a.ll"], ["b.ll"], ["c.ll"]],
        )

    def test_plan_buckets_rejects_empty_or_non_positive(self) -> None:
        with self.assertRaises(ValueError):
            promote_cgus.plan_buckets([], 4)
        with self.assertRaises(ValueError):
            promote_cgus.plan_buckets([("a.ll", 1)], 0)
        with self.assertRaises(ValueError):
            promote_cgus.plan_buckets([("a.ll", 1)], -2)

    def test_discover_handles_glob_metacharacters_and_empty_dir(self) -> None:
        with tempfile.TemporaryDirectory(prefix="skip-cgu-[meta]*?-") as tmp:
            objs = Path(tmp) / "objs[0]"
            objs.mkdir()
            self.assertEqual(promote_cgus.discover_ll_files(objs), [])
            with self.assertRaises(SystemExit):
                promote_cgus.main([str(objs), "skc", "4", "--out-dir", tmp])

            (objs / "b.ll").write_text("; b\n")
            (objs / "a.ll").write_text("; aaa\n")
            (objs / "ignore.o").write_bytes(b"\x00")
            (objs / "subdir.ll").mkdir()
            found = promote_cgus.discover_ll_files(objs)
            self.assertEqual(
                [(Path(p).name, sz) for p, sz in found],
                [("a.ll", 6), ("b.ll", 4)],
            )

    def test_atomic_promotion_no_gzip_gzip_and_failure_preserves_existing(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory(prefix="skip-promote-atomic-") as tmp:
            root = Path(tmp)
            objs = root / "objs[1]"
            objs.mkdir()
            (objs / "m0.ll").write_text("; mod0\n")
            (objs / "m1.ll").write_text("; mod1\n")
            (objs / "m2.ll").write_text("; mod2\n")

            out_dir = root / "bootstrap"
            out_dir.mkdir()
            # Pre-existing stale shards & unrelated binary artifacts.
            (out_dir / "skc_out64.ll.gz").write_bytes(
                gzip.compress(b"; old0\n")
            )
            (out_dir / "skc_vtables64.ll.gz").write_bytes(
                gzip.compress(b"; oldvt\n")
            )
            (out_dir / "skc_cgu_1.ll.gz").write_bytes(
                gzip.compress(b"; old1\n")
            )
            (out_dir / "skc_cgu_7.ll.gz").write_bytes(
                gzip.compress(b"; stale7\n")
            )
            (out_dir / "skargo_out64.ll.gz").write_bytes(
                gzip.compress(b"; keep\n")
            )

            fake_link = _write_executable(
                root / "fake-llvm-link",
                '#!/bin/sh\ncat "$@"\n',
            )
            fake_opt = _write_executable(
                root / "fake-opt",
                "#!/bin/sh\n"
                "out=\n"
                "while [ $# -gt 0 ]; do\n"
                '  if [ "$1" = -o ]; then out="$2"; shift 2; else shift; fi\n'
                "done\n"
                'cat > "$out"\n',
            )
            failing_opt = _write_executable(
                root / "fail-opt",
                "#!/bin/sh\nexit 1\n",
            )

            # 1. Failing opt leaves existing bootstrap files intact and cleans staging dir.
            # Also verify unrelated GZIP / OPT env vars (flags used by GNU gzip / Make)
            # are ignored and do not collide with binary resolution.
            with mock.patch.dict(
                os.environ,
                {
                    "SKIP_LLVM_LINK": str(fake_link),
                    "SKIP_OPT": str(failing_opt),
                    "OPT": "-O2",
                    "GZIP": "-9",
                },
            ):
                with self.assertRaises(RuntimeError):
                    promote_cgus.promote_cgus(objs, "skc", 2, out_dir)
            self.assertEqual(
                gzip.decompress((out_dir / "skc_out64.ll.gz").read_bytes()),
                b"; old0\n",
            )
            self.assertTrue((out_dir / "skc_cgu_7.ll.gz").exists())
            self.assertEqual(list(out_dir.glob(".promote-*")), [])

            # 2. Missing SKIP_OPT binary cleans up p1 and leaves bootstrap untouched.
            with mock.patch.dict(
                os.environ,
                {
                    "SKIP_LLVM_LINK": str(fake_link),
                    "SKIP_OPT": str(root / "nonexistent-opt"),
                },
            ):
                with self.assertRaises(FileNotFoundError):
                    promote_cgus.promote_cgus(objs, "skc", 2, out_dir)
            self.assertEqual(
                gzip.decompress((out_dir / "skc_out64.ll.gz").read_bytes()),
                b"; old0\n",
            )
            self.assertEqual(list(out_dir.glob(".promote-*")), [])

            # 3. Successful gzip promotion replaces shards and drops stale ones,
            # even when OPT=-O2 is set in the environment.
            with mock.patch.dict(
                os.environ,
                {
                    "SKIP_LLVM_LINK": str(fake_link),
                    "SKIP_OPT": str(fake_opt),
                    "OPT": "-O2",
                },
            ):
                produced = promote_cgus.promote_cgus(objs, "skc", 2, out_dir)
            self.assertEqual(
                sorted(p.name for p in produced),
                ["skc_cgu_1.ll.gz", "skc_out64.ll.gz"],
            )
            self.assertFalse((out_dir / "skc_vtables64.ll.gz").exists())
            self.assertFalse((out_dir / "skc_cgu_7.ll.gz").exists())
            self.assertTrue((out_dir / "skargo_out64.ll.gz").exists())
            self.assertEqual(list(out_dir.glob(".promote-*")), [])

            # 4. --no-gzip requires --out-dir and never removes existing .ll.gz files.
            with self.assertRaises(SystemExit):
                promote_cgus.main(["--no-gzip", str(objs), "skc", "2"])

            plain_dir = root / "plain"
            plain_dir.mkdir()
            (plain_dir / "skc_out64.ll.gz").write_bytes(
                gzip.compress(b"; keep gz\n")
            )
            (plain_dir / ".promote-skc-stale").mkdir()
            with mock.patch.dict(
                os.environ,
                {"SKIP_LLVM_LINK": str(fake_link), "SKIP_OPT": str(fake_opt)},
            ):
                promote_cgus.main(
                    [
                        "--out-dir",
                        str(plain_dir),
                        "--no-gzip",
                        str(objs),
                        "skc",
                        "2",
                    ]
                )
            self.assertEqual(
                sorted(p.name for p in plain_dir.iterdir()),
                ["skc_cgu_1.ll", "skc_out64.ll", "skc_out64.ll.gz"],
            )

    def test_worker_failure_aborts_blocked_sibling_subprocess(self) -> None:
        import time

        with tempfile.TemporaryDirectory(prefix="skip-promote-cancel-") as tmp:
            root = Path(tmp)
            objs = root / "objs"
            objs.mkdir()
            (objs / "a.ll").write_text("; aaa\n")
            (objs / "b.ll").write_text("; b\n")
            out_dir = root / "out"
            out_dir.mkdir()

            fake_link = _write_executable(
                root / "fake-llvm-link",
                '#!/bin/sh\ncat "$@"\n',
            )
            # CGU 0 sleeps 30s; CGU 1 fails immediately -> sibling must be killed fast.
            mixed_opt = _write_executable(
                root / "mixed-opt",
                "#!/bin/sh\n"
                "out=\n"
                "while [ $# -gt 0 ]; do\n"
                '  if [ "$1" = -o ]; then out="$2"; shift 2; else shift; fi\n'
                "done\n"
                'case "$out" in\n'
                "  *_cgu_1.ll) exit 1 ;;\n"
                "  *) exec sleep 30 ;;\n"
                "esac\n",
            )
            t0 = time.monotonic()
            with mock.patch.dict(
                os.environ,
                {"SKIP_LLVM_LINK": str(fake_link), "SKIP_OPT": str(mixed_opt)},
            ):
                with self.assertRaises(RuntimeError):
                    promote_cgus.promote_cgus(
                        objs, "skc", 2, out_dir, workers=2
                    )
            elapsed = time.monotonic() - t0
            self.assertLess(
                elapsed,
                5.0,
                f"blocked sibling subprocess was not aborted promptly ({elapsed:.2f}s)",
            )
            self.assertEqual(list(out_dir.glob(".promote-*")), [])

    def test_failing_opt_terminates_blocking_llvm_link_immediately(
        self,
    ) -> None:
        import time

        with tempfile.TemporaryDirectory(prefix="skip-promote-optfail-") as tmp:
            root = Path(tmp)
            objs = root / "objs"
            objs.mkdir()
            (objs / "a.ll").write_text("; aaa\n")
            (objs / "b.ll").write_text("; b\n")
            out_dir = root / "out"
            out_dir.mkdir()

            # Blocking llvm-link that does not write to stdout (so no SIGPIPE
            # when opt closes stdin) and sleeps 30s unless terminated.
            blocking_link = _write_executable(
                root / "blocking-llvm-link",
                "#!/bin/sh\nexec sleep 30\n",
            )
            failing_opt = _write_executable(
                root / "fail-opt",
                "#!/bin/sh\nexit 1\n",
            )
            t0 = time.monotonic()
            with mock.patch.dict(
                os.environ,
                {
                    "SKIP_LLVM_LINK": str(blocking_link),
                    "SKIP_OPT": str(failing_opt),
                },
            ):
                with self.assertRaises(RuntimeError):
                    promote_cgus.promote_cgus(
                        objs, "skc", 2, out_dir, workers=2
                    )
            elapsed = time.monotonic() - t0
            self.assertLess(
                elapsed,
                5.0,
                f"blocking llvm-link was not terminated promptly ({elapsed:.2f}s)",
            )
            self.assertEqual(list(out_dir.glob(".promote-*")), [])

    def test_sigterm_and_sigint_from_sig_ign_abort_cleanly(self) -> None:
        import signal
        import subprocess
        import time

        for sig in (signal.SIGTERM, signal.SIGINT):
            with self.subTest(sig=sig.name):
                with tempfile.TemporaryDirectory(
                    prefix=f"skip-promote-{sig.name}-"
                ) as tmp:
                    root = Path(tmp)
                    objs = root / "objs"
                    objs.mkdir()
                    (objs / "a.ll").write_text("; a\n")
                    out_dir = root / "out"
                    out_dir.mkdir()
                    marker = root / "started"

                    fake_link = _write_executable(
                        root / "fake-llvm-link",
                        '#!/bin/sh\ncat "$@"\n',
                    )
                    slow_opt = _write_executable(
                        root / "slow-opt",
                        f'#!/bin/sh\ntouch "{marker}"\nexec sleep 30\n',
                    )
                    env = os.environ.copy()
                    env["SKIP_LLVM_LINK"] = str(fake_link)
                    env["SKIP_OPT"] = str(slow_opt)

                    def _ignore_sigint() -> None:
                        signal.signal(signal.SIGINT, signal.SIG_IGN)

                    proc = subprocess.Popen(
                        [
                            sys.executable,
                            str(TOOLS_DIR / "promote_cgus.py"),
                            "--out-dir",
                            str(out_dir),
                            str(objs),
                            "skc",
                            "1",
                        ],
                        env=env,
                        preexec_fn=_ignore_sigint,
                    )
                    deadline = time.monotonic() + 5.0
                    while not marker.exists() and time.monotonic() < deadline:
                        time.sleep(0.05)
                    self.assertTrue(marker.exists(), "slow-opt never started")

                    t0 = time.monotonic()
                    proc.send_signal(sig)
                    rc = proc.wait(timeout=5.0)
                    elapsed = time.monotonic() - t0
                    self.assertEqual(rc, 130)
                    self.assertLess(elapsed, 5.0)
                    self.assertEqual(list(out_dir.glob(".promote-*")), [])


if __name__ == "__main__":
    unittest.main()

"""Unit tests for prebatch_invalid_tests.py."""

import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import prebatch_invalid_tests as prebatch


class PrebatchInvalidTests(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory(prefix="test-prebatch-")
        self.addCleanup(td.cleanup)
        self.root = Path(td.name) / "compiler"
        self.out_dir = Path(td.name) / "out"
        (self.root / "invalid_tests" / "a").mkdir(parents=True)
        (self.root / "invalid_tests" / "b" / "nested").mkdir(parents=True)
        for rel in (
            "invalid_tests/a/one",
            "invalid_tests/a/two",
            "invalid_tests/b/nested/three",
        ):
            (self.root / f"{rel}.sk").write_text("bad\n", encoding="utf-8")
            (self.root / f"{rel}.exp_err").write_text("err\n", encoding="utf-8")

    def _make_fake_skc(self, script_body: str) -> Path:
        fake = self.root / "fake_skc.sh"
        fake.write_text("#!/bin/sh\n" + script_body, encoding="utf-8")
        fake.chmod(fake.stat().st_mode | stat.S_IXUSR)
        return fake

    def test_discover_and_shard_parity_with_tests_sk(self):
        basenames = prebatch.discover_invalid_basenames(self.root)
        self.assertEqual(
            basenames,
            [
                "invalid_tests/a/one",
                "invalid_tests/a/two",
                "invalid_tests/b/nested/three",
            ],
        )
        shards = prebatch.build_shards(basenames, self.out_dir, jobs=2)
        self.assertEqual(len(shards), 2)
        self.assertEqual(
            shards[0],
            [
                f"{self.out_dir / 'invalid_tests_a_one.bin'} main invalid_tests/a/one.sk",
                f"{self.out_dir / 'invalid_tests_b_nested_three.bin'} main invalid_tests/b/nested/three.sk",
            ],
        )
        self.assertEqual(
            shards[1],
            [
                f"{self.out_dir / 'invalid_tests_a_two.bin'} main invalid_tests/a/two.sk",
            ],
        )

    def test_run_prebatch_writes_sidecars_and_ready_sentinel(self):
        fake_skc = self._make_fake_skc(
            'if [ "$SKARGO_BIN" != "skc" ]; then exit 99; fi\n'
            'manifest="$2"\n'
            'while IFS=" " read -r out main_fn src; do\n'
            '  [ -n "$out" ] || continue\n'
            '  [ -f "$src" ] || exit 88\n'
            '  printf "err for %s\\n" "$src" > "${out}.err"\n'
            'done < "$manifest"\n'
            "exit 2\n"
        )
        rc = prebatch.run_prebatch(
            self.root, self.out_dir, jobs=2, compiler=str(fake_skc)
        )
        self.assertEqual(rc, 0)
        self.assertTrue((self.out_dir / ".ready").is_file())
        self.assertFalse((self.out_dir / ".ready.tmp").exists())
        self.assertEqual(
            (self.out_dir / ".ready").read_text(encoding="utf-8").strip(),
            "units=3 missing=0",
        )
        self.assertEqual(
            (self.out_dir / "shard_0.rc").read_text(encoding="utf-8").strip(),
            "2",
        )
        for name in (
            "invalid_tests_a_one.bin.err",
            "invalid_tests_a_two.bin.err",
            "invalid_tests_b_nested_three.bin.err",
        ):
            self.assertTrue((self.out_dir / name).is_file(), name)

    def test_run_prebatch_reports_missing_when_shard_crashes(self):
        fake_skc = self._make_fake_skc("echo boom >&2\nexit 1\n")
        rc = prebatch.run_prebatch(
            self.root, self.out_dir, jobs=2, compiler=str(fake_skc)
        )
        self.assertEqual(rc, 1)
        self.assertTrue((self.out_dir / ".ready").is_file())
        self.assertEqual(
            (self.out_dir / ".ready").read_text(encoding="utf-8").strip(),
            "units=3 missing=3",
        )
        self.assertIn(
            "boom", (self.out_dir / "shard_0.log").read_text(encoding="utf-8")
        )


if __name__ == "__main__":
    unittest.main()

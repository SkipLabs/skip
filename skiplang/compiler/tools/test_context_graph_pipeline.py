"""End-to-end tests for Phase 5.3 single-state.db ContextGraph pipeline in skc.

Verifies:
1. Shared `frontend/<target>` across `dev` / `release` profiles and sibling
   binaries (`skc` / `skfmt` pattern) inside ONE `--state-db state.db`, with
   exact O(1) `executed=false` cut-off on unchanged stages and preservation of
   sibling stage slots across CLI invocations.
2. Declarative build (`--plan`) multi-stage DAG inside the same `--state-db`
   (`declbuild/extern`, `declbuild/c`, `declbuild/res` overlapped with Skip
   `frontend` -> `backend` -> `link`), strict per-stage incremental isolation
   (C edit skips frontend+backend; resource edit skips frontend+backend+C;
   Skip edit skips extern+C+res), and atomic manifest / compile_commands output.
3. Error rollback & recovery (syntax/type errors do not corrupt `state.db`),
   plus `--check` and `--emit=sklib` sharing the same `--state-db`.
"""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

STAGE_RE = re.compile(
    r"^\[cg\] stage=(?P<id>\S+) executed=(?P<exec>true|false) "
    r"cloned=(?P<cloned>true|false) rebased=(?P<rebased>true|false) "
    r"tick=(?P<tick>\d+)$"
)
LINK_RE = re.compile(r"^\[cg-link\]\s+(?P<rest>.+)$")


def parse_cg_trace(stderr):
    stages = {}
    for line in stderr.splitlines():
        m = STAGE_RE.match(line.strip())
        if m:
            stages[m.group("id")] = {
                "executed": m.group("exec") == "true",
                "cloned": m.group("cloned") == "true",
                "rebased": m.group("rebased") == "true",
                "tick": int(m.group("tick")),
            }
    return stages


def parse_cg_link_trace(stderr):
    events = []
    for line in stderr.splitlines():
        m = LINK_RE.match(line.strip())
        if m:
            entry = {}
            for tok in m.group("rest").split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    entry[k] = v
            events.append(entry)
    return events


def find_stage(stages, prefix):
    matches = [sid for sid in stages if sid.startswith(prefix)]
    if len(matches) != 1:
        raise AssertionError(
            f"Expected 1 stage starting with {prefix!r}, found {matches!r} "
            f"in {sorted(stages.keys())}"
        )
    return stages[matches[0]]


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"),
    "Set SKC_FUNCTION_TEST_COMPILER to a compiler wrapper",
)
class ContextGraphPipelineTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="skip-cg-pipeline-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        self.db = self.root / "target" / "state.db"
        self.db.parent.mkdir(parents=True, exist_ok=True)
        self.tick = 1

    def write(self, relpath, content):
        path = self.root / relpath
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, bytes):
            path.write_bytes(content)
        else:
            path.write_text(content)
        stamp = 946684800 + self.tick
        self.tick += 1
        os.utime(path, (stamp, stamp))
        return path

    def run_skc(self, args, expect_ok=True, extra_env=None, cwd=None):
        env = dict(os.environ)
        env.pop("SKC_FORCE_REBASE", None)
        env.pop("SKC_REBASE_AFTER", None)
        env.pop("SKC_LINKER", None)
        env["SKC_CG_TRACE"] = "1"
        if extra_env:
            env.update(extra_env)
        res = subprocess.run(
            [self.compiler, *args],
            capture_output=True,
            text=True,
            env=env,
            cwd=cwd,
            timeout=300,
        )
        if expect_ok:
            self.assertEqual(
                res.returncode,
                0,
                f"skc failed (args={args})\nstdout:\n{res.stdout}\n"
                f"stderr:\n{res.stderr}",
            )
        else:
            self.assertNotEqual(
                res.returncode,
                0,
                f"expected skc failure (args={args})\nstdout:\n{res.stdout}",
            )
        return res

    def test_single_state_db_shared_frontend_dev_release_and_sibling_binaries(
        self,
    ):
        lib = self.write(
            "lib.sk",
            "module Shared;\n"
            "fun value(): Int { 40 }\n"
            "fun altMain(): void { print_string(`alt:${value() + 2}`) }\n"
            "module end;\n",
        )
        app = self.write(
            "main.sk",
            "fun appEntry(): void { print_string(`main:${Shared.value() + 1}`) }\n",
        )
        sources = [str(lib), str(app)]
        app_dev = self.root / "target" / "app_dev"
        app_rel = self.root / "target" / "app_rel"
        alt_dev = self.root / "target" / "alt_dev"

        # 1. Cold dev build creates unified state.db.
        res1 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                "--export-function-as",
                "appEntry=skip_main",
                "-o",
                str(app_dev),
                *sources,
            ]
        )
        st1 = parse_cg_trace(res1.stderr)
        self.assertTrue(find_stage(st1, "frontend/")["executed"])
        self.assertTrue(find_stage(st1, "backend/")["executed"])
        self.assertTrue(find_stage(st1, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([app_dev], text=True).strip(), "main:41"
        )

        # 2. Exact no-op rerun: O(1) cut-off across every stage.
        res2 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                "--export-function-as",
                "appEntry=skip_main",
                "-o",
                str(app_dev),
                *sources,
            ]
        )
        st2 = parse_cg_trace(res2.stderr)
        self.assertFalse(find_stage(st2, "frontend/")["executed"])
        self.assertFalse(find_stage(st2, "backend/")["executed"])
        self.assertFalse(find_stage(st2, "link/")["executed"])

        # 3. Release build into the SAME state.db: frontend MUST skip in O(1)!
        res3 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--release",
                "-O2",
                "--export-function-as",
                "appEntry=skip_main",
                "-o",
                str(app_rel),
                *sources,
            ]
        )
        st3 = parse_cg_trace(res3.stderr)
        self.assertFalse(find_stage(st3, "frontend/")["executed"])
        self.assertTrue(find_stage(st3, "backend/")["executed"])
        self.assertTrue(find_stage(st3, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([app_rel], text=True).strip(), "main:41"
        )

        # 4. Sibling binary (skc/skfmt pattern) sharing sources: frontend skips!
        res4 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                "--export-function-as",
                "Shared.altMain=skip_main",
                "-o",
                str(alt_dev),
                *sources,
            ]
        )
        st4 = parse_cg_trace(res4.stderr)
        self.assertFalse(find_stage(st4, "frontend/")["executed"])
        be4 = find_stage(st4, "backend/")
        self.assertTrue(be4["executed"])
        self.assertTrue(be4["cloned"])
        self.assertFalse(be4["rebased"])
        self.assertTrue(find_stage(st4, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([alt_dev], text=True).strip(), "alt:42"
        )

        # 5. Switch back to dev: all dev stages were preserved -> full O(1) skip!
        res5 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                "--export-function-as",
                "appEntry=skip_main",
                "-o",
                str(app_dev),
                *sources,
            ]
        )
        st5 = parse_cg_trace(res5.stderr)
        self.assertFalse(find_stage(st5, "frontend/")["executed"])
        self.assertFalse(find_stage(st5, "backend/")["executed"])
        self.assertFalse(find_stage(st5, "link/")["executed"])

        # 6. Deleting output binary triggers ONLY link stage (frontend+backend skip).
        app_dev.unlink()
        res6 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                "--export-function-as",
                "appEntry=skip_main",
                "-o",
                str(app_dev),
                *sources,
            ]
        )
        st6 = parse_cg_trace(res6.stderr)
        self.assertFalse(find_stage(st6, "frontend/")["executed"])
        self.assertFalse(find_stage(st6, "backend/")["executed"])
        self.assertTrue(find_stage(st6, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([app_dev], text=True).strip(), "main:41"
        )

    def test_single_state_db_declbuild_overlap_and_incremental_isolation(self):
        # Set up a declarative build plan with [[extern]], [[c]], [[resource]],
        # and Skip sources sharing one --state-db.
        self.write("ext/src/val.txt", "10\n")
        ext_script = self.write(
            "ext/gen.sh",
            "#!/usr/bin/env bash\n"
            "set -euo pipefail\n"
            "v=$(head -n 1 src/val.txt)\n"
            "mkdir -p out\n"
            'printf "#define EXT_CONST %s\\n" "$v" > out/ext_gen.h\n'
            'printf "module Gen; fun extTag(): Int { %s } module end;\\n" "$v" '
            "> out/Gen.sk\n"
            "printf 'out/ext_gen.h: src/val.txt\\n' > out/gen.d\n"
            "touch -t 200001010000 out/ext_gen.h out/Gen.sk out/gen.d\n",
        )
        os.chmod(ext_script, 0o755)

        self.write(
            "app/csrc/bridge.c",
            "#include <stdint.h>\n"
            '#include "ext_gen.h"\n'
            "extern const unsigned char res_msg_bin[];\n"
            "extern const uint32_t res_msg_bin_len;\n"
            "int64_t cg_c_val(void) { return (int64_t)(EXT_CONST + 5); }\n"
            "int64_t cg_res_len(void) { return (int64_t)res_msg_bin_len; }\n"
            "int64_t cg_res_byte(int64_t i) { return (int64_t)res_msg_bin[i]; }\n",
        )
        self.write("app/res/msg.bin", b"HI")
        self.write(
            "app/src/Main.sk",
            '@debug\n@cpp_extern("cg_c_val") @no_alloc native fun cVal(): Int;\n'
            '@debug\n@cpp_extern("cg_res_len") @no_alloc native fun resLen(): Int;\n'
            '@debug\n@cpp_extern("cg_res_byte") @no_alloc native fun resByte(i: Int): Int;\n'
            "fun readRes(): String {\n"
            "  n = resLen();\n"
            "  String::fromChars(Array::fillBy(n, i -> Char::fromCode(resByte(i))))\n"
            "}\n"
            "fun main(): void {\n"
            "  print_string(`ext=${Gen.extTag()},c=${cVal()},res=${readRes()},sk=1`)\n"
            "}\n",
        )

        plan_path = self.write(
            "plan.toml",
            f"""[[module]]
name = "app"
base-dir = "{self.root / 'app'}"
skip-sources = ["{self.root / 'app/src/Main.sk'}"]

[[extern]]
name = "gen"
module = "app"
cwd = "{self.root / 'ext'}"
command = ["bash", "{ext_script}"]
inputs = ["{ext_script}"]
outputs = ["{self.root / 'ext/out/ext_gen.h'}", "{self.root / 'ext/out/Gen.sk'}"]
depfile = "{self.root / 'ext/out/gen.d'}"
generated-headers = ["{self.root / 'ext/out/ext_gen.h'}"]
generated-sources = ["{self.root / 'ext/out/Gen.sk'}"]

[[c]]
name = "bridge"
module = "app"
base-dir = "{self.root / 'app'}"
compiler = "clang"
source = "{self.root / 'app/csrc/bridge.c'}"
include-dirs = ["{self.root / 'ext/out'}"]
flags = ["-O0"]

[[resource]]
module = "app"
abs-path = "{self.root / 'app/res/msg.bin'}"
rel-path = "msg.bin"
symbol = "res_msg_bin"
""",
        )

        out_bin = self.root / "target" / "decl_app"
        manifest_path = self.root / "target" / "external.info"
        cc_path = self.root / "target" / "compile_commands.json"
        base_args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan_path),
            "--manifest",
            str(manifest_path),
            "--compile-commands",
            str(cc_path),
            "-O0",
            "--no-inline",
            "-o",
            str(out_bin),
        ]

        # 1. Cold build runs extern -> (c || res || frontend) -> backend -> link.
        res1 = self.run_skc(base_args)
        st1 = parse_cg_trace(res1.stderr)
        self.assertTrue(find_stage(st1, "declbuild/extern/")["executed"])
        self.assertTrue(find_stage(st1, "declbuild/c/")["executed"])
        self.assertTrue(find_stage(st1, "declbuild/res/")["executed"])
        self.assertTrue(find_stage(st1, "frontend/")["executed"])
        self.assertTrue(find_stage(st1, "backend/")["executed"])
        self.assertTrue(find_stage(st1, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(),
            "ext=10,c=15,res=HI,sk=1",
        )
        manifest_json = json.loads(manifest_path.read_text())
        self.assertIn("modules", manifest_json)
        cc_json = json.loads(cc_path.read_text())
        self.assertEqual(len(cc_json), 1)

        # 2. Edit ONLY C source -> frontend & backend & res & extern MUST skip!
        self.write(
            "app/csrc/bridge.c",
            "#include <stdint.h>\n"
            '#include "ext_gen.h"\n'
            "extern const unsigned char res_msg_bin[];\n"
            "extern const uint32_t res_msg_bin_len;\n"
            "int64_t cg_c_val(void) { return (int64_t)(EXT_CONST + 25); }\n"
            "int64_t cg_res_len(void) { return (int64_t)res_msg_bin_len; }\n"
            "int64_t cg_res_byte(int64_t i) { return (int64_t)res_msg_bin[i]; }\n",
        )
        res2 = self.run_skc(base_args)
        st2 = parse_cg_trace(res2.stderr)
        self.assertFalse(find_stage(st2, "declbuild/extern/")["executed"])
        self.assertTrue(find_stage(st2, "declbuild/c/")["executed"])
        self.assertFalse(find_stage(st2, "declbuild/res/")["executed"])
        self.assertFalse(find_stage(st2, "frontend/")["executed"])
        self.assertFalse(find_stage(st2, "backend/")["executed"])
        self.assertTrue(find_stage(st2, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(),
            "ext=10,c=35,res=HI,sk=1",
        )

        # 3. Edit ONLY binary resource -> frontend, backend, extern, C skip!
        self.write("app/res/msg.bin", b"OK!")
        res3 = self.run_skc(base_args)
        st3 = parse_cg_trace(res3.stderr)
        self.assertFalse(find_stage(st3, "declbuild/extern/")["executed"])
        self.assertFalse(find_stage(st3, "declbuild/c/")["executed"])
        self.assertTrue(find_stage(st3, "declbuild/res/")["executed"])
        self.assertFalse(find_stage(st3, "frontend/")["executed"])
        self.assertFalse(find_stage(st3, "backend/")["executed"])
        self.assertTrue(find_stage(st3, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(),
            "ext=10,c=35,res=OK!,sk=1",
        )

        # 4. Edit ONLY Skip source -> extern, C, res skip!
        self.write(
            "app/src/Main.sk",
            '@debug\n@cpp_extern("cg_c_val") @no_alloc native fun cVal(): Int;\n'
            '@debug\n@cpp_extern("cg_res_len") @no_alloc native fun resLen(): Int;\n'
            '@debug\n@cpp_extern("cg_res_byte") @no_alloc native fun resByte(i: Int): Int;\n'
            "fun readRes(): String {\n"
            "  n = resLen();\n"
            "  String::fromChars(Array::fillBy(n, i -> Char::fromCode(resByte(i))))\n"
            "}\n"
            "fun main(): void {\n"
            "  print_string(`ext=${Gen.extTag()},c=${cVal()},res=${readRes()},sk=2`)\n"
            "}\n",
        )
        res4 = self.run_skc(base_args)
        st4 = parse_cg_trace(res4.stderr)
        self.assertFalse(find_stage(st4, "declbuild/extern/")["executed"])
        self.assertFalse(find_stage(st4, "declbuild/c/")["executed"])
        self.assertFalse(find_stage(st4, "declbuild/res/")["executed"])
        self.assertTrue(find_stage(st4, "frontend/")["executed"])
        self.assertTrue(find_stage(st4, "backend/")["executed"])
        self.assertTrue(find_stage(st4, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(),
            "ext=10,c=35,res=OK!,sk=2",
        )

    def test_single_state_db_error_rollback_and_check_mode(self):
        src = self.write(
            "err_app.sk",
            'fun main(): void { print_string("good") }\n',
        )
        out_bin = self.root / "target" / "err_app"
        args = [
            "--state-db",
            str(self.db),
            "-O0",
            "--no-inline",
            "-o",
            str(out_bin),
            str(src),
        ]

        self.run_skc(args)
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "good"
        )

        # Syntax error rolls back cleanly with readable diagnostic.
        self.write("err_app.sk", "fun main(): void { print_string(\n")
        bad1 = self.run_skc(args, expect_ok=False)
        self.assertIn("err_app.sk", bad1.stderr)
        self.assertNotIn("Invariant violation", bad1.stderr)

        # Type error rolls back cleanly too.
        self.write(
            "err_app.sk",
            'fun main(): void { x: Int = "not-an-int"; print_string(`${x}`) }\n',
        )
        bad2 = self.run_skc(args, expect_ok=False)
        self.assertIn("err_app.sk", bad2.stderr)
        self.assertNotIn("Invariant violation", bad2.stderr)

        # Recovery + --check reuse the healthy state.db.
        self.write(
            "err_app.sk",
            'fun main(): void { print_string("recovered") }\n',
        )
        self.run_skc(["--state-db", str(self.db), "--check", str(src)])
        res_ok = self.run_skc(args)
        st_ok = parse_cg_trace(res_ok.stderr)
        # --check already updated frontend, so full build skips frontend!
        self.assertFalse(find_stage(st_ok, "frontend/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "recovered"
        )

    def test_opt_level_toggle_inline_byid_and_cli_flags(self):
        src = self.write(
            "opt_toggle.sk",
            "fun helper(x: Int): Int { x * 3 + 1 }\n"
            "fun main(): void { print_string(`${helper(10)}`) }\n",
        )
        out_o0 = self.root / "target" / "opt_o0"
        out_o2 = self.root / "target" / "opt_o2"

        # -O0 -> -O2 -> -O0 on shared --state-db exercises persisted Inline.byId
        # toggling between disabled and enabled across process reopens.
        self.run_skc(
            ["--state-db", str(self.db), "-O0", "-o", str(out_o0), str(src)]
        )
        self.assertEqual(
            subprocess.check_output([out_o0], text=True).strip(), "31"
        )

        self.run_skc(
            ["--state-db", str(self.db), "-O2", "-o", str(out_o2), str(src)]
        )
        self.assertEqual(
            subprocess.check_output([out_o2], text=True).strip(), "31"
        )

        self.write(
            "opt_toggle.sk",
            "fun helper(x: Int): Int { x * 4 + 2 }\n"
            "fun main(): void { print_string(`${helper(10)}`) }\n",
        )
        st = src.stat()
        os.utime(src, (st.st_atime, st.st_mtime + 2))
        self.run_skc(
            ["--state-db", str(self.db), "-O0", "-o", str(out_o0), str(src)]
        )
        self.assertEqual(
            subprocess.check_output([out_o0], text=True).strip(), "42"
        )
        self.run_skc(
            ["--state-db", str(self.db), "-O2", "-o", str(out_o2), str(src)]
        )
        self.assertEqual(
            subprocess.check_output([out_o2], text=True).strip(), "42"
        )

        # --one-shot --check --state-db must be rejected.
        bad = self.run_skc(
            [
                "--one-shot",
                "--check",
                "--state-db",
                str(self.db),
                str(src),
            ],
            expect_ok=False,
        )
        self.assertIn("--one-shot cannot be combined", bad.stderr)

    def test_stale_sklib_package_pruned_on_shared_state_db(self):
        # Build a named sklib package (`pkg_stale`) into shared --state-db,
        # then build an unrelated anonymous program sharing the same --state-db
        # that does NOT link `pkg_stale`. Stale definitions from `pkg_stale`
        # must be pruned so they cannot leak into the second build.
        lib_src = self.write(
            "stale_pkg.sk",
            "module StalePkg; fun secret(): Int { 123 } module end;\n",
        )
        lib_out = self.root / "target" / "libpkg_stale.sklib"
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--emit=sklib",
                "--sklib-name",
                "pkg_stale",
                "-o",
                str(lib_out),
                str(lib_src),
            ]
        )

        # Now compile an anonymous program that tries to call StalePkg.secret()
        # without passing libpkg_stale.sklib; it MUST fail with unbound name.
        app_src = self.write(
            "uses_stale.sk",
            "fun main(): void { print_string(`${StalePkg.secret()}`) }\n",
        )
        bad = self.run_skc(
            ["--state-db", str(self.db), "--check", str(app_src)],
            expect_ok=False,
        )
        self.assertIn("StalePkg", bad.stderr)

    def test_state_db_parent_dir_empty_flag_and_output_drift_relink(self):
        src = self.write(
            "drift_app.sk",
            'fun main(): void { print_string("hello") }\n',
        )
        # Empty --state-db must be rejected cleanly with non-zero exit.
        bad_empty = self.run_skc(
            ["--state-db", "", "--check", str(src)],
            expect_ok=False,
        )
        self.assertIn("--state-db requires a non-empty path", bad_empty.stderr)

        # Missing parent directories for --state-db must be created automatically.
        nested_db = self.root / "nested" / "sub" / "state.db"
        out_bin = self.root / "target" / "shared_out"
        self.run_skc(
            ["--state-db", str(nested_db), "-O0", "-o", str(out_bin), str(src)]
        )
        self.assertTrue(nested_db.exists())
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "hello"
        )

        # Overwrite the same -o path externally (e.g. another profile or stale
        # artifact); rebuilding with -O0 must detect output drift and relink.
        out_bin.write_bytes(b"corrupted-by-other-profile")
        res = self.run_skc(
            ["--state-db", str(nested_db), "-O0", "-o", str(out_bin), str(src)]
        )
        st_relink = parse_cg_trace(res.stderr)
        self.assertTrue(find_stage(st_relink, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "hello"
        )

    def test_multi_target_host_and_wasm32_clone_policy_and_rebase(self):
        prelude_dir = Path(__file__).resolve().parents[2] / "prelude"
        std_srcs = sorted(str(p) for p in (prelude_dir / "src").rglob("*.sk"))
        shared = self.write(
            "shared.sk",
            "module Shared;\nfun base(): Int { 10 }\nmodule end;\n",
        )
        host_only = self.write(
            "target_host.sk",
            'module Target;\nfun tag(): String { "target-host-tag" }\nmodule end;\n',
        )
        wasm_only = self.write(
            "target_wasm.sk",
            'module Target;\nfun tag(): String { "target-wasm32-tag" }\nmodule end;\n',
        )
        app = self.write(
            "app.sk",
            "fun main(): void { print_string(`${Target.tag()}:${Shared.base()}`) }\n",
        )
        plan_host = self.write(
            "plan_host.toml",
            f"""[[module]]
name = "std"
base-dir = {json.dumps(str(prelude_dir))}
skip-sources = {json.dumps(std_srcs)}
preambles = [{json.dumps(str(prelude_dir / "preamble/preamble64.ll"))}]

[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = {json.dumps([str(shared), str(host_only), str(app)])}
""",
        )
        plan_wasm = self.write(
            "plan_wasm.toml",
            f"""[[module]]
name = "std"
base-dir = {json.dumps(str(prelude_dir))}
skip-sources = {json.dumps(std_srcs)}
preambles = [{json.dumps(str(prelude_dir / "preamble/preamble32.ll"))}]

[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = {json.dumps([str(shared), str(wasm_only), str(app)])}
""",
        )
        out_host_ll = self.root / "target" / "app_host.ll"
        out_wasm_ll = self.root / "target" / "app_wasm.ll"

        host_args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan_host),
            "--export-function-as",
            "main=skip_main",
            "-O0",
            "--no-inline",
            "--emit=llvm-ir",
            "-o",
            str(out_host_ll),
        ]
        wasm_args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan_wasm),
            "--target=wasm32-unknown-unknown",
            "--export-function-as",
            "main=skip_main",
            "-O0",
            "--no-inline",
            "--emit=llvm-ir",
            "-o",
            str(out_wasm_ll),
        ]
        rebase_env = {"SKC_REBASE_AFTER": "2"}

        # 1. Cold host build creates primary `frontend/<host>`.
        r1 = self.run_skc(host_args, extra_env=rebase_env)
        st1 = parse_cg_trace(r1.stderr)
        fe1 = find_stage(st1, "frontend/")
        self.assertTrue(fe1["executed"])
        self.assertFalse(fe1["cloned"])
        self.assertTrue(out_host_ll.exists())

        # 2. First wasm32 build into the SAME state.db clones `frontend/<host>`
        #    in O(1) via ClonePolicy and applies only the wasm32 target delta.
        r2 = self.run_skc(wasm_args, extra_env=rebase_env)
        st2 = parse_cg_trace(r2.stderr)
        fe2 = find_stage(st2, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe2["executed"])
        self.assertTrue(fe2["cloned"])
        self.assertFalse(fe2["rebased"])
        self.assertTrue(out_wasm_ll.exists())
        wasm_ir2 = out_wasm_ll.read_text()
        self.assertIn("wasm32-unknown-unknown", wasm_ir2)
        self.assertIn("target-wasm32-tag", wasm_ir2)
        self.assertNotIn("target-host-tag", wasm_ir2)

        # 3. Exact no-op wasm32 rerun hits O(1) cut-off (zero re-clone!).
        r3 = self.run_skc(wasm_args, extra_env=rebase_env)
        st3 = parse_cg_trace(r3.stderr)
        fe3 = find_stage(st3, "frontend/wasm32-unknown-unknown")
        self.assertFalse(fe3["executed"])
        self.assertFalse(fe3["cloned"])
        self.assertFalse(fe3["rebased"])
        self.assertFalse(find_stage(st3, "backend/")["executed"])
        self.assertFalse(find_stage(st3, "link/")["executed"])

        # 3b. Case-insensitive falsy SKC_FORCE_REBASE must NOT trigger rebase.
        r3b = self.run_skc(
            wasm_args,
            extra_env={"SKC_REBASE_AFTER": "2", "SKC_FORCE_REBASE": " FALSE "},
        )
        st3b = parse_cg_trace(r3b.stderr)
        fe3b = find_stage(st3b, "frontend/wasm32-unknown-unknown")
        self.assertFalse(fe3b["cloned"])
        self.assertFalse(fe3b["rebased"])
        self.assertFalse(find_stage(st3b, "backend/")["executed"])
        self.assertFalse(find_stage(st3b, "link/")["executed"])

        # 4. Exact no-op host rerun stays primary (no cycle, O(1) cut-off).
        r4 = self.run_skc(host_args, extra_env=rebase_env)
        st4 = parse_cg_trace(r4.stderr)
        fe4 = find_stage(st4, "frontend/")
        self.assertFalse(fe4["executed"])
        self.assertFalse(fe4["cloned"])
        self.assertFalse(fe4["rebased"])
        self.assertFalse(find_stage(st4, "backend/")["executed"])
        self.assertFalse(find_stage(st4, "link/")["executed"])

        # 5. Two shared edits compiled on host advance primary editCount by 2.
        for val in (20, 30):
            self.write(
                "shared.sk",
                f"module Shared;\nfun base(): Int {{ {val} }}\nmodule end;\n",
            )
            rh = self.run_skc(host_args, extra_env=rebase_env)
            sth = parse_cg_trace(rh.stderr)
            self.assertTrue(find_stage(sth, "frontend/")["executed"])

        # 6. Next wasm32 build hits anti-divergence threshold (2) -> auto-rebases!
        r6 = self.run_skc(wasm_args, extra_env=rebase_env)
        st6 = parse_cg_trace(r6.stderr)
        fe6 = find_stage(st6, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe6["executed"])
        self.assertFalse(fe6["cloned"])
        self.assertTrue(fe6["rebased"])
        wasm_ir6 = out_wasm_ll.read_text()
        self.assertIn("target-wasm32-tag", wasm_ir6)
        self.assertNotIn("target-host-tag", wasm_ir6)
        shared_base_fn = re.search(
            r"define[^\n]*Shared\.base[^\n]*\n.*?\n\}", wasm_ir6, re.S
        )
        self.assertIsNotNone(shared_base_fn)
        self.assertRegex(shared_base_fn.group(0), r"\bi64 30\b")
        self.assertNotRegex(shared_base_fn.group(0), r"\bi64 10\b")

        # 7. Explicit SKC_FORCE_REBASE=1 forces rebase on demand.
        r7 = self.run_skc(
            wasm_args,
            extra_env={"SKC_REBASE_AFTER": "2", "SKC_FORCE_REBASE": "1"},
        )
        st7 = parse_cg_trace(r7.stderr)
        fe7 = find_stage(st7, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe7["executed"])
        self.assertTrue(fe7["rebased"])

        # 8. `--allow-module-private-access` isolates into its own `frontend/mpa`
        #    PeerCloneGroup (becomes primary, does NOT clone non-mpa peer), and
        #    invalid SKC_REBASE_AFTER warns and falls back cleanly.
        out_wasm_mpa_ll = self.root / "target" / "app_wasm_mpa.ll"
        r8 = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan_wasm),
                "--target=wasm32-unknown-unknown",
                "--export-function-as",
                "main=skip_main",
                "--allow-module-private-access",
                "-O0",
                "--no-inline",
                "--emit=llvm-ir",
                "-o",
                str(out_wasm_mpa_ll),
            ],
            extra_env={"SKC_REBASE_AFTER": "-1"},
        )
        st8 = parse_cg_trace(r8.stderr)
        fe8 = find_stage(st8, "frontend/wasm32-unknown-unknown/mpa")
        self.assertTrue(fe8["executed"])
        self.assertFalse(fe8["cloned"])
        self.assertFalse(fe8["rebased"])
        self.assertIn("ignoring invalid SKC_REBASE_AFTER", r8.stderr)

    def test_state_db_supports_llvm_and_deferred_inline_skip_helpers(self):
        ir_file = self.write(
            "helper.ll",
            "define i64 @cg_llvm_magic() {\n  ret i64 7\n}\n",
        )
        deferred_ir = self.write(
            "deferred.ll",
            "declare i64 @cg_skip_helper(i64)\n"
            "define i64 @cg_deferred_call(i64 %x) {\n"
            "  %r = call i64 @cg_skip_helper(i64 %x)\n"
            "  %out = add i64 %r, 1\n"
            "  ret i64 %out\n"
            "}\n",
        )
        src = self.write(
            "llvm_app.sk",
            '@debug\n@cpp_extern("cg_llvm_magic")\n@no_alloc\n'
            "native fun cgLlvmMagic(): Int;\n"
            '@debug\n@cpp_extern("cg_deferred_call")\n@no_alloc\n'
            "native fun cgDeferredCall(x: Int): Int;\n"
            '@export("cg_skip_helper")\n'
            "fun cgSkipHelper(x: Int): Int { x * 3 }\n"
            "fun main(): void {\n"
            "  print_string(`${cgLlvmMagic()},${cgDeferredCall(5)}`)\n"
            "}\n",
        )
        plan = self.write(
            "plan_llvm.toml",
            f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(src))}]

[[llvm]]
module = "app"
name = "helper"
sources = [{json.dumps(str(ir_file))}]

[[llvm]]
module = "app"
name = "deferred"
sources = [{json.dumps(str(deferred_ir))}]
inline-skip-helpers = ["llvm_app.sk"]
""",
        )
        out_bin = self.root / "target" / "llvm_app"
        manifest_path = self.root / "target" / "llvm.info"
        args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan),
            "--manifest",
            str(manifest_path),
            "-O0",
            "--no-inline",
            "-o",
            str(out_bin),
        ]
        r1 = self.run_skc(args)
        st1 = parse_cg_trace(r1.stderr)
        self.assertTrue(find_stage(st1, "declbuild/llvm/")["executed"])
        self.assertTrue(find_stage(st1, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "7,16"
        )

        # Warm no-op cut-off.
        r2 = self.run_skc(args)
        st2 = parse_cg_trace(r2.stderr)
        self.assertFalse(find_stage(st2, "declbuild/llvm/")["executed"])
        self.assertFalse(find_stage(st2, "frontend/")["executed"])
        self.assertFalse(find_stage(st2, "backend/")["executed"])
        self.assertFalse(find_stage(st2, "link/")["executed"])

        # Editing immediate [[llvm]] source reruns declbuild/llvm + link only.
        self.write(
            "helper.ll",
            "define i64 @cg_llvm_magic() {\n  ret i64 42\n}\n",
        )
        r3 = self.run_skc(args)
        st3 = parse_cg_trace(r3.stderr)
        self.assertTrue(find_stage(st3, "declbuild/llvm/")["executed"])
        self.assertFalse(find_stage(st3, "frontend/")["executed"])
        self.assertFalse(find_stage(st3, "backend/")["executed"])
        self.assertTrue(find_stage(st3, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "42,16"
        )

        # Editing deferred [[llvm]] source triggers link rerun without frontend/backend.
        self.write(
            "deferred.ll",
            "declare i64 @cg_skip_helper(i64)\n"
            "define i64 @cg_deferred_call(i64 %x) {\n"
            "  %r = call i64 @cg_skip_helper(i64 %x)\n"
            "  %out = add i64 %r, 10\n"
            "  ret i64 %out\n"
            "}\n",
        )
        r4 = self.run_skc(args)
        st4 = parse_cg_trace(r4.stderr)
        self.assertFalse(find_stage(st4, "frontend/")["executed"])
        self.assertFalse(find_stage(st4, "backend/")["executed"])
        self.assertTrue(find_stage(st4, "link/")["executed"])
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "42,25"
        )

    def test_state_db_pre_lto_and_emit_bitcode(self):
        c1 = self.write(
            "prelto/a.c",
            "#include <stdint.h>\n"
            "extern int64_t prelto_b(int64_t x);\n"
            "int64_t prelto_a(int64_t x) { return prelto_b(x) + 10; }\n",
        )
        c2 = self.write(
            "prelto/b.c",
            "#include <stdint.h>\n"
            "int64_t prelto_b(int64_t x) { return x * 4; }\n",
        )
        src = self.write(
            "prelto/Main.sk",
            '@debug\n@cpp_extern("prelto_a")\n@no_alloc\n'
            "native fun preltoA(x: Int): Int;\n"
            "fun main(): void { print_string(`${preltoA(5)}`) }\n",
        )
        plan = self.write(
            "plan_prelto.toml",
            f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root / 'prelto'))}
skip-sources = [{json.dumps(str(src))}]

[[c]]
name = "rt"
module = "app"
base-dir = {json.dumps(str(self.root / 'prelto'))}
compiler = "clang"
source = {json.dumps(str(c1))}
pre-lto = true
emit-bitcode = "rt_merged.bc"
flags = ["-O2"]

[[c]]
name = "rt"
module = "app"
base-dir = {json.dumps(str(self.root / 'prelto'))}
compiler = "clang"
source = {json.dumps(str(c2))}
pre-lto = true
emit-bitcode = "rt_merged.bc"
flags = ["-O2"]
""",
        )
        out_bin = self.root / "target" / "prelto_app"
        cc_path = self.root / "target" / "prelto_cc.json"
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan),
                "--compile-commands",
                str(cc_path),
                "--release",
                "-O2",
                "-o",
                str(out_bin),
            ]
        )
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "30"
        )
        cc_entries = json.loads(cc_path.read_text())
        self.assertEqual(len(cc_entries), 2)
        emitted_bcs = list((self.root / "target").rglob("rt_merged.bc"))
        self.assertTrue(
            len(emitted_bcs) == 1 and emitted_bcs[0].stat().st_size > 0,
            f"expected emitted pre-lto bitcode rt_merged.bc, found {emitted_bcs}",
        )

    def test_state_db_manifest_emits_c_warnings_once(self):
        c_file = self.write(
            "warn/w.c",
            "#include <stdint.h>\n"
            "#ifdef CG_NEVER_DEFINED_MACRO\n"
            "#include CG_UNIQUE_WARN_MACRO_XYZ\n"
            "#endif\n"
            "int64_t cg_warn_fn(void) { return 1; }\n",
        )
        src = self.write(
            "warn/Main.sk",
            '@debug\n@cpp_extern("cg_warn_fn")\n@no_alloc\n'
            "native fun cgWarnFn(): Int;\n"
            "fun main(): void { print_string(`${cgWarnFn()}`) }\n",
        )
        plan = self.write(
            "plan_warn.toml",
            f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root / 'warn'))}
skip-sources = [{json.dumps(str(src))}]

[[c]]
name = "w"
module = "app"
base-dir = {json.dumps(str(self.root / 'warn'))}
compiler = "clang"
source = {json.dumps(str(c_file))}
flags = ["-O0"]
""",
        )
        out_bin = self.root / "target" / "warn_app"
        manifest_path = self.root / "target" / "warn.info"
        cc_path = self.root / "target" / "warn_cc.json"
        res = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan),
                "--manifest",
                str(manifest_path),
                "--compile-commands",
                str(cc_path),
                "-O0",
                "--no-inline",
                "-o",
                str(out_bin),
            ]
        )
        self.assertEqual(
            res.stderr.count("CG_UNIQUE_WARN_MACRO_XYZ"),
            1,
            f"expected warning exactly once, got stderr:\n{res.stderr}",
        )

    def test_state_db_sklib_error_renders_source_snippet(self):
        lib_src = self.write(
            "sklib_diag/Lib.sk",
            "fun sklibUniqueDupFn(): Int { 123456 }\n",
        )
        sklib_path = self.root / "target" / "libdiag.sklib"
        sklib_path.parent.mkdir(parents=True, exist_ok=True)
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--emit=sklib",
                "--sklib-name",
                "diag",
                "-o",
                str(sklib_path),
                str(lib_src),
            ]
        )
        # Re-define the same function so the error points at the .sklib source.
        app_src = self.write(
            "sklib_diag/App.sk",
            "fun sklibUniqueDupFn(): Int { 999 }\n"
            "fun main(): void { print_string(`${sklibUniqueDupFn()}`) }\n",
        )
        bad = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--check",
                "-L",
                str(sklib_path.parent),
                "-l",
                "diag",
                str(app_src),
            ],
            expect_ok=False,
        )
        self.assertIn(
            "123456",
            bad.stderr,
            f"expected .sklib source snippet in error output:\n{bad.stderr}",
        )

    def test_state_db_concurrent_processes_serialized_by_flock(self):
        srcs = [
            self.write(
                f"conc/app_{i}.sk",
                f'fun main(): void {{ print_string("conc_{i}") }}\n',
            )
            for i in range(3)
        ]
        outs = [self.root / "target" / f"conc_{i}" for i in range(3)]
        cold_db = self.root / "target" / "concurrent_cold.db"
        env = dict(os.environ)
        env["SKC_CG_TRACE"] = "1"

        procs = []
        for i in range(3):
            cmd = [
                self.compiler,
                "--state-db",
                str(cold_db),
                "-O0",
                "--no-inline",
                "-o",
                str(outs[i]),
                str(srcs[i]),
            ]
            procs.append(
                subprocess.Popen(
                    cmd,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                    env=env,
                )
            )

        results = [p.communicate(timeout=180) + (p.returncode,) for p in procs]
        for i, (out, err, rc) in enumerate(results):
            self.assertEqual(
                rc,
                0,
                f"concurrent skc #{i} failed (rc={rc}):\nstdout:\n{out}\nstderr:\n{err}",
            )
            self.assertEqual(
                subprocess.check_output([outs[i]], text=True).strip(),
                f"conc_{i}",
            )

    def test_state_db_single_startup_no_duplicate_aslr_reexec(self):
        real_llvm_config = shutil.which("llvm-config")
        if not real_llvm_config:
            self.skipTest("llvm-config not found in PATH")
        shim_dir = self.root / "shim_bin"
        shim_dir.mkdir(parents=True, exist_ok=True)
        counter_file = self.root / "llvm_config_calls.log"
        shim = shim_dir / "llvm-config"
        shim.write_text(
            "#!/bin/sh\n"
            f'echo "$*" >> "{counter_file}"\n'
            f'exec "{real_llvm_config}" "$@"\n'
        )
        os.chmod(shim, 0o755)
        src = self.write(
            "aslr/main.sk",
            'fun main(): void { print_string("ok") }\n',
        )
        out_bin = self.root / "target" / "aslr_app"
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                "-o",
                str(out_bin),
                str(src),
            ],
            extra_env={"PATH": f"{shim_dir}:{os.environ.get('PATH', '')}"},
        )
        calls = counter_file.read_text().splitlines()
        self.assertEqual(
            calls.count("--version"),
            1,
            f"expected llvm-config --version once, got {calls}",
        )
        self.assertEqual(
            calls.count("--host-target"),
            1,
            f"expected llvm-config --host-target once, got {calls}",
        )

    def test_multi_target_host_and_wasm32_overlay_zero_rebase(self):
        prelude_dir = Path(__file__).resolve().parents[2] / "prelude"
        std_srcs = sorted(str(p) for p in (prelude_dir / "src").rglob("*.sk"))
        shared = self.write(
            "shared.sk",
            "module Shared;\nfun base(): Int { 10 }\nmodule end;\n",
        )
        host_only = self.write(
            "target_host.sk",
            'module Target;\nfun tag(): String { "target-host-tag" }\nmodule end;\n',
        )
        wasm_only = self.write(
            "target_wasm.sk",
            'module Target;\nfun tag(): String { "target-wasm32-tag" }\nmodule end;\n',
        )
        app = self.write(
            "app.sk",
            "fun main(): void { print_string(`${Target.tag()}:${Shared.base()}`) }\n",
        )
        plan_host = self.write(
            "plan_host.toml",
            f"""[[module]]
name = "std"
base-dir = {json.dumps(str(prelude_dir))}
skip-sources = {json.dumps(std_srcs)}
preambles = [{json.dumps(str(prelude_dir / "preamble/preamble64.ll"))}]

[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = {json.dumps([str(shared), str(host_only), str(app)])}
""",
        )
        plan_wasm = self.write(
            "plan_wasm.toml",
            f"""[[module]]
name = "std"
base-dir = {json.dumps(str(prelude_dir))}
skip-sources = {json.dumps(std_srcs)}
preambles = [{json.dumps(str(prelude_dir / "preamble/preamble32.ll"))}]

[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = {json.dumps([str(shared), str(wasm_only), str(app)])}
""",
        )
        out_host_ll = self.root / "target" / "app_host.ll"
        out_wasm_ll = self.root / "target" / "app_wasm.ll"

        host_args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan_host),
            "--export-function-as",
            "main=skip_main",
            "-O0",
            "--no-inline",
            "--emit=llvm-ir",
            "-o",
            str(out_host_ll),
        ]
        wasm_args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan_wasm),
            "--target=wasm32-unknown-unknown",
            "--export-function-as",
            "main=skip_main",
            "-O0",
            "--no-inline",
            "--emit=llvm-ir",
            "-o",
            str(out_wasm_ll),
        ]

        # 1. Cold host build creates primary `frontend/<host>`.
        r1 = self.run_skc(host_args)
        st1 = parse_cg_trace(r1.stderr)
        self.assertTrue(find_stage(st1, "frontend/")["executed"])

        # 2. First wasm32 build (default mode, NO SKC_REBASE_AFTER) initializes
        #    a data-only OverlayContext over `frontend/<host>` in O(1).
        r2 = self.run_skc(wasm_args)
        st2 = parse_cg_trace(r2.stderr)
        fe2 = find_stage(st2, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe2["executed"])
        self.assertTrue(fe2["cloned"])
        self.assertFalse(fe2["rebased"])
        wasm_ir2 = out_wasm_ll.read_text()
        self.assertIn("wasm32-unknown-unknown", wasm_ir2)
        self.assertIn("target-wasm32-tag", wasm_ir2)
        self.assertNotIn("target-host-tag", wasm_ir2)

        # 3. No-op wasm32 rerun hits O(1) cut-off!
        r3 = self.run_skc(wasm_args)
        st3 = parse_cg_trace(r3.stderr)
        self.assertFalse(
            find_stage(st3, "frontend/wasm32-unknown-unknown")["executed"]
        )
        self.assertFalse(find_stage(st3, "backend/")["executed"])
        self.assertFalse(find_stage(st3, "link/")["executed"])

        # 4. Three shared edits + an edit to the masked host-only file compiled
        #    on host advance primary without needing periodic rebases on wasm32.
        self.write(
            "target_host.sk",
            'module Target;\nfun tag(): String { "target-host-tag-v2" }\nmodule end;\n',
        )
        for val in (20, 30, 4242):
            self.write(
                "shared.sk",
                f"module Shared;\nfun base(): Int {{ {val} }}\nmodule end;\n",
            )
            rh = self.run_skc(host_args)
            sth = parse_cg_trace(rh.stderr)
            self.assertTrue(find_stage(sth, "frontend/")["executed"])

        # 5. Next wasm32 build advances base incrementally (`rebased=false`!)
        #    and emits the updated shared constant while keeping wasm32 tag.
        r5 = self.run_skc(wasm_args)
        st5 = parse_cg_trace(r5.stderr)
        fe5 = find_stage(st5, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe5["executed"])
        self.assertFalse(fe5["cloned"])
        self.assertFalse(fe5["rebased"])
        self.assertTrue(find_stage(st5, "backend/")["executed"])
        wasm_ir5 = out_wasm_ll.read_text()
        self.assertIn("target-wasm32-tag", wasm_ir5)
        self.assertNotIn("target-host-tag", wasm_ir5)
        shared_base_fn = re.search(
            r"define[^\n]*Shared\.base[^\n]*\n.*?\n\}", wasm_ir5, re.S
        )
        self.assertIsNotNone(shared_base_fn)
        self.assertRegex(shared_base_fn.group(0), r"\bi64 4242\b")

        # 6. Explicit SKC_FORCE_REBASE=1 re-seeds the overlay cleanly, and the
        #    following no-op rerun hits O(1) cut-off with valid IR.
        r6 = self.run_skc(wasm_args, extra_env={"SKC_FORCE_REBASE": "1"})
        st6 = parse_cg_trace(r6.stderr)
        fe6 = find_stage(st6, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe6["executed"])
        self.assertTrue(fe6["rebased"])
        wasm_ir6 = out_wasm_ll.read_text()
        self.assertIn("target-wasm32-tag", wasm_ir6)
        self.assertNotIn("target-host-tag", wasm_ir6)

        r6_noop = self.run_skc(wasm_args)
        st6_noop = parse_cg_trace(r6_noop.stderr)
        self.assertFalse(
            find_stage(st6_noop, "frontend/wasm32-unknown-unknown")["rebased"]
        )
        self.assertFalse(find_stage(st6_noop, "backend/")["executed"])
        self.assertFalse(find_stage(st6_noop, "link/")["executed"])

        # 7. Switching overlay -> clone (SKC_REBASE_AFTER=0) -> overlay on the
        #    same state.db cleanly transitions both ways.
        r7 = self.run_skc(wasm_args, extra_env={"SKC_REBASE_AFTER": "0"})
        st7 = parse_cg_trace(r7.stderr)
        fe7 = find_stage(st7, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe7["executed"])
        self.assertTrue(fe7["rebased"])

        r8 = self.run_skc(wasm_args)
        st8 = parse_cg_trace(r8.stderr)
        fe8 = find_stage(st8, "frontend/wasm32-unknown-unknown")
        self.assertTrue(fe8["executed"])
        self.assertTrue(fe8["rebased"])
        self.assertIn("target-wasm32-tag", out_wasm_ll.read_text())

    def test_declbuild_sync_file_invalidates_same_mtime_same_size_edit(self):
        c_src = self.write(
            "csrc/val.c",
            "#include <stdint.h>\nint64_t sync_val(void) { return 41; }\n",
        )
        old_mtime = c_src.stat().st_mtime
        app = self.write(
            "main.sk",
            '@debug\n@cpp_extern("sync_val")\n@no_alloc\nnative fun syncVal(): Int;\n'
            "fun main(): void { print_string(`${syncVal()}`) }\n",
        )
        plan = self.write(
            "plan.toml",
            f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(app))}]

[[c]]
module = "app"
name = "val"
source = {json.dumps(str(c_src))}
""",
        )
        out_bin = self.root / "target" / "sync_app"
        args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan),
            "-o",
            str(out_bin),
        ]

        # Wait past kRacyMtimeWindow before Build 1 so Build 1 caches a settled
        # non-racy (size, mtime, ctime, dev, ino) stat entry.
        time.sleep(3)
        self.run_skc(args)
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "41",
        )
        # No-op Build 2 hits the stat cache cleanly (declbuild/c skips).
        r_noop = self.run_skc(args)
        self.assertFalse(
            find_stage(parse_cg_trace(r_noop.stderr), "declbuild/c/")[
                "executed"
            ]
        )

        # Same-size edit with exact original mtime restored: ctime advances so
        # syncFile must NOT falsely hit the stat cache.
        c_src.write_text(
            "#include <stdint.h>\nint64_t sync_val(void) { return 42; }\n"
        )
        os.utime(c_src, (old_mtime, old_mtime))
        self.run_skc(args)
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "42",
        )

    def test_init_data_relinks_on_same_mtime_static_archive_edit(self):
        c_src = self.write(
            "lib.c",
            "#include <stdint.h>\nint64_t arc_val(void) { return 11; }\n",
        )
        obj = self.root / "lib.o"
        archive = self.root / "libarc.a"
        fixed_mtime = 946684900

        def build_archive(val):
            c_src.write_text(
                f"#include <stdint.h>\nint64_t arc_val(void) {{ return {val}; }}\n"
            )
            subprocess.run(
                ["clang", "-c", str(c_src), "-o", str(obj)], check=True
            )
            if archive.exists():
                archive.unlink()
            subprocess.run(
                ["llvm-ar", "rcs", str(archive), str(obj)], check=True
            )
            os.utime(archive, (fixed_mtime, fixed_mtime))

        build_archive(11)
        app = self.write(
            "main.sk",
            '@debug\n@cpp_extern("arc_val")\n@no_alloc\nnative fun arcVal(): Int;\n'
            "fun main(): void { print_string(`${arcVal()}`) }\n",
        )
        out_bin = self.root / "target" / "arc_app"
        legacy_db = self.root / "target" / "legacy.db"
        common = [str(app), str(archive), "-o", str(out_bin)]
        self.run_skc(["--init", str(legacy_db), *common])
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "11",
        )

        # Rebuild static archive with new symbol value but identical restored
        # mtime: --data must hash the archive content and relink!
        build_archive(22)
        self.run_skc(["--data", str(legacy_db), *common])
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "22",
        )

    def test_state_db_plan_deduplicates_shared_module_preambles(self):
        pre = self.write(
            "shared_pre.ll",
            "define i64 @shared_pre_magic() {\n  ret i64 77\n}\n",
        )
        lib = self.write(
            "lib.sk",
            '@debug\n@cpp_extern("shared_pre_magic")\n@no_alloc\n'
            "native fun sharedPreMagic(): Int;\n"
            "module Lib;\nfun val(): Int { sharedPreMagic() }\nmodule end;\n",
        )
        app = self.write(
            "main.sk",
            "fun main(): void { print_string(`${Lib.val()}`) }\n",
        )
        plan = self.write(
            "plan_dup_pre.toml",
            f"""[[module]]
name = "lib"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(lib))}]
preambles = [{json.dumps(str(pre))}]

[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
deps = ["lib"]
skip-sources = [{json.dumps(str(app))}]
preambles = [{json.dumps(str(pre))}]
""",
        )
        out_bin = self.root / "target" / "dup_pre_app"
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan),
                "-o",
                str(out_bin),
            ]
        )
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "77",
        )

    def test_state_db_plan_deduplicates_relative_and_env_preambles(self):
        pre = self.write(
            "shared_pre.ll",
            "define i64 @rel_pre_magic() {\n  ret i64 88\n}\n",
        )
        lib = self.write(
            "lib.sk",
            '@debug\n@cpp_extern("rel_pre_magic")\n@no_alloc\n'
            "native fun relPreMagic(): Int;\n"
            "module Lib;\nfun val(): Int { relPreMagic() }\nmodule end;\n",
        )
        app = self.write(
            "main.sk",
            "fun main(): void { print_string(`${Lib.val()}`) }\n",
        )
        plan = self.write(
            "plan_rel_pre.toml",
            f"""[[module]]
name = "lib"
base-dir = "."
skip-sources = ["lib.sk"]
preambles = ["shared_pre.ll"]

[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
deps = ["lib"]
skip-sources = [{json.dumps(str(app))}]
preambles = [{json.dumps(str(pre))}]
""",
        )
        out_bin = self.root / "target" / "rel_pre_app"
        existing_pre = os.environ.get("SKC_PREAMBLE", "")
        env_pre = (
            f"{existing_pre}{os.pathsep}./shared_pre.ll"
            if existing_pre
            else "./shared_pre.ll"
        )
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                "plan_rel_pre.toml",
                "-o",
                str(out_bin),
            ],
            extra_env={"SKC_PREAMBLE": env_pre},
            cwd=str(self.root),
        )
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "88",
        )

    def test_state_db_relinks_when_archive_in_link_args_changes(self):
        c_src = self.write(
            "ext_val.c",
            "#include <stdint.h>\nint64_t ext_archive_val(void) { return 41; }\n",
        )
        lib_dir = self.root / "extlib"
        lib_dir.mkdir(parents=True, exist_ok=True)
        obj = lib_dir / "ext_val.o"
        archive = lib_dir / "libextval.a"

        def build_archive(val):
            self.write(
                "ext_val.c",
                f"#include <stdint.h>\nint64_t ext_archive_val(void) {{ return {val}; }}\n",
            )
            subprocess.run(
                ["clang", "-c", str(c_src), "-o", str(obj)], check=True
            )
            if archive.exists():
                archive.unlink()
            subprocess.run(["ar", "rcs", str(archive), str(obj)], check=True)

        build_archive(41)
        app = self.write(
            "main.sk",
            '@debug\n@cpp_extern("ext_archive_val")\n@no_alloc\n'
            "native fun extArchiveVal(): Int;\n"
            "fun main(): void { print_string(`${extArchiveVal()}`) }\n",
        )
        out_bin = self.root / "target" / "link_arg_archive_app"
        args = [
            "--state-db",
            str(self.db),
            str(app),
            "--link-args",
            f"-L{lib_dir} -lextval",
            "-o",
            str(out_bin),
        ]
        self.run_skc(args)
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "41",
        )

        # Rebuild libextval.a with a new value without touching any .sk file.
        build_archive(99)
        r2 = self.run_skc(args)
        st2 = parse_cg_trace(r2.stderr)
        self.assertFalse(find_stage(st2, "frontend/")["executed"])
        self.assertTrue(find_stage(st2, "link/")["executed"])
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "99",
        )

    def test_state_db_plan_link_args_disable_localexec_tls(self):
        app = self.write(
            "main.sk",
            'fun main(): void { print_string("ok") }\n',
        )
        std_section = ""
        target_args = []
        if not sys.platform.startswith("linux"):
            prelude_dir = Path(__file__).resolve().parents[2] / "prelude"
            std_srcs = sorted(
                str(p) for p in (prelude_dir / "src").rglob("*.sk")
            )
            std_section = f"""[[module]]
name = "std"
base-dir = {json.dumps(str(prelude_dir))}
skip-sources = {json.dumps(std_srcs)}
preambles = [{json.dumps(str(prelude_dir / "preamble/preamble64.ll"))}]

"""
            target_args = ["--target=x86_64-unknown-linux-gnu"]

        plan_pie = self.write(
            "plan_tls_pie.toml",
            f"""{std_section}[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(app))}]
link-args = ["-pie"]
""",
        )
        plan_nopie = self.write(
            "plan_tls_nopie.toml",
            f"""{std_section}[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(app))}]
""",
        )
        out_pie = self.root / "target" / "tls_pie"
        out_nopie = self.root / "target" / "tls_nopie"

        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan_pie),
                *target_args,
                "--emit=llvm-ir-units",
                "-o",
                str(out_pie),
            ]
        )
        pie_units = sorted((self.root / "target" / "tls_pie.objs").glob("*.ll"))
        self.assertTrue(pie_units)
        pie_ir = "\n".join(p.read_text() for p in pie_units)
        self.assertIn(
            "@sk_gc_scan_ptr = external thread_local global ptr", pie_ir
        )
        self.assertNotIn("thread_local(localexec)", pie_ir)

        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan_nopie),
                *target_args,
                "--emit=llvm-ir-units",
                "-o",
                str(out_nopie),
            ]
        )
        nopie_units = sorted(
            (self.root / "target" / "tls_nopie.objs").glob("*.ll")
        )
        self.assertTrue(nopie_units)
        nopie_ir = "\n".join(p.read_text() for p in nopie_units)
        self.assertIn(
            "@sk_gc_scan_ptr = external thread_local(localexec) global ptr",
            nopie_ir,
        )

    def test_state_db_cross_boundary_archive_ordering_and_grouping(self):
        # Cross-boundary mutual call: CLI static archive (e.g. build.sk output)
        # calls an archive produced by a declarative [[extern]] step AND vice
        # versa, while a [[c]] object calls into the CLI archive.
        cli_c = self.write(
            "cli_side.c",
            "#include <stdint.h>\n"
            "int64_t ext_leaf_val(void);\n"
            "int64_t cli_helper(void) { return 10; }\n"
            "int64_t cli_entry(void) { return ext_leaf_val() + 5; }\n",
        )
        ext_c = self.write(
            "ext_side.c",
            "#include <stdint.h>\n"
            "int64_t cli_helper(void);\n"
            "int64_t ext_leaf_val(void) { return cli_helper() * 3; }\n",
        )
        c_bridge = self.write(
            "bridge.c",
            "#include <stdint.h>\n"
            "int64_t cli_entry(void);\n"
            "int64_t bridge_call(void) { return cli_entry() + 1; }\n",
        )
        lib_dir = self.root / "archives"
        lib_dir.mkdir(parents=True, exist_ok=True)
        cli_obj = lib_dir / "cli_side.o"
        cli_archive = lib_dir / "libcliside.a"
        subprocess.run(
            ["clang", "-c", str(cli_c), "-o", str(cli_obj)], check=True
        )
        subprocess.run(
            ["ar", "rcs", str(cli_archive), str(cli_obj)], check=True
        )

        ext_out_dir = self.root / "ext_out"
        ext_archive = ext_out_dir / "libextside.a"
        ext_script = self.write(
            "build_ext.sh",
            f"#!/bin/sh\nset -e\n"
            f"mkdir -p {json.dumps(str(ext_out_dir))}\n"
            f"clang -c {json.dumps(str(ext_c))} "
            f"-o {json.dumps(str(ext_out_dir / 'ext_side.o'))}\n"
            f"ar rcs {json.dumps(str(ext_archive))} "
            f"{json.dumps(str(ext_out_dir / 'ext_side.o'))}\n",
        )
        os.chmod(ext_script, 0o755)

        app = self.write(
            "main.sk",
            '@debug\n@cpp_extern("bridge_call")\n@no_alloc\n'
            "native fun bridgeCall(): Int;\n"
            "fun main(): void { print_string(`${bridgeCall()}`) }\n",
        )
        plan = self.write(
            "plan_cross_arch.toml",
            f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(app))}]

[[extern]]
name = "extside"
module = "app"
command = ["sh", {json.dumps(str(ext_script))}]
inputs = [{json.dumps(str(ext_c))}]
outputs = [{json.dumps(str(ext_archive))}]
link-libs = [{json.dumps(str(ext_archive))}]

[[c]]
name = "bridge"
module = "app"
source = {json.dumps(str(c_bridge))}
""",
        )

        out_bin = self.root / "target" / "cross_arch_app"
        # 1. Verify --no-link arg ordering: all .o before all .a, ELF start/end
        #    group wrapping multiple archives, link-args after archives.
        res_nolink = self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan),
                str(cli_archive),
                "--no-link",
                "-o",
                str(out_bin),
            ]
        )
        lines = res_nolink.stdout.splitlines()
        link_cmd = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        obj_indices = [
            i
            for i, a in enumerate(link_cmd)
            if a.endswith(".o") or a.endswith(".obj")
        ]
        arch_indices = [i for i, a in enumerate(link_cmd) if a.endswith(".a")]
        self.assertTrue(obj_indices, link_cmd)
        self.assertGreaterEqual(len(arch_indices), 2, link_cmd)
        self.assertLess(max(obj_indices), min(arch_indices), link_cmd)
        if sys.platform != "darwin":
            self.assertIn("-Wl,--start-group", link_cmd)
            self.assertIn("-Wl,--end-group", link_cmd)
            sg = link_cmd.index("-Wl,--start-group")
            eg = link_cmd.index("-Wl,--end-group")
            self.assertLess(sg, min(arch_indices), link_cmd)
            self.assertGreater(eg, max(arch_indices), link_cmd)

        # 2. Verify real link succeeds and computes (10 * 3) + 5 + 1 = 36.
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "--plan",
                str(plan),
                str(cli_archive),
                "-o",
                str(out_bin),
            ]
        )
        self.assertEqual(
            subprocess.run(
                [str(out_bin)], capture_output=True, text=True, check=True
            ).stdout.strip(),
            "36",
        )

    @unittest.skipUnless(
        shutil.which("clang++") and shutil.which("ld.lld"),
        "requires clang++ and ld.lld",
    )
    def test_in_process_filin_and_shared_declbuild_sibling_overlay(self):
        c_src = self.write(
            "csrc/calc.c",
            "#include <stdint.h>\n"
            "extern const unsigned char res_tag_bin[];\n"
            "extern const uint32_t res_tag_bin_len;\n"
            "int64_t c_val(void) { return 30 + (int64_t)res_tag_bin_len; }\n",
        )
        res_file = self.write("res/tag.bin", b"12345")
        shared_sk = self.write(
            "src/shared.sk",
            "module App;\n"
            '@debug\n@cpp_extern("c_val")\n'
            "@no_alloc\n"
            "native fun cVal(): Int;\n"
            "fun bonus(): Int { 1 }\n"
            "fun entryA(): void { print_string(`A:${cVal() + bonus()}`) }\n"
            "fun entryB(): void { print_string(`B:${cVal() + bonus() + 10}`) }\n"
            "module end;\n",
        )
        plan = self.write(
            "plan.toml",
            f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(shared_sk))}]

[[c]]
module = "app"
name = "calc"
base-dir = {json.dumps(str(self.root))}
source = {json.dumps(str(c_src))}
compiler = "clang"
flags = ["-O0"]

[[resource]]
module = "app"
rel-path = "res/tag.bin"
abs-path = {json.dumps(str(res_file))}
symbol = "res_tag_bin"
""",
        )

        bin_a = self.root / "target" / "bin_a"
        bin_b = self.root / "target" / "bin_b"
        args_a = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan),
            "-O0",
            "--no-inline",
            "--export-function-as",
            "App.entryA=skip_main",
            "-o",
            str(bin_a),
        ]
        args_b = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan),
            "-O0",
            "--no-inline",
            "--export-function-as",
            "App.entryB=skip_main",
            "-o",
            str(bin_b),
        ]

        # 1. Cold build of bin_a links in-process with Filin inside state.db
        #    (zero separate .filin.db sidecar).
        r1 = self.run_skc(args_a)
        st1 = parse_cg_trace(r1.stderr)
        lk1 = parse_cg_link_trace(r1.stderr)
        self.assertTrue(find_stage(st1, "frontend/")["executed"])
        self.assertTrue(find_stage(st1, "declbuild/c/")["executed"])
        self.assertTrue(find_stage(st1, "declbuild/res/")["executed"])
        self.assertTrue(find_stage(st1, "backend/")["executed"])
        self.assertTrue(find_stage(st1, "link/")["executed"])
        self.assertEqual(len(lk1), 1)
        self.assertEqual(lk1[0].get("linker"), "filin")
        self.assertEqual(lk1[0].get("incremental"), "false")
        self.assertEqual(list(self.root.rglob("*.filin.db*")), [])
        self.assertEqual(
            subprocess.check_output([bin_a], text=True).strip(), "A:36"
        )

        # 2. Sibling binary bin_b shares frontend, declbuild/c, AND declbuild/res
        #    in O(1) (`executed=false`), overlays backend (`cloned=true`), and
        #    links in-process via Filin.
        r2 = self.run_skc(args_b)
        st2 = parse_cg_trace(r2.stderr)
        lk2 = parse_cg_link_trace(r2.stderr)
        self.assertFalse(find_stage(st2, "frontend/")["executed"])
        self.assertFalse(find_stage(st2, "declbuild/c/")["executed"])
        self.assertFalse(find_stage(st2, "declbuild/res/")["executed"])
        be2 = find_stage(st2, "backend/")
        self.assertTrue(be2["executed"])
        self.assertTrue(be2["cloned"])
        self.assertFalse(be2["rebased"])
        self.assertTrue(find_stage(st2, "link/")["executed"])
        self.assertEqual(len(lk2), 1)
        self.assertEqual(lk2[0].get("linker"), "filin")
        self.assertEqual(
            subprocess.check_output([bin_b], text=True).strip(), "B:46"
        )

        # 3. 1-function Skip edit on bin_a -> Filin patches incrementally in place
        #    (`incremental=true`) while declbuild/c + declbuild/res skip!
        self.write(
            "src/shared.sk",
            "module App;\n"
            '@debug\n@cpp_extern("c_val")\n'
            "@no_alloc\n"
            "native fun cVal(): Int;\n"
            "fun bonus(): Int { 7 }\n"
            "fun entryA(): void { print_string(`A:${cVal() + bonus()}`) }\n"
            "fun entryB(): void { print_string(`B:${cVal() + bonus() + 10}`) }\n"
            "module end;\n",
        )
        r3 = self.run_skc(args_a)
        st3 = parse_cg_trace(r3.stderr)
        lk3 = parse_cg_link_trace(r3.stderr)
        self.assertFalse(find_stage(st3, "declbuild/c/")["executed"])
        self.assertFalse(find_stage(st3, "declbuild/res/")["executed"])
        self.assertTrue(find_stage(st3, "backend/")["executed"])
        self.assertTrue(find_stage(st3, "link/")["executed"])
        self.assertEqual(len(lk3), 1)
        self.assertEqual(lk3[0].get("linker"), "filin")
        self.assertEqual(lk3[0].get("incremental"), "true")
        self.assertEqual(
            subprocess.check_output([bin_a], text=True).strip(), "A:42"
        )
        # Sibling binary `bin_b` must remain intact after incremental relink of `bin_a`.
        self.assertEqual(
            subprocess.check_output([bin_b], text=True).strip(), "B:46"
        )

        # 4. Deleting output binary triggers only link/ and Filin recreates it.
        bin_a.unlink()
        r4 = self.run_skc(args_a)
        st4 = parse_cg_trace(r4.stderr)
        lk4 = parse_cg_link_trace(r4.stderr)
        self.assertFalse(find_stage(st4, "frontend/")["executed"])
        self.assertFalse(find_stage(st4, "backend/")["executed"])
        self.assertTrue(find_stage(st4, "link/")["executed"])
        self.assertEqual(len(lk4), 1)
        self.assertEqual(lk4[0].get("linker"), "filin")
        self.assertEqual(lk4[0].get("incremental"), "false")
        self.assertEqual(
            subprocess.check_output([bin_a], text=True).strip(), "A:42"
        )

        # 5. SKC_LINKER=lld forces lld fallback AND removes any stale
        #    standalone `<out>.filin.db` (invariant P9); subsequent
        #    SKC_LINKER=auto re-engages Filin cleanly (disk sync invalidated).
        stale_db = Path(f"{bin_a}.filin.db")
        stale_db.write_text("stale-db", encoding="utf-8")
        self.assertTrue(stale_db.exists())
        self.write(
            "src/shared.sk",
            "module App;\n"
            '@debug\n@cpp_extern("c_val")\n'
            "@no_alloc\n"
            "native fun cVal(): Int;\n"
            "fun bonus(): Int { 8 }\n"
            "fun entryA(): void { print_string(`A:${cVal() + bonus()}`) }\n"
            "fun entryB(): void { print_string(`B:${cVal() + bonus() + 10}`) }\n"
            "module end;\n",
        )
        r5 = self.run_skc(args_a, extra_env={"SKC_LINKER": "lld"})
        lk5 = parse_cg_link_trace(r5.stderr)
        self.assertEqual(len(lk5), 1)
        self.assertEqual(lk5[0].get("linker"), "lld")
        self.assertFalse(stale_db.exists())
        self.assertEqual(
            subprocess.check_output([bin_a], text=True).strip(), "A:43"
        )

        # 6. SKC_LINKER=filin fails strictly when driver probe is declined
        #    (e.g. response file `@rsp` in --link-args).
        rsp_file = self.write("extra.rsp", "")
        r_strict = self.run_skc(
            args_a + ["--link-args", f"@{rsp_file}"],
            extra_env={"SKC_LINKER": "filin"},
            expect_ok=False,
        )
        self.assertIn("filin:", r_strict.stderr)

        self.write(
            "src/shared.sk",
            "module App;\n"
            '@debug\n@cpp_extern("c_val")\n'
            "@no_alloc\n"
            "native fun cVal(): Int;\n"
            "fun bonus(): Int { 9 }\n"
            "fun entryA(): void { print_string(`A:${cVal() + bonus()}`) }\n"
            "fun entryB(): void { print_string(`B:${cVal() + bonus() + 10}`) }\n"
            "module end;\n",
        )
        r6 = self.run_skc(args_a)
        lk6 = parse_cg_link_trace(r6.stderr)
        self.assertEqual(len(lk6), 1)
        self.assertEqual(lk6[0].get("linker"), "filin")
        self.assertEqual(lk6[0].get("incremental"), "false")
        self.assertEqual(
            subprocess.check_output([bin_a], text=True).strip(), "A:44"
        )

    @unittest.skipUnless(
        shutil.which("clang++") and shutil.which("ld.lld"),
        "requires clang++ and ld.lld",
    )
    def test_output_drifted_same_size_relinks_and_repeat_no_link_emits_stdout(
        self,
    ):
        src = self.write(
            "src/main.sk",
            'fun main(): void { print_string("ok-42") }\n',
        )
        out_bin = self.root / "target" / "app"
        args = [
            "--state-db",
            str(self.db),
            "-O0",
            "--no-inline",
            str(src),
            "-o",
            str(out_bin),
        ]

        # 1. Cold build via Filin.
        r1 = self.run_skc(args, extra_env={"SKC_LINKER": "filin"})
        lk1 = parse_cg_link_trace(r1.stderr)
        self.assertEqual(len(lk1), 1)
        self.assertEqual(lk1[0].get("linker"), "filin")
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "ok-42"
        )

        # 2. Corrupt output in-place with the EXACT same byte length.
        orig_len = out_bin.stat().st_size
        out_bin.write_bytes(b"\x00" * orig_len)
        self.assertEqual(out_bin.stat().st_size, orig_len)

        # 3. Rebuild with no source edits: outputDrifted must clear Filin disk
        #    sync so flushToFile rewrites a valid binary instead of skipping.
        r2 = self.run_skc(args, extra_env={"SKC_LINKER": "filin"})
        st2 = parse_cg_trace(r2.stderr)
        lk2 = parse_cg_link_trace(r2.stderr)
        self.assertFalse(find_stage(st2, "frontend/")["executed"])
        self.assertFalse(find_stage(st2, "backend/")["executed"])
        self.assertTrue(find_stage(st2, "link/")["executed"])
        self.assertEqual(len(lk2), 1)
        self.assertEqual(lk2[0].get("linker"), "filin")
        self.assertEqual(lk2[0].get("incremental"), "false")
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "ok-42"
        )

        # 4. Repeat --no-link with --state-db must emit link args on EVERY run.
        nolink_args = args + ["--no-link"]
        nl1 = self.run_skc(nolink_args)
        nl2 = self.run_skc(nolink_args)
        self.assertIn("---LINK_ARGS_BEGIN---", nl1.stdout)
        self.assertIn("---LINK_ARGS_END---", nl1.stdout)
        self.assertIn("---LINK_ARGS_BEGIN---", nl2.stdout)
        self.assertIn("---LINK_ARGS_END---", nl2.stdout)

    @unittest.skipUnless(
        shutil.which("clang++")
        and shutil.which("ld.lld")
        and shutil.which("ar"),
        "requires clang++, ld.lld, and ar",
    )
    def test_probe_guards_and_static_lib_before_link_args_order(self):
        c_mid = self.write(
            "csrc/mid.c",
            "#include <stdint.h>\n"
            "extern int64_t leaf_val(void);\n"
            "int64_t mid_val(void) { return leaf_val() + 10; }\n",
        )
        c_leaf = self.write(
            "csrc/leaf.c",
            "#include <stdint.h>\n" "int64_t leaf_val(void) { return 32; }\n",
        )
        mid_o = self.root / "csrc" / "mid.o"
        leaf_o = self.root / "csrc" / "leaf.o"
        mid_a = self.root / "csrc" / "libmid.a"
        leaf_a = self.root / "csrc" / "libleaf.a"
        subprocess.run(
            ["clang", "-c", "-O0", str(c_mid), "-o", str(mid_o)], check=True
        )
        subprocess.run(
            ["clang", "-c", "-O0", str(c_leaf), "-o", str(leaf_o)], check=True
        )
        subprocess.run(["ar", "rcs", str(mid_a), str(mid_o)], check=True)
        subprocess.run(["ar", "rcs", str(leaf_a), str(leaf_o)], check=True)

        src = self.write(
            "src/main.sk",
            '@debug\n@cpp_extern("mid_val")\n'
            "@no_alloc\n"
            "native fun midVal(): Int;\n"
            "fun main(): void { print_string(`${midVal()}`) }\n",
        )
        out_bin = self.root / "target" / "order_bin"
        base_args = [
            "--state-db",
            str(self.db),
            "-O0",
            "--no-inline",
            str(src),
            str(mid_a),
            "-o",
            str(out_bin),
        ]

        # 1. `mid_a` (staticLibs) calls `leaf_val` defined in `leaf_a`
        #    (passed via --link-args): staticLibs MUST precede linkArgs.
        r1 = self.run_skc(
            base_args + ["--link-args", str(leaf_a)],
            extra_env={"SKC_LINKER": "filin"},
        )
        lk1 = parse_cg_link_trace(r1.stderr)
        self.assertEqual(len(lk1), 1)
        self.assertEqual(lk1[0].get("linker"), "filin")
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "42"
        )

        # 2. Driver probe must decline `-Xlinker -o<path>`, `-Xlinker @rsp`,
        #    and `-Wl,@rsp` under strict `SKC_LINKER=filin`.
        rsp_file = self.write("extra.rsp", "")
        for bad_args in (
            f"-Xlinker -o{out_bin}.alt",
            f"-Xlinker @{rsp_file}",
            f"-Wl,@{rsp_file}",
        ):
            r_bad = self.run_skc(
                base_args + ["--link-args", f"{leaf_a} {bad_args}"],
                extra_env={"SKC_LINKER": "filin"},
                expect_ok=False,
            )
            self.assertIn("filin:", r_bad.stderr, bad_args)

    @unittest.skipUnless(
        shutil.which("clang++") and shutil.which("ld.lld"),
        "requires clang++ and ld.lld",
    )
    def test_existing_link_stage_rewires_decl_mounts_and_hashes_c_flags(self):
        plain_sk = self.write(
            "src/plain.sk",
            'fun main(): void { print_string("plain") }\n',
        )
        out_bin = self.root / "target" / "shared_out"

        # 1. Build `shared_out` WITHOUT `--plan` (creates `link/` without
        #    declarative C/resource mount parents).
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                str(plain_sk),
                "-o",
                str(out_bin),
            ],
            extra_env={"SKC_LINKER": "filin"},
        )
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "plain"
        )

        # 2. Now build the SAME `shared_out` WITH `--plan` adding a `[[c]]`
        #    unit: ensureLinkGraph must rewire `kLinkMountCDir` onto `link/`.
        c_src = self.write(
            "csrc/val.c",
            "#include <stdint.h>\n"
            "#ifndef VAL\n"
            "#define VAL 0\n"
            "#endif\n"
            "int64_t get_val(void) { return VAL; }\n",
        )
        plan_sk = self.write(
            "src/with_c.sk",
            '@debug\n@cpp_extern("get_val")\n'
            "@no_alloc\n"
            "native fun getVal(): Int;\n"
            "fun main(): void { print_string(`val=${getVal()}`) }\n",
        )

        def write_plan(flag_val: int) -> Path:
            return self.write(
                "plan.toml",
                f"""[[module]]
name = "app"
base-dir = {json.dumps(str(self.root))}
skip-sources = [{json.dumps(str(plan_sk))}]

[[c]]
module = "app"
name = "val"
base-dir = {json.dumps(str(self.root))}
source = {json.dumps(str(c_src))}
compiler = "clang"
flags = ["-O0", "-DVAL={flag_val}"]
""",
            )

        plan = write_plan(11)
        plan_args = [
            "--state-db",
            str(self.db),
            "--plan",
            str(plan),
            "-O0",
            "--no-inline",
            "-o",
            str(out_bin),
        ]
        self.run_skc(plan_args, extra_env={"SKC_LINKER": "filin"})
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "val=11"
        )

        # 3. Change only `[[c]].flags` (`-DVAL=11` -> `-DVAL=99`): declCPlanTag
        #    must change so the new C flags recompile instead of reusing cache.
        write_plan(99)
        self.run_skc(plan_args, extra_env={"SKC_LINKER": "filin"})
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "val=99"
        )

        # 4. Switch back to plain build (no `--plan`) on the same `out_bin`:
        #    outputDrifted must detect the binary changed and rewrite "plain".
        self.run_skc(
            [
                "--state-db",
                str(self.db),
                "-O0",
                "--no-inline",
                str(plain_sk),
                "-o",
                str(out_bin),
            ],
            extra_env={"SKC_LINKER": "filin"},
        )
        self.assertEqual(
            subprocess.check_output([out_bin], text=True).strip(), "plain"
        )


if __name__ == "__main__":
    unittest.main()

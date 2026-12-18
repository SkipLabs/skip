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
import tempfile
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
        self.temporary = tempfile.TemporaryDirectory(
            prefix="skip-cg-pipeline-"
        )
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

    def run_skc(self, args, expect_ok=True, extra_env=None):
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
            'touch -d "2000-01-01" out/ext_gen.h out/Gen.sk out/gen.d\n',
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
            '@cpp_extern("cg_c_val") @no_alloc native fun cVal(): Int;\n'
            '@cpp_extern("cg_res_len") @no_alloc native fun resLen(): Int;\n'
            '@cpp_extern("cg_res_byte") @no_alloc native fun resByte(i: Int): Int;\n'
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
            '@cpp_extern("cg_c_val") @no_alloc native fun cVal(): Int;\n'
            '@cpp_extern("cg_res_len") @no_alloc native fun resLen(): Int;\n'
            '@cpp_extern("cg_res_byte") @no_alloc native fun resByte(i: Int): Int;\n'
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
            "fun main(): void { print_string(\"good\") }\n",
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
            "fun main(): void { x: Int = \"not-an-int\"; print_string(`${x}`) }\n",
        )
        bad2 = self.run_skc(args, expect_ok=False)
        self.assertIn("err_app.sk", bad2.stderr)
        self.assertNotIn("Invariant violation", bad2.stderr)

        # Recovery + --check reuse the healthy state.db.
        self.write(
            "err_app.sk",
            "fun main(): void { print_string(\"recovered\") }\n",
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

    def test_multi_target_host_and_wasm32_clone_policy_and_rebase(self):
        prelude_dir = Path(__file__).resolve().parents[2] / "prelude"
        std_srcs = sorted(str(p) for p in (prelude_dir / "src").rglob("*.sk"))
        shared = self.write(
            "shared.sk",
            "module Shared;\nfun base(): Int { 10 }\nmodule end;\n",
        )
        host_only = self.write(
            "target_host.sk",
            "module Target;\nfun tag(): String { \"target-host-tag\" }\nmodule end;\n",
        )
        wasm_only = self.write(
            "target_wasm.sk",
            "module Target;\nfun tag(): String { \"target-wasm32-tag\" }\nmodule end;\n",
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
            '@cpp_extern("c_val")\n'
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
            '@cpp_extern("c_val")\n'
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
            '@cpp_extern("c_val")\n'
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
            '@cpp_extern("c_val")\n'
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


if __name__ == "__main__":
    unittest.main()

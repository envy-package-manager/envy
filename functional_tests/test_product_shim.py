"""The Windows product shim, INSTALL_ON_RUN, and who owns a bin dir's names.

On Windows every product's script is `tools/<name>.exe`, the same native shim: it hands
`envy.bat` its own name and command line through the environment, and envy splits that
line itself, so no argument passes through cmd. INSTALL_ON_RUN makes a listed product's
script run `envy install` first -- once per call chain: a listed product the tool runs
skips the pass.
"""

from __future__ import annotations

import json
import os
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_product_run import WINDOWS, _ProductRunBase

# What a caller can hand a tool, cmd's metacharacters included: none may reach cmd.
TRICKY = [
    "plain", "with space", "", "a&b", "%PATH%", "^caret", "!bang!", "<|>", 'say "hi"',
    'trailing\\', 'C:\\dir with space\\', 'back\\\\slash', "h\u00e9llo w\u00f6rld \u20ac",
]

# The outer tool of a nested run: lists a product no package provides, which fails any
# install pass, then runs `inner` and reports how it went.
_NEST_PY = """import json, pathlib, subprocess, sys
manifest, inner = sys.argv[1], sys.argv[2]
with open(manifest, "a", encoding="utf-8") as f:
    f.write('\\nINSTALL_ON_RUN = { "tool", "nope" }\\n')
r = subprocess.run([inner, "x"], capture_output=True, text=True)
print(json.dumps({"rc": r.returncode, "stdout": r.stdout, "stderr": r.stderr}))
"""


class TestProductShim(_ProductRunBase):
    """The shim hands envy its name and arguments exactly as the caller gave them."""

    def command_project(self) -> Path:
        """`tool` execs the dumper directly: argv reaches it by the C runtime's rules."""
        products = (f'{{ tool = {{ command = {{ "{self.lua_path(Path(sys.executable))}", '
                    f'"{self.lua_path(self.dumper)}", "m" }} }} }}')
        return self.project("cmd", {"cmd.lua": self.user_spec("local.cmd@r1", products)},
                            ['{ spec = "local.cmd@r1", source = "cmd.lua" }'])

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_arguments_reach_the_tool_verbatim(self):
        proj = self.command_project()
        shim = test_config.product_shim().read_bytes()
        self.assertEqual(shim, self.wrapper(proj).read_bytes())
        out = self.tool(proj, *TRICKY)
        self.assertEqual("m", out["marker"])
        self.assertEqual(TRICKY, out["argv"])
        self.assertNotIn("ENVY_SHIM", out["env"])  # consumed: nothing envy starts sees it
        self.assertNotIn("ENVY_SHIM_CMDLINE", out["env"])

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_exit_code_passes_through(self):
        proj = self.command_project()
        r = self.call([self.wrapper(proj)], env={**self.env, "DUMP_EXIT": "7"})
        self.assertEqual(7, r.returncode, r.stderr)

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_any_spelling_of_its_name_runs_the_product(self):
        # The shim names the product by the file's stored name, not the caller's spelling:
        # cmd runs `TOOL` from PATH as TOOL.EXE, and a path may say it outright.
        proj = self.command_project()
        env = {**self.env, "PATH": f"{proj / 'tools'}{os.pathsep}{self.env['PATH']}"}
        for argv in (["cmd", "/d", "/c", "TOOL x"], [proj / "tools" / "TOOL.EXE", "x"]):
            with self.subTest(argv=argv):
                r = self.call(argv, env=env)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(["x"], json.loads(r.stdout)["argv"])


class TestInstallOnRun(_ProductRunBase):
    """A listed product's script runs all of `envy install` first."""

    def with_bystander(self) -> tuple[Path, Path]:
        """`tool`, plus a package nothing runs whose INSTALL leaves `flag` behind."""
        flag = self.tree / "bystander-installed"
        bystander = (
            'IDENTITY = "local.bystander@r1"\nFETCH = function() end\n'
            "INSTALL = function(install_dir)\n"
            f'  local h = io.open("{self.lua_path(flag)}", "w"); h:write("x"); h:close()\n'
            "end\n"
        )
        proj = self.project(
            "ior",
            {"tool.lua": self.tool_spec("local.tool@r1", "t"), "bystander.lua": bystander},
            ['{ spec = "local.tool@r1", source = "tool.lua" }',
             '{ spec = "local.bystander@r1", source = "bystander.lua" }'],
        )
        return proj, flag

    @staticmethod
    def list_products(proj: Path, names: str) -> None:
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"\nINSTALL_ON_RUN = {{ {names} }}\n")

    def test_listed_product_installs_the_project_first(self):
        proj, flag = self.with_bystander()
        self.tool(proj)  # unlisted: its own closure only
        self.assertFalse(flag.exists())

        self.list_products(proj, '"tool"')
        out = self.tool(proj, "a")
        self.assertEqual(["a"], out["argv"])
        self.assertTrue(flag.exists(), "INSTALL_ON_RUN ran no install")
        self.assertTrue(
            os.path.samefile(proj / "envy.lua", out["env"]["ENVY_RUN_INSTALLED"]))

    def test_unprovided_name_fails_install_and_the_run(self):
        proj, _ = self.with_bystander()
        self.list_products(proj, '"tool", "nope"')
        for r in (self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env),
                  self.call([self.wrapper(proj)])):
            self.assertNotEqual(0, r.returncode)
            self.assertIn("INSTALL_ON_RUN names 'nope', which no package provides",
                          r.stderr)

    def test_listed_product_a_listed_tool_runs_skips_the_install(self):
        # The outer run installs; its tool then breaks the list for any later install
        # pass. The inner run must skip that pass, as the same call run alone cannot.
        nest = self.tree / "nest.py"
        nest.write_text(_NEST_PY, encoding="utf-8")
        products = (f'{{ tool = {{ command = {{ "{self.lua_path(Path(sys.executable))}", '
                    f'"{self.lua_path(self.dumper)}", "inner" }} }},\n'
                    f'  outer = {{ command = {{ "{self.lua_path(Path(sys.executable))}", '
                    f'"{self.lua_path(nest)}" }} }} }}')
        proj = self.project("nest", {"n.lua": self.user_spec("local.n@r1", products)},
                            ['{ spec = "local.n@r1", source = "n.lua" }'])
        self.list_products(proj, '"tool", "outer"')

        r = self.call([self.wrapper(proj, "outer"), proj / "envy.lua",
                       self.wrapper(proj, "tool")])
        self.assertEqual(0, r.returncode, r.stderr)
        inner = json.loads(r.stdout)
        self.assertEqual(0, inner["rc"], inner["stderr"])
        self.assertEqual(["x"], json.loads(inner["stdout"])["argv"])

        alone = self.call([self.wrapper(proj, "tool"), "x"])
        self.assertNotEqual(0, alone.returncode)
        self.assertIn("INSTALL_ON_RUN names 'nope'", alone.stderr)


class TestBinDirNames(EnvyTestCase):
    """Every host stamps the shim envy embeds, at names that are envy's."""

    def setUp(self):
        super().setUp()
        spec = self.write_spec("tool.lua", (
            'IDENTITY = "local.tool@r1"\nUSER_MANAGED = true\n'
            'PRODUCTS = { tool = "tool" }\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n"))
        self.bin = self.work / "envy-bin"
        self.manifest = self.work / "envy.lua"
        self.manifest.write_text(
            '-- @envy bin "envy-bin"\n-- @envy platforms "all"\n-- @envy deploy "true"\n'
            f'PACKAGES = {{ {{ spec = "local.tool@r1", source = "{self.lua_path(spec)}" }} }}\n',
            encoding="utf-8")

    def sync(self, *flags):
        return self.run_envy("install", "--sync-only", *flags, "--manifest", self.manifest)

    def test_every_host_stamps_the_embedded_shim(self):
        self.assertEqual(0, self.sync().returncode)
        shim = test_config.product_shim().read_bytes()
        self.assertEqual(shim, (self.bin / "tool.exe").read_bytes())
        self.assertFalse((self.bin / "tool.bat").exists())

    def test_a_shim_with_the_current_stamp_stays_whatever_built_it(self):
        # Envys built by different MSVCs embed different bytes of one source: a committed
        # bin dir installed from both must not flip between them.
        self.assertEqual(0, self.sync().returncode)
        exe = self.bin / "tool.exe"
        shim = exe.read_bytes()
        other_build = shim[:0x40] + bytes(b ^ 0xFF for b in shim[0x40:0x50]) + shim[0x50:]
        exe.write_bytes(other_build)
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(other_build, exe.read_bytes())

        stale = bytearray(shim)
        stale[0x30] ^= 1  # the source digest's last character: another product_shim.c
        exe.write_bytes(bytes(stale))
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(shim, exe.read_bytes())

    def test_the_pre_shim_bat_is_pruned(self):
        self.bin.mkdir()
        legacy = self.bin / "tool.bat"
        legacy.write_bytes(b'@echo off\r\nrem envy-managed schema "7"\r\n'
                           b'"%~dp0envy.bat" product --run "tool" -- %*\r\n')
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertFalse(legacy.exists())
        self.assertTrue((self.bin / "tool.exe").exists())

    def test_envy_owns_its_names_and_leaves_the_rest(self):
        # INSTALL_ON_RUN, not a hand-written tool.cmd, puts work before a tool: envy's
        # tool.exe and tool replace what held their paths; tool.cmd is not envy's to touch.
        self.bin.mkdir()
        for name in ("tool.exe", "tool", "tool.cmd"):
            (self.bin / name).write_bytes(b"@echo mine\r\n")
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        shim = test_config.product_shim().read_bytes()
        self.assertEqual(shim, (self.bin / "tool.exe").read_bytes())
        self.assertIn(b"envy-managed", (self.bin / "tool").read_bytes())
        self.assertEqual(b"@echo mine\r\n", (self.bin / "tool.cmd").read_bytes())


if __name__ == "__main__":
    unittest.main()

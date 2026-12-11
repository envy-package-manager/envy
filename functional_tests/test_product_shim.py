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
import subprocess
import sys
import time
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

# The outer tool of a nested run: deletes the flag only a whole install restores, then
# runs `inner` and reports how it went and whether the flag came back.
_NEST_PY = """import json, os, subprocess, sys
flag, inner = sys.argv[1], sys.argv[2]
os.remove(flag)
r = subprocess.run([inner, "x"], capture_output=True, text=True)
print(json.dumps({"rc": r.returncode, "stdout": r.stdout, "stderr": r.stderr,
                  "flag": os.path.exists(flag)}))
"""

# A tool that stays up until told to stop: a shim of it is a running image.
_HOLD_PY = """import pathlib, sys, time
pathlib.Path(sys.argv[1]).write_text("up")
stop = pathlib.Path(sys.argv[2])
for _ in range(600):
    if stop.exists():
        break
    time.sleep(0.1)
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
        for name in ("ENVY_SHIM", "ENVY_SHIM_CMDLINE", "ENVY_SHIM_CWD"):
            self.assertNotIn(name, out["env"])  # consumed: nothing envy starts sees them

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

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_a_verbatim_path_runs_the_product(self):
        # What a canonicalizing caller (Rust's fs::canonicalize) hands CreateProcess.
        proj = self.command_project()
        r = self.call([f"\\\\?\\{self.wrapper(proj)}", "x"])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["x"], json.loads(r.stdout)["argv"])

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_the_tool_runs_in_a_unc_directory_it_was_called_from(self):
        # cmd refuses a UNC directory (a share, or WSL's \\wsl.localhost): envy goes back.
        unc = Path(f"\\\\localhost\\{self.tree.drive[0]}${self.tree.as_posix()[2:]}")
        if not unc.is_dir():
            self.skipTest("no administrative share to reach this tree by")
        proj = self.command_project()
        r = self.call([self.wrapper(proj), "x"], cwd=unc)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(os.path.samefile(unc, json.loads(r.stdout)["cwd"]))
        self.assertNotIn("UNC", r.stderr)

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_a_native_tool_sees_the_hosts_architecture(self):
        # The shim is x64 everywhere; on ARM64 it runs emulated, and what it hands on
        # must still say ARM64 to a native tool.
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet"
                            r"\Control\Session Manager\Environment") as key:
            host = winreg.QueryValueEx(key, "PROCESSOR_ARCHITECTURE")[0]
        cmd = self.lua_path(Path(os.environ["SystemRoot"]) / "System32" / "cmd.exe")
        products = f'{{ arch = {{ command = {{ "{cmd}", "/d", "/c", "set", "PROCESSOR_A" }} }} }}'
        proj = self.project("arch", {"a.lua": self.user_spec("local.a@r1", products)},
                            ['{ spec = "local.a@r1", source = "a.lua" }'])
        r = self.call([self.wrapper(proj, "arch")])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIn(f"PROCESSOR_ARCHITECTURE={host}", r.stdout.splitlines())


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

    def flag_pair(self, flag: Path, check_runs: str = "") -> str:
        """A user-managed package whose pair wants `flag`, which its INSTALL writes: a whole
        install restores it; a run of another package's product does not."""
        f = self.lua_path(flag)
        return ('IDENTITY = "local.flag@r1"\nUSER_MANAGED = true\n'
                "SETUP = { main = {\n"
                f"  CHECK = function() {check_runs}"
                f'local h = io.open("{f}") if h then h:close() end return h ~= nil end,\n'
                f'  INSTALL = function() local h = io.open("{f}", "w") h:write("x") '
                "h:close() end } }\n")

    def nest_project(self, flag: Path, check_runs: str = "") -> Path:
        """`tool` dumps; `outer` runs _NEST_PY; local.flag's pair keeps `flag`."""
        nest = self.tree / "nest.py"
        nest.write_text(_NEST_PY, encoding="utf-8")
        py = self.lua_path(Path(sys.executable))
        products = (f'{{ tool = {{ command = {{ "{py}", "{self.lua_path(self.dumper)}", '
                    f'"inner" }} }},\n'
                    f'  outer = {{ command = {{ "{py}", "{self.lua_path(nest)}" }} }} }}')
        return self.project(
            "nest",
            {"n.lua": self.user_spec("local.n@r1", products),
             "flag.lua": self.flag_pair(flag, check_runs)},
            ['{ spec = "local.n@r1", source = "n.lua" }',
             '{ spec = "local.flag@r1", source = "flag.lua", setup = { "main" } }'])

    def test_listed_product_installs_the_project_first(self):
        proj, flag = self.with_bystander()
        self.tool(proj)  # unlisted: its own closure only
        self.assertFalse(flag.exists())

        self.list_products(proj, '"tool"')
        out = self.tool(proj, "a")
        self.assertEqual(["a"], out["argv"])
        self.assertTrue(flag.exists(), "INSTALL_ON_RUN ran no install")
        digest, _, manifest = out["env"]["ENVY_RUN_INSTALLED"].partition(" ")
        self.assertRegex(digest, "^[0-9a-f]{16}$")
        self.assertTrue(os.path.samefile(proj / "envy.lua", manifest))

    def test_unprovided_name_fails_install_and_the_run(self):
        proj, _ = self.with_bystander()
        self.list_products(proj, '"tool", "nope"')
        for r in (self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env),
                  self.call([self.wrapper(proj)])):
            self.assertNotEqual(0, r.returncode)
            self.assertIn("INSTALL_ON_RUN names 'nope', which no package provides",
                          r.stderr)

    def test_listed_product_a_listed_tool_runs_skips_the_install(self):
        # The outer run installs; its tool deletes the flag only an install restores. The
        # inner run must skip that pass, as the same call run alone does not.
        flag = self.tree / "flag"
        proj = self.nest_project(flag)
        self.list_products(proj, '"tool", "outer"')

        r = self.call([self.wrapper(proj, "outer"), flag, self.wrapper(proj, "tool")])
        self.assertEqual(0, r.returncode, r.stderr)
        inner = json.loads(r.stdout)
        self.assertEqual(0, inner["rc"], inner["stderr"])
        self.assertEqual(["x"], json.loads(inner["stdout"])["argv"])
        self.assertFalse(inner["flag"], "the inner run installed again")

        self.tool(proj, "x")
        self.assertTrue(flag.exists(), "a run alone installed nothing")

    def test_a_manifest_edited_since_the_callers_run_installs_again(self):
        # A shell or IDE a listed tool started outlives the run: its marker names the
        # manifest as it was, so an edit since (a pull) installs again.
        flag = self.tree / "flag"
        proj = self.nest_project(flag)
        self.list_products(proj, '"tool"')
        marker = self.tool(proj)["env"]["ENVY_RUN_INSTALLED"]

        flag.unlink()
        self.tool(proj, env={**self.env, "ENVY_RUN_INSTALLED": marker})
        self.assertFalse(flag.exists(), "a current marker still installed")

        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write("-- pulled\n")
        self.tool(proj, env={**self.env, "ENVY_RUN_INSTALLED": marker})
        self.assertTrue(flag.exists(), "a stale marker skipped the install")

    def test_a_listed_product_an_install_runs_does_not_install_again(self):
        # A SETUP pair runs host-side, outside any payload phase: a listed product it runs
        # finds this manifest's install under way -- its caller's -- and installs only its
        # own closure. Waiting would deadlock on the pair's lock; installing, recurse.
        flag = self.tree / "flag"
        runs = self.tree / "runs"
        wrapper = self.wrapper(self.tree / "nest", "tool")
        cmd = f'"{wrapper}" from-check' if WINDOWS else f"'{wrapper}' from-check"
        check_runs = (f'local n = io.open("{self.lua_path(runs)}", "a") n:write("x") n:close() '
                      f"envy.run([[{cmd}]], {{ check = false, quiet = true }}) ")
        proj = self.nest_project(flag, check_runs)
        self.list_products(proj, '"tool"')

        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env,
                          timeout=90)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(flag.exists())
        self.assertEqual("xx", runs.read_text(), "each CHECK runs the tool once, unnested")

    @unittest.skipUnless(WINDOWS, "Windows refuses to replace a running image")
    def test_a_running_stale_shim_is_replaced(self):
        # A new envy restamps every shim; one still running (an IDE's language server, or
        # the listed run's own) moves aside, and a later install sweeps it.
        hold = self.tree / "hold.py"
        hold.write_text(_HOLD_PY, encoding="utf-8")
        products = (f'{{ tool = {{ command = {{ "{self.lua_path(Path(sys.executable))}", '
                    f'"{self.lua_path(hold)}" }} }} }}')
        proj = self.project("held", {"h.lua": self.user_spec("local.h@r1", products)},
                            ['{ spec = "local.h@r1", source = "h.lua" }'])
        exe = self.wrapper(proj)
        shim = exe.read_bytes()
        stale = bytearray(shim)
        stale[0x30] ^= 1  # another product_shim.c's stamp
        install = ["install", "--manifest", proj / "envy.lua"]

        def held(then) -> None:
            """Run the stale shim until `then` returns."""
            up, stop = self.tree / "up", self.tree / "stop"
            for f in (up, stop):
                f.unlink(missing_ok=True)
            exe.write_bytes(bytes(stale))
            p = subprocess.Popen([str(exe), str(up), str(stop)], env=self.env,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            try:
                for _ in range(600):
                    if up.exists() or p.poll() is not None:
                        break
                    time.sleep(0.1)
                self.assertTrue(up.exists(), "the tool never started")
                then()
            finally:
                stop.write_text("stop")
                _, err = p.communicate(timeout=60)
            self.assertEqual(0, p.returncode, err)

        def install_replaces_it() -> None:
            r = self.run_envy(*install, env=self.env)
            self.assertEqual(0, r.returncode, r.stderr)
            self.assertEqual(shim, exe.read_bytes())

        held(install_replaces_it)  # an unlisted tool: an install beside it
        self.list_products(proj, '"tool"')
        held(lambda: self.assertEqual(shim, exe.read_bytes()))  # the listed run's own

        r = self.run_envy(*install, env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual([], [p.name for p in (proj / "tools").iterdir()
                              if p.name.startswith(".envy-tmp-")])


class TestBinDirNames(EnvyTestCase):
    """Every host stamps the shim envy embeds, at names that are envy's."""

    def setUp(self):
        super().setUp()
        self.spec("tool")
        self.bin = self.work / "envy-bin"
        self.manifest = self.work / "envy.lua"
        self.manifest.write_text(
            '-- @envy bin "envy-bin"\n-- @envy platforms "all"\n-- @envy deploy "true"\n'
            f'PACKAGES = {{ {{ spec = "local.tool@r1", source = "{self.lua_path(self.spec_path)}" }} }}\n',
            encoding="utf-8")

    def spec(self, product: str) -> None:
        self.spec_path = self.write_spec("tool.lua", (
            f'IDENTITY = "local.tool@r1"\nUSER_MANAGED = true\n'
            f'PRODUCTS = {{ ["{product}"] = "tool" }}\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n"))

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

        exe.write_bytes(shim[:-0x100])  # its stamp intact: a checkout cut short
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(shim, exe.read_bytes())

    def test_a_product_renamed_by_case_renames_its_files(self):
        # The shim takes its product from its file's stored name, which a case-blind file
        # system keeps across a rewrite; a case-sensitive one would keep both.
        self.spec("Tool")
        self.assertEqual(0, self.sync().returncode)
        self.spec("tool")
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["envy", "envy.bat", "tool", "tool.exe"],
                         sorted(p.name for p in self.bin.iterdir()))

    def test_a_directory_at_a_products_name_fails_plainly(self):
        (self.bin / "tool.exe").mkdir(parents=True)
        r = self.sync()
        self.assertNotEqual(0, r.returncode)
        self.assertIn("is a directory, but that name is a product's", r.stderr)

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
        for name in ("tool.exe", "tool"):
            self.assertIn(f"replaced {self.bin / name}, which envy did not write", r.stderr)


if __name__ == "__main__":
    unittest.main()

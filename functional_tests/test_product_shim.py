"""The Windows product shim, COMMANDS, and who owns a bin dir's names.

On Windows every bin-dir entry is `tools/<name>.exe`, the same native shim: it hands
`envy.bat` its own name and command line through the environment, and envy splits that
line itself, so no argument passes through cmd. COMMANDS gives a bin-dir name a list, a
function or a script to run, and what to install first -- once per call chain: a command
a command runs skips what the outer pass covered.
"""

from __future__ import annotations

import json
import os
import shutil
import stat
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


class TestCommands(_ProductRunBase):
    """COMMANDS: bin-dir names that run a list, a function or a script, installing first."""

    NON_HOST = "linux" if WINDOWS else "windows"

    def with_bystander(self) -> tuple[Path, Path]:
        """`tool`, a package nothing runs whose INSTALL leaves `flag` behind, and one that
        is for another OS."""
        flag = self.tree / "bystander-installed"
        bystander = (
            'IDENTITY = "local.bystander@r1"\nFETCH = function() end\n'
            "INSTALL = function(install_dir)\n"
            f'  local h = io.open("{self.lua_path(flag)}", "w"); h:write("x"); h:close()\n'
            "end\n"
        )
        proj = self.project(
            "cmds",
            {"tool.lua": self.tool_spec("local.tool@r1", "t"), "bystander.lua": bystander,
             "other.lua": 'IDENTITY = "local.other@r1"\nFETCH = function() end\n'},
            ['{ spec = "local.tool@r1", source = "tool.lua" }',
             '{ spec = "local.bystander@r1", source = "bystander.lua" }',
             f'{{ spec = "local.other@r1", source = "other.lua", '
             f'platforms = {{ "{self.NON_HOST}" }} }}'],
        )
        return proj, flag

    def commands(self, proj: Path, body: str, sync: bool = True) -> None:
        """Append `COMMANDS = { body }`; sync stamps the bin entries of new names."""
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"\nCOMMANDS = {{ {body} }}\n")
        if sync:
            r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                              env=self.env)
            self.assertEqual(0, r.returncode, r.stderr)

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

    def marker(self, out: dict) -> dict:
        """The run marker's one entry, keyed by its manifest: that key folded in."""
        [(manifest, entry)] = json.loads(out["env"]["ENVY_RUN_INSTALLED"]).items()
        return {**entry, "manifest": manifest}

    # -- forms ----------------------------------------------------------------

    def test_a_list_runs_with_the_callers_args_after_it(self):
        proj, flag = self.with_bystander()
        self.commands(proj, 'tool = { "{{tool}}", "pre" }')
        out = self.tool(proj, "a", "b c")
        self.assertEqual(["pre", "a", "b c"], out["argv"])
        self.assertFalse(flag.exists(), "no install: its products' closures alone")
        self.assertNotIn("ENVY_RUN_INSTALLED", out["env"])

    def test_a_function_returns_the_argv_the_args_follow(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = function(args) return { "{{tool}}", "n=" .. #args } end')
        self.assertEqual(["n=2", "a", "b"], self.tool(proj, "a", "b")["argv"])

    def test_a_name_no_product_has_gets_a_bin_entry_until_dropped(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'hello = { "{{tool}}", "hi" }')
        self.assertEqual(["hi", "x"], self.tool(proj, "x", name="hello")["argv"])
        (proj / "envy.lua").write_text(
            (proj / "envy.lua").read_text(encoding="utf-8").replace("COMMANDS", "_X"),
            encoding="utf-8")
        self.install(proj)
        self.assertFalse(self.wrapper(proj, "hello").exists())
        self.assertTrue(self.wrapper(proj, "tool").exists())

    def test_env_and_cwd(self):
        proj, _ = self.with_bystander()
        (proj / "sub").mkdir()
        self.commands(proj, 'tool = { run = { "{{tool}}" }, cwd = "sub",\n'
                            '  env = { PROBE_PLAIN = "v", PROBE_WHERE = "{{tool}}" } }')
        out = self.tool(proj, cwd=self.tree)
        self.assertEqual("v", out["env"]["PROBE_PLAIN"])
        self.assertTrue(Path(out["env"]["PROBE_WHERE"]).is_file(), out["env"]["PROBE_WHERE"])
        self.assertTrue(os.path.samefile(proj / "sub", out["cwd"]))

    def test_a_command_for_another_platform_runs_nothing(self):
        # Not the product either: a `clang-format` skipped on Windows stays skipped. Every
        # host gets the entry, so a hook calling it everywhere finds it.
        proj, flag = self.with_bystander()
        self.commands(proj, f'tool = {{ run = {{ "{{{{tool}}}}", "cmd" }}, install = true, '
                            f'platforms = {{ "{self.NON_HOST}" }} }},\n'
                            f'fmt = {{ run = {{ "{{{{tool}}}}", "fmt" }}, '
                            f'platforms = {{ "{self.NON_HOST}" }} }}')
        for name in ("tool", "fmt"):
            with self.subTest(name=name):
                r = self.call([self.wrapper(proj, name), "a"])
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual("", r.stdout)
        self.assertFalse(flag.exists(), "a command that runs nothing installs nothing")

    @unittest.skipIf(WINDOWS, "POSIX's shells")
    def test_a_script_gets_the_args_as_the_shells_own(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = [["{{tool}}" pre "$@"]]')
        args = [a for a in TRICKY] + ["-x", "--", "$HOME", "a\nb"]
        self.assertEqual(["pre", *args], self.tool(proj, *args)["argv"])

    @unittest.skipUnless(WINDOWS, "PowerShell, Windows' default shell")
    def test_a_powershell_script_gets_the_args_verbatim(self):
        proj, _ = self.with_bystander()
        self.commands(proj, "tool = [[\n"
                            "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
                            "[Console]::Out.Write((ConvertTo-Json -InputObject @($args) "
                            "-Compress))\n]],\n"
                            'probe = [[& "{{tool}}" plain]]')
        args = [*TRICKY, "-x", "--", "-Path", "$env:PATH", "@args", "'q'"]
        r = self.call([self.wrapper(proj), *args])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(args, json.loads(r.stdout))
        self.assertEqual(["plain"], self.tool(proj, name="probe")["argv"])

    def test_a_custom_shell_gets_the_args_after_the_script(self):
        py = self.lua_path(Path(sys.executable))
        script = 'tool = [[import json, sys; print(json.dumps(sys.argv[1:]))]]'
        for shell in (f'{{ inline = {{ "{py}", "-c" }} }}',
                      f'function() return {{ file = {{ "{py}" }}, ext = ".py" }} end'):
            with self.subTest(shell=shell):
                proj, _ = self.with_bystander()
                with open(proj / "envy.lua", "a", encoding="utf-8") as f:
                    f.write(f"\nDEFAULT_SHELL = {shell}\n")
                self.commands(proj, script)
                r = self.call([self.wrapper(proj), "a", "b c", ""])
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(["a", "b c", ""], json.loads(r.stdout))
        copies = list((self.cache_root / "commands").glob("*.py"))
        self.assertEqual(1, len(copies), "the file shell runs one copy, named by content")

    # -- envy bin: what a bin entry runs, or the one asked for -----------------

    def bin(self, proj: Path, *argv) -> subprocess.CompletedProcess:
        return self.run_envy("bin", "--manifest", proj / "envy.lua", *argv, env=self.env)

    def test_bin_runs_the_command_unless_told_which(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { "{{tool}}", "cmd" }')
        for flags, argv in (((), ["cmd", "a"]), (("--command",), ["cmd", "a"]),
                            (("--product",), ["a"])):
            with self.subTest(flags=flags):
                r = self.bin(proj, *flags, "tool", "--", "a")
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(argv, json.loads(r.stdout)["argv"])
        self.assertEqual(["cmd", "a"], self.tool(proj, "a")["argv"])  # = `envy bin tool`

    def test_bin_command_needs_a_command(self):
        proj, _ = self.with_bystander()
        r = self.bin(proj, "--command", "tool")
        self.assertNotEqual(0, r.returncode)
        self.assertIn("COMMANDS has no 'tool'", r.stderr)

    def test_bin_names_neither(self):
        proj, _ = self.with_bystander()
        r = self.bin(proj, "nope")
        self.assertNotEqual(0, r.returncode)
        self.assertIn("'nope' is neither a command nor a product on this host", r.stderr)
        r = self.bin(proj, "--product", "nope")
        self.assertNotEqual(0, r.returncode)
        self.assertIn("no package on this host provides 'nope'", r.stderr)

    def test_bin_command_inside_itself_is_an_error(self):
        # Unqualified, the inner call runs the product; asked for the command, it would
        # loop, so it fails instead.
        call = self.tree / "call.py"
        call.write_text("import subprocess, sys\n"
                        "sys.exit(subprocess.run(sys.argv[1:]).returncode)\n", encoding="utf-8")
        proj, _ = self.with_bystander()
        py = self.lua_path(Path(sys.executable))
        self.commands(proj, f'tool = {{ "{py}", "{self.lua_path(call)}", '
                            f'"{self.lua_path(self.launcher(proj))}", "bin", "--command", "tool" }}')
        r = self.call([self.wrapper(proj)])
        self.assertNotEqual(0, r.returncode)
        self.assertIn("COMMANDS[\"tool\"] already runs above this call", r.stderr)

    # -- install --------------------------------------------------------------

    def test_install_true_installs_the_project_first(self):
        proj, flag = self.with_bystander()
        self.commands(proj, "tool = { install = true }")
        out = self.tool(proj, "a")
        self.assertEqual(["a"], out["argv"])
        self.assertTrue(flag.exists(), "install = true ran no install")
        marker = self.marker(out)
        self.assertRegex(marker["digest"], "^[0-9a-f]{16}$")
        self.assertTrue(os.path.samefile(proj / "envy.lua", marker["manifest"]))
        self.assertIs(True, marker["installed"])

    def test_install_queries_skip_packages_for_other_platforms(self):
        proj, flag = self.with_bystander()
        self.commands(proj, 'tool = { install = { "bystander", "local.other" } }')
        out = self.tool(proj)
        self.assertTrue(flag.exists())
        self.assertEqual(["bystander"], self.marker(out)["installed"])

    def test_an_install_list_this_host_empties_runs_no_pass(self):
        proj, flag = self.with_bystander()
        self.commands(proj, 'tool = { install = { "local.other" } }')
        out = self.tool(proj)
        self.assertNotIn("ENVY_RUN_INSTALLED", out["env"])
        self.assertFalse(flag.exists())

    def test_install_queries_all_for_other_platforms_run_no_pass(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { install = { "other" } }')
        self.assertNotIn("ENVY_RUN_INSTALLED", self.tool(proj)["env"])

    def test_an_install_query_matching_nothing_fails_everywhere(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { install = { "nope" } }', sync=False)
        for r in (self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env),
                  self.call([self.wrapper(proj)])):
            self.assertNotEqual(0, r.returncode)
            self.assertIn("query 'nope' not found in manifest", r.stderr)

    def test_unprovided_names_fail_install_and_the_run(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { "{{nope}}" }', sync=False)
        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("runs '{{nope}}', which no package provides", r.stderr)
        r = self.call([self.wrapper(proj)])
        self.assertNotEqual(0, r.returncode)
        self.assertIn("COMMANDS[\"tool\"] runs '{{nope}}', but no package on this host "
                      "provides 'nope'", r.stderr)

        proj2 =self.project("bare", {"t.lua": self.tool_spec("local.t@r1", "t")},
                             ['{ spec = "local.t@r1", source = "t.lua" }'])
        self.commands(proj2, "nope = { install = true }", sync=False)
        r = self.run_envy("install", "--manifest", proj2 / "envy.lua", env=self.env)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("has no run, and no package provides 'nope'", r.stderr)

    # -- nesting --------------------------------------------------------------

    def test_a_running_name_runs_its_product(self):
        call = self.tree / "call.py"
        call.write_text("import subprocess, sys\n"
                        "sys.exit(subprocess.run(sys.argv[1:]).returncode)\n", encoding="utf-8")
        proj, _ = self.with_bystander()
        py = self.lua_path(Path(sys.executable))
        self.commands(proj, f'tool = {{ "{py}", "{self.lua_path(call)}", '
                            f'"{self.lua_path(self.wrapper(proj))}" }}')
        out = self.tool(proj, "a")
        self.assertEqual(["a"], out["argv"])
        running = json.loads(out["env"]["ENVY_RUN_COMMANDS"])
        self.assertEqual([["tool"]], list(running.values()))

    def test_a_command_a_command_runs_skips_the_install(self):
        # The outer run installs; its tool deletes the flag only an install restores. The
        # inner run must skip that pass, as the same call run alone does not.
        flag = self.tree / "flag"
        proj = self.nest_project(flag)
        self.commands(proj, "tool = { install = true }, outer = { install = true }")

        r = self.call([self.wrapper(proj, "outer"), flag, self.wrapper(proj, "tool")])
        self.assertEqual(0, r.returncode, r.stderr)
        inner = json.loads(r.stdout)
        self.assertEqual(0, inner["rc"], inner["stderr"])
        self.assertEqual(["x"], json.loads(inner["stdout"])["argv"])
        self.assertFalse(inner["flag"], "the inner run installed again")

        self.tool(proj, "x")
        self.assertTrue(flag.exists(), "a run alone installed nothing")

    def test_a_manifest_edited_since_the_callers_run_installs_again(self):
        # A shell or IDE a command started outlives the run: its marker names the manifest
        # as it was, so an edit since (a pull) installs again.
        flag = self.tree / "flag"
        proj = self.nest_project(flag)
        self.commands(proj, "tool = { install = true }")
        marker = self.tool(proj)["env"]["ENVY_RUN_INSTALLED"]

        flag.unlink()
        self.tool(proj, env={**self.env, "ENVY_RUN_INSTALLED": marker})
        self.assertFalse(flag.exists(), "a current marker still installed")

        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write("-- pulled\n")
        self.tool(proj, env={**self.env, "ENVY_RUN_INSTALLED": marker})
        self.assertTrue(flag.exists(), "a stale marker skipped the install")

    def test_a_command_an_install_runs_does_not_install_again(self):
        # A SETUP pair runs host-side, outside any payload phase: a command it runs finds
        # this manifest's install under way -- its caller's -- and installs only its own
        # closure. Waiting would deadlock on the pair's lock; installing, recurse.
        flag = self.tree / "flag"
        runs = self.tree / "runs"
        seen = self.tree / "seen.json"
        wrapper = self.wrapper(self.tree / "nest", "tool")
        # PowerShell takes a bare quoted path for a string, so `&` calls it.
        cmd = f'& "{wrapper}" from-check' if WINDOWS else f"'{wrapper}' from-check"
        check_runs = (f"local r = envy.run([[{cmd}]], "
                      f"{{ check = false, quiet = true, capture = true }}) "
                      f'local n = io.open("{self.lua_path(runs)}", "a") '
                      f'n:write((r.exit_code == 0 and r.stdout:find("from-check", 1, true)) '
                      f'and "x" or "!") n:close() '
                      f'local s = io.open("{self.lua_path(seen)}", "w") s:write(r.stdout) '
                      "s:close() ")
        proj = self.nest_project(flag, check_runs)
        self.commands(proj, "tool = { install = true }")

        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env,
                          timeout=90)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(flag.exists())
        self.assertEqual("xx", runs.read_text(), "each CHECK runs the tool, which succeeds")
        # The skipped pass covered nothing: a command the tool runs must not skip its own.
        self.assertNotIn("ENVY_RUN_INSTALLED", json.loads(seen.read_text())["env"])

    @unittest.skipUnless(WINDOWS, "Windows refuses to replace a running image")
    def test_a_running_stale_shim_is_replaced(self):
        # A new envy restamps every shim; one still running (an IDE's language server, or
        # the installing command's own) moves aside, and a later install sweeps it.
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

        held(install_replaces_it)  # a plain product: an install beside it
        self.commands(proj, "tool = { install = true }", sync=False)
        held(lambda: self.assertEqual(shim, exe.read_bytes()))  # the command's own

        # Windows on ARM64 keeps an x64 image mapped a moment past its exit (see
        # test_config.rmtree): an install that soon leaves the aside for the next.
        for delay in (0.05, 0.1, 0.2, 0.4, 0.8, 1.6, 3.2, None):
            r = self.run_envy(*install, env=self.env)
            self.assertEqual(0, r.returncode, r.stderr)
            left = [p.name for p in (proj / "tools").iterdir()
                    if p.name.startswith(".envy-tmp-")]
            if not left or delay is None:
                break
            time.sleep(delay)
        self.assertEqual([], left)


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

    def stale_read_only_shim(self) -> Path:
        """tool.exe from another product_shim.c, read-only, as a Perforce checkout has it."""
        self.assertEqual(0, self.sync().returncode)
        exe = self.bin / "tool.exe"
        stale = bytearray(exe.read_bytes())
        stale[0x30] ^= 1
        exe.write_bytes(bytes(stale))
        exe.chmod(stat.S_IREAD)
        return exe

    def assertRestamped(self, exe: Path) -> None:
        self.assertEqual(test_config.product_shim().read_bytes(), exe.read_bytes())
        self.assertFalse(exe.stat().st_file_attributes & stat.FILE_ATTRIBUTE_READONLY)
        self.assertEqual([], [p.name for p in self.bin.iterdir()
                              if p.is_file() and p.name.startswith(".envy-tmp-")])

    @unittest.skipUnless(WINDOWS, "Windows refuses to replace a read-only file")
    def test_a_read_only_stale_shim_is_restamped(self):
        # Moved aside, which Windows allows, then dropped once the new one is in place.
        exe = self.stale_read_only_shim()
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertRestamped(exe)

    @unittest.skipUnless(WINDOWS, "Windows reuses pids, and won't replace a running image")
    @unittest.skipIf(os.environ.get("ENVY_TEST_WRAPPER"), "the wrapper's pid is not envy's")
    def test_an_aside_name_a_dead_envy_left_is_passed_over(self):
        # An earlier envy with this pid left asides whose images still run, which Windows
        # won't replace: directories stand in for them. Made as envy starts, well before
        # it loads, resolves and reaches the write; were it first, it would only pass.
        exe = self.stale_read_only_shim()
        p = subprocess.Popen(
            [str(self.envy), "--cache-root", str(self.cache_root), "install", "--sync-only",
             "--manifest", str(self.manifest)],
            cwd=self.project_root, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            encoding="utf-8", errors="replace")
        for seq in range(16):
            try:
                (self.bin / f".envy-tmp-old-{p.pid}.{seq}").mkdir()
            except FileExistsError:
                pass
        _, err = p.communicate(timeout=60)
        self.assertEqual(0, p.returncode, err)
        self.assertRestamped(exe)

    def test_every_host_stamps_the_embedded_shim(self):
        self.assertEqual(0, self.sync().returncode)
        shim = test_config.product_shim().read_bytes()
        self.assertEqual(shim, (self.bin / "tool.exe").read_bytes())
        self.assertFalse((self.bin / "tool.bat").exists())

    def test_a_shim_is_current_only_byte_for_byte(self):
        # Every envy of one source embeds the same committed bytes: a shim that keeps the
        # stamp but not the code is no shim of envy's, and a committed bin dir loses it.
        self.assertEqual(0, self.sync().returncode)
        exe = self.bin / "tool.exe"
        shim = exe.read_bytes()
        stale = bytearray(shim)
        stale[0x30] ^= 1  # the source digest's last character: another product_shim.c
        for what, on_disk in (
                ("other code", shim[:0x40] + bytes(b ^ 0xFF for b in shim[0x40:0x50])
                 + shim[0x50:]),
                ("padded", shim + b"padding"),
                ("other source", bytes(stale)),
                ("cut short", shim[:-0x100])):
            with self.subTest(what=what):
                exe.write_bytes(on_disk)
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

    def test_names_differing_by_case_alone_are_refused(self):
        # NTFS and APFS would hold one file for both: which ran would turn on the host.
        self.spec("Tool")
        with open(self.manifest, "a", encoding="utf-8") as f:
            f.write('COMMANDS = { tool = { "x" } }\n')
        r = self.sync()
        self.assertNotEqual(0, r.returncode)
        self.assertIn("product 'Tool' of local.tool@r1 and COMMANDS[\"tool\"] differ only "
                      "by case", r.stderr)
        self.assertEqual([], [p.name for p in self.bin.iterdir()
                              if p.name.lower().startswith("tool")])
        r = self.run_envy("product", "Tool", "--manifest", self.manifest)  # refresh: warns
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIn("bin dir not updated: deploy: product 'Tool'", r.stderr)

    def test_no_entry_replaces_the_manifest(self):
        # '@envy bin "."' shares the manifest's directory: envy.lua is no name at all, and
        # a variant's own name is refused before anything is written.
        ci = self.work / "ci.lua"
        head = '-- @envy bin "."\n-- @envy platforms "all"\n-- @envy deploy "true"\n'
        for name, why in (("CI.lua", 'COMMANDS["CI.lua"] would overwrite the manifest'),
                          ("envy.lua", "which the upward walk takes for a manifest")):
            with self.subTest(name=name):
                text = f'{head}PACKAGES = {{}}\nCOMMANDS = {{ ["{name}"] = {{ "x" }} }}\n'
                ci.write_text(text, encoding="utf-8")
                r = self.run_envy("install", "--sync-only", "--manifest", ci)
                self.assertNotEqual(0, r.returncode)
                self.assertIn(why, r.stderr)
                self.assertEqual(text, ci.read_text(encoding="utf-8"))
                self.assertFalse((self.work / f"{name}.exe").exists())

    def test_a_directory_at_a_products_name_fails_plainly(self):
        (self.bin / "tool.exe").mkdir(parents=True)
        r = self.sync()
        self.assertNotEqual(0, r.returncode)
        self.assertIn("is a directory, but that name is a product's", r.stderr)

    def test_a_new_shim_names_the_hand_written_wrapper_it_shadows(self):
        # PATHEXT runs tool.exe before tool.bat or tool.cmd: a wrapper that ran stops, so
        # the install that writes tool.exe says so.
        self.bin.mkdir()
        mine = b"@echo mine\r\n"
        for name in ("tool.bat", "tool.cmd"):
            (self.bin / name).write_bytes(mine)
        r = self.sync()
        self.assertEqual(0, r.returncode, r.stderr)
        for name in ("tool.bat", "tool.cmd"):
            self.assertEqual(mine, (self.bin / name).read_bytes())
            self.assertIn(f"{self.bin / name} no longer runs: tool.exe runs first; give "
                          'its work to COMMANDS["tool"]', r.stderr)
        self.assertNotIn("no longer runs", self.sync().stderr)  # said as tool.exe appears

    @unittest.skipIf(shutil.which("git") is None, "git is not on PATH")
    def test_a_new_shim_git_ignores_is_named(self):
        # A `*.exe` rule keeps shims out of a commit that takes the .bat files they
        # replace. A bin dir ignored whole is the project's choice.
        self.git("init", "-q", cwd=self.work)
        for rules, warned in (("*.exe\n", True), ("*.exe\n!envy-bin/*.exe\n", False),
                              ("envy-bin/\n", False)):
            with self.subTest(rules=rules):
                (self.work / ".gitignore").write_text(rules, encoding="utf-8")
                (self.bin / "tool.exe").unlink(missing_ok=True)
                r = self.sync()
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(warned, "git ignores envy-bin/tool.exe" in r.stderr, r.stderr)
                if warned:
                    self.assertIn("add '!envy-bin/*.exe' to .gitignore", r.stderr)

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
        # COMMANDS, not a hand-written tool.cmd, puts work before a tool: envy's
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

"""How a COMMANDS entry renders when `envy bin` runs it: its program, its literals, its
cwd, a function's args and a platform's arch.

A list's literal program anchors at the project root, its other elements stay as written;
an absolute cwd is taken as written; non-ASCII survives a list, an env value and a cwd; a
function gets a copy of the args; a bare program named like the command, in any spelling
its shim answers to, is looked up past the command's own bin-dir entry.
"""

from __future__ import annotations

import os
import shutil
import sys
import unittest
from pathlib import Path

from .test_platform_filter import _host_arch
from .test_product_run import WINDOWS, _ProductRunBase

EXT = '(envy.PLATFORM == "windows" and ".bat" or "")'
HOST_OS = "windows" if WINDOWS else ("darwin" if sys.platform == "darwin" else "linux")


class TestCommandsRender(_ProductRunBase):
    def with_tool(self, name: str) -> Path:
        """A project whose cache-managed local.tool provides the dumping `tool`."""
        return self.project(name, {"tool.lua": self.tool_spec("local.tool@r1", "T")},
                            ['{ spec = "local.tool@r1", source = "tool.lua" }'])

    def commands(self, proj: Path, body: str) -> None:
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"\nCOMMANDS = {{ {body} }}\n")
        r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)

    def test_a_literal_relative_program_is_the_project_roots_its_args_stay_as_written(self):
        proj = self.project("rel", {}, [])
        shutil.copytree(self.payload("REL"), proj / "scripts")
        self.commands(proj, f'rel = {{ "scripts/tool" .. {EXT}, "rel/arg", "./x" }},\n'
                            f'dot = {{ "./scripts/tool" .. {EXT} }}')
        away = self.make_temp_dir("away")
        for name, argv in (("rel", ["rel/arg", "./x"]), ("dot", [])):
            with self.subTest(name=name):
                seen = self.tool(proj, name=name, cwd=away)
                self.assertEqual("REL", seen["marker"])
                self.assertEqual(argv, seen["argv"])
                self.assertSamePath(away, seen["cwd"])  # no cwd field: the caller's

    def test_non_ascii_reaches_the_tool_through_a_list_an_env_value_and_a_cwd(self):
        proj = self.with_tool("uni")
        sub = proj / "s\u00fcb \u00e9t\u00e9"
        sub.mkdir()
        self.commands(proj, 'u = { run = { "{{tool}}", "h\u00e9llo \u2014 \u20ac" },\n'
                            '      cwd = "s\u00fcb \u00e9t\u00e9",\n'
                            '      env = { PROBE_U = "\u00f1:{{tool}}" } }')
        seen = self.tool(proj, "w\u00f6rld", name="u", cwd=self.tree)
        self.assertEqual(["h\u00e9llo \u2014 \u20ac", "w\u00f6rld"], seen["argv"])
        self.assertTrue(os.path.samefile(sub, seen["cwd"]), seen["cwd"])
        value = seen["env"]["PROBE_U"]
        self.assertTrue(value.startswith("\u00f1:"), value)
        self.assertTrue(Path(value[2:]).is_file(), value)

    def test_an_absolute_cwd_is_taken_as_written(self):
        proj = self.with_tool("abs")
        there = self.make_temp_dir("there")
        self.commands(proj, f'a = {{ run = {{ "{{{{tool}}}}" }}, cwd = "{self.lua_path(there)}" }}')
        self.assertTrue(os.path.samefile(there, self.tool(proj, name="a")["cwd"]))

    def test_a_function_gets_a_copy_of_the_args_the_tool_then_gets(self):
        proj = self.with_tool("copy")
        self.commands(proj, 'tool = function(args) args[1] = "changed" '
                            'args[#args + 1] = "extra" return { "{{tool}}", "n=" .. #args } end')
        self.assertEqual(["n=3", "a", "b"], self.tool(proj, "a", "b")["argv"])

    def test_a_script_program_named_like_the_command_skips_the_commands_own_entry(self):
        """`tool = "{{alias}} x"`, alias's argv[0] `tool`: PATH's next `tool`, not this."""
        real = self.payload("REAL")
        proj = self.project("own", {"um.lua": self.user_spec(
                                "local.um@r1", '{ alias = { command = { "tool", "-a" } } }')},
                            ['{ spec = "local.um@r1", source = "um.lua" }'])
        self.commands(proj, 'tool = "{{alias}} x"')
        env = dict(self.env, PATH=str(real) + os.pathsep + self.env.get("PATH", ""))
        seen = self.tool(proj, env=env)
        self.assertEqual("REAL", seen["marker"])
        self.assertEqual(["-a", "x"], seen["argv"])

    @unittest.skipUnless(WINDOWS, "the shim's .exe name, and Windows' case-blind lookup")
    def test_a_program_spelling_the_commands_shim_skips_it(self):
        """`tool = { "TOOL.EXE" }` names the command's own shim, which would only run envy
        again: the lookup passes it by, even with the bin dir on the caller's PATH, and
        says nothing else answers -- not that the command runs above itself."""
        proj = self.project("exe", {}, [])
        self.commands(proj, 'tool = { "TOOL.EXE", "y" }, tool2 = { "Tool2.Exe" }')
        env = dict(self.env, PATH=str(proj / "tools") + os.pathsep + self.env.get("PATH", ""))
        for name, program in (("tool", "TOOL.EXE"), ("tool2", "Tool2.Exe")):
            with self.subTest(name=name):
                r = self.call([self.wrapper(proj, name)], env=env)
                self.assertNotEqual(0, r.returncode)
                self.assertIn(f"COMMANDS[\"{name}\"] runs '{program}', not found on PATH",
                              r.stderr)

    def test_platforms_match_the_hosts_arch_too(self):
        arch = _host_arch()
        other_arch = "x86_64" if arch == "arm64" else "arm64"
        proj = self.with_tool("arch")
        self.commands(proj, f'here = {{ run = {{ "{{{{tool}}}}", "ran" }}, '
                            f'platforms = {{ "{HOST_OS}-{arch}" }} }},\n'
                            f'there = {{ run = {{ "{{{{tool}}}}", "ran" }}, '
                            f'platforms = {{ "{HOST_OS}-{other_arch}" }} }}')
        self.assertEqual(["ran"], self.tool(proj, name="here")["argv"])
        r = self.call([self.wrapper(proj, "there")])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("", r.stdout)


if __name__ == "__main__":
    unittest.main()

"""How `envy bin` plans a COMMANDS entry, and what `envy install` refuses up front.

A run installs what the command names in parallel, finds its program past the bin-dir
entries that would only run envy again, and gives the tool the ENV of what it names, of
its shell's DEPENDS and of what its install pass covered. A shape every run would refuse
fails the install instead.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

from . import test_config, test_product_shim
from .test_product_run import PINNED_VERSION, WINDOWS, _ProductRunBase

EXT = '(envy.PLATFORM == "windows" and ".bat" or "")'
HOST_SHELL = "ENVY_SHELL.POWERSHELL" if WINDOWS else "ENVY_SHELL.BASH"


class TestCommandPlan(_ProductRunBase):
    def commands(self, proj: Path, body: str, tail: str = "") -> None:
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"\n{tail}\nCOMMANDS = {{ {body} }}\n")
        r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)

    def dump_argv(self, marker: str) -> str:
        """A COMMANDS list running the dumper as `marker`."""
        return (f'"{self.lua_path(Path(sys.executable))}", '
                f'"{self.lua_path(self.dumper)}", "{marker}"')

    def dump_script(self, marker: str) -> str:
        """The same as a script in the host's shell."""
        call = f'"{Path(sys.executable)}" "{self.dumper}" {marker}'
        return "[[" + (f"& {call}" if WINDOWS else call) + "]]"

    def env_spec(self, identity: str, var: str, delay_until: Path | None = None,
                 waits_for: Path | None = None) -> str:
        """A cache-managed package providing nothing, whose ENV sets `var`; its INSTALL
        marks `delay_until` and waits up to 20s for `waits_for`, recording whether it
        came."""
        body = ""
        if delay_until and waits_for:
            mine, other = self.lua_path(delay_until), self.lua_path(waits_for)
            body = (f'local h = io.open("{mine}", "w") h:close() '
                    "local t, saw = os.time(), false "
                    "while os.time() - t < 20 do "
                    f'local o = io.open("{other}") if o then o:close() saw = true break end '
                    "end "
                    f'local r = io.open("{mine}.saw", "w") r:write(tostring(saw)) r:close() ')
        return (f'IDENTITY = "{identity}"\nFETCH = function() end\n'
                f"INSTALL = function(install_dir) {body}end\n"
                f'ENV = function() return {{ {var} = "set" }} end\n')

    # -- the program ----------------------------------------------------------

    def test_a_program_named_like_the_command_skips_the_commands_own_entry(self):
        """`tool = { "{{alias}}" }`, alias's value `tool`: PATH's next `tool`, not this."""
        real = self.payload("REAL")
        proj = self.project("own", {"um.lua": self.user_spec("local.um@r1",
                                                            '{ alias = "tool" }')},
                            ['{ spec = "local.um@r1", source = "um.lua" }'])
        self.commands(proj, 'tool = { "{{alias}}", "x" }')
        env = dict(self.env, PATH=str(real) + os.pathsep + self.env.get("PATH", ""))
        seen = self.tool(proj, env=env)
        self.assertEqual("REAL", seen["marker"])
        self.assertEqual(["x"], seen["argv"])

    def test_a_program_named_like_its_product_skips_that_products_entry(self):
        """`wrap = { "{{tool}}" }`, tool's value `tool`: bin/tool is COMMANDS["tool"] too,
        which would run before the host's tool."""
        real = self.payload("REAL")
        proj = self.project("supplier", {"um.lua": self.user_spec("local.um@r1",
                                                                 '{ tool = "tool" }')},
                            ['{ spec = "local.um@r1", source = "um.lua" }'])
        self.commands(proj, 'tool = { "{{tool}}", "via-command" }, '
                            'wrap = { "{{tool}}", "via-wrap" }')
        env = dict(self.env, PATH=str(real) + os.pathsep + self.env.get("PATH", ""))
        seen = self.tool(proj, name="wrap", env=env)
        self.assertEqual(("REAL", ["via-wrap"]), (seen["marker"], seen["argv"]))

    def test_a_command_wrapping_a_host_tool_by_its_own_name_reaches_the_host_tool(self):
        real = self.payload("REAL")
        proj = self.project("host", {}, [])
        self.commands(proj, 'tool = { "tool", "y" }')
        env = dict(self.env, PATH=str(real) + os.pathsep + self.env.get("PATH", ""))
        seen = self.tool(proj, env=env)
        self.assertEqual("REAL", seen["marker"])
        self.assertEqual(["y"], seen["argv"])

    def test_a_command_calling_its_own_entry_with_no_product_fails(self):
        proj = self.project("loop", {}, [])
        own = "tools/loop" + (".exe" if WINDOWS else "")
        self.commands(proj, f'loop = {{ "{own}" }}')
        r = self.call([self.wrapper(proj, "loop")])
        self.assertNotEqual(0, r.returncode)
        self.assertIn("already runs above this call, and no package on this host provides",
                      r.stderr)

    def test_a_relative_program_in_a_script_anchors_at_the_project_root(self):
        """`{{hello}}` in a string runs from any cwd, as it does in a list."""
        proj = self.project(
            "rel",
            {"um.lua": self.user_spec(
                "local.um@r1", f'{{ hello = {{ command = {{ "scripts/tool" .. {EXT} }} }} }}')},
            ['{ spec = "local.um@r1", source = "um.lua" }'])
        shutil.copytree(self.payload("REL"), proj / "scripts")
        self.commands(proj, 'viastr = "{{hello}} fromstring", '
                            'vialist = { "{{hello}}", "fromlist" }')
        away = self.make_temp_dir("elsewhere")
        for name, arg in (("vialist", "fromlist"), ("viastr", "fromstring")):
            with self.subTest(name=name):
                seen = self.tool(proj, name=name, cwd=away)
                self.assertEqual("REL", seen["marker"])
                self.assertEqual([arg], seen["argv"])

    def test_a_program_found_nowhere_names_what_runs_it(self):
        gone = "envy-test-no-such-tool"
        proj = self.project(
            "gone",
            {"um.lua": self.user_spec(
                "local.um@r1", f'{{ bare = "{gone}", cmdp = {{ command = {{ "{gone}" }} }} }}')},
            ['{ spec = "local.um@r1", source = "um.lua" }'])
        self.commands(proj, f'tool = {{ "{gone}", "x" }}')
        for verb, name, says in (("bin", "tool", f"COMMANDS[\"tool\"] runs '{gone}'"),
                                 ("bin", "bare", f"bin: 'bare' runs '{gone}'"),
                                 ("product", "cmdp", f"product: 'cmdp' runs '{gone}'")):
            with self.subTest(name=name):
                r = self.run_envy(verb, "--manifest", proj / "envy.lua", name, env=self.env)
                self.assertNotEqual(0, r.returncode)
                self.assertIn(f"{says}, not found on PATH", r.stderr)

    # -- where it runs --------------------------------------------------------

    def test_a_command_runs_where_its_caller_is_unless_it_names_a_cwd(self):
        proj = self.project("where", {}, [])
        absolute = self.make_temp_dir("absolute").resolve()
        self.commands(proj, f'here = {{ {self.dump_argv("H")} }},\n'
                            f'there = {{ run = {{ {self.dump_argv("T")} }}, '
                            f'cwd = "{self.lua_path(absolute)}" }}')
        away = self.make_temp_dir("away").resolve()
        self.assertSamePath(away, self.tool(proj, name="here", cwd=away)["cwd"])
        self.assertSamePath(absolute, self.tool(proj, name="there", cwd=away)["cwd"])

    def test_a_cwd_it_cannot_enter_fails_the_run(self):
        proj = self.project("nocwd", {}, [])
        self.commands(proj, f'tool = {{ run = {{ {self.dump_argv("N")} }}, cwd = "missing" }}')
        r = self.call([self.wrapper(proj)])
        self.assertNotEqual(0, r.returncode)
        self.assertIn('COMMANDS["tool"].cwd: cannot enter', r.stderr)
        self.assertEqual("", r.stdout)

    # -- what installs, and the ENV the tool gets ------------------------------

    def test_the_products_a_command_names_install_in_parallel(self):
        a, b = self.tree / "a.started", self.tree / "b.started"

        def providing(spec: str, product: str) -> str:  # `product` names x, INSTALL's
            write = 'envy.write(install_dir .. "x", "") '
            return (spec.replace("FETCH", f'PRODUCTS = {{ {product} = "x" }}\nFETCH')
                    .replace("function(install_dir) ", f"function(install_dir) {write}"))

        proj = self.project(
            "par",
            {"a.lua": providing(self.env_spec("local.a@r1", "DEP_A", a, b), "pa"),
             "b.lua": providing(self.env_spec("local.b@r1", "DEP_B", b, a), "pb")},
            ['{ spec = "local.a@r1", source = "a.lua" }',
             '{ spec = "local.b@r1", source = "b.lua" }'])
        self.commands(proj, f'both = {{ {self.dump_argv("P")}, "{{{{pa}}}}", "{{{{pb}}}}" }}')
        seen = self.tool(proj, name="both")
        self.assertEqual("P", seen["marker"])
        self.assertEqual("true", Path(f"{a}.saw").read_text(), "b never ran beside a")
        self.assertEqual("true", Path(f"{b}.saw").read_text(), "a never ran beside b")
        self.assertEqual("set", seen["env"].get("DEP_A"))
        self.assertEqual("set", seen["env"].get("DEP_B"))

    def test_an_activated_caller_gets_the_env_of_what_the_install_pass_covered(self):
        for i, install in enumerate(('{ "local.e" }', "true")):
            with self.subTest(install=install):
                proj = self.project(f"scope{i}",
                                    {"e.lua": self.env_spec("local.e@r1", "DEP_SCOPE")},
                                    ['{ spec = "local.e@r1", source = "e.lua" }'])
                self.commands(proj, f'probe = {{ run = {{ {self.dump_argv("S")} }}, '
                                    f"install = {install} }}")
                activated = self.activated(proj)  # before local.e is installed
                seen = self.tool(proj, name="probe", env=activated)
                self.assertEqual("set", seen["env"].get("DEP_SCOPE"))

    def test_what_the_install_pass_covered_lends_env_but_cannot_stop_the_tool(self):
        bad = self.env_spec("local.bad@r1", "DEP_BAD").replace(
            "ENV = function() return", 'ENV = function() error("boom-in-covered-env") return')
        proj = self.project("lend", {"e.lua": self.env_spec("local.e@r1", "DEP_LENT"),
                                     "bad.lua": bad},
                            ['{ spec = "local.e@r1", source = "e.lua" }',
                             '{ spec = "local.bad@r1", source = "bad.lua" }'])
        self.commands(proj, f'probe = {{ run = {{ {self.dump_argv("L")} }}, '
                            'install = { "local.e", "local.bad" } }')
        r = self.call([self.wrapper(proj, "probe")])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIn("boom-in-covered-env", r.stderr)  # a warning
        self.assertEqual("set", json.loads(r.stdout)["env"].get("DEP_LENT"))

    def test_a_script_gets_the_env_of_its_shells_depends(self):
        proj = self.project("shdep", {"s.lua": self.env_spec("local.s@r1", "DEP_SHELL")},
                            ['{ spec = "local.s@r1", source = "s.lua" }'])
        self.commands(proj, f"probe = {self.dump_script('SH')}",
                      tail=("DEFAULT_SHELL = { DEPENDS = { \"local.s@r1\" }, "
                            f"SHELL = function() return {HOST_SHELL} end }}"))
        seen = self.tool(proj, name="probe")
        self.assertEqual("SH", seen["marker"])
        self.assertEqual("set", seen["env"].get("DEP_SHELL"))

    def test_a_throwing_env_of_what_it_names_or_its_shell_needs_stops_it(self):
        """As a product's provider's does: the tool must not run without that ENV."""
        def throwing(spec: str, what: str) -> str:
            return spec.replace("ENV = ", f'ENV = function() error("{what}") end\n_ = ', 1)
        proj = self.project(
            "strict",
            {"t.lua": throwing(self.tool_spec("local.t@r1", "T"), "boom-in-named-env"),
             "s.lua": throwing(self.env_spec("local.s@r1", "DEP_S"), "boom-in-shell-env")},
            ['{ spec = "local.t@r1", source = "t.lua" }',
             '{ spec = "local.s@r1", source = "s.lua" }'])
        self.commands(proj, f'named = {{ "{{{{tool}}}}" }}, scripted = {self.dump_script("S")}',
                      tail=("DEFAULT_SHELL = { DEPENDS = { \"local.s@r1\" }, "
                            f"SHELL = function() return {HOST_SHELL} end }}"))
        for name, says in (("named", "boom-in-named-env"), ("scripted", "boom-in-shell-env")):
            with self.subTest(name=name):
                r = self.call([self.wrapper(proj, name)])
                self.assertNotEqual(0, r.returncode)
                self.assertIn(says, r.stderr)
                self.assertNotIn('"marker"', r.stdout)

    def test_a_name_no_host_package_provides_fails_the_run_saying_how_it_runs(self):
        """Provided only on another OS, install accepts it; this host's run cannot."""
        non_host = "linux" if WINDOWS else "windows"
        proj = self.project(
            "offhost", {"o.lua": self.user_spec("local.o@r1", '{ other = "x" }')},
            [f'{{ spec = "local.o@r1", source = "o.lua", platforms = {{ "{non_host}" }} }}'])
        self.commands(proj, 'other = { env = { PROBE_X = "1" } }, uses = { "{{other}}" }')
        for verb, name, says in (
                ("bin", "other", "COMMANDS[\"other\"] has no run, and no package on this "
                                 "host provides 'other'"),
                ("bin", "uses", "COMMANDS[\"uses\"] runs '{{other}}', but no package on this "
                                "host provides 'other'"),
                # The entry is its product: no hint to run it as a command.
                ("product", "other", "product: no package on this host provides 'other'\n")):
            with self.subTest(verb=verb, name=name):
                r = self.run_envy(verb, "--manifest", proj / "envy.lua", name, env=self.env)
                self.assertNotEqual(0, r.returncode)
                self.assertIn(says, r.stderr)

    # -- what reaches the tool and its install pass ---------------------------------

    def test_the_exit_code_is_the_tools_or_its_shells(self):
        py = self.lua_path(Path(sys.executable))
        proj = self.project("exit", {}, [])
        self.commands(proj, f'listed = {{ {self.dump_argv("X")} }}, '
                            'scripted = "import sys; sys.exit(7)"',
                      tail=f'DEFAULT_SHELL = {{ inline = {{ "{py}", "-c" }} }}')
        listed = self.call([self.wrapper(proj, "listed")], env=dict(self.env, DUMP_EXIT="7"))
        self.assertEqual(7, listed.returncode, listed.stderr)
        scripted = self.call([self.wrapper(proj, "scripted")])
        self.assertEqual(7, scripted.returncode, scripted.stderr)

    def test_an_install_pass_hides_the_run_markers_from_its_phases(self):
        """A SETUP pair the pass runs, and its envy.run child, see neither marker: they
        would skip installs and run products in place of commands."""
        seen = self.tree / "seen.txt"
        probe = ('"[$env:ENVY_RUN_INSTALLED][$env:ENVY_RUN_COMMANDS]"' if WINDOWS
                 else 'echo "[$ENVY_RUN_INSTALLED][$ENVY_RUN_COMMANDS]"')
        pair = ('IDENTITY = "local.pair@r1"\nUSER_MANAGED = true\n'
                "SETUP = { main = {\n"
                "  CHECK = function()\n"
                f'    local f = io.open("{self.lua_path(seen)}", "w")\n'
                '    f:write(tostring(os.getenv("ENVY_RUN_INSTALLED")), " ",\n'
                '            tostring(os.getenv("ENVY_RUN_COMMANDS")), " ",\n'
                f"            envy.run([[{probe}]], {{ capture = true }}).stdout)\n"
                "    f:close() return true end,\n"
                "  INSTALL = function() end } }\n")
        proj = self.project("markers", {"pair.lua": pair},
                            ['{ spec = "local.pair@r1", source = "pair.lua", '
                             'setup = { "main" } }'])
        self.commands(proj, f'probe = {{ run = {{ {self.dump_argv("M")} }}, install = true }}')
        env = dict(self.env, ENVY_RUN_INSTALLED='{"/elsewhere/envy.lua":{"digest":"0",'
                                                '"installed":true}}',
                   ENVY_RUN_COMMANDS='{"/elsewhere/envy.lua":["probe"]}')
        self.assertEqual("M", self.tool(proj, name="probe", env=env)["marker"])
        self.assertEqual("nil nil [][]", seen.read_text(encoding="utf-8").strip())


class TestCommandChecks(_ProductRunBase):
    """`envy install` refuses what every run of a command would."""

    def refused(self, body: str, want: str, tail: str = "") -> None:
        py = self.lua_path(Path(sys.executable))
        proj = self.project(
            "chk",
            {"um.lua": self.user_spec(
                "local.um@r1", f'{{ cmdp = {{ command = {{ "{py}", "-V" }} }}, '
                               'pathp = "p" }')},
            ['{ spec = "local.um@r1", source = "um.lua" }'])
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"\n{tail}\nCOMMANDS = {{ {body} }}\n")
        r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertNotEqual(0, r.returncode, f"install accepted {body}")
        self.assertIn(want, r.stderr)

    def test_a_command_product_inside_a_list_element(self):
        self.refused('emb = { "x", "--y={{cmdp}}" }',
                     "embeds command product 'cmdp' in '--y={{cmdp}}'")

    def test_a_command_product_in_env(self):
        self.refused('show = { run = { "x" }, env = { X = "{{cmdp}}" } }',
                     "COMMANDS[\"show\"].env.X embeds command product 'cmdp'")

    def test_a_command_product_inside_quotes_in_a_script(self):
        self.refused('q = [[echo " {{cmdp}} "]]', "is a command product inside quoted text",
                     tail=f"DEFAULT_SHELL = {HOST_SHELL}")

    def test_a_command_product_under_a_custom_shell(self):
        py = self.lua_path(Path(sys.executable))
        self.refused('c = "{{cmdp}}"', "a custom shell has no quoting",
                     tail=f'DEFAULT_SHELL = {{ inline = {{ "{py}", "-c" }} }}')

    @unittest.skipUnless(WINDOWS, "elsewhere a fixed CMD fails the manifest's load")
    def test_a_script_in_cmd(self):
        self.refused('s = "echo hi"', "cannot run in cmd", tail="DEFAULT_SHELL = ENVY_SHELL.CMD")

    @unittest.skipUnless(WINDOWS, "cmd is Windows'")
    def test_a_script_in_cmd_as_a_custom_shell(self):
        """cmd re-parses its args as code however it is reached."""
        self.refused('s = "echo hi"', "cannot run in cmd",
                     tail='DEFAULT_SHELL = { file = { "C:/Windows/System32/CMD.EXE", "/d", '
                          '"/c" }, ext = ".cmd" }')

    def test_a_path_product_inside_an_element_or_env_is_fine(self):
        proj = self.project("ok", {"um.lua": self.user_spec("local.um@r1", '{ pathp = "p" }')},
                            ['{ spec = "local.um@r1", source = "um.lua" }'])
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write('\nCOMMANDS = { ok = { run = { "x", "--y={{pathp}}" }, '
                    'env = { X = "{{pathp}}" } } }\n')
        r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)

    # -- what the checks see, and what they leave to a run ---------------------

    def checked(self, name: str, body: str, *install_args: str, tail: str = "",
                packages: list[str] | None = None, specs: dict[str, str] | None = None,
                deploy: bool = True) -> subprocess.CompletedProcess:
        """`envy install <install_args>` over a project declaring `COMMANDS = { body }`;
        local.um provides the command product cmdp and the path product pathp."""
        py = self.lua_path(Path(sys.executable))
        root = self.tree / name
        root.mkdir(parents=True)
        specs = {"um.lua": self.user_spec(
                     "local.um@r1", f'{{ cmdp = {{ command = {{ "{py}", "-V" }} }}, '
                                    'pathp = "p" }'),
                 **(specs or {})}
        for file_name, content in specs.items():
            (root / file_name).write_text(content, encoding="utf-8")
        if packages is None:
            packages = ['{ spec = "local.um@r1", source = "um.lua" }']
        (root / "envy.lua").write_text(
            f'-- @envy bin "tools"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
            f'-- @envy deploy "{"true" if deploy else "false"}"\n'
            f'-- @envy version "{PINNED_VERSION}"\n'
            "PACKAGES = {\n" + "".join(f"  {p},\n" for p in packages) + "}\n"
            f"{tail}\nCOMMANDS = {{ {body} }}\n",
            encoding="utf-8")
        return self.run_envy("install", *install_args, "--manifest", root / "envy.lua",
                             env=self.env)

    def test_a_name_nothing_provides_fails_in_a_script_and_in_env_too(self):
        for name, body, tail in (
                ("script", 's = "{{nope}} x"', f"DEFAULT_SHELL = {HOST_SHELL}"),
                ("env", 'e = { run = { "x" }, env = { X = "-{{nope}}" } }', ""),
                ("env-whole", 'c = { run = { "{{pathp}}" }, env = { Y = "{{nope}}" } }', "")):
            with self.subTest(name=name):
                r = self.checked(name, body, "--sync-only", tail=tail)
                self.assertNotEqual(0, r.returncode, f"install accepted {body}")
                self.assertIn("runs '{{nope}}', which no package provides", r.stderr)

    def test_an_escaped_or_whole_command_product_is_fine(self):
        r = self.checked("esc", 'l = { run = { "{{cmdp}}", "{{{{cmdp}}}}", "--y={{{{cmdp}}}}" },'
                                ' env = { X = "{{{{cmdp}}}}" } },\n'
                                's = "{{cmdp}} \'{{{{cmdp}}}}\'"',
                         "--sync-only", tail=f"DEFAULT_SHELL = {HOST_SHELL}")
        self.assertEqual(0, r.returncode, r.stderr)

    def test_a_product_only_another_platforms_package_provides_is_fine(self):
        """A Windows-only tool's command is declared from macOS too: names are checked
        against every platform's packages, whichever path install takes."""
        other = "linux" if WINDOWS else "windows"
        py = self.lua_path(Path(sys.executable))
        specs = {"far.lua": self.user_spec(
            "local.far@r1", f'{{ farcmd = {{ command = {{ "{py}", "-V" }} }}, farpath = "f" }}')}
        packages = ['{ spec = "local.um@r1", source = "um.lua" }',
                    f'{{ spec = "local.far@r1", source = "far.lua", platforms = {{ "{other}" }} }}']
        body = ('farcmd = { install = true }, w = { "{{farcmd}}", "{{farpath}}" },\n'
                'e = { run = { "x" }, env = { P = "{{farpath}}" } }')
        for name, args, deploy in (("whole", (), True), ("sync", ("--sync-only",), True),
                                   ("nodeploy", ("--sync-only",), False),
                                   ("full-nodeploy", (), False)):
            with self.subTest(name=name):
                r = self.checked(name, body, *args, packages=packages, specs=specs,
                                 deploy=deploy)
                self.assertEqual(0, r.returncode, r.stderr)

    def test_without_deploy_a_sync_still_resolves_what_commands_name(self):
        r = self.checked("nd-ok", 'ok = { "x", "--y={{pathp}}" }', "--sync-only", deploy=False)
        self.assertEqual(0, r.returncode, r.stderr)
        r = self.checked("nd-bad", 'bad = { "{{nope}}" }', "--sync-only", deploy=False)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("runs '{{nope}}', which no package provides", r.stderr)

    def test_a_manifest_with_no_packages_still_checks_its_commands(self):
        for deploy in (True, False):
            with self.subTest(deploy=deploy):
                tag = "d" if deploy else "nd"
                r = self.checked(f"empty-ok-{tag}", 'ok = { "echo", "hi" }', packages=[],
                                 deploy=deploy)
                self.assertEqual(0, r.returncode, r.stderr)
                r = self.checked(f"empty-bad-{tag}", 'bad = { "{{nope}}" }', packages=[],
                                 deploy=deploy)
                self.assertNotEqual(0, r.returncode)
                self.assertIn("runs '{{nope}}', which no package provides", r.stderr)
                r = self.checked(f"empty-run-less-{tag}", "nope = { install = true }",
                                 packages=[], deploy=deploy)
                self.assertNotEqual(0, r.returncode)
                self.assertIn("has no run, and no package provides 'nope'", r.stderr)

    def test_an_install_of_named_packages_leaves_commands_unchecked(self):
        """`envy install <query>` installs those packages and nothing else of the
        project's: COMMANDS are the whole install's to check."""
        body = 'bad = { "{{nope}}" }'
        r = self.checked("q-some", body, "local.um")
        self.assertEqual(0, r.returncode, r.stderr)
        r = self.checked("q-all", body)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("runs '{{nope}}', which no package provides", r.stderr)

    def test_a_functions_argv_waits_for_the_run_that_calls_it(self):
        r = self.checked("fn", 'f = function() return { "x", "--y={{cmdp}}" } end,\n'
                               'g = function() return { "{{nope}}" } end', "--sync-only")
        self.assertEqual(0, r.returncode, r.stderr)
        proj = self.tree / "fn"
        for name, want in (("f", "COMMANDS[\"f\"] embeds command product 'cmdp' in "
                                 "'--y={{cmdp}}'"),
                           ("g", "COMMANDS[\"g\"] runs '{{nope}}', but no package on this "
                                 "host provides 'nope'")):
            with self.subTest(name=name):
                run = self.call([self.wrapper(proj, name)])
                self.assertNotEqual(0, run.returncode)
                self.assertIn(want, run.stderr)

    def test_a_default_shell_function_is_not_run_but_names_are_checked(self):
        """Its shell is unknown until a run evaluates it: install checks names, never the
        shell's rules, and never runs the function."""
        tail = 'DEFAULT_SHELL = function() error("DEFAULT_SHELL ran at install") end'
        r = self.checked("dsf-ok", 's = "X={{cmdp}} \\"{{cmdp}}\\""', "--sync-only", tail=tail)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertNotIn("DEFAULT_SHELL ran at install", r.stderr)
        r = self.checked("dsf-bad", 's = "{{nope}}"', "--sync-only", tail=tail)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("runs '{{nope}}', which no package provides", r.stderr)
        self.assertNotIn("DEFAULT_SHELL ran at install", r.stderr)

class TestPhaseRunsACommandName(_ProductRunBase):
    def test_a_phase_naming_a_command_only_name_says_phases_run_products(self):
        proj = self.project(
            "ph",
            {"b.lua": 'IDENTITY = "local.b@r1"\nFETCH = function() end\n'
                      'BUILD = "hello from-phase"\nINSTALL = function() end\n'},
            ['{ spec = "local.b@r1", source = "b.lua" }'])
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write('\nCOMMANDS = { hello = { "x" } }\n')
        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("it is a COMMANDS entry, which a phase never runs", r.stderr)

    def test_a_phase_naming_a_name_nothing_has_says_it_is_not_on_path(self):
        proj = self.project(
            "ph-none",
            {"b.lua": 'IDENTITY = "local.b@r1"\nFETCH = function() end\n'
                      'BUILD = "envy bin envy-test-nowhere"\nINSTALL = function() end\n'},
            ['{ spec = "local.b@r1", source = "b.lua" }'])
        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("bin: 'envy-test-nowhere' not found on PATH", r.stderr)
        self.assertNotIn("COMMANDS entry", r.stderr)


_HOST_OS = "windows" if WINDOWS else ("darwin" if sys.platform == "darwin" else "linux")


class TestAProductAskNeverRunsACommand(_ProductRunBase):
    """`envy product x` and `envy bin --product x` name a product: a COMMANDS entry of that
    name never answers, and one alone says how it runs."""

    NON_HOST = test_product_shim.TestCommands.NON_HOST
    with_bystander = test_product_shim.TestCommands.with_bystander
    commands = test_product_shim.TestCommands.commands

    def ask(self, proj: Path, verb: str, *argv: str):
        return self.run_envy(verb, "--manifest", proj / "envy.lua", *argv, env=self.env)

    def test_a_name_both_answers_with_the_product(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { "{{tool}}", "from-command" }')
        r = self.ask(proj, "product", "tool")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertNotIn("from-command", r.stdout)
        self.assertTrue(Path(r.stdout.strip()).is_file(), r.stdout)  # the product's path
        r = self.ask(proj, "bin", "--product", "tool", "--", "a")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["a"], json.loads(r.stdout)["argv"])

    def test_a_command_alone_is_no_product(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'hello = { "{{tool}}", "x" }')
        for argv in (("product", "hello"), ("bin", "--product", "hello")):
            with self.subTest(argv=argv):
                r = self.ask(proj, *argv)
                self.assertNotEqual(0, r.returncode)
                self.assertIn("no package on this host provides 'hello'; "
                              'COMMANDS["hello"] is a command, not a product: run it with '
                              "envy bin hello -- <args>", r.stderr)

    def test_a_command_alone_off_its_platforms_says_so(self):
        proj, _ = self.with_bystander()
        self.commands(proj, f'hello = {{ run = {{ "{{{{tool}}}}" }}, '
                            f'platforms = {{ "{self.NON_HOST}" }} }}')
        for argv in (("product", "hello"), ("bin", "--product", "hello")):
            with self.subTest(argv=argv):
                r = self.ask(proj, *argv)
                self.assertNotEqual(0, r.returncode)
                self.assertIn('COMMANDS["hello"] is a command, not a product, and doesn\'t '
                              f"run on {_HOST_OS}-", r.stderr)


if __name__ == "__main__":
    unittest.main()

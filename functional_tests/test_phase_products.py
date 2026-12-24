"""`{{name}}` in phase shell text, expanded by envy before any shell runs.

Specs are written raw (no str.format) so braces read as envy sees them.
"""

from __future__ import annotations

import json
import os
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .trace_parser import PkgPhase

PY = Path(sys.executable)
WINDOWS = sys.platform == "win32"
NOTHING_TO_INSTALL = "INSTALL = function() end\n"  # an empty payload, on purpose
TIMEOUT = 60  # a held-Lua-lock regression hangs; this turns it into a failure

# Writes its arguments after the first, as JSON, to the file the first names.
_REC_PY = "import json, sys\nwith open(sys.argv[1], 'w') as f:\n    json.dump(sys.argv[2:], f)\n"


class TestPhaseProducts(EnvyTestCase):
    envy_watchdog_timeout = 2 * TIMEOUT  # a hang fails its own test at TIMEOUT instead
    def setUp(self) -> None:
        super().setUp()
        self.rec_py = self.write_spec("rec.py", _REC_PY)
        self.py_spec = self.write_spec(
            "py.lua",
            'IDENTITY = "local.py@v1"\nUSER_MANAGED = true\n'
            f'PRODUCTS = {{ py = "{PY.as_posix()}" }}\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n",
        )
        # local.tool@v1 installs lib/rec.py; `rec` runs it through `py`.
        self.tool_spec = self.write_spec(
            "tool.lua",
            'IDENTITY = "local.tool@v1"\n'
            'DEPENDENCIES = { { product = "py" } }\n'
            "FETCH = function() end\n"
            "INSTALL = function(install_dir)\n"
            f'  envy.copy("{self.lua_path(self.rec_py)}", install_dir .. "lib/rec.py")\n'
            "end\n"
            "PRODUCTS = {\n"
            '  ["rec.py"] = { value = "lib/rec.py", script = false },\n'
            '  rec = { command = { "{{py}}", "{{rec.py}}" } },\n'
            "}\n",
        )

    # -- fixtures -----------------------------------------------------------

    def consumer(self, body: str, deps: str = '{ product = "rec" }') -> Path:
        """local.c@v1 with `body` as its verbs and a no-op FETCH."""
        return self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\n'
            f"DEPENDENCIES = {{ {deps} }}\n"
            "FETCH = function() end\n" + body,
        )

    def manifest(self, *specs: tuple, setup: list[str] | None = None,
                 header: str = "") -> Path:
        """(identity, path) entries, with `setup` or a pair list of their own as a third."""
        entries = [("local.py@v1", self.py_spec), ("local.tool@v1", self.tool_spec)]
        lines = [test_config.spec_entry(*e) for e in entries]
        for identity, path, *own in specs:
            lines.append(test_config.spec_entry(identity, path, setup=own[0] if own else setup))
        m = test_config.write_spec_manifest(self.work, lines)
        if header:
            m.write_text(m.read_text(encoding="utf-8") + header, encoding="utf-8")
        return m

    def install_ok(self, manifest: Path):
        r = self.install(manifest, timeout=TIMEOUT)
        self.assertEqual(r.returncode, 0, f"stdout:\n{r.stdout}\nstderr:\n{r.stderr}")
        return r

    def fails(self, manifest: Path, *needles: str) -> str:
        r = self.install(manifest, timeout=TIMEOUT)
        self.assertNotEqual(r.returncode, 0, r.stderr)
        for needle in needles:
            self.assertIn(needle, r.stderr)
        return r.stderr

    def pkg_dir(self, manifest: Path, identity: str) -> Path:
        r = self.run_envy("package", identity, "--manifest", manifest, timeout=TIMEOUT)
        self.assertEqual(r.returncode, 0, r.stderr)
        return Path(r.stdout.strip())

    def read(self, manifest: Path, name: str, identity: str = "local.c@v1"):
        return json.loads((self.pkg_dir(manifest, identity) / name).read_text("utf-8"))

    def recorded(self, manifest: Path, name: str = "out.json") -> list[str]:
        """Installs, then reads rec.py's output from local.c@v1's payload."""
        self.install_ok(manifest)
        return self.read(manifest, name)

    def rec_path(self, manifest: Path) -> str:
        return str(self.pkg_dir(manifest, "local.tool@v1") / "lib" / "rec.py")

    def marker(self, name: str) -> tuple[Path, str]:
        """A marker path, and Lua that writes it."""
        path = self.work / name
        return path, f'envy.json.write("{self.lua_path(path)}", {{ 1 }})'

    # -- expansion ----------------------------------------------------------

    def test_string_build_runs_a_command_product(self):
        c = self.consumer('BUILD = "{{rec}} out.json a b"\n')
        m = self.manifest(("local.c@v1", c))
        r = self.install_ok(m)
        self.assertEqual(["a", "b"], self.read(m, "out.json"))
        access = [e.raw for e in r.events("lua_ctx_product_access", "local.c@v1")]
        self.assertEqual(1, len(access), access)
        self.assertTrue(access[0]["allowed"], access)
        self.assertEqual("rec", access[0]["target"])
        self.assertIn("rec.py", access[0]["reason"])  # the rendered line

    def test_string_stage_expands(self):
        c = self.consumer(
            'FETCH = function(tmp_dir)\n'
            '  envy.json.write(tmp_dir .. "seed.json", { 1 })\n'
            '  envy.commit_fetch("seed.json")\n'
            "end\n"
            'STAGE = "{{rec}} out.json s"\n',
            deps='{ product = "rec", needed_by = "stage" }',
        )
        self.assertEqual(["s"], self.recorded(self.manifest(("local.c@v1", c))))

    def test_function_result_and_envy_run_expand(self):
        c = self.consumer(
            "BUILD = function()\n"
            '  envy.run("{{rec}} run.json r")\n'
            '  return "{{rec}} out.json ret"\n'
            "end\n"
        )
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["ret"], self.recorded(m))
        self.assertEqual(["r"], self.read(m, "run.json"))

    @unittest.skipIf(" " in str(PY), "the user-managed {{py}} is inserted as written")
    def test_envy_run_keeps_env_values_and_obeys_its_shell(self):
        c = self.consumer(
            "BUILD = function()\n"
            "  envy.run([==[{{py}} -c \"import os,json;"
            "json.dump([os.environ['X']],open('env.json','w'))\"]==],\n"
            '           { env = { X = "{{rec}}" } })\n'
            "  envy.run(\"open('shell.json', 'w').write('[\\\"{{{{x}}}}\\\"]')\",\n"
            f'           {{ shell = {{ file = {{ "{PY.as_posix()}" }}, ext = ".py" }} }})\n'
            "end\n",
            deps='{ product = "py" }',
        )
        m = self.manifest(("local.c@v1", c))
        self.install_ok(m)
        self.assertEqual(["{{rec}}"], self.read(m, "env.json"))
        self.assertEqual(["{{x}}"], self.read(m, "shell.json"))

    @unittest.skipIf(" " in str(PY), "the user-managed {{py}} is inserted as written")
    def test_path_product_is_its_text_in_quotes_and_words(self):
        c = self.consumer(
            'BUILD = [[{{py}} "{{rec.py}}" out.json "{{rec.py}}" -f={{rec.py}}]]\n',
            deps='{ product = "py" }, { product = "rec.py" }',
        )
        m = self.manifest(("local.c@v1", c))
        out = self.recorded(m)
        rec = self.rec_path(m)
        self.assertEqual([rec, f"-f={rec}"], out)

    @unittest.skipIf(WINDOWS, "a POSIX heredoc")
    def test_path_product_in_a_heredoc(self):
        c = self.consumer(
            'BUILD = "cat > out.json <<EOF\\n[\\"{{rec.py}}\\"]\\nEOF\\n"\n',
            deps='{ product = "rec.py" }',
        )
        m = self.manifest(("local.c@v1", c))
        self.assertEqual([self.rec_path(m)], self.recorded(m))

    def test_escape_emits_braces(self):
        c = self.consumer(
            "BUILD = [[{{rec}} out.json '{{{{x}}}}' '{{ {{a}} }}' "
            "'{{{{range .}}{{.ID}}{{end}}}}']]\n"
        )
        self.assertEqual(
            ["{{x}}", "{{a}}", "{{range .}}{{.ID}}{{end}}"],
            self.recorded(self.manifest(("local.c@v1", c))),
        )

    def test_setup_strings_expand(self):
        check, install = self.work / "check.json", self.work / "install.json"
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\nUSER_MANAGED = true\n'
            'DEPENDENCIES = { { product = "rec" } }\n'
            "SETUP = {\n"
            f'  seen = {{ CHECK = "{{{{rec}}}} {self.lua_path(check)} c",\n'
            "           INSTALL = function() end },\n"
            "  run = { CHECK = function() return false end,\n"
            f'          INSTALL = "{{{{rec}}}} {self.lua_path(install)} i" }},\n'
            "}\n",
        )
        self.install_ok(self.manifest(("local.c@v1", c), setup=["seen", "run"]))
        self.assertEqual(["c"], json.loads(check.read_text(encoding="utf-8")))
        self.assertEqual(["i"], json.loads(install.read_text(encoding="utf-8")))

    def test_a_custom_shell_expands_paths_and_escapes(self):
        """Custom shells get paths and escapes expanded."""
        c = self.consumer(
            "BUILD = [[import json; "
            "json.dump([r'{{rec.py}}', '{{{{x}}}}'], open('out.json', 'w'))]]\n",
            deps='{ product = "rec.py" }')
        header = f'DEFAULT_SHELL = {{ file = {{ "{PY.as_posix()}" }}, ext = ".py" }}\n'
        m = self.manifest(("local.c@v1", c), header=header)
        out = self.recorded(m)
        self.assertEqual([self.rec_path(m), "{{x}}"], out)

    def test_a_custom_shell_refuses_a_command_product(self):
        c = self.consumer('BUILD = "{{rec}} out.json"\n')
        header = f'DEFAULT_SHELL = {{ file = {{ "{PY.as_posix()}" }}, ext = ".py" }}\n'
        self.fails(self.manifest(("local.c@v1", c), header=header),
                   "'{{rec}}' is a command product, and a custom shell has no quoting")

    def test_function_default_shell_still_checks_names_ahead(self):
        """Names are checked before fetch even when the shell is a function."""
        fetched, write = self.marker("fetched.json")
        c = self.consumer(f"FETCH = function() {write} end\n"
                          'BUILD = "print({{nope}})"\n')
        header = ("DEFAULT_SHELL = function()\n"
                  f'  return {{ file = {{ "{PY.as_posix()}" }}, ext = ".py" }}\nend\n')
        self.fails(self.manifest(("local.c@v1", c), header=header),
                   "local.c@v1 BUILD: pkg 'local.c@v1' does not declare product dependency "
                   "on 'nope'")
        self.assertFalse(fetched.exists())

    # -- own products -------------------------------------------------------

    def test_own_command_function_from_every_held_lock_site(self):
        """Own command functions run on the held Lua state; the phase context survives."""
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\n'
            'DEPENDENCIES = { { product = "py" } }\n'
            "FETCH = function() end\n"
            "BUILD = function(install_dir)\n"
            f'  envy.copy("{self.lua_path(self.rec_py)}", install_dir .. "lib/rec.py")\n'
            '  envy.run("{{myrec}} {{a}} run")\n'
            '  envy.json.write(install_dir .. "pc.json", { envy.product("a") })\n'
            '  return "{{myrec}} {{b}} ret"\n'
            "end\n"
            "PRODUCTS = {\n"
            '  a = { value = "a.json", script = false },\n'
            '  b = { value = "b.json", script = false },\n'
            "  myrec = { command = function(pkg_dir)\n"
            '    return { "{{py}}", pkg_dir .. "lib/rec.py" }\n'
            "  end },\n"
            "}\n",
        )
        m = self.manifest(("local.c@v1", c))
        self.install_ok(m)
        self.assertEqual(["run"], self.read(m, "a.json"))
        self.assertEqual(["ret"], self.read(m, "b.json"))
        (a,) = self.read(m, "pc.json")
        self.assertEqual(str(self.pkg_dir(m, "local.c@v1") / "a.json"), str(Path(a)))

    def test_own_command_function_and_path_before_install(self):
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\n'
            'DEPENDENCIES = { { product = "py" } }\n'
            "FETCH = function() end\n"
            "BUILD = function(install_dir)\n"
            f'  envy.copy("{self.lua_path(self.rec_py)}", install_dir .. "lib/rec.py")\n'
            "end\n"
            'INSTALL = "{{self_rec}} {{out}} k"\n'
            "PRODUCTS = {\n"
            '  out = { value = "out.json", script = false },\n'
            "  self_rec = { command = function(pkg_dir)\n"
            '    return { "{{py}}", pkg_dir .. "lib/rec.py" }\n'
            "  end },\n"
            "}\n",
        )
        self.assertEqual(["k"], self.recorded(self.manifest(("local.c@v1", c))))

    def test_own_command_splice_respects_needed_by_before_fetch(self):
        fetched, write = self.marker("fetched.json")
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\n'
            'DEPENDENCIES = { { product = "py", needed_by = "install" } }\n'
            f"FETCH = function() {write} end\n"
            'BUILD = "{{self_py}} -c 1"\n'
            'PRODUCTS = { self_py = { command = { "{{py}}" } } }\n',
        )
        self.fails(self.manifest(("local.c@v1", c)),
                   "local.c@v1 BUILD: '{{self_py}}': product 'py' needed_by 'install'")
        self.assertFalse(fetched.exists(), "checked before anything was fetched")

    def test_envy_product_reads_own_products(self):
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\n'
            'DEPENDENCIES = { { product = "py" } }\n'
            "FETCH = function() end\n"
            "INSTALL = function(install_dir)\n"
            '  envy.json.write(install_dir .. "out.json", { envy.product("own") })\n'
            '  envy.write(install_dir .. "own.txt", "")\n'
            "end\n"
            'PRODUCTS = { own = { value = "own.txt", script = false } }\n',
        )
        m = self.manifest(("local.c@v1", c))
        (own,) = self.recorded(m)
        self.assertEqual(str(self.pkg_dir(m, "local.c@v1") / "own.txt"), str(Path(own)))

    def test_product_dependency_on_an_own_product_is_refused(self):
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\n'
            'DEPENDENCIES = { { product = "mine" } }\n'
            "FETCH = function() end\n"
            'PRODUCTS = { mine = { value = "mine", script = false } }\n',
        )
        self.fails(self.manifest(("local.c@v1", c)),
                   "spec 'local.c@v1' provides product 'mine' itself")

    # -- checked ahead ------------------------------------------------------

    def test_string_verbs_are_checked_before_fetch(self):
        for needed_by, build, needle in (
            ("install", '"{{rec}} out.json"', "needed_by 'install'"),
            ("build", '"X={{rec}} true"', "fills whole words"),
            ("build", '"{{rec out.json"', "unterminated '{{'"),
        ):
            with self.subTest(build=build):
                fetched, write = self.marker(f"fetched-{needed_by}-{len(build)}.json")
                c = self.write_spec(
                    "c.lua",
                    'IDENTITY = "local.c@v1"\n'
                    f'DEPENDENCIES = {{ {{ product = "rec", needed_by = "{needed_by}" }} }}\n'
                    f"FETCH = function() {write} end\nBUILD = {build}\n",
                )
                self.fails(self.manifest(("local.c@v1", c)), "local.c@v1 BUILD", needle)
                self.assertFalse(fetched.exists())

    def test_selected_setup_strings_are_checked_before_any_pair_runs(self):
        checked, write = self.marker("checked.json")
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\nUSER_MANAGED = true\n'
            "SETUP = { main = {\n"
            f"  CHECK = function() {write} return false end,\n"
            '  INSTALL = "{{nope}} x" } }\n',
        )
        self.fails(self.manifest(("local.c@v1", c), setup=["main"]),
                   "local.c@v1 SETUP.main.INSTALL: pkg 'local.c@v1' does not declare "
                   "product dependency on 'nope'")
        self.assertFalse(checked.exists())

    def test_unselected_and_off_platform_pairs_go_unchecked(self):
        other_os = "linux" if WINDOWS else "windows"
        c = self.write_spec(
            "c.lua",
            'IDENTITY = "local.c@v1"\nUSER_MANAGED = true\n'
            "SETUP = {\n"
            "  main = { CHECK = function() return true end, INSTALL = function() end },\n"
            f'  away = {{ PLATFORMS = {{ "{other_os}" }}, CHECK = "{{{{nope}}}}", INSTALL = "x" }},\n'
            '  other = { CHECK = "{{nope}}", INSTALL = "x" },\n'
            "}\n",
        )
        self.install_ok(self.manifest(("local.c@v1", c), setup=["main", "away"]))

    def test_a_cache_hit_is_never_checked(self):
        """`--run` through a cached package skips checking its verbs."""
        c = self.consumer('BUILD = "{{rec}} out.json built"\n'
                          'PRODUCTS = { cc = { command = { "{{rec}}" } } }\n')
        m = self.manifest(("local.c@v1", c))
        self.install_ok(m)
        self.consumer("BUILD = \"docker ps --format '{{.ID}}'\"\n"
                      'PRODUCTS = { cc = { command = { "{{rec}}" } } }\n')
        out = self.work / "ran.json"
        r = self.run_envy("bin", "--manifest", m, "cc", "--", out, "z",
                          timeout=TIMEOUT)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(["z"], json.loads(out.read_text(encoding="utf-8")))

    def test_listing_ignores_a_bad_verb(self):
        """Graph-only commands skip phase-string checks."""
        c = self.consumer('BUILD = "{{nope}} x"\n')
        r = self.run_envy("product", "--json", "--manifest", self.manifest(("local.c@v1", c)),
                          timeout=TIMEOUT)
        self.assertEqual(r.returncode, 0, r.stderr)

    # -- refusals -----------------------------------------------------------

    @unittest.skipIf(WINDOWS, "a POSIX command product")
    def test_a_command_inside_quotes_is_refused(self):
        tool = self.write_spec(
            "t.lua",
            'IDENTITY = "local.t@v1"\nUSER_MANAGED = true\n'
            'PRODUCTS = { cmd = { command = { "/bin/echo", "$(printf INJECTED)" } } }\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n")
        c = self.consumer("BUILD = [[printf '%s\\n' \" {{cmd}} \" > out.txt]]\n",
                          deps='{ product = "cmd" }')
        self.fails(self.manifest(("local.t@v1", tool), ("local.c@v1", c)),
                   "local.c@v1 BUILD: '{{cmd}}' is a command product inside quoted text")

    def test_unknown_product_is_refused_with_the_escape_hint(self):
        c = self.consumer("BUILD = \"docker ps --format '{{.ID}}'\"\n")
        self.fails(self.manifest(("local.c@v1", c)),
                   "local.c@v1 BUILD: pkg 'local.c@v1' does not declare product "
                   "dependency on '.ID'; for the braces themselves write '{{{{.ID}}}}'")

    def test_transitive_product_resolves(self):  # py reaches c only through tool
        c = self.consumer('BUILD = "{{py}} {{rec.py}} out.json t"\n')
        self.assertEqual(["t"], self.recorded(self.manifest(("local.c@v1", c))))

    def test_transitive_product_waits_for_its_edge(self):
        c = self.consumer('BUILD = "{{py}} -c 1"\n',
                          deps='{ product = "rec", needed_by = "install" }')
        self.fails(self.manifest(("local.c@v1", c)),
                   "product 'py' needed_by 'install' but accessed during 'build'")

    def test_grant_takes_the_earliest_edge_reaching_the_provider(self):
        """py is behind rec's edge (install) and mid's (build): BUILD may use it."""
        mid = self.write_spec(
            "mid.lua",
            'IDENTITY = "local.mid@v1"\nUSER_MANAGED = true\n'
            'DEPENDENCIES = { { product = "py" } }\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n",
        )
        c = self.consumer('BUILD = "{{py}} -c 1"\n' + NOTHING_TO_INSTALL,
                          deps='{ product = "rec", needed_by = "install" }, '
                               f'{{ spec = "local.mid@v1", source = "{self.lua_path(mid)}", '
                               'needed_by = "build" }')
        self.install_ok(self.manifest(("local.c@v1", c)))

    def test_check_waits_for_every_dependencys_check(self):
        """c's hash folds in tool's, so c's check follows tool's though its edge is install's."""
        c = self.consumer('INSTALL = "{{rec}} out.json a"\n',
                          deps='{ product = "rec", needed_by = "install" }')
        r = self.install_ok(self.manifest(("local.c@v1", c)))
        def first(event: str, spec: str) -> int:
            return min(e.seq for e in r.events(event, spec) if e.phase == PkgPhase.PKG_CHECK)
        self.assertLess(first("phase_complete", "local.tool@v1"),
                        first("phase_start", "local.c@v1"))

    def test_product_outside_the_closure_is_refused_with_a_hint(self):
        other = self.write_spec(
            "other.lua",
            'IDENTITY = "local.other@v1"\nUSER_MANAGED = true\n'
            'PRODUCTS = { zz = "zz" }\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n",
        )
        c = self.consumer('BUILD = "{{zz}}"\n')
        self.fails(self.manifest(("local.other@v1", other), ("local.c@v1", c)),
                   "'local.other@v1' provides product 'zz'", '{ product = "zz" }')

    # -- bare names: the bin dir on a phase's PATH --------------------------

    def user_spec(self, name: str, products: str) -> Path:
        """local.<name>@v1: user-managed, always satisfied, declaring `products`."""
        return self.write_spec(
            f"{name}.lua",
            f'IDENTITY = "local.{name}@v1"\nUSER_MANAGED = true\n'
            f"PRODUCTS = {products}\n"
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n",
        )

    def probe(self, out: Path) -> str:
        """Shell text recording the PATH it runs with, and ENVY_PHASE, to `out` as JSON."""
        return (f"{PY.as_posix()} -c \"import json, os; json.dump([os.environ['PATH']"
                f".split(os.pathsep), os.environ.get('ENVY_PHASE')], "
                f"open('{out.as_posix()}', 'w'))\"")

    def probed(self, out: Path) -> tuple[list[str], str | None]:
        path, phase = json.loads(out.read_text("utf-8"))
        return [os.path.realpath(e) for e in path if e], phase

    def host_tool(self, name: str) -> dict[str, str]:
        """An env whose PATH leads with a host `name` that runs rec.py."""
        tools = self.make_temp_dir("host")
        if WINDOWS:
            (tools / f"{name}.cmd").write_text(f'@"{PY}" "{self.rec_py}" %*\n')
        else:
            (tools / name).write_text(f'#!/bin/sh\nexec "{PY}" "{self.rec_py}" "$@"\n')
            (tools / name).chmod(0o755)
        env = test_config.get_test_env()
        env["PATH"] = os.pathsep.join([str(tools), env["PATH"]])
        return env

    def other_spec(self) -> Path:
        """local.other@v1: a project product no consumer here depends on."""
        return self.user_spec("other", '{ zz = "zz" }')

    def test_bare_command_product_runs_from_the_bin_dir(self):
        c = self.consumer('BUILD = "rec out.json a b"\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["a", "b"], self.recorded(m))

    def test_a_phase_runs_the_product_a_command_overrides(self):
        """COMMANDS is the project's: a phase's bare `rec` is still the product."""
        c = self.consumer('BUILD = "rec out.json a b"\n')
        m = self.manifest(("local.c@v1", c),
                          header='COMMANDS = { rec = { "{{py}}", "-c", "raise SystemExit(9)" } }\n')
        self.assertEqual(["a", "b"], self.recorded(m))

    def test_a_phase_asking_for_a_command_fails(self):
        c = self.consumer('BUILD = "envy bin --command rec out.json"\n')
        m = self.manifest(("local.c@v1", c),
                          header='COMMANDS = { rec = { "{{py}}", "-c", "pass" } }\n')
        self.fails(m, "a phase runs products, never COMMANDS")

    def test_a_phase_asking_for_a_product_runs_it(self):
        c = self.consumer('BUILD = "envy bin --product rec out.json a b"\n')
        m = self.manifest(("local.c@v1", c),
                          header='COMMANDS = { rec = { "{{py}}", "-c", "raise SystemExit(9)" } }\n')
        self.assertEqual(["a", "b"], self.recorded(m))

    def test_a_phase_asking_for_a_product_it_may_not_run_fails(self):
        """Not the host's `zz`, which a bare name would run: --product asked for the
        project's, which is no dependency of c's."""
        out = self.work / "zz.json"
        c = self.consumer(f'BUILD = "envy bin --product zz {out.as_posix()} h"\n')
        m = self.manifest(("local.other@v1", self.other_spec()), ("local.c@v1", c))
        r = self.install(m, env=self.host_tool("zz"), timeout=TIMEOUT)
        self.assertNotEqual(0, r.returncode, r.stderr)
        self.assertIn("bin: the build phase of local.c@v1 may not run product 'zz'",
                      r.stderr)
        self.assertFalse(out.exists(), "the host's zz ran")

    def test_a_phase_asking_for_its_own_unbuilt_product_fails(self):
        out = self.work / "own.json"
        c = self.consumer(f'BUILD = "envy bin --product zown {out.as_posix()} o"\n'
                          'PRODUCTS = { zown = "bin/zown" }\n')
        m = self.manifest(("local.c@v1", c))
        r = self.install(m, env=self.host_tool("zown"), timeout=TIMEOUT)
        self.assertNotEqual(0, r.returncode, r.stderr)
        self.assertIn("may not run product 'zown'", r.stderr)
        self.assertFalse(out.exists(), "the host's zown ran")

    def test_package_stamps_the_scripts_its_phases_run(self):
        """No install ever ran: `package` stamps the bin dir before c's BUILD needs `rec`."""
        c = self.consumer('BUILD = "rec out.json a b"\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["a", "b"], self.read(m, "out.json"))
        self.assertTrue((self.work / "envy-bin" / ("rec.exe" if WINDOWS else "rec")).exists())

    def test_product_run_stamps_the_scripts_its_phases_run(self):
        c = self.consumer('BUILD = "rec out.json r"\n'
                          'PRODUCTS = { show = { command = { "{{py}}", "-c", "print(42)" } } }\n')
        m = self.manifest(("local.c@v1", c))
        r = self.run_envy("bin", "show", "--manifest", m, timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("42", r.stdout.strip())
        self.assertEqual(["r"], self.read(m, "out.json"))

    def test_bare_product_runs_in_the_phase_env(self):
        """No activation: the tool sees the phase's sandboxed ENV, not the project's."""
        envtool = self.write_spec(
            "envtool.lua",
            'IDENTITY = "local.envtool@v1"\n'
            'DEPENDENCIES = { { product = "py" } }\n'
            "FETCH = function() end\n" + NOTHING_TO_INSTALL +
            "ENV = function(pkg_dir, pkg_state_dir) return { PHASE_STATE = pkg_state_dir } end\n"
            "PRODUCTS = { envrec = { command = { \"{{py}}\", \"-c\",\n"
            "  \"import json, os, sys; json.dump([os.environ['PHASE_STATE']], "
            "open(sys.argv[1], 'w'))\" } } }\n",
        )
        c = self.consumer('BUILD = "envrec out.json"\n', deps='{ product = "envrec" }')
        m = self.manifest(("local.envtool@v1", envtool), ("local.c@v1", c))
        [state] = self.recorded(m)
        self.assertTrue(Path(state).is_relative_to(self.cache_root), state)

    def test_bare_name_outside_the_phase_runs_the_hosts(self):
        """As if the script weren't there: the project's `zz` is no dependency of c's."""
        out = self.work / "zz.json"
        c = self.consumer(f'BUILD = "zz {out.as_posix()} h"\n' + NOTHING_TO_INSTALL)
        m = self.manifest(("local.other@v1", self.other_spec()), ("local.c@v1", c))
        r = self.install(m, env=self.host_tool("zz"), timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["h"], json.loads(out.read_text("utf-8")))

    def test_own_product_not_yet_installed_runs_the_hosts(self):
        """c's own `zown` lands at INSTALL; until then its BUILD finds the host's."""
        out = self.work / "own.json"
        c = self.consumer(f'BUILD = "zown {out.as_posix()} o"\n'
                          'INSTALL = function(install_dir)\n'
                          '  envy.write(install_dir .. "bin/zown", "")\n'
                          'end\n'
                          'PRODUCTS = { zown = "bin/zown" }\n')
        m = self.manifest(("local.c@v1", c))
        r = self.install(m, env=self.host_tool("zown"), timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["o"], json.loads(out.read_text("utf-8")))

    def test_a_variant_manifest_alone_leaves_bare_names_to_the_host(self):
        """No envy.lua for the scripts' launcher to find: their bin dir would only fail, so
        a lone `--manifest ci.lua` leaves its phases' bare names to the host's PATH."""
        out = self.work / "ci.json"
        c = self.consumer(f'BUILD = "rec {out.as_posix()} v"\n' + NOTHING_TO_INSTALL)
        ci = self.manifest(("local.c@v1", c)).rename(self.work / "ci.lua")
        r = self.install(ci, env=self.host_tool("rec"), timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["v"], json.loads(out.read_text("utf-8")))

    def test_bare_name_resolves_the_graph_its_build_did(self):
        """`install local.a@v1` leaves local.b@v1 out, so `tag` is the weak fallback's; a
        bare name's process resolves those roots too, not the whole manifest."""
        def tagger(name: str) -> Path:
            return self.user_spec(name, f'{{ tag = {{ command = {{ "{PY.as_posix()}", "-c",'
                                        f' "import json, sys; json.dump([\'{name}\'], '
                                        f'open(sys.argv[1], \'w\'))" }} }} }}')
        fb, b = tagger("fb"), tagger("b")
        braces, bare = self.work / "braces.json", self.work / "bare.json"
        a = self.write_spec(
            "a.lua",
            'IDENTITY = "local.a@v1"\n'
            f'DEPENDENCIES = {{ {{ product = "tag", weak = {{ spec = "local.fb@v1", '
            f'source = "{self.lua_path(fb)}" }} }} }}\n'
            "FETCH = function() end\n"
            "BUILD = function()\n"
            f'  envy.run("{{{{tag}}}} {braces.as_posix()}")\n'
            f'  envy.run("tag {bare.as_posix()}")\n'
            "end\n" + NOTHING_TO_INSTALL,
        )
        m = self.manifest(("local.b@v1", b), ("local.a@v1", a))
        r = self.install(m, "local.a@v1", timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["fb"], json.loads(braces.read_text("utf-8")))
        self.assertEqual(["fb"], json.loads(bare.read_text("utf-8")))

    def test_a_bare_name_ignores_another_platforms_entry(self):
        """The other platform's row, listed first, won the key in the bare name's process,
        so the host's `tag` ran instead: another payload under the same hash."""
        here = {"win32": "windows", "darwin": "darwin"}.get(sys.platform, "linux")
        there = "linux" if WINDOWS else "windows"

        def tagger(filename: str) -> Path:
            return self.write_spec(
                filename,
                'IDENTITY = "local.t@v1"\nFETCH = function() end\n' + NOTHING_TO_INSTALL +
                f'PRODUCTS = {{ tag = {{ command = {{ "{PY.as_posix()}", "-c",'
                f' "import json, sys; json.dump([\'t\'], open(sys.argv[1], \'w\'))" }} }} }}\n')
        t, other = tagger("t.lua"), tagger("t-elsewhere.lua")
        env = self.host_tool("tag")
        for i, foreign in enumerate((t, other)):
            with self.subTest(source=foreign.name):
                out = self.work / f"tag{i}.json"
                c = self.consumer(f'BUILD = "tag {out.as_posix()} host"\n' + NOTHING_TO_INSTALL,
                                  deps='{ spec = "local.t@v1" }')
                rows = "\n".join(
                    f'  {{ spec = "local.t@v1", source = "{self.lua_path(src)}",'
                    f' platforms = {{ "{on}" }} }},'
                    for src, on in ((foreign, there), (t, here)))
                m = test_config.write_spec_manifest(
                    self.work, [rows, test_config.spec_entry("local.c@v1", c)])
                test_config.rmtree(self.cache_root / "packages")
                r = self.install(m, env=env, timeout=TIMEOUT)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(["t"], json.loads(out.read_text("utf-8")))

    def test_own_product_runs_by_bare_name(self):
        """No nested install: the package is mid-build, holding its own lock."""
        c = self.consumer('BUILD = "own out.json k"\n'
                          'PRODUCTS = { own = { command = { "{{py}}", "{{rec.py}}" } } }\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["k"], self.recorded(m))

    def test_bare_program_resolves_on_the_callers_path(self):
        """The script resolves a bare program where it runs: envy.run's PATH counts."""
        tools = self.make_temp_dir("tools")
        if WINDOWS:
            (tools / "zrec.cmd").write_text(f'@"{PY}" "{self.rec_py}" %*\n')
        else:
            (tools / "zrec").write_text(f'#!/bin/sh\nexec "{PY}" "{self.rec_py}" "$@"\n')
            (tools / "zrec").chmod(0o755)
        path = os.pathsep.join([str(self.work / "envy-bin"), str(tools), os.environ["PATH"]])
        c = self.consumer(
            "BUILD = function()\n"
            f'  envy.run("zrec out.json p", {{ env = {{ PATH = [==[{path}]==] }} }})\n'
            "end\n",
            deps='{ product = "zrec" }',
        )
        m = self.manifest(("local.bare@v1", self.user_spec("bare", '{ zrec = "zrec" }')),
                          ("local.c@v1", c))
        self.assertEqual(["p"], self.recorded(m))

    # -- bare names through a third-party script ---------------------------
    # A build script, not envy's shell, resolves the name: the bin dir and ENVY_PHASE must
    # survive the hop, and each nested envy must run without waiting on a lock.

    def script(self, name: str, posix: str, cmd: str) -> Path:
        """A third-party script: sh on POSIX, cmd (`call` for a bin-dir name) on Windows."""
        path = self.work / (f"{name}.cmd" if WINDOWS else name)
        path.write_text(f"@echo off\n{cmd}" if WINDOWS else f"#!/bin/sh\nset -e\n{posix}")
        if not WINDOWS:
            path.chmod(0o755)
        return path

    def outer_spec(self) -> Path:
        """local.outer@v1: `outer` is a user-managed script that runs bare `rec` itself."""
        outer = self.script("outer", 'rec "$1" outer-saw "$2"\n', "call rec %1 outer-saw %2\n")
        return self.user_spec("outer", f'{{ outer = "{outer.as_posix()}" }}')

    def test_a_script_runs_a_bare_product_then_carries_on(self):
        build = self.script("build", 'rec "$1" s\necho after > "$2"\n',
                            'call rec %1 s\n>"%~2" echo after\n')
        c = self.consumer(f'BUILD = "{build.as_posix()} out.json after.txt"\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["s"], self.recorded(m))
        after = self.pkg_dir(m, "local.c@v1") / "after.txt"
        self.assertEqual("after", after.read_text().strip())

    def test_a_python_script_runs_a_bare_product(self):
        """CreateProcess skips PATHEXT but tries .exe: Windows' shim is found bare too."""
        build = self.work / "build.py"
        build.write_text("import subprocess, sys\n"
                         "subprocess.run(['rec', sys.argv[1], 'py'], check=True)\n")
        c = self.consumer(f'BUILD = "{PY.as_posix()} {build.as_posix()} out.json"\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["py"], self.recorded(m))

    def test_envy_run_of_a_script_runs_a_bare_product(self):
        build = self.script("build", 'rec "$1" r\n', "call rec %1 r\n")
        c = self.consumer(f'BUILD = function() envy.run("{build.as_posix()} out.json") end\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["r"], self.recorded(m))

    def test_a_product_runs_another_by_bare_name(self):
        """Two nested envys deep: script, then `outer`, then `rec`."""
        build = self.script("build", 'outer "$1" deep\n', "call outer %1 deep\n")
        c = self.consumer(f'BUILD = "{build.as_posix()} out.json"\n',
                          deps='{ product = "rec" }, { product = "outer" }')
        m = self.manifest(("local.outer@v1", self.outer_spec()), ("local.c@v1", c))
        self.assertEqual(["outer-saw", "deep"], self.recorded(m))

    def test_a_script_runs_its_packages_own_product(self):
        """The package holds its own lock mid-build; its script's nested envy must not wait."""
        build = self.script("build", 'own "$1" mine\n', "call own %1 mine\n")
        c = self.consumer(f'BUILD = "{build.as_posix()} out.json"\n'
                          'PRODUCTS = { own = { command = { "{{py}}", "{{rec.py}}" } } }\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["mine"], self.recorded(m))

    def test_parallel_builds_run_shared_products_through_scripts(self):
        build = self.script("build", 'rec "$1" a\nouter "$2" b\n',
                            "call rec %1 a\ncall outer %2 b\n")
        names = ("c", "d", "e", "f")
        specs = [("local.outer@v1", self.outer_spec())]
        specs += [(f"local.{n}@v1", self.write_spec(
            f"{n}.lua",
            f'IDENTITY = "local.{n}@v1"\n'
            'DEPENDENCIES = { { product = "rec" }, { product = "outer" } }\n'
            f'FETCH = function() end\nBUILD = "{build.as_posix()} a.json b.json"\n'))
            for n in names]
        m = self.manifest(*specs)
        self.install_ok(m)
        for n in names:
            self.assertEqual(["a"], self.read(m, "a.json", f"local.{n}@v1"))
            self.assertEqual(["outer-saw", "b"], self.read(m, "b.json", f"local.{n}@v1"))

    @unittest.skipIf(" " in str(PY), "the interpreter is written unquoted")
    def test_fetch_dependency_builds_without_the_bin_dir(self):
        """It builds during resolution, before stamping; a bare name's resolve would wait
        on its own lock."""
        seen, seen_c = self.work / "seen.json", self.work / "seen_c.json"
        s = self.write_spec(
            "s.lua",
            'IDENTITY = "local.s@v1"\nFETCH = function() end\n'
            f"BUILD = [==[{self.probe(seen)}]==]\n" + NOTHING_TO_INSTALL,
        )
        parent = self.write_spec(
            "parent.lua",
            'IDENTITY = "local.parent@v1"\nUSER_MANAGED = true\n'
            'DEPENDENCIES = { { spec = "gen.thing@v1", source = {\n'
            f'  dependencies = {{ {{ spec = "local.s@v1", source = "{self.lua_path(s)}" }} }},\n'
            "  fetch = function(tmp_dir)\n"
            '    local f = io.open(tmp_dir .. "/spec.lua", "w")\n'
            "    f:write('IDENTITY = \"gen.thing@v1\"\\nUSER_MANAGED = true\\n' ..\n"
            "            'SETUP = { m = { CHECK = function() return true end, ' ..\n"
            "            'INSTALL = function() end } }\\n')\n"
            "    f:close()\n"
            '    envy.commit_fetch("spec.lua")\n'
            "  end } } }\n"
            "SETUP = { m = { CHECK = function() return true end, INSTALL = function() end } }\n",
        )
        c = self.consumer(f"BUILD = [==[{self.probe(seen_c)}]==]\n" + NOTHING_TO_INSTALL)
        self.install_ok(self.manifest(("local.parent@v1", parent), ("local.c@v1", c)))
        bin_dir = os.path.realpath(self.work / "envy-bin")
        path, phase = self.probed(seen)
        self.assertNotIn(bin_dir, path)
        self.assertIsNone(phase)
        path, phase = self.probed(seen_c)  # the control: an ordinary package's BUILD
        self.assertIn(bin_dir, path)
        self.assertIsNotNone(phase)

    def test_spec_fetches_and_setup_pairs_get_no_bin_dir(self):
        """A spec fetch runs mid-resolution, which a bare name's resolve would wait on; a
        pair probes the host, where `command -v uown` must not find uown's own script."""
        seen_fetch, seen_pair = self.work / "fetch.json", self.work / "pair.json"
        check = ('"command -v uown"' if not WINDOWS else
                 "function() return false end")
        u = self.write_spec(
            "u.lua",
            'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\nPRODUCTS = { uown = "uown" }\n'
            f"SETUP = {{ main = {{ CHECK = {check},\n"
            f"  INSTALL = [==[{self.probe(seen_pair)}]==] }} }}\n",
        )
        parent = self.write_spec(
            "parent.lua",
            'IDENTITY = "local.parent@v1"\nUSER_MANAGED = true\n'
            'DEPENDENCIES = { { spec = "gen.thing@v1", source = {\n'
            f'  dependencies = {{ {{ spec = "local.py@v1", source = "{self.lua_path(self.py_spec)}" }} }},\n'
            "  fetch = function(tmp_dir)\n"
            f"    envy.run([==[{self.probe(seen_fetch)}]==])\n"
            '    local f = io.open(tmp_dir .. "/spec.lua", "w")\n'
            "    f:write('IDENTITY = \"gen.thing@v1\"\\nUSER_MANAGED = true\\n' ..\n"
            "            'SETUP = { m = { CHECK = function() return true end, ' ..\n"
            "            'INSTALL = function() end } }\\n')\n"
            "    f:close()\n"
            '    envy.commit_fetch("spec.lua")\n'
            "  end } } }\n"
            "SETUP = { m = { CHECK = function() return true end, INSTALL = function() end } }\n",
        )
        lines = [test_config.spec_entry("local.py@v1", self.py_spec),
                 test_config.spec_entry("local.tool@v1", self.tool_spec),
                 test_config.spec_entry("local.parent@v1", parent),
                 test_config.spec_entry("local.u@v1", u, setup=["main"])]
        m = test_config.write_spec_manifest(self.work, lines)
        self.install_ok(m)
        bin_dir = os.path.realpath(self.work / "envy-bin")
        for out in (seen_fetch, seen_pair):
            with self.subTest(out=out.name):
                path, phase = self.probed(out)
                self.assertNotIn(bin_dir, path)
                self.assertIsNone(phase)

    def bin_dir_first(self, env: dict[str, str]) -> dict[str, str]:
        """`env` as CI leaves it once a step adds the project's bin dir to PATH."""
        return {**env, "PATH": os.pathsep.join([str(self.work / "envy-bin"), env["PATH"]])}

    def test_an_inherited_bin_dir_satisfies_no_pair(self):
        """The pair's CHECK finds the host's `uown`, or nothing: never the product's own
        script, which would report an absent tool as installed."""
        out, installed = self.marker("installed.json")
        check = '"where.exe uown"' if WINDOWS else '"command -v uown"'
        u = self.write_spec(
            "u.lua",
            'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\nPRODUCTS = { uown = "uown" }\n'
            f"SETUP = {{ main = {{ CHECK = {check},\n"
            f"  INSTALL = function() {installed} end }} }}\n",
        )
        m = self.manifest(("local.u@v1", u), setup=["main"])
        r = self.install(m, env=self.bin_dir_first(test_config.get_test_env()),
                         timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(out.exists(), "CHECK found the product's own script")

    def test_no_phase_sees_the_callers_project_root(self):
        """`envy run` and an activation export it; a payload that recorded it would differ
        by who built it."""
        c = self.consumer(f"BUILD = [==[{PY.as_posix()} -c \"import json, os; json.dump("
                          "os.environ.get('ENVY_PROJECT_ROOT'), open('root.json', 'w'))\""
                          "]==]\n")
        m = self.manifest(("local.c@v1", c))
        env = {**test_config.get_test_env(), "ENVY_PROJECT_ROOT": str(self.work)}
        r = self.install(m, env=env, timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIsNone(self.read(m, "root.json"))

    def capped(self, log: Path, command: str) -> str:
        """`command`, noted in `log`; past 20 notes it fails instead, so that a command
        which runs itself ends."""
        return f"echo x >> '{log}'; test $(wc -l < '{log}') -le 20 && {command}"

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_pair_may_probe_its_own_tool_by_name(self):
        """`envy run uown` leads PATH with the bin dir. A CHECK that found bin/uown there
        would run the product, so the CHECK, so the product, without end."""
        checks = self.work / "checks"
        for check in ("uown /dev/null ver", "{{uown}} /dev/null ver"):
            with self.subTest(check=check):
                checks.unlink(missing_ok=True)
                u = self.write_spec(
                    "u.lua",
                    'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\n'
                    'PRODUCTS = { uown = "uown" }\n'
                    f"SETUP = {{ main = {{ CHECK = [==[{self.capped(checks, check)}]==],\n"
                    "  INSTALL = function() end } }\n",
                )
                m = self.manifest(("local.u@v1", u), setup=["main"])
                env = {**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)}
                self.assertEqual(0, self.install(m, env=env, timeout=TIMEOUT).returncode)
                checks.unlink()
                out = self.work / "out.json"
                r = self.run_envy("run", "uown", out, "all", cwd=self.work, env=env,
                                  timeout=TIMEOUT)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(["all"], json.loads(out.read_text("utf-8")))
                self.assertEqual(1, len(checks.read_text().splitlines()), "CHECKs run")

    def linked(self, env: dict[str, str], *names: str) -> dict[str, str]:
        """`env` with PATH led by a ~/bin of links to this project's `names`."""
        links = self.make_temp_dir("links")
        for name in names:
            (links / name).symlink_to(self.work / "envy-bin" / name)
        return {**env, "PATH": os.pathsep.join([str(links), env["PATH"]])}

    @unittest.skipIf(WINDOWS, "POSIX symlinks")
    def test_a_pair_may_probe_a_tool_whose_script_is_linked(self):
        """~/bin/uown, a link to the script: under the pair it is the host's `uown`, or
        nothing, as if no script were there -- never the pair again."""
        checks, out = self.work / "checks", self.work / "out.json"
        u = self.write_spec(
            "u.lua",
            'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\nPRODUCTS = { uown = "uown" }\n'
            f"SETUP = {{ main = {{ CHECK = [==[{self.capped(checks, 'uown /dev/null ver')}]==],\n"
            "  INSTALL = function() end } }\n",
        )
        m = self.manifest(("local.u@v1", u), setup=["main"])
        bare = {**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(self.cache_root)}
        self.assertEqual(0, self.install(m, env=bare, timeout=TIMEOUT).returncode)

        checks.unlink()
        r = self.run_envy("--verbose", "install", "--manifest", m,
                          env=self.linked(bare, "uown"), timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(3, len(checks.read_text().splitlines()), "each CHECK ran once")
        self.assertIn("bin: 'uown' not found on PATH", r.stderr)

        env = self.linked({**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)},
                          "uown")
        for argv in ([self.work / "envy-bin" / "envy", "install"], ["uown", out, "all"]):
            with self.subTest(argv=argv):
                checks.unlink()
                r = test_config.run([str(a) for a in argv], capture_output=True, text=True,
                                    env=env, cwd=self.work, timeout=TIMEOUT)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(1, len(checks.read_text().splitlines()), "CHECKs run")
        self.assertEqual(["all"], json.loads(out.read_text("utf-8")))

    @staticmethod
    def wrap_spec() -> str:
        """local.w@v1: `wrap` runs `uown`, so needs whatever provides it."""
        return ('IDENTITY = "local.w@v1"\nUSER_MANAGED = true\n'
                'DEPENDENCIES = { { product = "uown" } }\n'
                'PRODUCTS = { wrap = { command = { "{{uown}}" } } }\n'
                "SETUP = { main = { CHECK = function() return true end,\n"
                "                   INSTALL = function() end } }\n")

    @unittest.skipIf(WINDOWS, "POSIX symlinks")
    def test_a_pair_may_run_a_linked_tool_that_needs_it(self):
        """`wrap` runs `uown`, whose pair runs `wrap`: it works once that pair's CHECK
        passes. Until then it fails; installing the pair would wait on its own caller."""
        checks, done, err = (self.work / n for n in ("checks", "done", "err"))
        u = self.write_spec(
            "u.lua",
            'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\nPRODUCTS = { uown = "uown" }\n'
            f"SETUP = {{ main = {{ CHECK = [==[{self.capped(checks, f'test -e {done}')}]==],\n"
            f"  INSTALL = [==[wrap /dev/null 2>'{err}' || touch '{done}'\n"
            "    wrap /dev/null ok]==] } }\n",
        )
        w = self.write_spec("w.lua", self.wrap_spec())
        m = self.manifest(("local.u@v1", u), ("local.w@v1", w), setup=["main"])
        env = {**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)}
        self.assertEqual(0, self.run_envy("install", "--sync-only", "--manifest", m,
                                          env=env).returncode)
        env = self.linked(env, "wrap")
        for argv in ([self.work / "envy-bin" / "envy", "install"], ["wrap", "/dev/null"]):
            with self.subTest(argv=argv):
                r = test_config.run([str(a) for a in argv], capture_output=True, text=True,
                                    env=env, cwd=self.work, timeout=TIMEOUT)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertIn("a SETUP pair of local.u@v1 runs above this call, which would wait",
                              err.read_text("utf-8"))
                err.unlink()
                done.unlink()

    @unittest.skipIf(WINDOWS, "POSIX symlinks")
    def test_a_pairs_check_may_run_a_linked_tool_that_needs_it(self):
        """A CHECK that is its own prerequisite is false, not a fork bomb."""
        checks = self.work / "checks"
        u = self.write_spec(
            "u.lua",
            'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\nPRODUCTS = { uown = "uown" }\n'
            f"SETUP = {{ main = {{ CHECK = [==[{self.capped(checks, 'wrap /dev/null x')}]==],\n"
            "  INSTALL = function() end } }\n",
        )
        w = self.write_spec("w.lua", self.wrap_spec())
        m = self.manifest(("local.u@v1", u), ("local.w@v1", w), setup=["main"])
        m.write_text(m.read_text("utf-8") + 'COMMANDS = { cmd = { "{{uown}}", "/dev/null" } }\n',
                     encoding="utf-8")
        env = {**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)}
        self.assertEqual(0, self.run_envy("install", "--sync-only", "--manifest", m,
                                          env=env).returncode)
        env = self.linked(env, "wrap", "cmd")
        for argv, ran in ((["envy-bin/envy", "install"], 6), (["wrap", "/dev/null"], 6),
                          (["cmd"], 6)):
            with self.subTest(argv=argv):
                r = test_config.run(argv, capture_output=True, text=True, env=env,
                                    cwd=self.work, timeout=TIMEOUT)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertIn("CHECK is still not satisfied", r.stderr)
                self.assertEqual(ran, len(checks.read_text().splitlines()), "CHECKs run")
                checks.unlink()

    def printer(self, name: str, tool: str, *lines: str) -> Path:
        """local.<name>@v1: installs `tool`, a script that prints "pinned"."""
        return self.write_spec(
            f"{name}.lua",
            f'IDENTITY = "local.{name}@v1"\nFETCH = function() end\n'
            f"INSTALL = [==[printf '#!/bin/sh\\necho pinned\\n' >{tool}; chmod +x {tool}]==]\n"
            f'PRODUCTS = {{ {tool} = "{tool}" }}\n' + "".join(lines),
        )

    def install_beside(self, manifest: Path, host: str | None = "zz"):
        """Installs with a host tool `host` on PATH, and scripts that find this cache."""
        env = self.host_tool(host) if host else test_config.get_test_env()
        return self.install(manifest, env={**env, "ENVY_CACHE_ROOT": str(self.cache_root)},
                            timeout=TIMEOUT)

    def ran(self, manifest: Path, host: str | None = "zz") -> str:
        """Installs in a project with nothing done yet; what the `out` a pair wrote holds."""
        for name in ("out", "done"):
            (self.work / name).unlink(missing_ok=True)
        r = self.install_beside(manifest, host)
        self.assertEqual(0, r.returncode, r.stderr)
        return (self.work / "out").read_text()

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_pair_runs_its_packages_own_product(self):
        """bin/zz is this package's `zz` under its own pair -- never the host's, which would
        differ silently, nor the pair again, which would wait on itself."""
        for install in ("touch done; envy-bin/zz >out", "envy-bin/zz >out; touch done",
                        "envy-bin/envy bin --product zz >out; touch done"):
            with self.subTest(install=install):
                p = self.printer("p", "zz", 'SETUP = { main = { CHECK = "test -e done",'
                                            f" INSTALL = [==[{install}]==] }} }}\n")
                m = self.manifest(("local.p@v1", p), setup=["main"])
                self.assertEqual("pinned\n", self.ran(m))
                self.assertEqual("pinned\n", self.ran(m, host=None))

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_pair_runs_a_tool_that_runs_its_packages_product(self):
        """`lint` finds `zz` by name in the activation it runs in: still the project's."""
        p = self.printer("p", "zz", 'SETUP = { main = { CHECK = "test -e done",'
                                    ' INSTALL = "touch done; envy-bin/lint >out" } }\n')
        lint = self.write_spec(
            "lint.lua",
            'IDENTITY = "local.lint@v1"\nFETCH = function() end\n'
            'DEPENDENCIES = { { product = "zz" } }\n'
            "INSTALL = [==[printf '#!/bin/sh\\nexec zz\\n' >lint; chmod +x lint]==]\n"
            'PRODUCTS = { lint = "lint" }\n',
        )
        m = self.manifest(("local.p@v1", p, ["main"]), ("local.lint@v1", lint))
        (self.work / "done").touch()
        self.assertEqual(0, self.install_beside(m).returncode)
        self.assertEqual("pinned\n", self.ran(m))

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_manifest_that_runs_its_own_tool_is_told(self):
        """bin/zz loads the manifest, which runs bin/zz, which no graph can answer yet: that
        one is the host's, and says so, or fails."""
        m = self.manifest(("local.z@v1", self.printer("z", "zz")))
        self.assertEqual(0, self.install_beside(m).returncode)
        err = self.work / "err"
        m.write_text(m.read_text("utf-8") + "envy.run([==["
                     f"{self.work}/envy-bin/zz {self.work}/out 2>>{err}]==])\n", encoding="utf-8")
        for host in (None, "zz"):
            with self.subTest(host=host):
                r = self.install_beside(m, host)
                self.assertEqual(host is not None, r.returncode == 0, r.stderr)
                self.assertIn("the project's 'zz' cannot run until what started this call is "
                              "done", err.read_text("utf-8"))
                err.unlink()

    SHELL_FROM_P = ('DEFAULT_SHELL = { DEPENDS = { "local.p@v1" },\n'
                    "  SHELL = function() return ENVY_SHELL.BASH end }\n")

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_the_shells_dependency_runs_the_projects_tools(self):
        """What supplies the shell runs before anything else, yet `zz` needs none of it."""
        z = self.printer("z", "zz")
        for verb in ('SETUP = { main = { CHECK = "test -e done",'
                     ' INSTALL = "envy-bin/zz >out; touch done" } }\n',
                     "BUILD = function()\n"
                     '  envy.run(envy.PROJECT_ROOT .. "/envy-bin/zz >" .. envy.PROJECT_ROOT .. "/out")\n'
                     "end\n" + NOTHING_TO_INSTALL):
            with self.subTest(verb=verb):
                pair = "SETUP" in verb
                p = self.write_spec("p.lua", 'IDENTITY = "local.p@v1"\n' + verb + (
                    "USER_MANAGED = true\n" if pair else "FETCH = function() end\n"))
                self.install_ok(self.manifest(("local.z@v1", z)))
                m = self.manifest(("local.z@v1", z),
                                  ("local.p@v1", p, ["main"] if pair else None),
                                  header=self.SHELL_FROM_P)
                self.assertEqual("pinned\n", self.ran(m))

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_tool_that_needs_the_shell_cannot_supply_it(self):
        """`zz` is not built yet and its verbs need the shell, so what runs it: a cycle, which
        fails saying so instead of hanging or finding the host's."""
        z = self.printer("z", "zz")
        for verb, says in (
                ('SETUP = { main = { CHECK = "test -e done",'
                 ' INSTALL = "envy-bin/zz >out && touch done" } }\nUSER_MANAGED = true\n',
                 "a SETUP pair of local.p@v1 runs above this call, which would wait on it"),
                ("BUILD = function() envy.run(envy.PROJECT_ROOT .. '/envy-bin/zz') end\n"
                 "FETCH = function() end\n" + NOTHING_TO_INSTALL,
                 "local.p@v1 is being built above this call, which would wait on it")):
            with self.subTest(says=says):
                p = self.write_spec("p.lua", 'IDENTITY = "local.p@v1"\n' + verb)
                m = self.manifest(("local.z@v1", z),
                                  ("local.p@v1", p, ["main"] if "SETUP" in verb else None),
                                  header=self.SHELL_FROM_P)
                r = self.install_beside(m)
                self.assertNotEqual(0, r.returncode)
                self.assertIn(says, r.stderr)

    def siblings(self, a: str, b: str) -> Path:
        """A manifest with pairs `a` and `b` of local.u@v1, whose `uown` `wrap` runs."""
        u = self.write_spec(
            "u.lua",
            'IDENTITY = "local.u@v1"\nUSER_MANAGED = true\n'
            'PRODUCTS = { uown = "/bin/echo" }\n'
            f"SETUP = {{ a = {{ {a} }}, b = {{ {b} }} }}\n",
        )
        w = self.write_spec("w.lua", self.wrap_spec())
        return self.manifest(("local.u@v1", u, ["a", "b"]), ("local.w@v1", w))

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_pair_may_run_a_tool_that_needs_its_sibling(self):
        """`wrap` needs every pair of u. The one above it is satisfied; the other runs, or is
        waited for, as it would be from anywhere else."""
        a = 'CHECK = "test -e done", INSTALL = "touch done; envy-bin/wrap hi >out"'
        for b in ('CHECK = "false", INSTALL = "echo b >>runs"',
                  'CHECK = "test -e b", INSTALL = "sleep 1; echo b >>runs; touch b"'):
            for order in ("", 'DEPENDS = { "b" }, '):
                with self.subTest(b=b, order=order):
                    for name in ("runs", "b"):
                        (self.work / name).unlink(missing_ok=True)
                    self.assertEqual("hi\n", self.ran(self.siblings(order + a, b)))
                    self.assertEqual(2 if "false" in b else 1,
                                     len((self.work / "runs").read_text().splitlines()))

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_sibling_pairs_that_need_themselves_fail(self):
        """Each runs `wrap` before its own CHECK passes, so `wrap` would wait on both: each
        on its caller, and on the other, whose `wrap` waits on it."""
        def pair(name: str) -> str:  # each starts `wrap` once both hold their locks
            other = "b" if name == "a" else "a"
            return (f'CHECK = "test -e {name}.done", INSTALL = "touch {name}.up; '
                    f"for i in $(seq 100); do test -e {other}.up && break; sleep 0.1; done; "
                    f'envy-bin/wrap hi && touch {name}.done"')
        r = self.install_beside(self.siblings(pair("a"), pair("b")))
        self.assertNotEqual(0, r.returncode)
        for name in ("a", "b"):
            self.assertIn(f"SETUP.{name}: a SETUP pair of local.u@v1 runs above this call",
                          r.stderr)

    @unittest.skipIf(WINDOWS, "POSIX symlinks")
    def test_a_manifest_may_run_a_linked_tool_by_name(self):
        """envy.run at manifest scope, as a pair's CHECK: the nested load ends there."""
        runs = self.work / "runs"
        u = self.user_spec("u", '{ uown = "uown" }')
        m = self.manifest(("local.u@v1", u))
        env = {**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)}
        self.assertEqual(0, self.install(m, env=env, timeout=TIMEOUT).returncode)
        text = self.capped(runs, "uown /dev/null ver")
        m.write_text(m.read_text("utf-8") + f"envy.run([==[{text}]==])\n", encoding="utf-8")
        r = self.install(m, env=self.linked(env, "uown"), timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(2, len(runs.read_text().splitlines()), "manifest loads")

    @unittest.skipIf(WINDOWS, "POSIX symlinks")
    def test_a_spec_fetch_may_run_a_linked_tool_by_name(self):
        """The script would resolve the graph, so wait on the very spec being fetched."""
        u = self.user_spec("u", '{ uown = "uown" }')
        env = {**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)}
        self.assertEqual(0, self.install(self.manifest(("local.u@v1", u)), env=env,
                                         timeout=TIMEOUT).returncode)
        out = self.work / "out.json"
        parent = self.write_spec(
            "parent.lua",
            'IDENTITY = "local.parent@v1"\nUSER_MANAGED = true\n'
            'DEPENDENCIES = { { spec = "gen.thing@v1", source = {\n'
            "  fetch = function(tmp_dir)\n"
            f'    envy.run("uown {out.as_posix()} ver")\n'
            '    local f = io.open(tmp_dir .. "/spec.lua", "w")\n'
            "    f:write('IDENTITY = \"gen.thing@v1\"\\nUSER_MANAGED = true\\n' ..\n"
            "            'SETUP = { m = { CHECK = function() return true end, ' ..\n"
            "            'INSTALL = function() end } }\\n')\n"
            "    f:close()\n"
            '    envy.commit_fetch("spec.lua")\n'
            "  end } } }\n"
            "SETUP = { m = { CHECK = function() return true end, INSTALL = function() end } }\n",
        )
        m = self.manifest(("local.u@v1", u), ("local.parent@v1", parent))
        r = self.install(m, env=self.linked(env, "uown"), timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["ver"], json.loads(out.read_text("utf-8")))

    @unittest.skipIf(WINDOWS, "POSIX shell text")
    def test_a_manifest_may_run_a_products_tool_by_name(self):
        """As a CHECK may: envy.run at manifest scope finds the host's, not bin/uown."""
        runs, out = self.work / "runs", self.work / "out.json"
        u = self.user_spec("u", '{ uown = "uown" }')
        text = self.capped(runs, "uown /dev/null ver")
        m = self.manifest(("local.u@v1", u), header=f"envy.run([==[{text}]==])\n")
        env = {**self.host_tool("uown"), "ENVY_CACHE_ROOT": str(self.cache_root)}
        self.assertEqual(0, self.install(m, env=env, timeout=TIMEOUT).returncode)
        runs.unlink()
        r = self.run_envy("run", "uown", out, "all", cwd=self.work, env=env, timeout=TIMEOUT)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["all"], json.loads(out.read_text("utf-8")))
        self.assertEqual(1, len(runs.read_text().splitlines()), "manifest loads")

    def test_manifest_flag_names_another_project(self):
        """`--manifest` names another project, whose tool runs instead; its own phases see
        their own ENVY_PHASE, none of this one's."""
        seen = self.work / "other.json"
        oth = self.write_spec(
            "oth.lua",
            'IDENTITY = "local.oth@v1"\nFETCH = function() end\n'
            f"BUILD = [==[{self.probe(seen)}]==]\n{NOTHING_TO_INSTALL}"
            f'PRODUCTS = {{ oz = {{ command = {{ "{PY.as_posix()}" }} }} }}\n',
        )
        other = test_config.write_spec_manifest(self.make_temp_dir("other"),
                                                [("local.oth@v1", oth)])
        c = self.consumer(f'BUILD = "envy bin oz --manifest {other.as_posix()} '
                          f'-- {self.rec_py.as_posix()} out.json m"\n')
        m = self.manifest(("local.c@v1", c))
        self.assertEqual(["m"], self.recorded(m))
        phase = json.loads(self.probed(seen)[1])
        self.assertTrue(os.path.samefile(other, phase["manifest"]), phase)

    def test_path_outside_the_safe_set_is_refused(self):
        self.cache_root = self.make_temp_dir("cache") / "with space"
        c = self.consumer('BUILD = "{{py}} {{rec.py}} out.json"\n',
                          deps='{ product = "py" }, { product = "rec.py" }')
        self.fails(self.manifest(("local.c@v1", c)), "with space",
                   "under a cache root", "ENVY_CACHE_ROOT")

    def test_envy_run_without_a_package_refuses_placeholders(self):
        err = self.lua_error('envy.run("echo {{rec}}")')
        self.assertIn("'{{rec}}' names a product, but no package's phase runs this", err)

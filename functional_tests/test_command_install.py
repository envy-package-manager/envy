"""A COMMANDS install pass: once per call chain, and never skipped for a sibling.

A command's `install` runs `envy install` first unless a pass above this call covered it
from the same manifest files and the same cache. Two runs at once both get the install:
the second waits for the first, as `envy install` does. Only an install of this manifest
above the call -- a SETUP pair's command is its child -- is never waited on.
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

from . import test_config, test_setup
from .test_product_run import BINARY_NAME, PINNED_VERSION, WINDOWS, _ProductRunBase

# The tool: whether the flag only an install writes exists, and the marker it inherited.
_PROBE_PY = """import json, os, sys
print(json.dumps({"flag": os.path.exists(sys.argv[1]),
                  "marker": os.environ.get("ENVY_RUN_INSTALLED")}))
"""

# Runs argv with a deadline; appends how it went to `out`.
_RECORD_PY = """import json, subprocess, sys
out, argv = sys.argv[1], sys.argv[2:]
try:
    r = subprocess.run(argv, capture_output=True, text=True, timeout=20)
    rec = {"rc": r.returncode, "stderr": r.stderr}
except subprocess.TimeoutExpired:
    rec = {"rc": None, "stderr": "timed out"}
with open(out, "a", encoding="utf-8") as f:
    f.write(json.dumps(rec) + "\\n")
"""

# The outer tool of a nested run: deletes the flag only a pass restores, runs argv, and
# reports how that went and whether the flag came back.
_NEST_PY = """import json, os, subprocess, sys
flag, argv = sys.argv[1], sys.argv[2:]
os.remove(flag)
r = subprocess.run(argv, capture_output=True, text=True)
print(json.dumps({"rc": r.returncode, "stdout": r.stdout, "stderr": r.stderr,
                  "flag": os.path.exists(flag)}))
"""

WAITING = "install: waiting for another envy installing"


def shell_call(args: list) -> str:
    """`args` as one call in the host's default shell: PowerShell calls a quoted program
    through `&`."""
    if WINDOWS:
        return "& " + " ".join(f'"{a}"' for a in args)
    return " ".join(f"'{a}'" for a in args)


def other_spelling(path: Path) -> Path:
    """`path` spelled another way: case swapped on Windows, whose `absolute` keeps case;
    through `tools/..` elsewhere, which POSIX `absolute` keeps (Windows' collapses it)."""
    if WINDOWS:
        return Path(str(path).swapcase())
    return path.parent / "tools" / ".." / path.name


class TestCommandInstall(_ProductRunBase):
    await_condition = test_setup.TestSetupPairs.await_condition

    def setUp(self) -> None:
        super().setUp()
        self.flag = self.tree / "flag"
        self.started = self.tree / "started"
        self.probe = self.tree / "probe.py"
        self.probe.write_text(_PROBE_PY, encoding="utf-8")
        self.nest = self.tree / "nest.py"
        self.nest.write_text(_NEST_PY, encoding="utf-8")

    def probe_spec(self) -> str:
        """local.probe: `probe`, which reports the flag; its closure never writes it."""
        py = self.lua_path(Path(sys.executable))
        return self.user_spec("local.probe@r1",
                              f'{{ probe = {{ command = {{ "{py}", '
                              f'"{self.lua_path(self.probe)}", '
                              f'"{self.lua_path(self.flag)}" }} }} }}')

    def pair_spec(self, identity: str, flag: Path, check_runs: str = "",
                  install_runs: str = "", release: Path | None = None) -> str:
        """A user-managed package nothing runs, whose pair wants `flag`: INSTALL marks
        `started`, runs `install_runs`, waits for `release`, then writes the flag. Only an
        install restores it."""
        f, s = self.lua_path(flag), self.lua_path(self.started)
        wait = ""
        if release:
            cmd = test_setup.TestSetupPairs.wait_for_file_cmd(release)
            wait = f"envy.run([[{cmd}]], {{ quiet = true }}) "
        return (f'IDENTITY = "{identity}"\nUSER_MANAGED = true\n'
                "SETUP = { main = {\n"
                f"  CHECK = function() {check_runs}"
                f'local h = io.open("{f}") if h then h:close() end return h ~= nil end,\n'
                f'  INSTALL = function() local s = io.open("{s}", "w") s:close() '
                f"{install_runs}{wait}"
                f'local h = io.open("{f}", "w") h:write("x") h:close() end }} }}\n')

    def slow_spec(self, **kw) -> str:
        """local.slow: the pair that keeps the flag."""
        return self.pair_spec("local.slow@r1", self.flag, **kw)

    PACKAGES = ['{ spec = "local.probe@r1", source = "probe.lua" }',
                '{ spec = "local.slow@r1", source = "slow.lua", setup = { "main" } }']

    def slow_project(self, commands: str = "probe = { install = true }",
                     name: str = "slow", specs: dict[str, str] | None = None,
                     packages: list[str] | None = None, **kw) -> Path:
        proj = self.project(name, {"probe.lua": self.probe_spec(),
                                   "slow.lua": self.slow_spec(**kw), **(specs or {})},
                            self.PACKAGES + (packages or []))
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"COMMANDS = {{ {commands} }}\n")
        self.sync(proj)
        return proj

    def sync(self, proj: Path) -> None:
        r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)

    def probe_run(self, proj: Path, env: dict[str, str] | None = None) -> dict:
        return self.tool(proj, name="probe", env=env)

    def nested(self, proj: Path) -> dict:
        """Run `outer`, whose tool is _NEST_PY; return what its inner probe printed."""
        out = self.tool(proj, name="outer")
        self.assertEqual(0, out["rc"], out["stderr"])
        return json.loads(out["stdout"])

    def nest_argv(self, *argv) -> str:
        """A COMMANDS list running _NEST_PY over the flag, then `argv`."""
        return ", ".join(f'"{self.lua_path(Path(a))}"' if isinstance(a, Path) else f'"{a}"'
                         for a in (Path(sys.executable), self.nest, self.flag, *argv))

    # -- one install at a time ------------------------------------------------

    def test_every_install_of_a_manifest_waits_for_the_one_under_way(self):
        """A second command's pass, an install under another manifest's, and one naming the
        manifest another way all wait on its install lock, not on the pair's."""
        release = self.tree / "release"
        proj = self.slow_project(release=release)
        manifest = proj / "envy.lua"
        envy = [str(self.envy), "--cache-root", str(self.cache_root), "install", "--manifest"]
        waiters = {
            "a second run": ([str(self.wrapper(proj, "probe"))], self.env),
            "under another install": ([*envy, str(manifest)],
                                      {**self.env,
                                       "ENVY_INSTALLING": '["/elsewhere/envy.lua"]'}),
            "spelled another way": ([*envy, str(other_spelling(manifest))], self.env),
        }
        first_err = self.tree / "first.err"
        with open(first_err, "w", encoding="utf-8") as err:
            first = test_config.popen([str(self.wrapper(proj, "probe"))], env=self.env,
                                      cwd=self.tree, stdout=subprocess.PIPE, stderr=err)
        started = []
        try:
            self.await_condition(self.started.exists, first, "the first run never installed")
            for label, (argv, env) in waiters.items():
                err_path = self.tree / f"{label.replace(' ', '-')}.err"
                with open(err_path, "w", encoding="utf-8") as err:
                    p = test_config.popen(argv, env=env, cwd=self.tree,
                                          stdout=subprocess.PIPE, stderr=err)
                started.append((label, p, err_path))
                # Either lock's row: the pair's means it took another install lock.
                said = lambda: err_path.read_text(encoding="utf-8", errors="replace")
                self.await_condition(lambda: WAITING in said() or "to release" in said(),
                                     p, f"{label}: never waited")
                self.assertIn(WAITING, said(), label)
        finally:
            release.write_text("go", encoding="utf-8")
            out, _ = first.communicate(timeout=120)
            outs = {label: (p, p.communicate(timeout=120)[0], e) for label, p, e in started}
        self.assertEqual(0, first.returncode, first_err.read_text(encoding="utf-8"))
        self.assertTrue(json.loads(out)["flag"])
        for label, (p, stdout, err_path) in outs.items():
            self.assertEqual(0, p.returncode, f"{label}: {err_path.read_text()}")
        self.assertTrue(json.loads(outs["a second run"][1])["flag"],
                        "the second run ran its tool before the install finished")

    def test_an_install_inside_its_own_install_fails_rather_than_waits(self):
        record = self.tree / "record.py"
        record.write_text(_RECORD_PY, encoding="utf-8")
        out = self.tree / "inner.jsonl"
        cmd = shell_call([sys.executable, record, out, self.envy, "--cache-root",
                          self.cache_root, "install", "--manifest",
                          self.tree / "slow" / "envy.lua"])
        proj = self.slow_project(check_runs=f"envy.run([[{cmd}]], {{ quiet = true }}) ")
        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=self.env,
                          timeout=120)
        self.assertEqual(0, r.returncode, r.stderr)
        inner = [json.loads(line) for line in out.read_text(encoding="utf-8").splitlines()]
        self.assertTrue(inner)
        for rec in inner:
            self.assertEqual(1, rec["rc"], rec["stderr"])
            self.assertIn("is installing above this call, which would wait on it",
                          rec["stderr"])

    def test_installs_nest_across_manifests_without_waiting_on_their_own(self):
        """A's pair installs B, whose pair installs A: that one fails at once. Waiting on
        A's lock, which its own ancestor holds, would never end."""
        record = self.tree / "record.py"
        record.write_text(_RECORD_PY, encoding="utf-8")
        out = self.tree / "inner.jsonl"
        a, b = self.tree / "a" / "envy.lua", self.tree / "b" / "envy.lua"
        envy = [self.envy, "--cache-root", self.cache_root, "install", "--manifest"]
        flag_a, flag_b = self.tree / "flag-a", self.tree / "flag-b"
        run = lambda argv: f"envy.run([[{shell_call(argv)}]], {{ quiet = true }}) "
        self.project("b", {"b.lua": self.pair_spec(
            "local.b@r1", flag_b, install_runs=run([sys.executable, record, out, *envy, a]))},
            ['{ spec = "local.b@r1", source = "b.lua", setup = { "main" } }'])
        self.project("a", {"a.lua": self.pair_spec("local.a@r1", flag_a,
                                                   install_runs=run([*envy, b]))},
                     ['{ spec = "local.a@r1", source = "a.lua", setup = { "main" } }'])
        r = self.run_envy("install", "--manifest", a, env=self.env, timeout=120)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(flag_a.exists() and flag_b.exists())
        [rec] = [json.loads(line) for line in out.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(1, rec["rc"], rec["stderr"])
        self.assertIn("is installing above this call, which would wait on it", rec["stderr"])

    def test_a_free_install_lock_is_taken_though_an_install_above_names_it(self):
        """ENVY_INSTALLING outlives its install in a shell a pair started: with the lock
        free, an install and a command's pass go ahead."""
        proj = self.slow_project()
        [key] = json.loads(self.probe_run(proj)["marker"])
        env = {**self.env, "ENVY_INSTALLING": json.dumps([key])}
        self.flag.unlink()
        r = self.run_envy("install", "--manifest", proj / "envy.lua", env=env)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(self.flag.exists())
        self.flag.unlink()
        self.assertTrue(self.probe_run(proj, env=env)["flag"], "the pass was skipped")

    # -- what a pass installs, and when again ----------------------------------

    def test_install_queries_install_those_alone(self):
        idle = self.tree / "idle-flag"
        proj = self.slow_project(
            'probe = { install = { "local.slow" } }',
            specs={"idle.lua": self.pair_spec("local.idle@r1", idle)},
            packages=['{ spec = "local.idle@r1", source = "idle.lua", setup = { "main" } }'])
        self.assertTrue(self.probe_run(proj)["flag"])
        self.assertFalse(idle.exists(), "the pass installed past its queries")

    def test_a_nested_pass_adds_its_queries_to_the_outer_ones(self):
        idle = self.tree / "idle-flag"
        probe = self.wrapper(self.tree / "nested", "probe")
        proj = self.slow_project(
            f'outer = {{ run = {{ {self.nest_argv(probe)} }}, install = {{ "local.slow" }} }},\n'
            'probe = { install = { "local.idle" } }', name="nested",
            specs={"idle.lua": self.pair_spec("local.idle@r1", idle)},
            packages=['{ spec = "local.idle@r1", source = "idle.lua", setup = { "main" } }'])
        seen = self.nested(proj)
        self.assertFalse(seen["flag"], "the inner pass installed local.slow again")
        self.assertTrue(idle.exists(), "the inner pass skipped local.idle")
        [entry] = json.loads(seen["marker"]).values()
        self.assertEqual(["local.slow", "local.idle"], entry["installed"])

    def test_a_marker_holds_for_any_spelling_of_its_manifest(self):
        proj = self.tree / "spelled"
        spelled = other_spelling(proj / "envy.lua")
        inner = self.nest_argv(self.launcher(proj), "bin", "--manifest", spelled, "probe")
        self.slow_project(f"outer = {{ run = {{ {inner} }}, install = true }},\n"
                          "probe = { install = true }", name="spelled")
        self.assertFalse(self.nested(proj)["flag"],
                         f"{spelled} installed again under {proj / 'envy.lua'}'s marker")

    def test_a_subproject_edit_installs_again(self):
        proj = self.project("subs", {}, [])
        sub = proj / "sub"
        sub.mkdir()
        header = "".join((proj / "envy.lua").read_text(encoding="utf-8")
                         .splitlines(keepends=True)[:4])
        (sub / "probe.lua").write_text(self.probe_spec(), encoding="utf-8")
        (sub / "slow.lua").write_text(self.slow_spec(), encoding="utf-8")
        (sub / "envy.lua").write_text(
            header + "PACKAGES = {\n" + "".join(f"  {p},\n" for p in self.PACKAGES) + "}\n",
            encoding="utf-8")
        (proj / "envy.lua").write_text(
            header + 'local sub = envy.subproject("sub")\nPACKAGES = sub.PACKAGES\n'
                     "COMMANDS = { probe = { install = true } }\n", encoding="utf-8")
        self.sync(proj)
        marker = self.probe_run(proj)["marker"]
        self.assertTrue(self.flag.exists())

        self.flag.unlink()
        self.probe_run(proj, env={**self.env, "ENVY_RUN_INSTALLED": marker})
        self.assertFalse(self.flag.exists(), "a current marker still installed")

        with open(sub / "envy.lua", "a", encoding="utf-8") as f:
            f.write("-- pulled\n")
        self.probe_run(proj, env={**self.env, "ENVY_RUN_INSTALLED": marker})
        self.assertTrue(self.flag.exists(), "a subproject edit skipped the install")

    def test_another_cache_installs_again(self):
        proj = self.slow_project()
        marker = self.probe_run(proj)["marker"]
        self.flag.unlink()

        other = self.make_temp_dir("other-cache")
        cached = other / "envy" / PINNED_VERSION / BINARY_NAME
        cached.parent.mkdir(parents=True)
        shutil.copy2(self.envy, cached)
        self.probe_run(proj, env={**self.env, "ENVY_CACHE_ROOT": str(other),
                                  "ENVY_RUN_INSTALLED": marker})
        self.assertTrue(self.flag.exists(), "a marker from another cache skipped the install")

    def test_markers_nested_past_reason_are_ignored(self):
        # picojson recurses per level: such a value once overflowed envy's stack.
        proj = self.slow_project()
        deep = {"ENVY_RUN_COMMANDS": "[" * 20000, "ENVY_RUN_INSTALLED": '{"a":' * 20000,
                "ENVY_PHASE": "[" * 20000}
        self.assertTrue(self.probe_run(proj, env={**self.env, **deep})["flag"])

    # -- a pass is `envy install`, run for a tool ------------------------------

    def test_a_pass_reads_the_env_envy_install_would(self):
        proj = self.slow_project()
        r = self.run_envy("bin", "--manifest", proj / "envy.lua", "probe", cwd=self.tree,
                          env={**self.env, "ENVY_IGNORE_DEPOT": "bogus"})
        self.assertNotEqual(0, r.returncode)
        self.assertIn('COMMANDS["probe"]: cannot install before it:', r.stderr)
        self.assertFalse(self.flag.exists())

    def test_a_failed_pass_runs_no_tool(self):
        proj = self.slow_project(install_runs='error("boom-in-pass") ')
        r = self.call([self.wrapper(proj, "probe")])
        self.assertNotEqual(0, r.returncode)
        self.assertIn("boom-in-pass", r.stderr)
        self.assertEqual("", r.stdout)

    def test_a_pass_of_cache_hits_stays_off_the_tools_stderr_and_the_shells(self):
        """Hits log at DEBUG, and only work re-activates the project's shells: a pass is
        no `envy install` typed at a prompt."""
        proj = self.slow_project(specs={"t.lua": self.tool_spec("local.t@r1", "T")},
                                 packages=['{ spec = "local.t@r1", source = "t.lua" }'])
        self.install(proj)
        [genfile] = (self.cache_root / "activate").iterdir()
        generation = genfile.read_bytes()
        r = self.call([self.wrapper(proj, "probe")])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertNotIn("cache hit", r.stderr)
        self.assertEqual(generation, genfile.read_bytes(), "a pass of hits re-activated")
        self.assertIn("cache hit", self.run_envy("install", "--manifest", proj / "envy.lua",
                                                 env=self.env).stderr)
        self.assertNotEqual(generation, genfile.read_bytes())

    # -- what a whole install checks ------------------------------------------

    def undeployed(self, name: str, specs: dict[str, str], packages: list[str],
                   commands: str) -> Path:
        """A project without `@envy deploy`, whose COMMANDS are `commands`."""
        proj = self.project(name, specs, packages)
        text = (proj / "envy.lua").read_text(encoding="utf-8")
        self.assertIn('-- @envy deploy "true"\n', text)
        (proj / "envy.lua").write_text(
            text.replace('-- @envy deploy "true"\n', "") + f"COMMANDS = {{ {commands} }}\n",
            encoding="utf-8")
        return proj

    def test_a_whole_install_checks_commands_against_every_platforms_products(self):
        """Deployed or not: a product only another OS's package provides is provided."""
        non_host = "linux" if WINDOWS else "windows"
        proj = self.undeployed(
            "undeployed",
            {"t.lua": self.tool_spec("local.t@r1", "T"),
             "o.lua": self.user_spec("local.o@r1", '{ other = "x" }')},
            ['{ spec = "local.t@r1", source = "t.lua" }',
             f'{{ spec = "local.o@r1", source = "o.lua", platforms = {{ "{non_host}" }} }}'],
            'a = { "{{tool}}" }, b = { "{{other}}" }')
        for flags in (("--sync-only",), ()):
            with self.subTest(flags=flags):
                r = self.run_envy("install", *flags, "--manifest", proj / "envy.lua",
                                  env=self.env)
                self.assertEqual(0, r.returncode, r.stderr)

    def test_an_install_of_nothing_checks_commands_and_one_of_queries_does_not(self):
        bad = 'x = { "{{nope}}" }'
        empty = self.undeployed("empty", {}, [], bad)
        r = self.run_envy("install", "--manifest", empty / "envy.lua", env=self.env)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("runs '{{nope}}', which no package provides", r.stderr)

        proj = self.undeployed("queried", {"t.lua": self.tool_spec("local.t@r1", "T")},
                               ['{ spec = "local.t@r1", source = "t.lua" }'], bad)
        r = self.run_envy("install", "local.t", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(self.pkg_complete("local.t@r1"))

    def test_a_pass_reports_no_unused_package_state(self):
        proj = self.slow_project()
        (proj / ".envy" / "state" / "local.gone").mkdir(parents=True)
        r = self.run_envy("install", cwd=proj, env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIn("Unused package state: local.gone", r.stderr)
        r = self.call([self.wrapper(proj, "probe")])
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertNotIn("Unused package state", r.stderr)


if __name__ == "__main__":
    unittest.main()

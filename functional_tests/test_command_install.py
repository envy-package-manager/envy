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
import time
import unittest
from pathlib import Path

from . import test_config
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


class TestCommandInstall(_ProductRunBase):
    def setUp(self) -> None:
        super().setUp()
        self.flag = self.tree / "flag"
        self.started = self.tree / "started"
        self.probe = self.tree / "probe.py"
        self.probe.write_text(_PROBE_PY, encoding="utf-8")

    def probe_spec(self) -> str:
        """local.probe: `probe`, which reports the flag; its closure never writes it."""
        py = self.lua_path(Path(sys.executable))
        return self.user_spec("local.probe@r1",
                              f'{{ probe = {{ command = {{ "{py}", '
                              f'"{self.lua_path(self.probe)}", '
                              f'"{self.lua_path(self.flag)}" }} }} }}')

    def slow_spec(self, seconds: float = 0, check_runs: str = "") -> str:
        """local.slow, which nothing runs: its INSTALL marks `started`, spins, writes the
        flag. Only a whole install restores it."""
        f, s = self.lua_path(self.flag), self.lua_path(self.started)
        spin = (f"local t = os.clock() while os.clock() - t < {seconds} do end "
                if seconds else "")
        return ('IDENTITY = "local.slow@r1"\nUSER_MANAGED = true\n'
                "SETUP = { main = {\n"
                f"  CHECK = function() {check_runs}"
                f'local h = io.open("{f}") if h then h:close() end return h ~= nil end,\n'
                f'  INSTALL = function() local s = io.open("{s}", "w") s:close() {spin}'
                f'local h = io.open("{f}", "w") h:write("x") h:close() end }} }}\n')

    PACKAGES = ['{ spec = "local.probe@r1", source = "probe.lua" }',
                '{ spec = "local.slow@r1", source = "slow.lua", setup = { "main" } }']

    def slow_project(self, **kw) -> Path:
        proj = self.project("slow", {"probe.lua": self.probe_spec(),
                                     "slow.lua": self.slow_spec(**kw)}, self.PACKAGES)
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write("COMMANDS = { probe = { install = true } }\n")
        self.sync(proj)
        return proj

    def sync(self, proj: Path) -> None:
        r = self.run_envy("install", "--sync-only", "--manifest", proj / "envy.lua",
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)

    def probe_run(self, proj: Path, env: dict[str, str] | None = None) -> dict:
        return self.tool(proj, name="probe", env=env)

    def test_a_second_run_waits_for_the_first_ones_install(self):
        proj = self.slow_project(seconds=3)
        exe = [str(self.wrapper(proj, "probe"))]
        first = subprocess.Popen(exe, env=self.env, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, text=True)
        try:
            for _ in range(600):
                if self.started.exists() or first.poll() is not None:
                    break
                time.sleep(0.05)
            self.assertTrue(self.started.exists(), "the first run never installed")
            second = test_config.run(exe, env=self.env, capture_output=True, text=True,
                                     timeout=90)
        finally:
            out, err = first.communicate(timeout=90)
        self.assertEqual(0, first.returncode, err)
        self.assertTrue(json.loads(out)["flag"])
        self.assertEqual(0, second.returncode, second.stderr)
        self.assertTrue(json.loads(second.stdout)["flag"],
                        "the second run ran its tool before the install finished")
        self.assertIn("install: waiting for another envy installing", second.stderr)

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

    def test_an_install_inside_its_own_install_fails_rather_than_waits(self):
        record = self.tree / "record.py"
        record.write_text(_RECORD_PY, encoding="utf-8")
        out = self.tree / "inner.jsonl"
        args = [sys.executable, record, out, self.envy, "--cache-root", self.cache_root,
                "install", "--manifest", self.tree / "slow" / "envy.lua"]
        # PowerShell, Windows' default shell, calls a quoted program through `&`.
        cmd = ("& " if WINDOWS else "") + " ".join(
            f'"{a}"' if WINDOWS else f"'{a}'" for a in args)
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


if __name__ == "__main__":
    unittest.main()

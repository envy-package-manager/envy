"""An entry reaches the disk before `envy-complete` or `envy-fetch-imported` vouches for it.

A power loss can't be staged here, so the trace stands in: every entry a run completes was
flushed first. A complete entry is never checked again, so one with bytes missing stays.
"""

import hashlib
import stat
import sys
import tarfile
import unittest
from concurrent.futures import ThreadPoolExecutor

from . import test_config
from .env import EnvyTestCase

_SPEC = """IDENTITY = "{identity}"
FETCH = {{ source = "{source}", sha256 = "{sha256}" }}
INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.copy(stage_dir, install_dir)
  local tool = install_dir .. "/bin/deep/tool.sh"
  envy.run(envy.PLATFORM == "windows" and "Set-ItemProperty '" .. tool .. "' IsReadOnly $true"
           or "chmod 444 '" .. tool .. "'")  -- which Windows opens for no write, a flush's too
end
"""


class TestCacheFlush(EnvyTestCase):
    def test_every_entry_is_flushed_before_it_is_complete(self):
        payload = self.work / "tool.sh"
        payload.write_text("#!/bin/sh\n", encoding="utf-8")
        served = self.make_temp_dir("serve")
        with tarfile.open(served / "tool.tar.gz", "w:gz") as tf:
            tf.add(payload, arcname="bin/deep/tool.sh")
        url = self.serve_directory(served)
        spec = _SPEC.format(
            identity="test.flushed@v1", source=f"{url}/tool.tar.gz",
            sha256=hashlib.sha256((served / "tool.tar.gz").read_bytes()).hexdigest())
        (served / "flushed.lua").write_text(spec, encoding="utf-8")
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "test.flushed@v1", source = "{url}/flushed.lua" }} }}')

        run = self.install(manifest)

        self.assertEqual(0, run.returncode, run.stderr)
        flushed = {e.raw["entry_dir"]: e.seq for e in run.events("cache_entry_flushed")}
        done = [e for e in run.events("cache_entry_finalized")
                if e.raw["disposition"] == "completed"]
        self.assertEqual(2, len(done), "the spec's entry and the package's")
        for entry in done:
            self.assertIn(entry.raw["entry_dir"], flushed)
            self.assertLess(flushed[entry.raw["entry_dir"]], entry.seq)

        [entry] = self.pkg_entries("test.flushed@v1")
        [tool] = entry.rglob("tool.sh")
        self.assertFalse(tool.stat().st_mode & stat.S_IWUSR, "still read-only")

    def test_an_imported_fetch_is_flushed_before_its_marker_vouches_for_it(self):
        """The next install skips FETCH on its word, and checks no hash."""
        source = self.write_spec("input.txt", "what FETCH supplies\n")
        self.write_spec("input.lua", f"""IDENTITY = "local.input@v1"
FETCH = {{ source = "{self.lua_path(source)}" }}
INSTALL = function(install_dir, stage_dir, fetch_dir)
  envy.copy(fetch_dir .. "input.txt", install_dir .. "input.txt")
end
""")
        manifest = self.write_manifest(
            'PACKAGES = { { spec = "local.input@v1", source = "input.lua" } }')
        self.assertEqual(0, self.install(manifest).returncode)
        out = self.make_temp_dir("export")
        run = self.run_envy("export", "-o", out, "--manifest", manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        [archive] = out.glob("*.tar.zst")
        test_config.rmtree(self.cache_root / "packages")

        run = self.run_envy("import", archive)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("fetch-only import", run.stdout)
        [entry] = self.pkg_entries("local.input@v1")
        self.assertTrue((entry / "envy-fetch-imported").exists())
        [flushed] = run.events("cache_entry_flushed")
        self.assertEqual("local.input@v1", flushed.spec)
        [left] = run.events("cache_entry_finalized")
        self.assertEqual("kept_partial", left.raw["disposition"])
        self.assertLess(flushed.seq, left.seq)

    @unittest.skipUnless(sys.platform == "win32", "only there can a file be held")
    def test_scratch_that_is_held_open_is_not_flushed(self):
        """What can't be deleted is warned of; that it can't be opened either is no news."""
        import _winapi
        go, where = self.work / "go", self.work / "where"
        self.write_spec("held.lua", f"""IDENTITY = "local.held@v1"
FETCH = function() end
INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir)
  envy.write(install_dir .. "a.txt", "a")
  envy.write(tmp_dir .. "held.txt", "h")
  envy.write("{self.lua_path(where)}", tmp_dir .. "held.txt")
  envy.run([[{self.wait_for_file_cmd(go)}]])
end
""")

        def hold():
            self.await_condition(lambda: where.exists() and
                                 where.read_text().endswith("held.txt"), "INSTALL")
            held = _winapi.CreateFile(where.read_text(), _winapi.GENERIC_READ, 0, 0,
                                      _winapi.OPEN_EXISTING, 0, 0)
            self.addCleanup(_winapi.CloseHandle, held)
            go.touch()

        with ThreadPoolExecutor(1) as pool:
            holding = pool.submit(hold)
            run = self.install(self.write_manifest(
                'PACKAGES = { { spec = "local.held@v1", source = "held.lua" } }'))
            holding.result()
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("could not remove", run.stderr)
        self.assertTrue(self.pkg_complete("local.held@v1"))

    @unittest.skipIf(sys.platform == "win32", "POSIX modes")
    def test_what_cannot_be_flushed_file_by_file_still_installs(self):
        """Files their owner can't open, or too many: the volume is flushed instead."""
        self.write_spec("odd.lua", """IDENTITY = "local.odd@v1"
FETCH = function() end
INSTALL = "mkdir d && echo a > d/a && echo b > b && chmod 0 b && chmod 111 d"
""")
        self.write_spec("many.lua", """IDENTITY = "local.many@v1"
FETCH = function() end
INSTALL = "for i in $(seq 100); do echo $i > $i; done"
""")  # past what Linux flushes one by one
        run = self.install(self.write_manifest(
            'PACKAGES = { { spec = "local.odd@v1", source = "odd.lua" },'
            ' { spec = "local.many@v1", source = "many.lua" } }'))
        for path in self.cache_root.rglob("pkg/*"):
            self.addCleanup(path.chmod, 0o755)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"local.odd@v1", "local.many@v1"},
                         {e.spec for e in run.events("cache_entry_flushed")})


if __name__ == "__main__":
    unittest.main()

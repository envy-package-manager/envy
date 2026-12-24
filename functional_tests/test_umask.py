"""Whose umask decides a file's mode.

Modes are part of a payload, so a package's come out the same whoever builds it; every
file outside the cache is made under the umask of whoever ran envy.
"""

from __future__ import annotations

import io
import os
import stat
import sys
import tarfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import parse_export_line

# What a script or a tool sees under each: 027 and 077 lose what they take from readers.
SEEN = {0o000: 0o000, 0o002: 0o002, 0o007: 0o002, 0o022: 0o022, 0o027: 0o022, 0o077: 0o022}

# Everything that makes a file: an archive with and without entries for its directories, a
# loose download, a git checkout, each envy.* writer, Lua itself, and a script.
MAKER = '''IDENTITY = "local.maker@v1"
EXPORTABLE = true
FETCH = {{
  {{ source = "{archive}" }}, {{ source = "{loose}" }}, {{ source = "{repo}", ref = "main" }},
}}
STAGE = function(fetch_dir, stage_dir)
  envy.extract_all(fetch_dir, stage_dir)
end
BUILD = function(install_dir, stage_dir, fetch_dir)
  envy.write(stage_dir .. "/written", "w")
  envy.write(stage_dir .. "/deep/er/run.sh", "#!/bin/sh\\n", {{ executable = true }})
  envy.mkdir(stage_dir .. "/made/dir")
  envy.copy(fetch_dir .. "/loose.txt", stage_dir .. "/copied")
  local f = assert(io.open(stage_dir .. "/lua", "w")); f:write("l"); f:close()
  envy.run([[
    mkdir sub; echo s > sub/script; cp ../../fetch/loose.txt cp; umask > mask
    echo s > secret; chmod 600 secret; mkdir private; echo p > private/p; chmod 700 private
  ]])
  envy.run("echo i > asked", {{ interactive = true }})
end
'''


@unittest.skipIf(sys.platform == "win32", "POSIX modes")
class TestUmask(EnvyTestCase):
    envy_watchdog_timeout = 120
    maxDiff = None

    def setUp(self):
        super().setUp()
        self.env = {**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(self.cache_root)}

    def maker(self) -> Path:
        archive, loose = self.work / "src.tar.gz", self.work / "loose.txt"
        with tarfile.open(archive, "w:gz") as tar:
            for name, mode in (("implied/dir/plain", 0o644), ("implied/tool", 0o755),
                               ("implied/shipped-private", 0o600)):
                info = tarfile.TarInfo(name)
                info.size, info.mode, info.mtime = 1, mode, 1_500_000_000
                tar.addfile(info, io.BytesIO(b"x"))
        loose.write_text("loose")
        loose.chmod(0o644)
        repo = self.make_git_repo({"src/a": "a", "b": "b"})
        spec = self.write_spec(
            "maker.lua", MAKER.format(archive=archive, loose=loose, repo=repo))
        return test_config.write_spec_manifest(self.work, [("local.maker@v1", spec)])

    @staticmethod
    def modes(root: Path) -> dict[str, str]:
        """Every path below a payload; a git checkout's own metadata is no one's payload."""
        return {str(p.relative_to(root)): oct(stat.S_IMODE(p.lstat().st_mode))
                for p in root.rglob("*") if ".git" not in p.parts and p.name != "mask"}

    def payload(self) -> Path:
        entry, = self.pkg_entries("local.maker@v1")
        return entry / "pkg"

    def test_a_payloads_modes_do_not_depend_on_the_builders_umask(self):
        manifest = self.maker()
        built, shas, archives = {}, {}, {}
        for umask in (0o022, 0o027, 0o077):
            self.cache_root = self.make_temp_dir("built")
            out = self.make_temp_dir("out")
            run = self.run_envy("export", "-o", out, "--manifest", manifest, umask=umask)
            self.assertEqual(0, run.returncode, run.stderr)
            built[umask] = self.modes(self.payload())
            shas[umask], archives[umask] = parse_export_line(run.stdout)
        for umask in (0o027, 0o077):
            self.assertEqual(built[0o022], built[umask], oct(umask))
        for path, mode in {"written": 0o644, "deep": 0o755, "deep/er/run.sh": 0o755,
                           "made/dir": 0o755, "copied": 0o644, "cp": 0o644, "lua": 0o644,
                           "asked": 0o644,
                           "sub": 0o755, "sub/script": 0o644, "implied/dir": 0o755,
                           "implied/dir/plain": 0o644, "implied/tool": 0o755,
                           "secret": 0o600, "private": 0o700, "private/p": 0o644,
                           "implied/shipped-private": 0o600}.items():
            self.assertEqual(oct(mode), built[0o077].get(path), path)
        self.assertTrue(any(path.endswith("src/a") for path in built[0o077]), built[0o077])

        for umask in (0o022, 0o077):  # nor on the importer's
            self.cache_root = self.make_temp_dir("imported")
            run = self.run_envy("import", archives[0o077], umask=umask)
            self.assertEqual(0, run.returncode, run.stderr)
            self.assertEqual(built[0o022], self.modes(Path(run.stdout.strip())), oct(umask))

    def test_one_key_is_one_archive_under_any_umask(self):
        spec = self.write_spec(
            "plain.lua",
            'IDENTITY = "local.plain@v1"\nEXPORTABLE = true\nFETCH = function() end\n'
            'INSTALL = "mkdir d; echo x > d/f; echo y > t; chmod +x t; echo z > s; chmod 600 s"\n')
        manifest = test_config.write_spec_manifest(self.work, [("local.plain@v1", spec)])
        shas = {}
        for umask in SEEN:
            self.cache_root = self.make_temp_dir("built")
            run = self.run_envy("export", "-o", self.make_temp_dir("out"), "--manifest",
                                manifest, umask=umask)
            self.assertEqual(0, run.returncode, run.stderr)
            shas[oct(umask)] = parse_export_line(run.stdout)[0]
        self.assertEqual(1, len(set(shas.values())), shas)

    def test_a_group_shared_cache_stays_group_writable(self):
        """Only what a umask takes from readers is given back: 002 is never made 022."""
        spec = self.write_spec(
            "g.lua", 'IDENTITY = "local.g@v1"\nFETCH = function() end\n'
            'INSTALL = "echo x > f; mkdir d"\n')
        manifest = test_config.write_spec_manifest(self.work, [("local.g@v1", spec)])
        test_config.rmtree(self.cache_root)
        run = self.install(manifest, umask=0o002)
        self.assertEqual(0, run.returncode, run.stderr)
        entry, = self.pkg_entries("local.g@v1")
        for path in (self.cache_root / "locks", entry, entry / "pkg", entry / "pkg" / "d",
                     entry / "pkg" / "f"):
            self.assertTrue(path.stat().st_mode & stat.S_IWGRP, path)

    def project(self) -> Path:
        """A payload whose tool, build, and SETUP pair each say which umask they ran under."""
        spec = self.write_spec(
            "p.lua",
            'IDENTITY = "local.p@v1"\nFETCH = function() end\n'
            "INSTALL = [==[umask > mask; printf '#!/bin/sh\\numask\\n' > tool\n"
            "chmod 755 tool]==]\n"
            'PRODUCTS = { tool = "tool" }\n')
        pair = self.write_spec(
            "s.lua",
            'IDENTITY = "local.s@v1"\nUSER_MANAGED = true\nSETUP = {\n'
            '  text = { CHECK = "test -e text", INSTALL = "umask > text" },\n'
            '  fn = { CHECK = "test -e fn", INSTALL = function() envy.run("umask > fn") end } }\n')
        manifest = test_config.write_spec_manifest(self.work, [
            test_config.spec_entry("local.p@v1", spec),
            test_config.spec_entry("local.s@v1", pair, setup=["text", "fn"])])
        manifest.write_text(
            manifest.read_text(encoding="utf-8") + 'COMMANDS = { say = "umask" }\n',
            encoding="utf-8")
        return manifest

    def test_scripts_and_tools_outside_the_cache_keep_the_callers(self):
        manifest = self.project()
        for umask, inside in SEEN.items():
            with self.subTest(umask=oct(umask)):
                test_config.rmtree(self.cache_root / "packages")
                for name in ("text", "fn"):
                    (self.work / name).unlink(missing_ok=True)

                def says(*args) -> int:
                    run = self.run_envy(*args, cwd=self.work, env=self.env, umask=umask)
                    self.assertEqual(0, run.returncode, run.stderr)
                    return int(run.stdout.strip(), 8)

                self.assertEqual(umask, says("bin", "tool"), "a tool it first installs")
                run = self.install(manifest, umask=umask, env=self.env)
                self.assertEqual(0, run.returncode, run.stderr)
                entry, = self.pkg_entries("local.p@v1")
                self.assertEqual(inside, int((entry / "pkg" / "mask").read_text(), 8))
                self.assertEqual(umask, int((self.work / "text").read_text(), 8))
                self.assertEqual(umask, int((self.work / "fn").read_text(), 8))
                self.assertEqual(umask, says("bin", "tool"), "one already installed")
                self.assertEqual(umask, says("bin", "say"), "a command")
                self.assertEqual(umask, says("run", "sh", "-c", "umask"))

    def test_files_envy_makes_for_the_user_keep_the_callers(self):
        self.project()
        run = self.install(self.work / "envy.lua", umask=0o077, env=self.env)
        self.assertEqual(0, run.returncode, run.stderr)
        src = self.make_temp_dir("src")
        (src / "f").write_text("x")
        fetched = self.work / "fetched"
        run = self.run_envy("fetch", f"{self.serve_directory(src)}/f", fetched, umask=0o077)
        self.assertEqual(0, run.returncode, run.stderr)
        run = self.run_lua(f'envy.write("{self.work}/lua", "x")', umask=0o077)
        self.assertEqual(0, run.returncode, run.stderr)
        for path in (self.work / "envy-bin", fetched, self.work / "lua"):
            self.assertEqual(0, path.stat().st_mode & 0o066, f"{path} is open to others")

    def test_the_umask_comes_back_after_a_build_that_failed(self):
        spec = self.write_spec(
            "bad.lua", 'IDENTITY = "local.bad@v1"\nFETCH = function() end\n'
            'INSTALL = "exit 3"\n')
        manifest = test_config.write_spec_manifest(self.work, [("local.bad@v1", spec)])
        run = self.run_lua(
            f"local r = envy.run([==['{self.envy}' --cache-root '{self.cache_root}' install"
            f" --manifest '{manifest}']==], {{ capture = true, check = false }})\n"
            "assert(r.exit_code == 1)\n"
            'print(envy.run("umask", { capture = true }).stdout)\n', umask=0o077)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(0o077, int(run.stderr.strip(), 8))


if __name__ == "__main__":
    unittest.main()

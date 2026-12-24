"""Whose umask decides a file's mode.

An archive is the same bytes whoever built it. What envy makes outside the cache is made
under the umask of whoever ran it: 077 means private, whatever else is running.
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

UMASKS = (0o000, 0o002, 0o007, 0o022, 0o027, 0o077)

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
    mkdir sub; echo s > sub/script; cp ../../fetch/loose.txt cp; ln -s cp link
    echo s > secret; chmod 600 secret; mkdir private; echo p > private/p; chmod 700 private
    echo r > readonly; chmod 444 readonly; chmod 555 made/dir
    find . -name .git -prune -exec rm -rf {{}} +
    mkdir shut; chmod 600 shut
  ]])
end
'''


@unittest.skipIf(sys.platform == "win32", "POSIX modes")
class TestUmask(EnvyTestCase):
    envy_watchdog_timeout = 120
    maxDiff = None

    def maker(self) -> tuple[Path, Path]:
        archive, loose = self.work / "src.tar.gz", self.work / "loose.txt"
        with tarfile.open(archive, "w:gz") as tar:
            for name, mode in (("implied/dir/plain", 0o644), ("implied/tool", 0o755),
                               ("implied/shipped-private", 0o600)):
                info = tarfile.TarInfo(name)
                info.size, info.mode, info.mtime = 1, mode, 1_500_000_000
                tar.addfile(info, io.BytesIO(b"x"))
        loose.write_text("loose")
        repo = self.make_git_repo({"src/a": "a", "b": "b"})
        spec = self.write_spec(
            "maker.lua", MAKER.format(archive=archive, loose=loose, repo=repo))
        return test_config.write_spec_manifest(self.work, [("local.maker@v1", spec)]), loose

    def export(self, manifest: Path, umask: int) -> tuple[str, Path]:
        """(sha256, archive)"""
        run = self.run_envy("export", "-o", self.make_temp_dir("out"), "--manifest", manifest,
                            umask=umask)
        self.assertEqual(0, run.returncode, run.stderr)
        sha, archive = parse_export_line(run.stdout)
        return sha, Path(archive)

    @staticmethod
    def modes(root: Path) -> dict[str, str]:
        return {str(p.relative_to(root)): oct(stat.S_IMODE(p.stat().st_mode))
                for p in root.rglob("*")}

    def test_one_key_is_one_archive_under_any_umask(self):
        manifest, loose = self.maker()
        built = {}
        for umask in UMASKS:
            loose.chmod(0o666 & ~umask)  # as that user's own checkout has it
            self.cache_root = self.make_temp_dir("built")
            built[oct(umask)] = self.export(manifest, umask)
        for root, dirs, files in os.walk(self.cache_root):  # as an image's cache may be
            for name in (*dirs, *files):
                if not (path := Path(root) / name).is_symlink():
                    path.chmod(stat.S_IMODE(path.stat().st_mode) & ~0o222)
        built["read-only"] = self.export(manifest, 0o022)
        for path in self.cache_root.rglob("*"):
            if path.is_dir() and not path.is_symlink():
                path.chmod(0o755)
        shas = {how: sha for how, (sha, _) in built.items()}
        self.assertEqual(1, len(set(shas.values())), shas)

        runs, plain = oct(0o755), oct(0o644)
        for umask in (0o022, 0o077):  # nor is what comes out of it the importer's
            self.cache_root = self.make_temp_dir("imported")
            run = self.run_envy("import", built["0o77"][1], umask=umask)
            self.assertEqual(0, run.returncode, run.stderr)
            modes = self.modes(Path(run.stdout.strip()))
            for path, mode in {"written": plain, "deep": runs, "deep/er/run.sh": runs,
                               "made/dir": runs, "copied": plain, "cp": plain, "lua": plain,
                               "sub": runs, "sub/script": plain, "implied/dir": runs,
                               "implied/dir/plain": plain, "implied/tool": runs,
                               "secret": plain, "private": runs, "private/p": plain,
                               "shut": runs,
                               "readonly": plain, "implied/shipped-private": plain}.items():
                self.assertEqual(mode, modes.get(path), f"{path} under {umask:03o}")
            self.assertTrue(any(path.endswith("src/a") for path in modes), modes)

    def test_a_group_shared_cache_stays_group_writable(self):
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

    def beside_a_build(self, made: Path, *command: str) -> None:
        """Runs `command` under 077 while a package builds until `made` is there."""
        test_config.rmtree(self.cache_root / "packages")
        slow = self.write_spec(
            "slow.lua", 'IDENTITY = "local.slow@v1"\nEXPORTABLE = true\n'
            "FETCH = function() end\nINSTALL = [==[touch f\n"
            f"for i in $(seq 200); do ls {made} >/dev/null 2>&1 && break; sleep 0.05; done\n"
            f"ls {made}]==]\n")
        quick = self.write_spec(
            "quick.lua", 'IDENTITY = "local.quick@v1"\nEXPORTABLE = true\n'
            'FETCH = function() end\nINSTALL = "mkdir d; echo x > d/f"\n')
        host = self.write_spec(
            "host.lua", 'IDENTITY = "local.host@v1"\nUSER_MANAGED = true\n'
            "SETUP = { main = { CHECK = function() return envy.exists('token') end,\n"
            "  INSTALL = function(dir)\n"
            f"    local f = assert(io.open('{self.work}/token', 'w')); f:write('t'); f:close()\n"
            f"    envy.run('umask > {self.work}/seen')\n  end }} }}\n")
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "local.slow@v1", source = "{slow}" }},\n'
            f'  {{ spec = "local.quick@v1", source = "{quick}", vendor = true }},\n'
            f'  {{ spec = "local.host@v1", source = "{host}", setup = {{ "main" }} }} }}\n'
            'VENDOR_ROOT = "third_party"\n')
        run = self.run_envy(*command, "--manifest", manifest, umask=0o077, timeout=60)
        self.assertEqual(0, run.returncode, run.stderr)

    def test_files_outside_the_cache_are_private_under_077_while_a_package_builds(self):
        """An archive, a vendored tree, and what a SETUP function or its script writes."""
        out = self.make_temp_dir("out")
        self.beside_a_build(out / "local.quick*", "export", "-o", out)
        archives = list(out.glob("local.*"))
        self.assertEqual(2, len(archives), archives)
        vendored = self.work / "third_party"
        for made in (vendored / "*quick*", self.work / "token"):
            for path in (vendored, self.work / "token", self.work / "seen"):
                test_config.rmtree(path) if path.is_dir() else path.unlink(missing_ok=True)
            self.beside_a_build(made, "install")
            self.assertEqual(0o077, int((self.work / "seen").read_text(), 8))
            for path in (*archives, vendored, *vendored.iterdir(), self.work / "token"):
                self.assertEqual(0, path.stat().st_mode & 0o077, f"{path} is open to others")


if __name__ == "__main__":
    unittest.main()

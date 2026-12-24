"""A cache nobody can write: baked into an image, mounted read-only, another user's.

Whatever it holds whole is usable; the first thing that would have to write says so.
"""

from __future__ import annotations

import hashlib
import os
import stat
import subprocess
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyRun, EnvyTestCase

TIMEOUT = 60


@unittest.skipIf(sys.platform == "win32", "POSIX permissions")
@unittest.skipIf(sys.platform != "win32" and os.geteuid() == 0, "root writes anywhere")
class TestReadOnlyCache(EnvyTestCase):
    envy_watchdog_timeout = 120

    def setUp(self):
        super().setUp()
        self.addCleanup(self.set_writable, True)
        self.tool = self.write_spec(
            "tool.lua",
            'IDENTITY = "local.tool@v1"\nFETCH = function() end\n'
            "INSTALL = [==[printf '#!/bin/sh\\necho ran\\n' > tool; chmod +x tool]==]\n"
            'PRODUCTS = { tool = "tool" }\n')

    def set_writable(self, writable: bool) -> None:
        for root, dirs, files in os.walk(self.cache_root):
            for path in (Path(root), *(Path(root) / f for f in files)):
                if not path.is_symlink():
                    mode = stat.S_IMODE(path.lstat().st_mode)
                    path.chmod(mode | stat.S_IWUSR if writable else mode & ~0o222)

    def manifest(self, *extra: str) -> Path:
        return test_config.write_spec_manifest(
            self.work, [test_config.spec_entry("local.tool@v1", self.tool), *extra])

    def filled(self, manifest: Path) -> None:
        """Installs `manifest`, then takes away every right to write the cache."""
        run = self.install(manifest, timeout=TIMEOUT)
        self.assertEqual(0, run.returncode, run.stderr)
        self.set_writable(False)

    def tree(self) -> list[tuple[str, int]]:
        return sorted((str(p), p.lstat().st_mtime_ns) for p in self.cache_root.rglob("*"))

    def assertQuietSuccess(self, run: EnvyRun) -> None:
        self.assertEqual(0, run.returncode, run.stderr)
        for word in ("Permission denied", "read-only", "warning", "failed"):
            self.assertNotIn(word, run.stderr)

    def assertRefused(self, run: EnvyRun, *needles: str) -> None:
        self.assertNotEqual(0, run.returncode, run.stderr)
        for needle in (*needles, "read-only", str(self.cache_root)):
            self.assertIn(needle, run.stderr)

    def test_an_install_of_what_it_holds_succeeds_and_stamps_the_bin_dir(self):
        manifest = self.manifest()
        self.filled(manifest)
        script = self.work / "envy-bin" / "tool"
        script.unlink()
        before = self.tree()
        for args in ((), ("local.tool@v1",), ("--sync-only",)):
            with self.subTest(args=args):
                self.assertQuietSuccess(self.install(manifest, *args, timeout=TIMEOUT))
                self.assertTrue(script.exists(), "the bin dir is the project's to write")
        self.assertEqual(before, self.tree())

    def test_a_cache_without_a_locks_directory(self):
        """An image may leave out what looks like scratch."""
        manifest = self.manifest()
        run = self.install(manifest, timeout=TIMEOUT)
        self.assertEqual(0, run.returncode, run.stderr)
        test_config.rmtree(self.cache_root / "locks")
        self.set_writable(False)
        self.assertQuietSuccess(self.install(manifest, timeout=TIMEOUT))

    def test_every_other_command_that_needs_only_what_it_holds(self):
        manifest = self.manifest()
        self.filled(manifest)
        env = {**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(self.cache_root)}
        for args, out in ((("package", "local.tool@v1", "--manifest", manifest), "/pkg"),
                          (("product", "tool", "--manifest", manifest), "tool"),
                          (("bin", "tool"), "ran")):
            with self.subTest(args=args[0]):
                run = self.run_envy(*args, env=env, cwd=self.work, timeout=TIMEOUT)
                self.assertQuietSuccess(run)
                self.assertIn(out, run.stdout)

    def test_vendoring_what_it_holds(self):
        manifest = self.manifest()
        self.filled(manifest)
        text = manifest.read_text(encoding="utf-8").replace(
            'spec = "local.tool@v1"', 'vendor = true, spec = "local.tool@v1"')
        manifest.write_text(text + 'VENDOR_ROOT = "third_party"\n', encoding="utf-8")
        self.assertQuietSuccess(
            self.run_envy("vendor", "--all", "--manifest", manifest, timeout=TIMEOUT))
        self.assertTrue(list((self.work / "third_party").rglob("tool")))

    def test_a_missing_package_is_named(self):
        self.filled(self.manifest())
        other = self.write_spec(
            "other.lua", 'IDENTITY = "local.other@v1"\nFETCH = function() end\n'
            "INSTALL = 'echo x > f'\n")
        manifest = self.manifest(test_config.spec_entry("local.other@v1", other))
        self.assertRefused(self.install(manifest, timeout=TIMEOUT), "local.other@v1")
        self.assertRefused(self.run_envy("package", "local.other@v1", "--manifest", manifest,
                                         timeout=TIMEOUT), "local.other@v1")
        run = self.install(manifest, "local.tool@v1", timeout=TIMEOUT)
        self.assertQuietSuccess(run)  # nobody asked for the missing one

    def test_a_missing_spec_is_named(self):
        """One fetched into specs/, by its hash, rather than read where it lies."""
        self.filled(self.manifest())
        text = 'IDENTITY = "acme.far@v1"\nFETCH = function() end\nINSTALL = "echo x > f"\n'
        far = self.write_spec("far.lua", text)
        sha = hashlib.sha256(far.read_bytes()).hexdigest()
        manifest = self.manifest(
            f'{{ spec = "acme.far@v1", source = "{far}", sha256 = "{sha}" }}')
        self.assertRefused(self.install(manifest, timeout=TIMEOUT), "acme.far@v1")

    def pair(self, check: str, install: str) -> str:
        spec = self.write_spec(
            "host.lua",
            'IDENTITY = "local.host@v1"\nUSER_MANAGED = true\nSETUP = { main = {\n'
            f"  CHECK = [==[{check}]==], INSTALL = [==[{install}]==] }} }}\n")
        return test_config.spec_entry("local.host@v1", spec, setup=["main"])

    def test_a_setup_pair_runs_only_its_check(self):
        """A satisfied one needs no lock; the rest would run unguarded, so they don't."""
        done, ran = self.work / "done", self.work / "ran"
        manifest = self.manifest(self.pair(f"test -e '{done}'", f"touch '{ran}' '{done}'"))
        self.filled(manifest)
        self.assertTrue(done.exists())
        ran.unlink()
        self.assertQuietSuccess(self.install(manifest, timeout=TIMEOUT))
        done.unlink()
        self.assertRefused(self.install(manifest, timeout=TIMEOUT), "local.host@v1", "main")
        self.assertFalse(ran.exists(), "INSTALL ran without its lock")

    def test_an_install_below_itself_is_still_refused(self):
        """No lock file says one is running above; the environment has to."""
        runs, err, stop = (self.work / name for name in ("runs", "err", "stop"))
        stop.touch()
        nested = (f"'{self.envy}' --cache-root '{self.cache_root}' install"
                  f" --manifest '{self.work / 'envy.lua'}'")
        manifest = self.manifest(self.pair(
            f"test -e '{stop}' && exit 0; echo x >> '{runs}'\n"
            f"[ $(wc -l < '{runs}') -gt 5 ] || {nested} 2>> '{err}' || true", "true"))
        self.filled(manifest)
        stop.unlink()
        run = self.install(manifest, timeout=TIMEOUT)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("is installing above this call", err.read_text("utf-8"))
        self.assertEqual("x\n", runs.read_text())

    def test_only_a_refused_write_goes_without_the_lock(self):
        """A locks/ that is broken some other way is an error, not a read-only cache."""
        manifest = self.manifest()
        run = self.install(manifest, timeout=TIMEOUT)
        self.assertEqual(0, run.returncode, run.stderr)
        test_config.rmtree(self.cache_root / "locks")
        (self.cache_root / "locks").write_text("not a directory")
        run = self.install(manifest, timeout=TIMEOUT)
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("locks", run.stderr)

    def test_installs_at_once(self):
        """None has the lock; all stamp the same bin dir, and all succeed."""
        manifest = self.manifest()
        self.filled(manifest)
        test_config.rmtree(self.work / "envy-bin")
        procs = [test_config.popen(
            [str(self.envy), "--cache-root", str(self.cache_root), "install",
             "--manifest", str(manifest)],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) for _ in range(4)]
        for proc in procs:
            _, err = proc.communicate(timeout=TIMEOUT)
            self.assertEqual(0, proc.returncode, err)
        self.assertTrue((self.work / "envy-bin" / "tool").exists())


if __name__ == "__main__":
    unittest.main()

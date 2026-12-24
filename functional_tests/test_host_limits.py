"""Installs under the host's limits, and with state every thread of envy shares.

macOS gives a process 256 open files, and one umask for all its threads: a large manifest
must neither run out of the first nor see a sibling's change to the second.
"""

from __future__ import annotations

import os
import sys
import tarfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

POSIX_ONLY = unittest.skipIf(sys.platform == "win32", "POSIX resource limits and umask")


@POSIX_ONLY
class TestHostLimits(EnvyTestCase):
    envy_watchdog_timeout = 120

    def limited(self, limits: str, *args) -> "test_config.subprocess.CompletedProcess":
        """Run envy from a shell that first ran `limits`."""
        return test_config.run(
            test_config.after_sh(limits, [self.envy, "--cache-root", self.cache_root, *args]),
            capture_output=True, cwd=self.work,
        )

    def install_all(self, specs: dict[str, str], limits: str = ":"):
        entries = [
            test_config.spec_entry(f"local.{name}@v1", self.write_spec(
                f"{name}.lua", f'IDENTITY = "local.{name}@v1"\n{body}\n'))
            for name, body in specs.items()
        ]
        manifest = test_config.write_spec_manifest(self.work, entries)
        return self.limited(limits, "install", "--manifest", manifest)

    def archive(self, files: int) -> Path:
        tree = self.make_temp_dir("tree")
        for i in range(files):
            (tree / f"f{i}").write_text(f"{i}\n")
        path = self.work / "src.tar.gz"
        with tarfile.open(path, "w:gz") as tar:
            tar.add(tree, "src")
        return path

    def test_a_hundred_packages_at_macos_default_of_256_open_files(self):
        """Every package holds a lock and its script's pipes until the last one is done."""
        body = (f'FETCH = "{self.archive(3)}"\nSTAGE = {{ strip = 1 }}\n'
                'BUILD = "sleep 1"')
        run = self.install_all({f"p{i}": body for i in range(100)}, "ulimit -S -n 256")
        self.assertEqual(0, run.returncode, run.stderr[-2000:])

    def test_a_fetch_of_hundreds_of_files_within_a_hard_limit(self):
        """One connection and one open file per entry, all at once, is more than 256."""
        served = self.make_temp_dir("served")
        for i in range(300):
            (served / f"f{i}").write_text(f"{i}\n")
        url = self.serve_directory(served)
        body = ("FETCH = {}\n"
                f'for i = 0, 299 do FETCH[i + 1] = "{url}/f" .. i end\n'
                "INSTALL = 'cp ../../fetch/f* \"$PWD\"'")
        run = self.install_all({"many": body}, "ulimit -n 256")
        self.assertEqual(0, run.returncode, run.stderr[-2000:])

    @unittest.skipIf(sys.platform != "win32" and os.geteuid() == 0, "root writes anywhere")
    def test_a_download_that_cannot_be_written_says_why(self):
        served = self.make_temp_dir("served")
        (served / "f").write_text("x")
        locked = self.make_temp_dir("locked")
        (locked / "old").write_text("x")
        locked.chmod(0o555)
        url = self.serve_directory(served)
        for name in ("f", "old"):
            with self.subTest(name=name):
                run = self.run_envy("fetch", f"{url}/f", locked / name)
                self.assertEqual(1, run.returncode, run.stderr)
                self.assertIn(str(locked / name), run.stderr)
                self.assertIn("Permission denied", run.stderr)

    def test_a_script_beside_an_extraction_keeps_the_callers_umask(self):
        """libarchive asks for the umask by setting it to 0 and back, process-wide."""
        specs = {f"x{i}": f'FETCH = "{self.archive(1500)}"' for i in range(6)}
        for i in range(4):
            specs[f"s{i}"] = (
                "FETCH = function() end\n"
                "INSTALL = function(install_dir)\n"
                "  for _ = 1, 40 do\n"
                '    envy.run("umask >> \\"$D/mask\\"", { env = { D = install_dir } })\n'
                "  end\n"
                "end"
            )
        run = self.install_all(specs, "umask 022")
        self.assertEqual(0, run.returncode, run.stderr[-2000:])
        masks = [line for i in range(4) for entry in self.pkg_entries(f"local.s{i}@v1")
                 for line in (entry / "pkg" / "mask").read_text().split()]
        self.assertEqual(160, len(masks))
        self.assertEqual({"0022"}, set(masks))

    def test_a_deploy_that_runs_out_of_disk_leaves_no_partial_copy(self):
        """The binary is larger than the file size limit, which stands in for the disk. TSan
        starts by writing 512 KiB to a temp file, and dies if it cannot."""
        manifest = self.write_manifest("PACKAGES = {}\n")
        self.limited("trap '' XFSZ; ulimit -f 2048", "install", "--manifest", manifest)
        deployed = [p.name for p in (self.cache_root / "envy").glob("*/*")]
        self.assertEqual(["envy.lua"], deployed)


if __name__ == "__main__":
    unittest.main()

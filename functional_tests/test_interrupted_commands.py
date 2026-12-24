"""What an interrupted command leaves behind: nothing, or what the next run gets past.

Every command here is caught with a file half-written, so the test reads what is on disk at
the moment a signal ends envy, not what a race happened to leave.
"""

from __future__ import annotations

import os
import signal
import socket
import subprocess
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase, QuietHTTPHandler

PIN = "0" * 64


class StallingHandler(QuietHTTPHandler):
    """Sends the start of a file, then nothing more until the other end hangs up."""

    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Length", "1000000")
        self.end_headers()
        self.wfile.write(b"x" * 65536)
        self.wfile.flush()
        self.rfile.read(1)


@unittest.skipIf(sys.platform == "win32", "POSIX signals")
class InterruptedCase(EnvyTestCase):
    envy_watchdog_timeout = 60

    def setUp(self):
        super().setUp()
        self.tmp = self.make_temp_dir("tmp")

    def files(self) -> dict[str, int]:
        """Every path under the work directory and TMPDIR, with its size."""
        return {str(p): p.lstat().st_size if p.is_file() else -1
                for root in (self.work, self.tmp) for p in root.rglob("*")}

    def start(self, args, until, **env) -> subprocess.Popen:
        """`envy <args>`, running and at the point where until() is true."""
        proc = subprocess.Popen(
            [str(self.envy), "--cache-root", str(self.cache_root), *map(str, args)],
            cwd=self.work, env={
                **test_config.get_test_env(), "TMPDIR": str(self.tmp),
                # A signal ends envy with its threads mid-work: what they hold is not a leak.
                "VALGRIND_OPTS": "--errors-for-leak-kinds=none", **env},
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.addCleanup(proc.stderr.close)
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        self.await_condition(until, "the command mid-write", proc)
        return proc

    def interrupt(self, args, until, *, name="SIGINT", **env) -> bytes:
        """Signal `envy <args>` once until() is true; returns its stderr."""
        proc = self.start(args, until, **env)
        proc.send_signal(getattr(signal, name))
        code = proc.wait(timeout=test_config.floored_timeout(20))
        stderr = proc.stderr.read()
        self.assertEqual(128 + getattr(signal, name), code, stderr)
        return stderr


class TestADownload(InterruptedCase):
    def setUp(self):
        super().setUp()
        self.url = self.serve_handler(StallingHandler)

    def check(self, *args, files: int = 1, **kwargs):
        """The command leaves the disk as it was, caught with `files` partial downloads."""
        before = self.files()

        def downloading() -> bool:
            now = self.files()
            return sum(now[p] > before.get(p, 0) for p in now) >= files

        for name in ("SIGINT", "SIGTERM"):
            with self.subTest(args=args[0], signal=name):
                self.interrupt(args, downloading, name=name, **kwargs)
                self.assertEqual(before, self.files())

    def manifest(self, directives: str, body: str = "PACKAGES = {}\n") -> Path:
        path = self.work / "envy.lua"
        path.write_text(f"{directives}{test_config.make_manifest(body)}")
        return path

    def test_the_envy_a_manifest_pins(self):
        self.manifest(f'-- @envy version "9.9.9"\n-- @envy mirror "{self.url}"\n'
                      f'-- @envy sha256sums "{PIN}"\n')
        self.check("install", files=2, ENVY_TEST_SELF_VERSION="1.0.0")

    def test_the_checksums_use_pins(self):
        self.manifest('-- @envy version "1.0.0"\n')
        self.check("use", "9.9.9", "--mirror", self.url, "--pin-sums", ENVY_NO_REEXEC="1")

    def test_a_depots_index(self):
        spec = self.write_spec("s.lua", 'IDENTITY = "local.s@v1"\nFETCH = function() end\n')
        manifest = self.manifest("", f'PACKAGE_DEPOTS = {{ "{self.url}/a.txt", "{self.url}/b.txt" }}\n'
                                 f'PACKAGES = {{ {test_config.spec_entry("local.s@v1", spec)} }}\n')
        run = self.run_envy("install", "--sync-only", "--manifest", manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.check("install", files=2)

    def test_what_merge_depot_reads(self):
        listing = self.work / "new.txt"
        listing.write_text("")
        self.check("merge-depot", listing, "--existing", f"{self.url}/e.txt")
        self.check("merge-depot", listing, "--retain", f"{self.url}/r.txt")

    def test_a_mirror(self):
        out = self.work / "mirror"
        out.mkdir()
        self.check("mirror-envy", "9.9.9", out, "--from", self.url, files=2)

    def test_a_file(self):
        kept = self.work / "kept"
        kept.write_text("old\n")
        self.check("fetch", f"{self.url}/f", kept)
        self.assertEqual("old\n", kept.read_text())
        self.check("fetch", f"{self.url}/f", self.work / "new")


class TestAnExport(InterruptedCase):
    def setUp(self):
        super().setUp()
        payload = self.work / "payload.bin"
        payload.write_bytes(os.urandom(120_000_000))  # incompressible: a while to archive
        spec = self.write_spec("s.lua", 'IDENTITY = "local.s@v1"\nEXPORTABLE = true\n'
                               f'FETCH = {{ source = "{payload}" }}\n')
        manifest = test_config.write_spec_manifest(
            self.work, [test_config.spec_entry("local.s@v1", spec)])
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.out = self.work / "out"
        self.out.mkdir()
        self.export = ["export", "--manifest", manifest, "-o", self.out]

    def test_leaves_a_whole_archive_or_none(self):
        self.interrupt(self.export, lambda: any(self.out.iterdir()))
        for left in self.out.iterdir():  # the signal can land just after the last write
            self.assertNotIn(".envy-tmp-", left.name)
            test_config.rmtree(self.cache_root / "packages")
            run = self.run_envy("import", left)
            self.assertEqual(0, run.returncode, run.stderr)

    def test_publishes_nothing_once_its_file_is_removed(self):
        """As a signal removes it, while the thread writing it runs on for a moment."""
        proc = self.start(self.export, lambda: any(self.out.iterdir()))
        for partial in self.out.iterdir():
            self.assertIn(".envy-tmp-", partial.name)
            partial.unlink()
        code = proc.wait(timeout=test_config.floored_timeout(50))
        self.assertEqual({}, {p.name: p.stat().st_size for p in self.out.iterdir()})
        stderr = proc.stderr.read()
        self.assertEqual(1, code, stderr)
        self.assertIn(b"Failed to write archive trailer", stderr)


class TestAClone(InterruptedCase):
    def test_does_not_refuse_the_next_one(self):
        repo = self.make_git_repo({"a.txt": "a\n"})
        for existing in (False, True):
            with self.subTest(existing=existing):
                out = self.work / f"out-{existing}"
                if existing:
                    out.mkdir()
                with socket.create_server(("127.0.0.1", 0)) as silent:
                    silent.settimeout(test_config.floored_timeout(20))
                    url = f"http://127.0.0.1:{silent.getsockname()[1]}/r.git"

                    def asked() -> bool:
                        self.addCleanup(silent.accept()[0].close)
                        return True

                    self.interrupt(["fetch", url, out, "--ref", "main"], asked)
                run = self.run_envy("fetch", repo, out, "--ref", "main")
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual("a\n", (out / "a.txt").read_text())
                self.assertEqual([], [p.name for p in self.work.glob(".envy-tmp-*")])


if __name__ == "__main__":
    unittest.main()

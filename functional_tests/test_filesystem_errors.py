"""Filesystem failures reach the user as errors that say what failed, never as aborts.

libc++ throws std::filesystem's errors from inside its dylib, which macOS code built with
-fno-rtti can't catch as std::exception: a deleted working directory or an unreadable one
aborted envy. envy builds with RTTI; these pin the real paths (POSIX-only where Windows
can't stage the failure). Blocked envy.copy/move live in test_file_ops, every boundary in
test_exception_boundaries. Assertions name paths and errno text, not one library's wording.
"""

from __future__ import annotations

import os
import sys
import unittest

from . import test_config
from .env import EnvyTestCase

POSIX_ONLY = unittest.skipIf(sys.platform == "win32", "POSIX cwd, TMPDIR and file modes")
RUNNING_AS_ROOT = sys.platform != "win32" and os.geteuid() == 0


class TestFilesystemErrorsReachTheUser(EnvyTestCase):
    @POSIX_ONLY
    def test_a_deleted_working_directory_is_an_error_not_an_abort(self):
        script = self.work / "rel.lua"
        script.write_text('envy.exists("relative")\n', encoding="utf-8")
        for args in (["lua", script], ["install"]):
            with self.subTest(command=args[0]):
                gone = self.make_temp_dir("gone")
                # Not run_envy: the cwd must be gone before envy starts, and a wrapper such
                # as valgrind could not start there either.
                run = test_config.run(
                    ["/bin/sh", "-c", 'cd "$1" && rmdir "$1" && shift && exec "$@"', "sh",
                     gone, self.envy, "--cache-root", self.cache_root, *args],
                    capture_output=True,
                )
                self.assertEqual(1, run.returncode, test_config.describe_exit(run))
                self.assertRegex(run.stderr, r"current.path")
                self.assertIn("No such file or directory", run.stderr)

    @POSIX_ONLY
    def test_an_unusable_temp_directory_is_named(self):
        missing = self.work / "missing"
        run = self.run_lua('envy.run("echo hi")\n', env={**os.environ, "TMPDIR": str(missing)})
        self.assertEqual(1, run.returncode, run.stderr)
        self.assertIn(str(missing), run.stderr)

    @POSIX_ONLY
    @unittest.skipIf(RUNNING_AS_ROOT, "root lists unreadable directories anyway")
    def test_an_unreadable_directory_is_named(self):
        locked = self.make_temp_dir("locked")
        locked.chmod(0)
        self.addCleanup(locked.chmod, 0o755)  # LIFO: runs before make_temp_dir's rmtree
        run = self.run_envy("hash", locked)
        self.assertEqual(1, run.returncode, run.stderr)
        self.assertIn(str(locked), run.stderr)
        self.assertIn("Permission denied", run.stderr)

    @POSIX_ONLY
    @unittest.skipIf(RUNNING_AS_ROOT, "root writes to read-only directories anyway")
    def test_an_entry_that_cannot_be_completed_is_an_error_not_an_abort(self):
        """envy marks an entry complete by creating a file in it; the disk may be full."""
        bad = self.write_spec("bad.lua", (
            'IDENTITY = "local.bad@v1"\nFETCH = function() end\n'
            "INSTALL = function(install_dir)\n"
            '  envy.run("echo x > \\"$D/tool\\"; chmod 555 \\"$D/..\\"",'
            " { env = { D = install_dir } })\nend\n"))
        slow = self.write_spec("slow.lua", (
            'IDENTITY = "local.slow@v1"\nFETCH = function() end\n'
            "INSTALL = function(install_dir)\n"
            '  envy.run("sleep 0.5; echo x > \\"$D/tool\\"", { env = { D = install_dir } })\n'
            "end\n"))
        manifest = test_config.write_spec_manifest(
            self.work, [("local.bad@v1", bad), ("local.slow@v1", slow)])
        run = self.install(manifest)
        entry, = self.pkg_entries("local.bad@v1")
        self.addCleanup(entry.chmod, 0o755)
        self.assertEqual(1, run.returncode, test_config.describe_exit(run))
        self.assertIn("local.bad@v1", run.stderr)
        self.assertRegex(run.stderr, r"envy-complete\S*: Permission denied")
        self.assertTrue(self.pkg_complete("local.slow@v1"), run.stderr)


if __name__ == "__main__":
    unittest.main()

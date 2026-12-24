"""The harness's own platform plumbing: guards in test_config and env that must be able to
fail. Long paths off stops the run at import, saying how to fix it; rmtree outwaits a
Windows image still mapped after its exit, and no longer; a spawn outwaits an executable a
sibling's child still holds open for writing, and no longer; a fixture's git leaves nothing
running in its repo; a deployed .exe is the shim byte for byte; a subprocess budget never
undercuts a slow runner's ENVY_TEST_TIMEOUT; a hung command fails its own test, and a run
the watchdog ends still reports the failures before it.
"""

from __future__ import annotations

import errno
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase


class _Key:
    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False


class _Registry:
    """winreg's surface _long_paths_enabled reads, answering `value` or raising it."""

    HKEY_LOCAL_MACHINE = object()

    def __init__(self, value):
        self.value = value

    def OpenKey(self, root, path):  # noqa: N802 -- winreg's name
        assert root is self.HKEY_LOCAL_MACHINE and path.endswith(r"\Control\FileSystem")
        return _Key()

    def QueryValueEx(self, _key, name):  # noqa: N802
        assert name == "LongPathsEnabled"
        if isinstance(self.value, BaseException):
            raise self.value
        return self.value, 4


class TestLongPathsCheck(unittest.TestCase):
    def test_only_a_value_of_one_is_on(self):
        for value, on in ((1, True), (0, False), (FileNotFoundError(), False),
                          (PermissionError(), False)):
            with self.subTest(value=value):
                self.assertIs(on, test_config._long_paths_enabled(_Registry(value)))

    def test_off_on_windows_stops_the_run_with_the_fix(self):
        with self.assertRaises(SystemExit) as stop:
            test_config._require_long_paths("win32", lambda: False)
        self.assertIn("LongPathsEnabled is not 1", str(stop.exception.code))
        self.assertIn("New-ItemProperty", str(stop.exception.code))

    def test_on_or_off_windows_runs(self):
        test_config._require_long_paths("win32", lambda: True)
        test_config._require_long_paths("linux", lambda: False)


@unittest.skipUnless(sys.platform == "win32", "Windows refuses to delete an open file")
class TestRmtreeRetries(unittest.TestCase):
    DELAYS = [0.05, 0.1, 0.2, 0.4, 0.8, 1.6, 3.2]

    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="rmtree-", dir=test_config.RUN_TEMP_ROOT))
        held = self.root / "sub" / "held.exe"
        held.parent.mkdir()
        held.write_bytes(b"x")
        self.handle = open(held, "rb")  # no FILE_SHARE_DELETE: unlinking it is denied
        self.addCleanup(lambda: (self.handle.close(), test_config.rmtree(self.root)))

    def test_a_file_released_while_it_waits_is_removed(self):
        slept = []

        def sleep(delay: float) -> None:
            slept.append(delay)
            if len(slept) == 3:
                self.handle.close()

        test_config.rmtree(self.root, sleep)
        self.assertFalse(self.root.exists())
        self.assertEqual(self.DELAYS[:3], slept)

    def test_a_file_held_past_every_delay_fails(self):
        slept = []
        with self.assertRaises(PermissionError):
            test_config.rmtree(self.root, slept.append)
        self.assertEqual(self.DELAYS, slept)


@unittest.skipUnless(sys.platform == "linux", "Linux refuses to exec a file open for writing")
class TestSpawnOutwaitsTextFileBusy(unittest.TestCase):
    DELAYS = [0.01, 0.02, 0.04, 0.08, 0.16, 0.32, 0.64]

    def setUp(self) -> None:
        root = Path(tempfile.mkdtemp(prefix="busy-", dir=test_config.RUN_TEMP_ROOT))
        self.addCleanup(test_config.rmtree, root)
        self.exe = root / "tool"
        self.exe.write_text("#!/bin/sh\nexit 7\n", encoding="utf-8")
        self.exe.chmod(0o755)
        self.writer = open(self.exe, "ab")  # the fd a sibling's child holds until its exec
        self.addCleanup(self.writer.close)

    def test_a_file_released_while_it_waits_runs(self):
        slept = []

        def sleep(delay: float) -> None:
            slept.append(delay)
            if len(slept) == 3:
                self.writer.close()

        ran = test_config._outwait_text_file_busy(lambda: subprocess.run([self.exe]), sleep)
        self.assertEqual(7, ran.returncode)
        self.assertEqual(self.DELAYS[:3], slept[:3])  # the race under test may add one

    def test_a_file_held_past_every_delay_fails(self):
        slept = []
        with self.assertRaises(OSError) as raised:
            test_config._outwait_text_file_busy(lambda: subprocess.Popen([self.exe]),
                                                slept.append)
        self.assertEqual(errno.ETXTBSY, raised.exception.errno)
        self.assertEqual(self.DELAYS, slept)


@unittest.skipIf(shutil.which("git") is None, "git binary not available")
class TestFixtureGitLeavesNothingRunning(unittest.TestCase):
    def test_a_commit_starts_no_background_maintenance(self):
        repo = Path(tempfile.mkdtemp(prefix="git-", dir=test_config.RUN_TEMP_ROOT))
        self.addCleanup(test_config.rmtree, repo)
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@t.invalid",
               "-c", "commit.gpgsign=false"]
        self.assertEqual(0, test_config.run([*git, "init", "-q"], cwd=repo).returncode)
        commit = test_config.run([*git, "commit", "-q", "--allow-empty", "-m", "c"], cwd=repo,
                                 capture_output=True, env={**os.environ, "GIT_TRACE": "1"})
        self.assertEqual(0, commit.returncode, commit.stderr)
        self.assertNotIn("maintenance run", commit.stderr)  # detached; outlives the fixture


class TestTargetNewlines(unittest.TestCase):
    def test_an_exe_must_be_the_shim_byte_for_byte(self):
        shim = test_config.product_shim().read_bytes()
        work = Path(tempfile.mkdtemp(prefix="shim-", dir=test_config.RUN_TEMP_ROOT))
        self.addCleanup(test_config.rmtree, work)
        exe = work / "TOOL.EXE"
        exe.write_bytes(shim)
        EnvyTestCase.assertTargetNewlines(self, exe)
        exe.write_bytes(shim[:-1] + bytes([shim[-1] ^ 1]))
        with self.assertRaises(AssertionError):
            EnvyTestCase.assertTargetNewlines(self, exe)


@unittest.skipIf(sys.platform == "win32", "nothing forks on Windows")
class TestNoPythonInAFork(unittest.TestCase):
    def test_the_runner_refuses_preexec_fn(self):
        ran = test_config.run(
            [sys.executable, "-c",
             "import subprocess, sys; from functional_tests.__main__ import _forbid_fork\n"
             "sys.addaudithook(_forbid_fork); subprocess.run(['true'], check=True)\n"
             "print('plain'); subprocess.run(['true'], preexec_fn=lambda: None)"],
            cwd=Path(__file__).resolve().parent.parent, capture_output=True)
        self.assertEqual("plain\n", ran.stdout, ran.stderr)
        self.assertIn("preexec_fn in the threaded test runner", ran.stderr)


class TestRunTimeoutFloor(unittest.TestCase):
    def test_a_timeout_is_floored_at_the_runners_budget(self):
        self.assertEqual(30, test_config.floored_timeout(0.05, {"ENVY_TEST_TIMEOUT": "30"}))

    def test_without_a_budget_a_timeout_stands(self):
        self.assertEqual(0.05, test_config.floored_timeout(0.05, {}))


class TestHungTestReport(unittest.TestCase):
    envy_watchdog_timeout = 60

    def run_suite(self, budget: int, hang: str) -> str:
        """What the parallel runner prints for one failing test and one that hangs."""
        suite = Path(tempfile.mkdtemp(prefix="suite-", dir=test_config.RUN_TEMP_ROOT)) / "s"
        self.addCleanup(test_config.rmtree, suite.parent)
        suite.mkdir()
        (suite / "__init__.py").touch()
        (suite / "test_tiny.py").write_text(
            "import sys, time, unittest\n"
            "from functional_tests import test_config\n"
            "class Tiny(unittest.TestCase):\n"
            "    def test_fails(self):\n"
            "        self.fail('an ordinary failure')\n"
            "    def test_hangs(self):\n"
            f"        {hang}\n",
            encoding="utf-8")
        ran = test_config.run(
            [sys.executable, "-c",
             "import pathlib, sys, unittest; from functional_tests import __main__ as m; "
             "m._run_parallel(unittest.TestLoader(), pathlib.Path(sys.argv[1]), 2)", suite],
            cwd=Path(__file__).resolve().parent.parent, capture_output=True, timeout=50,
            env={**os.environ, "ENVY_TEST_TIMEOUT": str(budget)})
        self.assertEqual(1, ran.returncode, ran.stdout + ran.stderr)
        self.assertIn("an ordinary failure", ran.stdout, ran.stderr)
        return ran.stdout + ran.stderr

    def test_a_hung_command_times_out_before_its_test_is_killed(self):
        said = self.run_suite(3, "time.sleep(0.8); test_config.run("
                                 "[sys.executable, '-c', 'import time; time.sleep(20)'], "
                                 "timeout=2)")
        self.assertIn("TimeoutExpired", said)
        self.assertNotIn("watchdog: test", said)

    def test_a_hung_test_is_killed_after_the_failures_are_reported(self):
        self.assertIn("test_tiny.Tiny.test_hangs' exceeded", self.run_suite(1, "time.sleep(20)"))


if __name__ == "__main__":
    unittest.main()

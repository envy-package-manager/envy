"""The harness's own platform plumbing: guards in test_config and env that must be able to
fail. Long paths off stops the run at import, saying how to fix it; rmtree outwaits a
Windows image still mapped after its exit, and no longer; a deployed .exe is the shim
byte for byte; a subprocess budget never undercuts a slow runner's ENVY_TEST_TIMEOUT.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import contextmanager
from pathlib import Path
from unittest import mock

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


class _ThisThreadsSleep:
    """test_config's `time`, whose sleep this thread alone hands to `on_sleep`: tests
    running beside it keep the real one."""

    def __init__(self, on_sleep):
        self._thread, self._on_sleep = threading.get_ident(), on_sleep

    def __getattr__(self, name):
        return getattr(time, name)

    def sleep(self, delay: float) -> None:
        if threading.get_ident() == self._thread:
            self._on_sleep(delay)
        else:
            time.sleep(delay)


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

    @contextmanager
    def sleeps(self, on_sleep):
        with mock.patch.object(test_config, "time", _ThisThreadsSleep(on_sleep)):
            yield

    def test_a_file_released_while_it_waits_is_removed(self):
        slept = []

        def sleep(delay: float) -> None:
            slept.append(delay)
            if len(slept) == 3:
                self.handle.close()

        with self.sleeps(sleep):
            test_config.rmtree(self.root)
        self.assertFalse(self.root.exists())
        self.assertEqual(self.DELAYS[:3], slept)

    def test_a_file_held_past_every_delay_fails(self):
        slept = []
        with self.sleeps(slept.append), self.assertRaises(PermissionError):
            test_config.rmtree(self.root)
        self.assertEqual(self.DELAYS, slept)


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


if __name__ == "__main__":
    unittest.main()


class TestRunTimeoutFloor(unittest.TestCase):
    _NAP = [sys.executable, "-c", "import time; time.sleep(0.5)"]

    def test_a_timeout_is_floored_at_the_runners_budget(self):
        with mock.patch.dict(os.environ, {"ENVY_TEST_TIMEOUT": "30"}):
            self.assertEqual(0, test_config.run(self._NAP, timeout=0.05).returncode)

    def test_without_a_budget_a_timeout_stands(self):
        env = {k: v for k, v in os.environ.items() if k != "ENVY_TEST_TIMEOUT"}
        with mock.patch.dict(os.environ, env, clear=True):
            with self.assertRaises(subprocess.TimeoutExpired):
                test_config.run(self._NAP, timeout=0.05)

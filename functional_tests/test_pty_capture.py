"""Tests for the functional-test harness itself: test_config's pty helpers.

macOS throws away a pty's unread output when its last writer closes. The helpers used to
close their own copy of the secondary at spawn, so the child's exit was that close: on a
loaded runner envy exited before the reader caught up, taking its final rows -- or a
short run's every byte -- with it, and the TUI tests failed intermittently.
"""

from __future__ import annotations

import sys
import unittest

from . import test_config
from .env import EnvyTestCase


@unittest.skipIf(sys.platform == "win32", "no pty on Windows")
class TestPtyCapture(EnvyTestCase):
    def test_output_written_just_before_exit_is_kept(self):
        handle = test_config.pty_spawn(
            [sys.executable, "-c", "import sys; sys.stderr.write('painted')"]
        )
        handle[0].wait(timeout=30)  # what a loaded runner does to the reader
        self.assertEqual((0, b"painted"), test_config.pty_collect(*handle, timeout=30))

    def test_a_child_that_outlives_the_timeout_is_killed(self):
        child = "import sys, time; print('x', file=sys.stderr, end='', flush=True); time.sleep(60)"
        handle = test_config.pty_spawn([sys.executable, "-c", child])
        self.assertEqual((None, b"x"), test_config.pty_collect(*handle, timeout=2))

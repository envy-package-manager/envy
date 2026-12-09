"""test_config's pty helpers: macOS drops a pty's unread output when its last writer closes,
so a child's exit must not be that close."""

from __future__ import annotations

import sys
import unittest

from . import test_config
from .env import EnvyTestCase


@unittest.skipIf(sys.platform == "win32", "no pty on Windows")
class TestPtyCapture(EnvyTestCase):
    def test_output_written_just_before_exit_is_kept(self):
        """Fails only on macOS, which drops the bytes; Linux keeps them either way."""
        proc, primary, secondary = test_config.pty_spawn(
            [sys.executable, "-c", "import sys; sys.stderr.write('painted')"]
        )
        proc.wait(timeout=30)  # what a loaded runner does to the reader
        self.assertEqual((0, b"painted"), test_config.pty_collect(proc, primary, secondary, 30))

    def test_a_child_still_running_at_the_timeout_is_killed(self):
        """Silent or painting every few ms -- envy's live region repaints at 30 Hz."""
        for body in ("time.sleep(60)", "while True: print('x', file=sys.stderr); time.sleep(0.01)"):
            with self.subTest(body=body):
                proc, primary, secondary = test_config.pty_spawn(
                    [sys.executable, "-c", f"import sys, time\n{body}"]
                )
                code, _ = test_config.pty_collect(proc, primary, secondary, timeout=2)
                self.assertIsNone(code)

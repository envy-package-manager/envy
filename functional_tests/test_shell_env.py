"""ENVY_INSTALLING: the manifests whose install lock an install holds, as the processes it
starts see them -- from a phase or from DEFAULT_SHELL. A nested install of one of them
fails rather than wait on its caller; a name no live install holds blocks nothing.
"""

from __future__ import annotations

import json
import os
import sys

from .env import EnvyTestCase

WINDOWS = sys.platform == "win32"


def _dump(seen) -> str:
    """A builtin-shell line writing $ENVY_INSTALLING to `seen`."""
    return (f"[IO.File]::WriteAllText('{seen}', \"$env:ENVY_INSTALLING\")" if WINDOWS
            else f"printf '%s' \"$ENVY_INSTALLING\" > '{seen}'")


class TestInstalling(EnvyTestCase):
    envy_watchdog_timeout = 60

    def test_a_default_shell_function_sees_its_install(self):
        """DEFAULT_SHELL's context names no package root; its envy.run still sees it."""
        seen = self.work / "seen.txt"
        self.write_spec("probe.lua", 'IDENTITY = "local.probe@v1"\nFETCH = function() end\n'
                                     'INSTALL = "exit 0"\n')
        builtin = "POWERSHELL" if WINDOWS else "SH"
        manifest = self.write_manifest(
            f"DEFAULT_SHELL = function()\n  envy.run([[{_dump(seen)}]])\n"
            f"  return ENVY_SHELL.{builtin}\nend\n"
            'PACKAGES = { { spec = "local.probe@v1", source = "probe.lua" } }\n')

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        [key] = json.loads(seen.read_text(encoding="utf-8"))
        self.assertTrue(os.path.samefile(manifest, key), key)

    def test_a_phase_sees_its_install_and_a_stale_name_blocks_nothing(self):
        seen = self.work / "seen.txt"
        self.write_spec("probe.lua", 'IDENTITY = "local.probe@v1"\nFETCH = function() end\n'
                                     "INSTALL = function(install_dir)\n"
                                     f"  envy.run([[{_dump(seen)}]])\nend\n")
        manifest = self.write_manifest(
            'PACKAGES = { { spec = "local.probe@v1", source = "probe.lua" } }\n')

        first = self.install(manifest)
        self.assertEqual(0, first.returncode, first.stderr)
        [key] = json.loads(seen.read_text(encoding="utf-8"))
        self.assertTrue(os.path.samefile(manifest, key), key)

        # Its install long gone, the name holds no lock: this one takes it and runs.
        again = self.install(manifest, env={**os.environ, "ENVY_INSTALLING": json.dumps([key])})
        self.assertEqual(0, again.returncode, again.stderr)
        self.assertNotIn("installing above this call", again.stderr)

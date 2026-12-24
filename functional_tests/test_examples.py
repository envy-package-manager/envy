"""The specs under examples/ install from archives laid out as their publishers' are."""

import gzip
import os
import unittest
import zipfile
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

EXAMPLES = Path(__file__).resolve().parent.parent / "examples"


class TestExamples(EnvyTestCase):
    def test_taplo_installs_its_binary(self):
        """taplo ships a bare .gz, or a .zip on Windows."""
        served = self.make_temp_dir("served")
        (served / "1.0").mkdir()
        for arch in ("aarch64", "x86_64"):
            for platform in ("darwin", "linux"):
                name = f"taplo-{platform}-{arch}.gz"
                (served / "1.0" / name).write_bytes(gzip.compress(b"#!/bin/sh\necho taplo\n"))
            with zipfile.ZipFile(served / "1.0" / f"taplo-windows-{arch}.zip", "w") as z:
                z.writestr("taplo.exe", "taplo")

        spec = (EXAMPLES / "local.taplo@r0.lua").read_text(encoding="utf-8")
        released = "https://github.com/tamasfe/taplo/releases/download"
        self.assertIn(released, spec)
        path = self.write_spec("taplo.lua", spec.replace(released, self.serve_directory(served)))
        entry = test_config.spec_entry("local.taplo@r0", path, options='{ version = "1.0" }')
        manifest = test_config.write_spec_manifest(self.work, [entry])

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        found = self.run_envy("product", "taplo", "--manifest", manifest)
        self.assertEqual(0, found.returncode, found.stderr)
        tool = Path(found.stdout.strip())
        self.assertIn(b"taplo", tool.read_bytes())
        self.assertTrue(os.access(tool, os.X_OK))


if __name__ == "__main__":
    unittest.main()

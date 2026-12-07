"""A project refuses mutative work on an OS its '@envy platforms' leaves out."""

from __future__ import annotations

import unittest

from . import test_config
from .env import EnvyTestCase

OTHER = "posix" if test_config.HOST_PLATFORMS == "windows" else "windows"
SHELL = "powershell" if test_config.HOST_PLATFORMS == "windows" else "bash"
REFUSAL = "excludes this host's OS"


class TestUndeclaredHost(EnvyTestCase):
    def setUp(self) -> None:
        super().setUp()
        spec = self.write_spec(
            "t.lua",
            'IDENTITY = "local.t@v1"\nUSER_MANAGED = true\nPRODUCTS = { t = "t" }\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n",
        )
        entry = test_config.spec_entry("local.t@v1", spec, setup=["main"])
        self.manifest = test_config.write_spec_manifest(self.work, [entry], deploy=True)
        text = self.manifest.read_text(encoding="utf-8")  # a pin nothing can fetch
        self.manifest.write_text('-- @envy version "9.9.9"\n' + text, encoding="utf-8")
        test_config.set_manifest_platforms(self.manifest, OTHER)
        self.empty = self.make_temp_dir("archives")
        self.depot = self.work / "depot.txt"
        self.depot.write_text("")

    def run_here(self, *args, reexec: bool = True):
        """Refusals come first: before re-exec would fetch the pin from a dead mirror."""
        env = test_config.get_test_env()
        env["ENVY_MIRROR"] = (self.work / "no-mirror").as_uri()
        env["ENVY_TEST_SELF_VERSION" if reexec else "ENVY_NO_REEXEC"] = "1.0.0" if reexec else "1"
        return self.run_envy(*args, cwd=self.work, env=env)

    def test_mutative_commands_refuse(self):
        for args in (
            ("install",),
            ("install", "--sync-only"),
            ("package", "local.t@v1"),
            ("product", "t"),
            ("product", "--run", "t"),
            ("export", "-o", str(self.empty)),
            ("vendor", "--all"),
            ("import", "--dir", str(self.empty)),
            ("import", str(self.depot)),
            ("use", "0.1.6"),
            ("state", "clean"),
            ("state", "clean", "local.t"),
            ("cache", "--local"),
        ):
            with self.subTest(args=args):
                r = self.run_here(*args)
                self.assertNotEqual(0, r.returncode, r.stderr)
                self.assertIn(REFUSAL, r.stderr)
                self.assertIn(f'"{OTHER}"', r.stderr)
                self.assertIn(f'declare "{test_config.HOST_PLATFORMS}"', r.stderr)

        self.assertFalse((self.work / "envy-bin").exists())  # nothing stamped
        self.assertNotIn("0.1.6", self.manifest.read_text(encoding="utf-8"))

    def test_read_only_commands_run(self):
        for args in (("product",), ("product", "--json"), ("state",), ("activate", SHELL)):
            with self.subTest(args=args):
                r = self.run_here(*args, reexec=False)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertNotIn(REFUSAL, r.stderr)


if __name__ == "__main__":
    unittest.main()

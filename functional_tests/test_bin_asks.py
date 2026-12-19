"""What an explicit ask gets: `envy bin --command x` never a product; `envy bin --product
x` and `envy product x` never a command -- save a COMMANDS entry without `run`, which is
its product. Under a phase, a record envy cannot trust stops the run.
"""

from __future__ import annotations

import json
import os
import subprocess
import unittest
from pathlib import Path

from . import test_product_shim
from .test_product_run import _ProductRunBase


class TestWhatAnAskGets(_ProductRunBase):
    NON_HOST = test_product_shim.TestCommands.NON_HOST
    with_bystander = test_product_shim.TestCommands.with_bystander
    commands = test_product_shim.TestCommands.commands

    def bin(self, proj: Path, *argv) -> subprocess.CompletedProcess:
        return self.run_envy("bin", "--manifest", proj / "envy.lua", *argv, env=self.env,
                             cwd=self.tree)

    def test_command_runs_an_entry_without_run_as_its_product(self):
        """With the entry's install, env and cwd: what `bin/tool` runs too."""
        proj, flag = self.with_bystander()
        (proj / "sub").mkdir()
        self.commands(proj, 'tool = { install = true, cwd = "sub", env = { PROBE_CMD = "c" } }')
        r = self.bin(proj, "--command", "tool", "--", "a")
        self.assertEqual(0, r.returncode, r.stderr)
        seen = json.loads(r.stdout)
        self.assertEqual(("t", ["a"]), (seen["marker"], seen["argv"]))
        self.assertEqual("c", seen["env"].get("PROBE_CMD"))
        self.assertTrue(os.path.samefile(proj / "sub", seen["cwd"]))
        self.assertTrue(flag.exists(), "its install never ran")

    def test_an_entry_off_its_platforms_runs_nothing_unless_the_product_is_asked_for(self):
        proj, flag = self.with_bystander()
        self.commands(proj, f'tool = {{ run = {{ "{{{{tool}}}}", "cmd" }}, install = true, '
                            f'env = {{ PROBE_CMD = "c" }}, platforms = {{ "{self.NON_HOST}" }} }}')
        for flags in ((), ("--command",)):
            with self.subTest(flags=flags):
                r = self.bin(proj, *flags, "tool", "--", "a")
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual("", r.stdout)
        r = self.bin(proj, "--product", "tool", "--", "a")
        self.assertEqual(0, r.returncode, r.stderr)
        seen = json.loads(r.stdout)
        self.assertEqual(["a"], seen["argv"])
        for name in ("PROBE_CMD", "ENVY_RUN_INSTALLED", "ENVY_RUN_COMMANDS"):
            self.assertNotIn(name, seen["env"])
        self.assertFalse(flag.exists(), "a product ask ran the command's install")

    def test_product_lists_no_command(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { "{{tool}}", "from-command" }, hello = { "{{tool}}" }')
        r = self.run_envy("product", "--json", "--manifest", proj / "envy.lua", env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        listed = json.loads(r.stdout)
        self.assertNotIn("hello", listed)
        self.assertIsInstance(listed["tool"], str)  # the product's path, not an argv
        r = self.run_envy("product", "--manifest", proj / "envy.lua", env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        rows = [line.split()[0] for line in r.stderr.splitlines() if line.strip()]
        self.assertIn("tool", rows)
        self.assertNotIn("hello", rows)
        self.assertNotIn("from-command", r.stderr)

    # -- a phase's record ------------------------------------------------------

    def under_phase(self, proj: Path, **record) -> subprocess.CompletedProcess:
        """`bin/tool` as if a phase of this project ran it, with `record` its ENVY_PHASE."""
        phase = json.dumps({"bin": str(proj / "tools"), **record})
        return self.call([self.wrapper(proj)], env={**self.env, "ENVY_PHASE": phase})

    def test_a_phase_record_envy_cannot_read_fails(self):
        proj, _ = self.with_bystander()
        r = self.under_phase(proj, phase="bogus", roots=[])
        self.assertNotEqual(0, r.returncode)
        self.assertIn("bin: unreadable ENVY_PHASE: ", r.stderr)
        self.assertEqual("", r.stdout)

    def test_a_phase_whose_package_changed_since_its_build_fails(self):
        proj, _ = self.with_bystander()
        r = self.under_phase(proj, manifest=str(proj / "envy.lua"), pkg="local.tool@r1",
                             phase="build", root=str(proj), roots=["local.tool@r1"],
                             hash="0")
        self.assertNotEqual(0, r.returncode)
        self.assertIn("no longer resolves 'local.tool@r1' as its build did", r.stderr)
        self.assertEqual("", r.stdout)


if __name__ == "__main__":
    unittest.main()

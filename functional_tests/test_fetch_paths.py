"""Functional tests for what a relative path means to FETCH, envy.fetch and depots.

The directory envy runs from never decides: every install here runs from one that holds
its own file of the same name, or none at all.
"""

import hashlib
import shutil
import unittest

from . import test_config
from .env import EnvyTestCase


class TestRelativeFetchPaths(EnvyTestCase):
    IDENTITY = "local.relative@v1"

    def setUp(self):
        super().setUp()
        self.write_spec("f.txt", "beside the spec")
        self.elsewhere = self.work / "sub"
        self.write_spec("f.txt", "wrong", self.elsewhere)

    def install_spec(self, body: str):
        """Install a spec beside f.txt, running from the directory with the other one."""
        spec = self.write_spec("spec.lua", f'IDENTITY = "{self.IDENTITY}"\n{body}\n')
        manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])
        before = sorted(p.name for p in self.elsewhere.iterdir())
        run = self.install(manifest, cwd=self.elsewhere)
        self.assertEqual(before, sorted(p.name for p in self.elsewhere.iterdir()))
        return run

    def payload(self, run, name: str = "f.txt") -> str:
        self.assertEqual(0, run.returncode, run.stderr)
        entries = self.pkg_entries(self.IDENTITY)
        self.assertEqual(1, len(entries), entries)
        return (entries[0] / "pkg" / name).read_text(encoding="utf-8")

    def test_a_declared_source_is_beside_the_spec(self):
        for form in (
            'FETCH = "f.txt"',
            'FETCH = { source = "./f.txt" }',
            'FETCH = { "f.txt" }',
            'FETCH = function() return "f.txt" end',
        ):
            with self.subTest(form):
                self.assertEqual("beside the spec", self.payload(self.install_spec(form)))
                test_config.rmtree(self.cache_root / "packages")

    @unittest.skipIf(shutil.which("git") is None, "git binary not available")
    def test_a_declared_git_source_is_beside_the_spec(self):
        repo = self.make_git_repo({"g.txt": "from git"})
        shutil.move(repo, self.work / "r.git")
        run = self.install_spec(
            'FETCH = { source = "r.git", ref = "main" }\n'
            "INSTALL = function(install_dir, stage_dir)\n"
            '  envy.copy(stage_dir .. "r.git/g.txt", install_dir .. "g.txt")\nend'
        )
        self.assertEqual("from git", self.payload(run, "g.txt"))

    def test_envy_fetch_paths_are_in_the_phase_directory(self):
        """As every other envy.* path in FETCH: the source, dest and verify_hash's file."""
        digest = hashlib.sha256(b"made here").hexdigest()
        run = self.install_spec(
            "FETCH = function(tmp)\n"
            '  envy.write("made.txt", "made here")\n'
            '  assert(envy.fetch("made.txt", { dest = "dl" }) == "made.txt")\n'
            f'  assert(envy.verify_hash("dl/made.txt", "{digest}"))\n'
            '  envy.move("dl/made.txt", "f.txt")\n'
            '  envy.commit_fetch("f.txt")\nend'
        )
        self.assertEqual("made here", self.payload(run))

    def test_envy_fetch_into_dot_can_be_committed(self):
        source = self.lua_path(self.work / "f.txt")
        run = self.install_spec(
            f'FETCH = function() envy.commit_fetch(envy.fetch("{source}", {{ dest = "." }})) end'
        )
        self.assertEqual("beside the spec", self.payload(run))

    def test_a_nested_name_is_committed_under_its_directory(self):
        run = self.install_spec(
            'FETCH = function() envy.write("sub/a.txt", "A"); envy.commit_fetch("sub/a.txt") end\n'
            "INSTALL = function(install_dir, stage_dir, fetch_dir)\n"
            '  envy.copy(fetch_dir .. "sub/a.txt", install_dir .. "a.txt")\nend'
        )
        self.assertEqual("A", self.payload(run, "a.txt"))

    def test_a_name_outside_tmp_dir_cannot_be_committed(self):
        """An absolute name was renamed onto itself: 'installed', with nothing in it."""
        for name in ('tmp .. "a.txt"', '"../a.txt"', '"sub/../../a.txt"'):
            with self.subTest(name):
                run = self.install_spec(
                    'FETCH = function(tmp) envy.write(tmp .. "a.txt", "A"); '
                    f"envy.commit_fetch({name}) end"
                )
                self.assertNotEqual(0, run.returncode, run.stderr)
                self.assertIn("inside tmp_dir", run.stderr)
                test_config.rmtree(self.cache_root / "packages")


class TestRelativeDepotPaths(EnvyTestCase):
    """A committed manifest names its depot by where it sits in the project."""

    IDENTITY = "local.stocked@v1"

    def setUp(self):
        super().setUp()
        self.write_spec(
            "spec.lua",
            f'IDENTITY = "{self.IDENTITY}"\nEXPORTABLE = true\n'
            'FETCH = function(tmp) envy.write(tmp .. "f", "F"); envy.commit_fetch("f") end\n',
        )
        self.packages = (
            f'PACKAGES = {{ {{ spec = "{self.IDENTITY}", source = "./spec.lua" }} }}\n'
        )
        run = self.run_envy(
            "export", "-o", self.work / "depot", "--manifest", self.write_manifest(self.packages)
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.archive = next((self.work / "depot").glob("*.tar.zst"))
        self.digest = hashlib.sha256(self.archive.read_bytes()).hexdigest()
        self.write_spec("depot/index.txt", f"{self.digest}  depot/{self.archive.name}\n")
        test_config.rmtree(self.cache_root / "packages")
        self.elsewhere = self.make_temp_dir("elsewhere")

    def assertImported(self, depots: str):
        manifest = self.write_manifest(self.packages + f"PACKAGE_DEPOTS = {{ {depots} }}\n")
        run = self.install(manifest, cwd=self.elsewhere)
        self.assertEqual(0, run.returncode, run.stderr)
        checks = [e.raw["result"] for e in run.events("depot_check")]
        self.assertEqual(["hit"], checks, run.stderr)
        self.assertEqual({self.IDENTITY: "imported"}, run.outcomes(), run.stderr)

    def test_a_depot_and_its_archives_are_named_from_the_project(self):
        self.assertImported('"depot/index.txt"')

    def test_a_depot_functions_entries_are_named_from_the_project(self):
        self.assertImported(
            f'{{ FETCH = function() return {{ {{ url = "depot/{self.archive.name}" }} }} end }}'
        )

    def test_a_depot_function_can_download_its_index(self):
        """No package is in context there, which envy.fetch once read through a null."""
        url = self.serve_directory(self.work / "depot")
        self.assertImported(
            "{ FETCH = function(ctx)\n"
            f'  return envy.fetch("{url}/index.txt", {{ dest = ctx.tmp_dir }})\nend }}'
        )


if __name__ == "__main__":
    unittest.main()

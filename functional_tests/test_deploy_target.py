"""Where envy self-deploys (#447): into the cache its command resolves, and nowhere else.

A local-cache project never writes the user-wide cache, so each test runs in a sandboxed
HOME and asserts on every tree a wrong resolution could reach.
"""

import sys
import unittest
from pathlib import Path
from types import SimpleNamespace

from . import test_config
from .env import EnvyTestCase

HOST = test_config.HOST_PLATFORMS


class TestDeployTarget(EnvyTestCase):
    envy_watchdog_timeout = 60  # a wrong deploy copies the (sanitized) binary per run

    def setUp(self):
        super().setUp()
        self.version = test_config.get_envy_version()

    def _scene(self) -> SimpleNamespace:
        """Local-cache projects P and Q, a dir in neither, and a sandboxed HOME."""
        root = self.make_temp_dir("scene")
        env = test_config.sandbox_home_env(root / "home")
        s = SimpleNamespace(
            env=env,
            user_wide=test_config.sandbox_user_wide_root(env),
            p=self._project(root / "p"),
            q=self._project(root / "q"),
            outside=root / "outside",
        )
        s.outside.mkdir()
        return s

    @staticmethod
    def _project(path: Path, header: str = "", cache: str = "out/.envy") -> Path:
        (path / "tools").mkdir(parents=True, exist_ok=True)
        (path / "envy.lua").write_text(
            f'-- @envy bin "tools"\n-- @envy platforms "{HOST}"\n'
            f'-- @envy cache-local "{cache}"\n{header}PACKAGES = {{}}\n',
            encoding="utf-8",
        )
        return path

    def _envy(self, s: SimpleNamespace, *args, cwd: Path):
        return test_config.run(
            [str(self.envy), *(str(a) for a in args)],
            cwd=cwd, capture_output=True, text=True, env=s.env, timeout=30,
        )

    def _deployed(self, root: Path) -> bool:
        return (root / "envy" / self.version / self.envy.name).is_file()

    def assertUntouched(self, s: SimpleNamespace, *projects: Path, detail: str = ""):
        for tree in ("envy", "shell"):
            self.assertFalse((s.user_wide / tree).exists(), f"user-wide {tree}/ {detail}")
        for p in projects:
            self.assertFalse((p / "out" / ".envy").exists(), f"{p.name}'s tree {detail}")

    def test_a_command_with_no_manifest_deploys_nowhere(self):
        """It uses no cache: not the cwd's, not --project's, not the user-wide one.

        Bare in another project is how shell hooks run `deactivate`: the cached binary
        itself, no launcher and no --project, from wherever the user just cd'd to.
        """
        files = self.make_temp_dir("files")
        (files / "a.txt").write_text("a", encoding="utf-8")
        (files / "noop.lua").write_text("-- noop\n", encoding="utf-8")
        (files / "junk.tar.gz").write_bytes(b"not an archive")
        (files / "depot.txt").write_text("", encoding="utf-8")
        # Each must parse; failing afterwards is fine, as deploy used to precede execute.
        commands = {
            "version": ["version"],
            "hash": ["hash", files / "a.txt"],
            "lua": ["lua", files / "noop.lua"],
            "deactivate": ["deactivate", "bash"],
            "extract": ["extract", files / "junk.tar.gz", files / "x"],
            "fetch": ["fetch", files / "a.txt", files / "fetched.txt"],
            "git-resolve": ["git-resolve", (files / "no-repo").as_uri(), "main"],
            "merge-depot": ["merge-depot", files / "depot.txt"],
            "mirror-envy": ["mirror-envy", "not-a-version", files / "mirror"],
        }
        for name, argv in commands.items():
            for how in ("--project P, in Q", "--project P, outside", "bare, in Q"):
                with self.subTest(command=name, how=how):
                    s = self._scene()
                    anchor = [] if how.startswith("bare") else ["--project", s.p]
                    cwd = s.outside if how.endswith("outside") else s.q
                    self._envy(s, *anchor, *argv, cwd=cwd)
                    self.assertUntouched(s, s.p, s.q, detail=f"written by {name}")

    def test_init_deploys_where_it_writes_types(self):
        """The new project is on the user-wide cache, so envy lands there alone."""
        s = self._scene()
        new = s.outside / "new"

        r = self._envy(s, "--project", s.p, "init", new, new / "tools", "--platform", HOST,
                       cwd=s.q)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(self._deployed(s.user_wide), f"no envy under {s.user_wide}")
        self.assertFalse((s.p / "out").exists(), "deployed into --project's tree")
        self.assertFalse((s.q / "out").exists(), "deployed into the cwd's tree")

    def test_a_manifest_envy_rejects_deploys_nowhere(self):
        """The launchers ignore a directive envy rejects; envy fell back to user-wide."""
        s = self._scene()
        self._project(s.p, '-- @envy cache-posix "/opt/x"\n')

        r = self._envy(s, "--project", s.p, "install", cwd=s.outside)

        self.assertNotEqual(0, r.returncode, r.stdout)
        self.assertIn("cache-posix", r.stderr)
        self.assertUntouched(s, s.p)

    def test_install_deploys_into_the_manifest_it_names(self):
        """--manifest outranks the cwd for the command, so for its deploy too."""
        s = self._scene()

        r = self._envy(s, "install", "--manifest", s.p / "envy.lua", cwd=s.outside)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertUntouched(s, s.q)
        self.assertTrue(self._deployed(s.p / "out" / ".envy"))

    def test_install_subproject_deploys_into_the_leafs_cache(self):
        """--subproject loads the nearest manifest; deploying to the top split the run."""
        s = self._scene()
        leaf = s.p / "leaf"
        self._project(leaf, '-- @envy root "false"\n', cache="leaf-cache")

        r = self._envy(s, "--project", s.p, "install", "--subproject", cwd=leaf)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertUntouched(s, s.p, s.q)
        self.assertTrue(self._deployed(leaf / "leaf-cache"))

    def test_run_deploys_into_the_scripts_project(self):
        """`run cmd -- script` discovers from the script; the deploy did from the cwd."""
        s = self._scene()
        probe = s.p / "probe.py"
        probe.write_text("pass\n", encoding="utf-8")

        r = self._envy(s, "run", sys.executable, "--", probe, cwd=s.outside)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertUntouched(s, s.q)
        self.assertTrue(self._deployed(s.p / "out" / ".envy"))

    def test_shell_outside_any_project_writes_the_hooks_it_prints(self):
        """`envy shell` is how a user first gets hooks; it deploys into their root."""
        s = self._scene()

        r = self._envy(s, "shell", "bash", cwd=s.outside)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue((s.user_wide / "shell" / "hook.bash").is_file())


if __name__ == "__main__":
    unittest.main()

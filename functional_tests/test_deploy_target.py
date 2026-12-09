"""Where envy self-deploys (#447): only into the cache its command resolves.

HOME is sandboxed; each test asserts on every tree a wrong resolution could reach.
"""

import sys
import unittest
from pathlib import Path
from types import SimpleNamespace

from . import test_config
from .env import EnvyTestCase
from .test_export_import import create_test_archive
from .trace_parser import TraceParser

HOST = test_config.HOST_PLATFORMS
LOCAL = Path("out", ".envy")  # every scene project's cache-local tree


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
    def _project(path: Path, header: str = "", cache: str = LOCAL.as_posix()) -> Path:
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
            self.assertFalse((p / LOCAL).exists(), f"{p.name}'s tree {detail}")

    def test_a_command_with_no_manifest_deploys_nowhere(self):
        """No cache, so no deploy: not the cwd's, --project's or user-wide.
        Bare in Q is how shell hooks run `deactivate`."""
        files = self.make_temp_dir("files")
        (files / "a.txt").write_text("a", encoding="utf-8")
        (files / "noop.lua").write_text("-- noop\n", encoding="utf-8")
        (files / "junk.tar.gz").write_bytes(b"not an archive")
        (files / "depot.txt").write_text("", encoding="utf-8")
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
            for anchored, where in ((True, "q"), (True, "outside"), (False, "q")):
                with self.subTest(command=name, anchored=anchored, cwd=where):
                    s = self._scene()
                    anchor = ["--project", s.p] if anchored else []
                    r = self._envy(s, *anchor, *argv, cwd=getattr(s, where))
                    self.assertNotIn("Error: ", r.stderr)  # parsed; failing later is fine
                    self.assertUntouched(s, s.p, s.q, detail=f"written by {name}")

    def test_init_deploys_where_it_writes_types(self):
        """The new project is on the user-wide cache, so envy lands there alone."""
        s = self._scene()
        new = s.outside / "new"

        r = self._envy(s, "--project", s.p, "init", new, new / "tools", "--platform", HOST,
                       cwd=s.q)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue(self._deployed(s.user_wide), f"no envy under {s.user_wide}")
        self.assertTrue((s.user_wide / "envy" / self.version / "envy.lua").is_file())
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

        r = self._envy(s, "install", "--manifest", s.p / "envy.lua", cwd=s.q)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertUntouched(s, s.q)
        self.assertTrue(self._deployed(s.p / LOCAL))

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

        r = self._envy(s, "run", sys.executable, "--", probe, cwd=s.q)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertUntouched(s, s.q)
        self.assertTrue(self._deployed(s.p / LOCAL))

    def test_activate_resolves_its_project_once(self):
        """It resolved, then cmd_startup_load re-read and re-resolved: two answers a
        concurrent `cache --local` could split."""
        s = self._scene()
        trace = s.outside / "trace.jsonl"
        sh = "powershell" if sys.platform == "win32" else "bash"  # what each OS activates

        r = self._envy(s, f"--trace=file:{trace}", "--project", s.p, "activate", sh,
                       cwd=s.outside)

        self.assertEqual(0, r.returncode, r.stderr)
        events = [e for e in TraceParser(trace).parse() if e.event == "manifest_resolved"]
        self.assertEqual(1, len(events), [e.raw for e in events])
        self.assertTrue(self._deployed(s.p / LOCAL))

    def test_import_of_an_archive_deploys_into_the_manifest_it_names(self):
        """The archive path ignored --manifest, so package and envy landed in the cwd's."""
        work = self.make_temp_dir("pkg")
        digest = create_test_archive(work / "t.tar.gz")
        (work / "pkg.lua").write_text(
            'IDENTITY = "local.dt_pkg@v1"\nEXPORTABLE = true\nSTAGE = { strip = 1 }\n'
            f'FETCH = {{ source = "{(work / "t.tar.gz").as_posix()}",\n'
            f'          sha256 = "{digest}" }}\n',
            encoding="utf-8",
        )
        manifest = work / "envy.lua"
        manifest.write_text(test_config.make_manifest(
            f'PACKAGES = {{ {{ spec = "local.dt_pkg@v1", '
            f'source = "{(work / "pkg.lua").as_posix()}" }} }}\n'), encoding="utf-8")
        for args in (["install"], ["export", "local.dt_pkg@v1", "-o", work]):
            run = self.run_envy(*args, "--manifest", manifest)
            self.assertEqual(0, run.returncode, run.stderr)
        archive, = work.glob("*.tar.zst")
        s = self._scene()

        r = self._envy(s, "import", archive, "--manifest", s.p / "envy.lua", cwd=s.q)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertUntouched(s, s.q)
        self.assertTrue(self._deployed(s.p / LOCAL))
        self.assertTrue((s.p / LOCAL / "packages").is_dir())

    def test_shell_outside_any_project_writes_the_hooks_it_prints(self):
        """`envy shell` is how a user first gets hooks; it deploys into their root."""
        s = self._scene()

        r = self._envy(s, "shell", "bash", cwd=s.outside)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue((s.user_wide / "shell" / "hook.bash").is_file())

    def test_shell_in_a_local_project_deploys_nothing(self):
        """A local tree never holds hooks, so `shell` has no reason to fill it."""
        s = self._scene()

        r = self._envy(s, "--project", s.p, "shell", "bash", cwd=s.outside)

        self.assertNotEqual(0, r.returncode, r.stdout)
        self.assertIn("never populates shell hooks", r.stderr)
        self.assertUntouched(s, s.p)

    def test_shell_under_an_override_ignores_the_manifest(self):
        """An override alone decides the hook root, so a bad manifest can't block it."""
        s = self._scene()
        self._project(s.p, '-- @envy cache-posix "/opt/x"\n')
        override = s.outside / "override"

        r = self._envy(s, "--cache-root", override, "--project", s.p, "shell", "zsh",
                       cwd=s.outside)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue((override / "shell" / "hook.zsh").is_file())

    def test_cache_mode_refuses_a_bad_override_before_writing(self):
        """`cache --local`/`--shared` wrote the marker, then failed on the override."""
        for flag, via_env in (("--shared", False), ("--local", False), ("--local", True)):
            with self.subTest(flag=flag, via_env=via_env):
                s = self._scene()
                if flag == "--local":  # shared by default, so --local records a marker
                    (s.p / "envy.lua").write_text(
                        f'-- @envy platforms "{HOST}"\nPACKAGES = {{}}\n',
                        encoding="utf-8")
                if via_env:
                    s.env["ENVY_CACHE_ROOT"] = "relative"
                cli = [] if via_env else ["--cache-root", "relative"]

                r = self._envy(s, *cli, "--project", s.p, "cache", flag, cwd=s.outside)

                self.assertNotEqual(0, r.returncode, r.stdout)
                self.assertIn("cache root override", r.stderr)
                self.assertEqual([], list(s.p.glob(".envy-cache-*")))


if __name__ == "__main__":
    unittest.main()

"""ENVY_CACHE_MODE_OVERRIDE: one user's cache mode, for every project that hasn't got one.

Precedence: --cache-root/ENVY_CACHE_ROOT > `envy cache` marker > ENVY_CACHE_MODE_OVERRIDE >
@envy cache-mode > @envy cache-local > shared. The launchers' half of the same rule is in
test_launcher_root.py (parity), test_bootstrap.py (end to end) and test_reexec.py.
"""

import itertools
import subprocess
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

VAR = "ENVY_CACHE_MODE_OVERRIDE"
REFUSED = f'{VAR} must be "local" or "shared"'
MARKERS = {"local": ".envy-cache-local", "shared": ".envy-cache-shared"}

# Manifest header -> (mode it declares, the tier `envy cache` names for it).
DIRECTIVES = {
    "": ("shared", "default"),
    '-- @envy cache-local "out/.envy"\n': ("local", "@envy cache-local"),
    '-- @envy cache-mode "local"\n': ("local", "@envy cache-mode"),
    '-- @envy cache-mode "shared"\n': ("shared", "@envy cache-mode"),
    '-- @envy cache-local "out/.envy"\n-- @envy cache-mode "shared"\n':
        ("shared", "@envy cache-mode"),
}
LOCAL_DEFAULT = '-- @envy cache-local "out/.envy"\n'

SPEC = """IDENTITY = "local.pkg@r1"
PRODUCTS = { tool = "tool.txt" }
FETCH = function() end
INSTALL = function(install_dir)
  local f = io.open(install_dir .. "/tool.txt", "w"); f:write("x"); f:close()
end
"""


class _ModeOverrideBase(EnvyTestCase):
    envy_watchdog_timeout = 120  # matrices, and a self-deploy into each fresh tree

    def setUp(self) -> None:
        super().setUp()
        self.work = self.work.resolve()  # envy reports macOS's /private/var
        self.project = self.work / "project"
        self.project.mkdir()
        self.base_env = test_config.sandbox_home_env(self.work / "home")
        self.user_wide = test_config.sandbox_user_wide_root(self.base_env)

    def declare(self, header: str, packages: str = "PACKAGES = {}\n") -> str:
        """Write the project's manifest; returns `header`, for chaining into local_tree()."""
        (self.project / "envy.lua").write_text(
            header + test_config.make_manifest(packages), encoding="utf-8")
        return header

    def declare_package(self, header: str) -> None:
        self.write_spec("pkg.lua", SPEC, self.project)
        self.declare(header, 'PACKAGES = { { spec = "local.pkg@r1", source = "pkg.lua" } }\n')

    def local_tree(self, header: str = LOCAL_DEFAULT) -> Path:
        return self.project / ("out/.envy" if "cache-local" in header else ".envy/cache")

    def set_marker(self, mode: str | None) -> None:
        for name in MARKERS.values():
            (self.project / name).unlink(missing_ok=True)
        if mode:
            (self.project / MARKERS[mode]).touch()

    def recorded(self) -> set[str]:
        return {mode for mode, name in MARKERS.items() if (self.project / name).exists()}

    def env(self, override: str | None, **extra: str) -> dict[str, str]:
        return {**self.base_env, **({} if override is None else {VAR: override}), **extra}

    def envy_as(self, override: str | None, *args, cwd: Path | None = None,
                **extra: str) -> subprocess.CompletedProcess:
        """`envy <args>` in the project, with no --cache-root: that outranks everything."""
        return test_config.run(
            [str(self.envy), *(str(a) for a in args)],
            cwd=cwd or self.project, capture_output=True, text=True,
            env=self.env(override, **extra))

    def root(self, override: str | None, **kwargs) -> Path:
        r = self.envy_as(override, "cache", "--root", **kwargs)
        self.assertEqual(0, r.returncode, r.stderr)
        return Path(r.stdout.strip())

    def assertInstalledOnlyIn(self, tree: Path, *others: Path) -> None:
        self.assertTrue((tree / "packages" / "local.pkg@r1").is_dir(), f"nothing in {tree}")
        for other in others:
            self.assertFalse((other / "packages").exists(), f"packages also in {other}")


class TestModeOverrideResolution(_ModeOverrideBase):
    """Which tree wins, and which tier takes the credit."""

    def test_every_combination_of_directive_marker_and_override(self) -> None:
        for header, marker, override in itertools.product(
            DIRECTIVES, (None, "local", "shared"), (None, "", "local", "shared")
        ):
            with self.subTest(header=header, marker=marker, override=override):
                self.declare(header)
                self.set_marker(marker)
                mode, tier = (
                    (marker, "recorded by 'envy cache'") if marker
                    else (override, VAR) if override  # set but empty is unset
                    else DIRECTIVES[header])
                want = self.local_tree(header) if mode == "local" else self.user_wide

                r = self.envy_as(override, "cache")

                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(f"Cache: {want}  ({tier})", r.stdout.splitlines()[0])

    def test_an_explicit_root_outranks_the_override(self) -> None:
        self.declare(LOCAL_DEFAULT)
        explicit = self.work / "explicit"
        for override in ("local", "shared"):
            with self.subTest(override=override):
                self.assertEqual(explicit, self.root(override, ENVY_CACHE_ROOT=str(explicit)))
                r = self.envy_as(override, "--cache-root", explicit, "cache", "--root")
                self.assertEqual(str(explicit), r.stdout.strip(), r.stderr)

    def test_a_marker_in_a_relocated_state_dir_still_wins(self) -> None:
        self.declare('-- @envy state-dir "st"\n')
        (self.project / "st").mkdir()
        (self.project / "st" / MARKERS["local"]).touch()
        self.assertEqual(self.project / ".envy" / "cache", self.root("shared"))

    def test_the_local_tree_anchors_to_the_manifest_from_any_directory(self) -> None:
        self.declare("")
        sub = self.project / "a" / "b"
        sub.mkdir(parents=True)
        self.assertEqual(self.project / ".envy" / "cache", self.root("local", cwd=sub))

    def test_the_user_wide_root_ignores_it(self) -> None:
        self.declare(LOCAL_DEFAULT)
        for override in ("local", "shared", "bogus"):
            with self.subTest(override=override):
                r = self.envy_as(override, "cache", "--user-wide-root")
                self.assertEqual(str(self.user_wide), r.stdout.strip(), r.stderr)


class TestModeOverrideOutsideAProject(_ModeOverrideBase):
    """No project means nothing to override: `local` has no directory to anchor to."""

    def test_no_manifest_means_the_user_wide_cache(self) -> None:
        for override in ("local", "shared", "bogus"):
            with self.subTest(override=override):
                self.assertEqual(self.user_wide, self.root(override))

    def test_init_creates_a_project_whatever_it_says(self) -> None:
        for n, extra in enumerate(((), ("--envy-version", "1.2.3"))):
            with self.subTest(extra=extra):
                target = self.work / f"fresh{n}"
                r = self.envy_as("local", "init", target, target / "tools", "--platform",
                                 test_config.HOST_PLATFORMS, *extra,
                                 ENVY_NO_REEXEC="1")  # a stamped build would fetch 1.2.3
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertTrue((target / "envy.lua").is_file())
                self.assertTrue((self.user_wide / "envy").is_dir())


class TestModeOverrideRejectsBadValues(_ModeOverrideBase):
    def test_only_the_two_modes_are_values(self) -> None:
        self.declare("")
        for bad in ("Shared", "LOCAL", "1", "true", "none", " shared", "shared ", "a&b"):
            with self.subTest(value=bad):
                r = self.envy_as(bad, "cache", "--root")
                self.assertNotEqual(0, r.returncode, r.stdout)
                self.assertIn(REFUSED, r.stderr)
                self.assertIn(f"'{bad}'", r.stderr)

    def test_a_bad_value_fails_before_any_write(self) -> None:
        """Even under a marker that would have won: a typo must not wait to be noticed."""
        self.declare_package(LOCAL_DEFAULT)
        for marker, args in itertools.product(
            (None, "shared"),
            (("install",), ("cache",), ("cache", "--local"), ("cache", "--shared"),
             ("cache", "--self-deploy"), ("product", "tool")),
        ):
            with self.subTest(marker=marker, args=args):
                self.set_marker(marker)
                before = sorted(self.work.rglob("*"))
                r = self.envy_as("bogus", *args)
                self.assertNotEqual(0, r.returncode, r.stdout)
                self.assertIn(REFUSED, r.stderr)
                self.assertEqual(before, sorted(self.work.rglob("*")))

    def test_a_bad_value_is_never_read_where_it_cannot_matter(self) -> None:
        self.declare_package(LOCAL_DEFAULT)
        for args in (("--version",), ("version",),
                     ("--cache-root", self.cache_root, "cache", "--root"),
                     ("--cache-root", self.cache_root, "install")):
            with self.subTest(args=args):
                r = self.envy_as("bogus", *args)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertNotIn(VAR, r.stderr)


class TestModeOverrideAndTheMarkerCommands(_ModeOverrideBase):
    """`envy cache --local/--shared` is the per-project choice, and has to stay one."""

    def test_a_request_always_takes_effect_and_is_recorded_when_it_must_be(self) -> None:
        """Recorded unless the manifest and the override both already say so."""
        for header, override, request, stale in itertools.product(
            ("", LOCAL_DEFAULT), (None, "", "local", "shared"), ("local", "shared"),
            (None, "local", "shared"),
        ):
            with self.subTest(header=header, override=override, request=request, stale=stale):
                self.declare(header)
                self.set_marker(stale)
                agreed = DIRECTIVES[header][0] == request and (override or request) == request

                r = self.envy_as(override, "cache", f"--{request}")

                self.assertEqual(0, r.returncode, r.stderr)
                want = self.local_tree(header) if request == "local" else self.user_wide
                self.assertEqual(set() if agreed else {request}, self.recorded())
                self.assertIn(f"Cache: {want}  (", r.stdout)
                self.assertEqual(want, self.root(override))

    def test_a_recorded_choice_outlives_the_override(self) -> None:
        """Chosen under one value, it holds under the other and with none."""
        for override, request in itertools.product(("local", "shared"), ("local", "shared")):
            with self.subTest(override=override, request=request):
                opposite_default = LOCAL_DEFAULT if request == "shared" else ""
                self.declare(opposite_default)
                self.set_marker(None)
                r = self.envy_as(override, "cache", f"--{request}")
                self.assertEqual(0, r.returncode, r.stderr)
                want = self.user_wide if request == "shared" else self.project / ".envy/cache"
                for later in (None, "local", "shared"):
                    self.assertEqual(want, self.root(later), f"later {VAR}={later}")

    def test_opting_a_project_out_of_a_shared_override(self) -> None:
        """--local on a local-default project used to be a no-op: the manifest agreed."""
        self.declare(LOCAL_DEFAULT)
        self.assertEqual(self.user_wide, self.root("shared"))

        r = self.envy_as("shared", "cache", "--local")

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIn(f"Previous: {self.user_wide}", r.stdout)
        self.assertEqual(1, len(list((self.user_wide / "activate").iterdir())),
                         "shells activated under the override were not told to refresh")
        self.assertEqual({"local"}, self.recorded())
        self.assertEqual(self.local_tree(), self.root("shared"))

        # Without the variable the marker is redundant, so the same command clears it.
        self.assertEqual(0, self.envy_as(None, "cache", "--local").returncode)
        self.assertEqual(set(), self.recorded())

    def test_the_choice_is_recorded_even_under_an_explicit_root(self) -> None:
        """The root outranks the mode for this run only. Skipping the variable here would
        find `--local` redundant and record nothing, losing it once the root is unset."""
        self.declare(LOCAL_DEFAULT)
        explicit = self.work / "explicit"
        by_flag = lambda mode: self.envy_as(mode, "--cache-root", explicit, "cache", "--local")
        by_env = lambda mode: self.envy_as(
            mode, "cache", "--local", ENVY_CACHE_ROOT=str(explicit))
        for name, choose_local in (("flag", by_flag), ("env", by_env)):
            with self.subTest(root=name):
                self.set_marker(None)
                r = choose_local("bogus")  # so a bad value can't be waved through
                self.assertNotEqual(0, r.returncode, r.stdout)
                self.assertIn(REFUSED, r.stderr)
                self.assertEqual(set(), self.recorded())

                r = choose_local("shared")
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual({"local"}, self.recorded())
                self.assertEqual(self.local_tree(), self.root("shared"))

    def test_both_markers_is_still_an_error_and_still_repairable(self) -> None:
        self.declare("")
        for name in MARKERS.values():
            (self.project / name).touch()
        r = self.envy_as("shared", "cache", "--root")
        self.assertNotEqual(0, r.returncode)
        self.assertIn("both", r.stderr)

        self.assertEqual(0, self.envy_as("shared", "cache", "--local").returncode)
        self.assertEqual({"local"}, self.recorded())


class TestModeOverrideScenarios(_ModeOverrideBase):
    """Whole commands: where the bytes land, not what a report says."""

    def install(self, override: str | None) -> subprocess.CompletedProcess:
        r = self.envy_as(override, "install")
        self.assertEqual(0, r.returncode, r.stderr)
        return r

    def test_shared_moves_a_local_project_into_the_user_wide_cache(self) -> None:
        """The reason this exists: one variable, and no clone grows its own cache."""
        self.declare_package(LOCAL_DEFAULT)

        r = self.install("shared")

        self.assertInstalledOnlyIn(self.user_wide, self.local_tree())
        self.assertFalse((self.project / "out").exists(), "the local tree was created anyway")
        self.assertEqual(set(), self.recorded(), "an install must not record a choice")
        self.assertNotIn("Caching packages in", r.stderr)
        self.assertTrue((self.user_wide / "shell").is_dir(), "a shared tree gets the hooks")

    def test_two_local_clones_share_one_package(self) -> None:
        self.declare_package(LOCAL_DEFAULT)
        self.install("shared")
        [entry] = (self.user_wide / "packages" / "local.pkg@r1").iterdir()
        built = (entry / "pkg" / "tool.txt").stat().st_mtime_ns

        first, self.project = self.project, self.work / "clone"
        self.project.mkdir()
        self.declare_package(LOCAL_DEFAULT)
        self.install("shared")

        self.assertEqual([entry], list(entry.parent.iterdir()))
        self.assertEqual(built, (entry / "pkg" / "tool.txt").stat().st_mtime_ns)
        for clone in (first, self.project):
            self.assertFalse((clone / "out").exists())

    def test_local_keeps_a_shared_project_out_of_the_user_wide_cache(self) -> None:
        self.declare_package("")

        r = self.install("local")

        self.assertInstalledOnlyIn(self.project / ".envy" / "cache")
        self.assertFalse(self.user_wide.exists(), "a local run wrote to the user-wide cache")
        self.assertIn("Caching packages in", r.stderr)

    def test_a_project_already_local_stays_local(self) -> None:
        """Existing `envy cache --local` state wins; the override is for projects without."""
        self.declare_package("")
        self.assertEqual(0, self.envy_as(None, "cache", "--local").returncode)

        self.install("shared")

        self.assertInstalledOnlyIn(self.project / ".envy" / "cache", self.user_wide)

    def test_a_local_tree_on_disk_is_not_a_choice(self) -> None:
        """Only a marker is: a tree an earlier install left behind is unused, not deleted."""
        self.declare_package(LOCAL_DEFAULT)
        self.install(None)
        self.assertInstalledOnlyIn(self.local_tree(), self.user_wide)

        self.install("shared")

        self.assertTrue((self.user_wide / "packages" / "local.pkg@r1").is_dir())
        self.assertTrue((self.local_tree() / "packages" / "local.pkg@r1").is_dir())

    def test_every_consumer_reads_the_same_tree(self) -> None:
        self.declare_package(LOCAL_DEFAULT)
        self.install("shared")
        shell = "powershell" if sys.platform == "win32" else "bash"
        for args in (("product", "tool"), ("package", "local.pkg@r1"), ("activate", shell)):
            with self.subTest(args=args):
                r = self.envy_as("shared", *args)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertPathContains(r.stdout.replace("\\\\", "\\"), str(self.user_wide))
        self.assertFalse((self.project / "out").exists())

    def test_import_fills_the_tree_install_reads(self) -> None:
        self.declare_package(LOCAL_DEFAULT)
        self.install(None)
        archives = self.make_temp_dir("export")
        r = self.envy_as(None, "export", "-o", archives)
        self.assertEqual(0, r.returncode, r.stderr)
        test_config.rmtree(self.project / "out")
        [archive] = archives.iterdir()

        r = self.envy_as("shared", "import", archive)

        self.assertEqual(0, r.returncode, r.stderr)
        self.assertInstalledOnlyIn(self.user_wide, self.local_tree())

    def test_shell_populates_hooks_only_when_it_resolves_shared(self) -> None:
        """`envy shell` in a local project writes none; the override decides which it is."""
        for header, override, writes in ((LOCAL_DEFAULT, "shared", True), ("", "local", False)):
            with self.subTest(override=override):
                self.declare(header)
                test_config.rmtree(self.user_wide)
                r = self.envy_as(override, "shell", "zsh")
                self.assertEqual(writes, r.returncode == 0, r.stderr)
                self.assertEqual(writes, (self.user_wide / "shell" / "hook.zsh").is_file())

    def test_an_envy_started_by_envy_run_agrees(self) -> None:
        self.declare(LOCAL_DEFAULT)
        (self.project / "envy-bin").mkdir()  # `run` needs the bin dir; a file anchors it
        r = self.envy_as("shared", "--project", self.project, "run", self.envy, "cache", "--root")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(str(self.user_wide), r.stdout.strip())

    @unittest.skipIf(sys.platform == "win32", "the phase script is sh")
    def test_an_envy_started_by_a_phase_agrees(self) -> None:
        """Phases get ENVY_CACHE_ROOT only under an explicit root, so this one re-reads."""
        self.declare_package(LOCAL_DEFAULT)
        self.write_spec("pkg.lua", f"""IDENTITY = "local.pkg@r1"
FETCH = function() end
INSTALL = function(install_dir)
  envy.run('"{self.envy}" --project "{self.project}" cache --root > "' ..
           install_dir .. '/root.txt"')
end
""", self.project)
        self.install("shared")
        [seen] = (self.user_wide / "packages").rglob("root.txt")
        self.assertEqual(str(self.user_wide), seen.read_text().strip())


if __name__ == "__main__":
    unittest.main()

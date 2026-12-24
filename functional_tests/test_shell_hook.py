"""Integration tests for envy shell hook behavior."""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

# --- where a manifest's header ends -------------------------------------------------------
#
# Every hook reads the header the same way parse_envy_meta does in src/manifest.cpp, and the
# same way src/resources/envy walks it: blank lines and comments, stopping at the first line
# of code, with no line cap. A hook that stops earlier or reads further puts a different
# project's bin directory on PATH than the envy it sits next to resolves. The four scripts
# used to cap at 20 lines and anchor `--` at column 0, so all three fixtures below were read
# wrong -- and in the same wrong way, which is why they are shared across the four classes.

_HEADER_PREAMBLE = "\n".join(
    f"-- preamble line {i}" if i % 5 else "" for i in range(1, 26)
)

# `root "false"` sitting under the first line of code is not a directive, so this manifest is
# its own project root and the walk must stop here rather than climb to the ancestor.
_ROOT_FALSE_BELOW_CODE = '-- @envy bin "tools"\nPACKAGES = {}\n-- @envy root "false"\n'

# Tab-indented and past the 20th line, so both directives still count and the walk continues
# upward. Tabs indent a header line exactly as spaces do.
_ROOT_FALSE_AFTER_PREAMBLE = (
    _HEADER_PREAMBLE + '\n\t-- @envy root "false"\n\t-- @envy bin "tools"\nPACKAGES = {}\n'
)

# The same preamble with `root` absent: this manifest is the root, and the `bin` beneath the
# preamble is the directory the hook has to put on PATH.
_BIN_AFTER_PREAMBLE = _HEADER_PREAMBLE + '\n\t-- @envy bin "tools"\nPACKAGES = {}\n'

# discover()'s walk: a `.git` dir ends it, and with no root manifest the topmost
# `root "false"` one is the project. The hooks did neither (#448).
_ROOT_FALSE = '-- @envy root "false"\n-- @envy bin "tools"\nPACKAGES = {}\n'


# A bin dir may sit at any depth under its manifest, so every hook joins '@envy bin' onto
# the manifest dir rather than assuming one component, and keeps walking past the
# intermediates to find that manifest in the first place.
_DEEP_BIN = "a/b/c/bin"


def _real(path) -> str:
    """A path in its physical spelling.

    The four hooks disagree about symlinks -- zsh (`:A`), fish (`realpath`) and pwsh
    (`Resolve-Path`) resolve the bin dir, bash reports the logical path -- so a raw
    string compare would pass or fail on macOS's /var -> /private/var alone rather
    than on the depth under test.
    """
    return str(Path(path).resolve())


def _path_entries(raw: str) -> list[str]:
    return [_real(e) for e in raw.strip().split(os.pathsep) if e]


def _init_project(project: Path, cache: Path) -> dict[str, str]:
    """`envy init` at `project`; the env its launcher finds this envy in `cache` with."""
    env = {**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(cache)}
    result = test_config.run(
        [str(test_config.get_envy_executable()), "init", str(project),
         str(project / "tools"), "--platform", test_config.HOST_PLATFORMS],
        capture_output=True, text=True, env=env, timeout=30,
    )
    assert result.returncode == 0, result.stderr
    return {k: v for k, v in env.items() if not k.startswith(("ENVY_SHELL_", "ENVY_ACTIVATE_"))}


def _write_deep_project(parent_dir: Path, name: str) -> tuple[Path, Path]:
    """A project whose bin dir sits four levels under its manifest."""
    project = parent_dir / name
    bin_dir = project / "a" / "b" / "c" / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    (project / "envy.lua").write_text(f'-- @envy bin "{_DEEP_BIN}"\nPACKAGES = {{}}\n')
    return project, bin_dir


def _write_git_boundary_project(parent_dir: Path, prefix: str) -> Path:
    """A `root "false"` checkout inside a root project; returns the checkout."""
    outer = _write_project(parent_dir, f"{prefix}-outer", '-- @envy bin "tools"\nPACKAGES = {}\n')
    inner = _write_project(outer, "checkout", _ROOT_FALSE)
    (inner / ".git").mkdir()
    return inner


def _write_project(parent_dir: Path, name: str, content: str) -> Path:
    """A project directory under `parent_dir` with a `tools/` bin dir and `content`."""
    project = parent_dir / name
    project.mkdir(parents=True, exist_ok=True)
    (project / "tools").mkdir(exist_ok=True)
    (project / "envy.lua").write_text(content)
    return project


# An envy pinned below 0.6.0 has no `activate`: running it dumps usage on every entry, so
# the hook must not run it at all. 0.6.0 and the 0.0.0 dev build are still asked.
_PINS = {"0.5.1": False, "0.6.0": True, "0.0.0": True}


def _write_pinned_projects(parent_dir: Path, prefix: str) -> dict[str, Path]:
    """One project per `_PINS` version, its launcher leaving `tools/ran` when run."""
    projects = {}
    for version in _PINS:
        project = _write_project(
            parent_dir,
            f"{prefix}-{version}",
            f'-- @envy version "{version}"\n-- @envy bin "tools"\nPACKAGES = {{}}\n',
        )
        launcher = project / "tools" / "envy"
        launcher.write_text('#!/bin/sh\ntouch "$(dirname "$0")/ran"\nexit 1\n')
        launcher.chmod(0o755)
        (project / "tools" / "envy.bat").write_text(
            '@echo off\r\ntype nul > "%~dp0ran"\r\nexit /b 1\r\n'
        )
        projects[version] = project
    return projects


@unittest.skipIf(sys.platform == "win32", "bash hook tests require Unix")
class TestBashHook(EnvyTestCase):
    """Test bash shell hook behavior by sourcing and invoking _envy_hook."""

    def setUp(self) -> None:
        self._temp_dir = self.make_temp_dir("_temp_dir")
        self._cache_dir = self._temp_dir / "cache"
        self._envy = test_config.get_envy_executable()

        # Trigger self-deploy to get hook files
        project_dir = self._temp_dir / "setup-project"
        bin_dir = self._temp_dir / "setup-bin"
        env = test_config.get_test_env()
        env["ENVY_CACHE_ROOT"] = str(self._cache_dir)
        test_config.run(
            [str(self._envy), "init", str(project_dir), str(bin_dir), "--platform", test_config.HOST_PLATFORMS],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )

        self._hook_path = self._cache_dir / "shell" / "hook.bash"
        assert self._hook_path.exists(), f"Hook not found at {self._hook_path}"

    def tearDown(self) -> None:
        if hasattr(self, "_temp_dir") and self._temp_dir.exists():
            shutil.rmtree(self._temp_dir, ignore_errors=True)

    @staticmethod
    def _hook_test_env() -> dict[str, str]:
        """Clean environment for hook tests — strip ENVY_SHELL_* to avoid leaking host config."""
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(("ENVY_SHELL_", "ENVY_ACTIVATE_")):
                del env[key]
        return env

    def _run_bash_hook_test(self, script: str) -> subprocess.CompletedProcess[str]:
        """Run a bash script that sources the hook and tests behavior."""
        return test_config.run(
            ["bash", "-e", "-c", script],
            capture_output=True,
            text=True,
            timeout=10,
            env=self._hook_test_env(),
        )

    def _make_envy_project(self, name: str, bin_val: str = "tools") -> Path:
        """Create a minimal envy project directory."""
        project = self._temp_dir / name
        project.mkdir(parents=True, exist_ok=True)
        (project / "tools").mkdir(exist_ok=True)
        manifest = project / "envy.lua"
        manifest.write_text(f'-- @envy bin "{bin_val}"\nPACKAGES = {{}}\n')
        return project

    def test_cd_into_project_adds_bin_to_path(self) -> None:
        project = self._make_envy_project("proj1")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'  # force re-check
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_cd_into_subdirectory_keeps_path(self) -> None:
        project = self._make_envy_project("proj2")
        sub = project / "src"
        sub.mkdir()
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'cd "{sub}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_cd_out_removes_bin_from_path(self) -> None:
        project = self._make_envy_project("proj3")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f"cd /tmp\n"
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(str(project / "tools"), result.stdout)

    def test_cd_between_projects_swaps_path(self) -> None:
        proj_a = self._make_envy_project("projA", "tools")
        proj_b = self._make_envy_project("projB", "tools")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{proj_a}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'cd "{proj_b}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(proj_b / "tools"), result.stdout)
        self.assertNotIn(str(proj_a / "tools"), result.stdout)

    def test_envy_project_root_set(self) -> None:
        project = self._make_envy_project("proj4")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(project), result.stdout.strip())

    def test_envy_project_root_unset_when_leaving(self) -> None:
        project = self._make_envy_project("proj5")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f"cd /tmp\n"
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "root=${{ENVY_PROJECT_ROOT:-unset}}"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual("root=unset", result.stdout.strip())

    def test_missing_bin_directive_no_path_change(self) -> None:
        project = self._temp_dir / "no-bin"
        project.mkdir(parents=True)
        (project / "envy.lua").write_text("PACKAGES = {}\n")
        original_path = "/usr/bin:/bin"
        result = self._run_bash_hook_test(
            f'export PATH="{original_path}"\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(original_path, result.stdout.strip())

    def test_disable_env_var(self) -> None:
        project = self._make_envy_project("proj-disable")
        result = self._run_bash_hook_test(
            f"export ENVY_SHELL_HOOK_DISABLE=1\n"
            f'export PATH="/usr/bin:/bin"\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(str(project / "tools"), result.stdout)

    def test_nested_root_false_finds_ancestor(self) -> None:
        parent = self._make_envy_project("parent-proj")
        child = parent / "sub"
        child.mkdir(parents=True, exist_ok=True)
        (child / "tools").mkdir(exist_ok=True)
        (child / "envy.lua").write_text(
            '-- @envy root "false"\n-- @envy bin "tools"\nPACKAGES = {}\n'
        )
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{child}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "root=$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        # Should find the parent project (which is root=true by default)
        self.assertIn(str(parent), result.stdout)

    # --- where a manifest's header ends ---
    #
    # Compared exactly, not with assertIn: the child's path has the parent's as a prefix, so
    # a containment check passes for either answer.

    def test_root_false_below_the_first_code_line_is_not_a_directive(self) -> None:
        parent = self._make_envy_project("hdr-below-parent")
        child = _write_project(parent, "sub", _ROOT_FALSE_BELOW_CODE)
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{child}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(child), result.stdout.strip())

    def test_root_false_under_a_long_preamble_is_still_a_directive(self) -> None:
        parent = self._make_envy_project("hdr-preamble-parent")
        child = _write_project(parent, "sub", _ROOT_FALSE_AFTER_PREAMBLE)
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{child}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(parent), result.stdout.strip())

    def test_bin_under_a_long_preamble_reaches_path(self) -> None:
        project = _write_project(self._temp_dir, "hdr-bin-preamble", _BIN_AFTER_PREAMBLE)
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_the_walk_matches_discover(self) -> None:
        for project in (
            _write_git_boundary_project(self._temp_dir, "git"),
            _write_project(self._temp_dir, "lone", _ROOT_FALSE),
        ):
            with self.subTest(project=project.name):
                result = self._run_bash_hook_test(
                    f'source "{self._hook_path}"\n'
                    f'cd "{project}"\n'
                    f'_ENVY_LAST_PWD=""\n'
                    f'_envy_hook\n'
                    f'echo "$ENVY_PROJECT_ROOT"'
                )
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual(str(project), result.stdout.strip())

    def test_pin_predating_activate_never_runs_the_launcher(self) -> None:
        projects = _write_pinned_projects(self._temp_dir, "pin")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            + "".join(f'cd "{p}"; _envy_hook\n' for p in projects.values())
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        for version, project in projects.items():
            self.assertEqual(_PINS[version], (project / "tools" / "ran").exists(), version)
            self.assertIn(f"envy: entering {project.name}", result.stderr)

    def test_bin_dir_with_spaces(self) -> None:
        project = self._temp_dir / "space proj"
        project.mkdir(parents=True, exist_ok=True)
        (project / "my tools").mkdir(exist_ok=True)
        (project / "envy.lua").write_text('-- @envy bin "my tools"\nPACKAGES = {}\n')
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "my tools"), result.stdout)

    def test_deep_bin_dir_reaches_path(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "bash-deep")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(bin_dir), _path_entries(result.stdout)[0])

    def test_deep_bin_dir_project_root_is_the_manifest_dir(self) -> None:
        project, _ = _write_deep_project(self._temp_dir, "bash-deep-root")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(project), _real(result.stdout.strip()))

    def test_an_intermediate_of_a_deep_bin_dir_is_not_a_project(self) -> None:
        """`a/b` holds no envy.lua, so the walk climbs past it to the real manifest."""
        project, bin_dir = _write_deep_project(self._temp_dir, "bash-deep-mid")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project / "a" / "b"}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$ENVY_PROJECT_ROOT"\n'
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        root, path = result.stdout.strip().split("\n")
        self.assertEqual(_real(project), _real(root))
        self.assertEqual(_real(bin_dir), _path_entries(path)[0])

    def test_deep_bin_dir_leaves_path_on_the_way_out(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "bash-deep-out")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'cd "{self._temp_dir}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(_real(bin_dir), _path_entries(result.stdout))

    def test_existing_path_entries_preserved(self) -> None:
        project = self._make_envy_project("proj-path")
        result = self._run_bash_hook_test(
            f'export PATH="/usr/local/bin:/usr/bin:/bin"\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("/usr/local/bin", result.stdout)
        self.assertIn("/usr/bin", result.stdout)
        self.assertIn("/bin", result.stdout)
        self.assertIn(str(project / "tools"), result.stdout)

    def test_initial_activation_inside_project(self) -> None:
        """Sourcing hook while already in a project activates immediately."""
        project = self._make_envy_project("proj-init")
        result = self._run_bash_hook_test(
            f'cd "{project}"\nsource "{self._hook_path}"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    # --- v2: enter/leave messages ---

    def test_entering_message_on_cd_into_project(self) -> None:
        project = self._make_envy_project("proj-msg-enter")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering proj-msg-enter", result.stderr)
        self.assertIn("tools added to PATH", result.stderr)

    def test_leaving_message_on_cd_out(self) -> None:
        project = self._make_envy_project("proj-msg-leave")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f"cd /tmp\n"
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: leaving proj-msg-leave", result.stderr)
        self.assertIn("PATH restored", result.stderr)

    def test_switching_projects_prints_leave_and_enter(self) -> None:
        proj_a = self._make_envy_project("proj-sw-A")
        proj_b = self._make_envy_project("proj-sw-B")
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{proj_a}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'cd "{proj_b}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        leave_pos = result.stderr.index("leaving proj-sw-A")
        enter_pos = result.stderr.index("entering proj-sw-B")
        self.assertLess(leave_pos, enter_pos)

    def test_no_duplicate_message_within_project(self) -> None:
        project = self._make_envy_project("proj-nodup")
        sub = project / "src"
        sub.mkdir()
        result = self._run_bash_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'cd "{sub}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, result.stderr.count("entering proj-nodup"))

    def test_initial_activation_prints_message(self) -> None:
        project = self._make_envy_project("proj-init-msg")
        result = self._run_bash_hook_test(
            f'cd "{project}"\nsource "{self._hook_path}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering proj-init-msg", result.stderr)

    # --- v2: raccoon prompt ---

    def test_raccoon_in_prompt_when_in_project(self) -> None:
        project = self._make_envy_project("proj-raccoon")
        result = self._run_bash_hook_test(
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d", result.stdout)

    def test_raccoon_removed_on_leave(self) -> None:
        project = self._make_envy_project("proj-raccoon-rm")
        result = self._run_bash_hook_test(
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f"cd /tmp\n"
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("$", result.stdout)

    def test_raccoon_disabled_via_env_var(self) -> None:
        project = self._make_envy_project("proj-raccoon-off")
        result = self._run_bash_hook_test(
            f"export ENVY_SHELL_NO_ICON=1\n"
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("$", result.stdout)

    def test_non_utf8_locale_no_raccoon_and_ascii_dash(self) -> None:
        project = self._make_envy_project("proj-c-locale")
        result = self._run_bash_hook_test(
            f"export LANG=C\n"
            f"unset LC_ALL LC_CTYPE\n"
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("--", result.stderr)
        self.assertNotIn("\u2014", result.stderr)

    # --- v5: display control env vars ---

    def test_messages_suppressed_via_env_var(self) -> None:
        """ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1 suppresses enter/leave text."""
        project = self._make_envy_project("proj-no-announce")
        result = self._run_bash_hook_test(
            f"export ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1\n"
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PATH"\n'
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        # PATH still modified
        self.assertIn(str(project / "tools"), result.stdout)
        # Raccoon still shown
        self.assertIn("\U0001f99d", result.stdout)
        # No entering/leaving messages
        self.assertNotIn("envy: entering", result.stderr)

    def test_messages_suppressed_but_icon_shown(self) -> None:
        """Messages suppressed, icon still shown — vars are independent."""
        project = self._make_envy_project("proj-ann-no-icon-yes")
        result = self._run_bash_hook_test(
            f"export ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1\n"
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("envy: entering", result.stderr)
        self.assertIn("\U0001f99d", result.stdout)

    def test_icon_suppressed_but_messages_shown(self) -> None:
        """Icon suppressed, messages still shown — vars are independent."""
        project = self._make_envy_project("proj-icon-no-ann-yes")
        result = self._run_bash_hook_test(
            f"export ENVY_SHELL_NO_ICON=1\n"
            f'PS1="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'_ENVY_LAST_PWD=""\n'
            f"_envy_hook\n"
            f'echo "$PS1"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering", result.stderr)
        self.assertNotIn("\U0001f99d", result.stdout)

    # --- the user's own shell setup ---

    def test_a_prompt_command_sees_the_last_commands_status(self) -> None:
        """The hook runs ahead of the user's PROMPT_COMMAND, whose `$?` is the command's."""
        project = self._make_envy_project("proj-status")
        rc = self._temp_dir / "rc"
        rc.write_text(
            "unset HISTFILE\nPS1=\n"
            '__prompt() { local ec=$?; echo "ec=$ec"; }\nPROMPT_COMMAND=__prompt\n'
            f'source "{self._hook_path}"\n'
        )
        result = test_config.run(
            ["bash", "--rcfile", str(rc), "-i"],
            input=f'false\n(exit 42)\ncd "{project}"; (exit 43)\n(exit 44)\nexit 0\n',
            capture_output=True, text=True, timeout=10, env=self._hook_test_env(),
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(["ec=0", "ec=1", "ec=42", "ec=43", "ec=44"],
                         [ln for ln in result.stdout.splitlines() if ln.startswith("ec=")])
        self.assertIn("envy: entering proj-status", result.stderr)

    def test_the_hook_is_no_new_failure_of_the_last_command(self) -> None:
        """Handing on `$?` neither ends a `set -e` shell nor fires the ERR trap again."""
        rc = self._temp_dir / "rc"
        for setup, typed, want in (
            ("set -e", "[[ -f /nope ]] && echo yes\necho alive\n", ["alive"]),
            ("trap 'echo ERR $?' ERR", "false\n\n \n[[ -f /nope ]] && echo yes\nsh -c 'exit 3'\n",
             ["ERR 1", "ERR 3"]),
        ):
            for theirs in ("", "PROMPT_COMMAND=:\n"):
                with self.subTest(setup=setup, theirs=theirs):
                    rc.write_text(f'unset HISTFILE\nPS1=\n{theirs}source "{self._hook_path}"\n'
                                  f"{setup}\n")
                    result = test_config.run(
                        ["bash", "--rcfile", str(rc), "-i"], input=f"{typed}exit 0\n",
                        capture_output=True, text=True, timeout=10, env=self._hook_test_env(),
                    )
                    self.assertEqual(want, result.stdout.splitlines(), result.stderr)
                    self.assertEqual(0, result.returncode, result.stderr)

    def test_a_cd_that_prints_does_not_reach_path(self) -> None:
        """`cd() { builtin cd "$@" && ls; }` is a common .bashrc line."""
        project = self._temp_dir / "proj-cd"
        env = _init_project(project, self._cache_dir)
        script = (
            'cd() { builtin cd "$@" && ls; }\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}" > /dev/null\n'
            "_envy_hook\n"
            'echo "key=${ENVY_ACTIVATE_KEY:-}"\n'
            'echo "path=$PATH"'
        )
        result = test_config.run(["bash", "-e", "-c", script], capture_output=True, text=True,
                                 timeout=30, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        key, path = result.stdout.split("\npath=")
        self.assertEqual(f"key={project}", key)
        self.assertEqual(_real(project / "tools"), _path_entries(path)[0])
        self.assertNotIn("\n", path.rstrip("\n"))


@unittest.skipUnless(shutil.which("zsh"), "zsh not installed")
@unittest.skipIf(sys.platform == "win32", "zsh hook tests require Unix")
class TestZshHook(EnvyTestCase):
    """Test zsh shell hook behavior."""

    def setUp(self) -> None:
        self._temp_dir = self.make_temp_dir("_temp_dir")
        self._cache_dir = self._temp_dir / "cache"
        self._envy = test_config.get_envy_executable()

        project_dir = self._temp_dir / "setup-project"
        bin_dir = self._temp_dir / "setup-bin"
        env = test_config.get_test_env()
        env["ENVY_CACHE_ROOT"] = str(self._cache_dir)
        test_config.run(
            [str(self._envy), "init", str(project_dir), str(bin_dir), "--platform", test_config.HOST_PLATFORMS],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        self._hook_path = self._cache_dir / "shell" / "hook.zsh"

    def tearDown(self) -> None:
        if hasattr(self, "_temp_dir") and self._temp_dir.exists():
            shutil.rmtree(self._temp_dir, ignore_errors=True)

    def _make_envy_project(self, name: str) -> Path:
        project = self._temp_dir / name
        project.mkdir(parents=True, exist_ok=True)
        (project / "tools").mkdir(exist_ok=True)
        (project / "envy.lua").write_text('-- @envy bin "tools"\nPACKAGES = {}\n')
        return project

    @staticmethod
    def _hook_test_env() -> dict[str, str]:
        """Clean environment for hook tests — strip ENVY_SHELL_* to avoid leaking host config."""
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(("ENVY_SHELL_", "ENVY_ACTIVATE_")):
                del env[key]
        return env

    def _run_zsh_hook_test(self, script: str) -> subprocess.CompletedProcess[str]:
        """Run a zsh script with -f (skip RC files) to avoid CI hangs."""
        return test_config.run(
            ["zsh", "-f", "-c", script],
            capture_output=True,
            text=True,
            timeout=30,
            env=self._hook_test_env(),
        )

    def test_cd_into_project_adds_bin_to_path(self) -> None:
        project = self._make_envy_project("zsh-proj1")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_cd_out_removes_path(self) -> None:
        project = self._make_envy_project("zsh-proj2")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd /tmp\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(str(project / "tools"), result.stdout)

    def test_cd_between_projects_swaps_path(self) -> None:
        proj_a = self._make_envy_project("zsh-projA")
        proj_b = self._make_envy_project("zsh-projB")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{proj_a}"\ncd "{proj_b}"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(proj_b / "tools"), result.stdout)
        self.assertNotIn(str(proj_a / "tools"), result.stdout)

    def test_envy_project_root_set(self) -> None:
        project = self._make_envy_project("zsh-proj-root")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(project), result.stdout.strip())

    def test_deep_bin_dir_reaches_path(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "zsh-deep")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(bin_dir), _path_entries(result.stdout)[0])

    def test_deep_bin_dir_project_root_is_the_manifest_dir(self) -> None:
        project, _ = _write_deep_project(self._temp_dir, "zsh-deep-root")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(project), _real(result.stdout.strip()))

    def test_an_intermediate_of_a_deep_bin_dir_is_not_a_project(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "zsh-deep-mid")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project / "a" / "b"}"\n'
            f'echo "$ENVY_PROJECT_ROOT"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        root, path = result.stdout.strip().split("\n")
        self.assertEqual(_real(project), _real(root))
        self.assertEqual(_real(bin_dir), _path_entries(path)[0])

    def test_deep_bin_dir_leaves_path_on_the_way_out(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "zsh-deep-out")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f'cd "{self._temp_dir}"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(_real(bin_dir), _path_entries(result.stdout))

    # --- where a manifest's header ends ---

    def test_root_false_below_the_first_code_line_is_not_a_directive(self) -> None:
        parent = self._make_envy_project("zsh-hdr-below")
        child = _write_project(parent, "sub", _ROOT_FALSE_BELOW_CODE)
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{child}"\necho "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(child), result.stdout.strip())

    def test_root_false_under_a_long_preamble_is_still_a_directive(self) -> None:
        parent = self._make_envy_project("zsh-hdr-preamble")
        child = _write_project(parent, "sub", _ROOT_FALSE_AFTER_PREAMBLE)
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{child}"\necho "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(parent), result.stdout.strip())

    def test_bin_under_a_long_preamble_reaches_path(self) -> None:
        project = _write_project(self._temp_dir, "zsh-hdr-bin", _BIN_AFTER_PREAMBLE)
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho "$PATH"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_the_walk_matches_discover(self) -> None:
        for project in (
            _write_git_boundary_project(self._temp_dir, "zsh-git"),
            _write_project(self._temp_dir, "zsh-lone", _ROOT_FALSE),
        ):
            with self.subTest(project=project.name):
                result = self._run_zsh_hook_test(
                    f'source "{self._hook_path}"\n'
                    f'cd "{project}"\n'
                    f'echo "$ENVY_PROJECT_ROOT"'
                )
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual(str(project), result.stdout.strip())

    def test_pin_predating_activate_never_runs_the_launcher(self) -> None:
        projects = _write_pinned_projects(self._temp_dir, "zsh-pin")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\n'
            + "".join(f'cd "{p}"\n' for p in projects.values())
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        for version, project in projects.items():
            self.assertEqual(_PINS[version], (project / "tools" / "ran").exists(), version)
            self.assertIn(f"envy: entering {project.name}", result.stderr)

    # --- v2: enter/leave messages ---

    def test_entering_message_on_cd_into_project(self) -> None:
        project = self._make_envy_project("zsh-msg-enter")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering zsh-msg-enter", result.stderr)
        self.assertIn("tools added to PATH", result.stderr)

    def test_leaving_message_on_cd_out(self) -> None:
        project = self._make_envy_project("zsh-msg-leave")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd /tmp\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: leaving zsh-msg-leave", result.stderr)
        self.assertIn("PATH restored", result.stderr)

    def test_switching_projects_prints_leave_and_enter(self) -> None:
        proj_a = self._make_envy_project("zsh-sw-A")
        proj_b = self._make_envy_project("zsh-sw-B")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{proj_a}"\ncd "{proj_b}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        leave_pos = result.stderr.index("leaving zsh-sw-A")
        enter_pos = result.stderr.index("entering zsh-sw-B")
        self.assertLess(leave_pos, enter_pos)

    def test_no_duplicate_message_within_project(self) -> None:
        project = self._make_envy_project("zsh-nodup")
        sub = project / "src"
        sub.mkdir()
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd "{sub}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, result.stderr.count("entering zsh-nodup"))

    def test_initial_activation_prints_message(self) -> None:
        project = self._make_envy_project("zsh-init-msg")
        result = self._run_zsh_hook_test(
            f'cd "{project}"\nsource "{self._hook_path}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering zsh-init-msg", result.stderr)

    # --- v2: raccoon prompt ---

    def test_raccoon_in_prompt_when_in_project(self) -> None:
        project = self._make_envy_project("zsh-raccoon")
        result = self._run_zsh_hook_test(
            f'PROMPT="$ "\nsource "{self._hook_path}"\ncd "{project}"\necho "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d", result.stdout)

    def test_raccoon_removed_on_leave(self) -> None:
        project = self._make_envy_project("zsh-raccoon-rm")
        result = self._run_zsh_hook_test(
            f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\ncd "{project}"\ncd /tmp\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("$", result.stdout)

    def test_raccoon_disabled_via_env_var(self) -> None:
        project = self._make_envy_project("zsh-raccoon-off")
        result = self._run_zsh_hook_test(
            f"export ENVY_SHELL_NO_ICON=1\n"
            f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("$", result.stdout)

    def test_raccoon_prompt_when_switching_projects(self) -> None:
        proj_a = self._make_envy_project("zsh-raccoon-sw-A")
        proj_b = self._make_envy_project("zsh-raccoon-sw-B")
        result = self._run_zsh_hook_test(
            f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{proj_a}"\ncd "{proj_b}"\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d", result.stdout)

    def test_envy_project_root_updated_on_switch(self) -> None:
        proj_a = self._make_envy_project("zsh-root-sw-A")
        proj_b = self._make_envy_project("zsh-root-sw-B")
        result = self._run_zsh_hook_test(
            f'source "{self._hook_path}"\n'
            f'cd "{proj_a}"\ncd "{proj_b}"\n'
            f'echo "$ENVY_PROJECT_ROOT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(proj_b), result.stdout.strip())

    def test_raccoon_survives_theme_overwrite(self) -> None:
        """Raccoon is re-applied when a theme's precmd overwrites PROMPT."""
        project = self._make_envy_project("zsh-raccoon-theme")
        result = self._run_zsh_hook_test(
            # Register a fake theme precmd that rebuilds PROMPT (like OMZ themes)
            f'_fake_theme_precmd() {{ PROMPT="THEME> " }}\n'
            f"precmd_functions+=(_fake_theme_precmd)\n"
            # Source envy hook (appends _envy_precmd after fake theme)
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            # Simulate a precmd cycle (non-interactive zsh doesn't auto-fire)
            f'for f in "${{precmd_functions[@]}}"; do "$f"; done\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d", result.stdout)
        self.assertIn("THEME>", result.stdout)

    # Stand-in for iTerm2/VS Code shell integration: re-prepend a prompt mark whenever PROMPT
    # differs from the copy it decorated last. Racing the hook's own precmd is the point.
    _REDECORATOR = (
        "_fake_mark_precmd() {\n"
        '  [[ "$_fake_mark_ps1" == "$PROMPT" ]] && return\n'
        '  PROMPT="%{MARK%}$PROMPT"\n'
        '  _fake_mark_ps1="$PROMPT"\n'
        "}\n"
        "precmd_functions+=(_fake_mark_precmd)\n"
    )

    # Re-expands per cycle on purpose: _envy_precmd reorders itself to the end of the array.
    _PRECMD_CYCLES = 'repeat 5 { for f in $precmd_functions; do "$f"; done }\n'

    def test_raccoon_not_multiplied_by_a_prompt_redecorator(self) -> None:
        """Exactly one raccoon, however often another precmd re-marks PROMPT."""
        project = self._make_envy_project("zsh-raccoon-redecorate")
        result = self._run_zsh_hook_test(
            self._REDECORATOR + f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n' + self._PRECMD_CYCLES + 'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, result.stdout.count("\U0001f99d"))

    def test_leaving_clears_a_stack_of_raccoons(self) -> None:
        """A PROMPT already carrying icons from an older hook leaves clean, not one short."""
        project = self._make_envy_project("zsh-raccoon-stacked")
        result = self._run_zsh_hook_test(
            f'PROMPT="%{{\U0001f99d%2G%}} %{{\U0001f99d%2G%}} $ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\ncd /tmp\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("$", result.stdout)

    def test_raccoon_removed_on_leave_when_a_mark_sits_ahead_of_it(self) -> None:
        """Leaving strips the icon even when another decorator's mark precedes it."""
        project = self._make_envy_project("zsh-raccoon-redecorate-rm")
        result = self._run_zsh_hook_test(
            self._REDECORATOR + f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n' + self._PRECMD_CYCLES + "cd /tmp\n"
            + self._PRECMD_CYCLES + 'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertIn("$", result.stdout)

    # --- p10k integration ---

    def test_p10k_segment_registered(self) -> None:
        """When p10k is detected, envy auto-registers its segment."""
        project = self._make_envy_project("zsh-p10k-reg")
        result = self._run_zsh_hook_test(
            # Minimal p10k mock: define p10k function and elements array
            f"p10k() {{ : }}\n"
            f"typeset -ga POWERLEVEL9K_LEFT_PROMPT_ELEMENTS=(os_icon dir vcs)\n"
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'echo "elements=${{POWERLEVEL9K_LEFT_PROMPT_ELEMENTS[*]}}"\n'
            f'echo "active=$_ENVY_PROMPT_ACTIVE"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        elements = result.stdout.split("elements=")[1].split("\n")[0]
        self.assertIn("envy", elements)
        self.assertTrue(elements.startswith("envy "), "envy should be first element")
        self.assertIn("active=1", result.stdout)

    def test_p10k_no_prompt_modification(self) -> None:
        """With p10k present, PROMPT is not modified by envy."""
        project = self._make_envy_project("zsh-p10k-noprompt")
        result = self._run_zsh_hook_test(
            f'PROMPT="$ "\n'
            f"p10k() {{ : }}\n"
            f"typeset -ga POWERLEVEL9K_LEFT_PROMPT_ELEMENTS=(dir)\n"
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)
        self.assertEqual("$", result.stdout.strip())

    def test_p10k_segment_function_renders(self) -> None:
        """prompt_envy() calls p10k segment with raccoon when active."""
        project = self._make_envy_project("zsh-p10k-render")
        result = self._run_zsh_hook_test(
            # p10k mock that echoes -t value
            f"p10k() {{\n"
            f'  if [ "$1" = "segment" ]; then\n'
            f"    shift\n"
            f"    while [ $# -gt 0 ]; do\n"
            f'      case "$1" in -t) echo "$2"; return ;; *) shift ;; esac\n'
            f"    done\n"
            f"  fi\n"
            f"}}\n"
            f"typeset -ga POWERLEVEL9K_LEFT_PROMPT_ELEMENTS=(dir)\n"
            f'source "{self._hook_path}"\n'
            f'cd "{project}"\n'
            f"prompt_envy"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d", result.stdout)

    def test_p10k_segment_hidden_when_inactive(self) -> None:
        """prompt_envy() produces no output when not in a project."""
        result = self._run_zsh_hook_test(
            # Mock that only echoes for segment calls (reload is silent)
            f'p10k() {{ [ "$1" = "segment" ] && echo "SHOULD_NOT_APPEAR" }}\n'
            f"typeset -ga POWERLEVEL9K_LEFT_PROMPT_ELEMENTS=(dir)\n"
            f'source "{self._hook_path}"\n'
            f"prompt_envy\n"
            f'echo "done"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("SHOULD_NOT_APPEAR", result.stdout)
        self.assertIn("done", result.stdout)

    def test_p10k_segment_not_registered_when_prompt_disabled(self) -> None:
        """ENVY_SHELL_NO_ICON=1 prevents p10k segment registration."""
        result = self._run_zsh_hook_test(
            f"export ENVY_SHELL_NO_ICON=1\n"
            f"p10k() {{ : }}\n"
            f"typeset -ga POWERLEVEL9K_LEFT_PROMPT_ELEMENTS=(os_icon dir vcs)\n"
            f'source "{self._hook_path}"\n'
            f'echo "elements=${{POWERLEVEL9K_LEFT_PROMPT_ELEMENTS[*]}}"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        elements = result.stdout.split("elements=")[1].split("\n")[0]
        self.assertNotIn("envy", elements)

    # --- v5: display control env vars ---

    def test_messages_suppressed_via_env_var(self) -> None:
        """ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1 suppresses enter/leave text."""
        project = self._make_envy_project("zsh-no-announce")
        result = self._run_zsh_hook_test(
            f"export ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1\n"
            f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f'echo "$PATH"\necho "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)
        self.assertIn("\U0001f99d", result.stdout)
        self.assertNotIn("envy: entering", result.stderr)

    def test_messages_suppressed_but_icon_shown(self) -> None:
        project = self._make_envy_project("zsh-ann-no-icon-yes")
        result = self._run_zsh_hook_test(
            f"export ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1\n"
            f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("envy: entering", result.stderr)
        self.assertIn("\U0001f99d", result.stdout)

    def test_icon_suppressed_but_messages_shown(self) -> None:
        project = self._make_envy_project("zsh-icon-no-ann-yes")
        result = self._run_zsh_hook_test(
            f"export ENVY_SHELL_NO_ICON=1\n"
            f'PROMPT="$ "\n'
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f'echo "$PROMPT"'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering", result.stderr)
        self.assertNotIn("\U0001f99d", result.stdout)


@unittest.skipUnless(shutil.which("fish"), "fish not installed")
@unittest.skipIf(sys.platform == "win32", "fish hook tests require Unix")
class TestFishHook(EnvyTestCase):
    """Test fish shell hook behavior."""

    def setUp(self) -> None:
        self._temp_dir = self.make_temp_dir("_temp_dir")
        self._cache_dir = self._temp_dir / "cache"
        self._envy = test_config.get_envy_executable()

        project_dir = self._temp_dir / "setup-project"
        bin_dir = self._temp_dir / "setup-bin"
        env = test_config.get_test_env()
        env["ENVY_CACHE_ROOT"] = str(self._cache_dir)
        test_config.run(
            [str(self._envy), "init", str(project_dir), str(bin_dir), "--platform", test_config.HOST_PLATFORMS],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        self._hook_path = self._cache_dir / "shell" / "hook.fish"

    def tearDown(self) -> None:
        if hasattr(self, "_temp_dir") and self._temp_dir.exists():
            shutil.rmtree(self._temp_dir, ignore_errors=True)

    def _make_envy_project(self, name: str) -> Path:
        project = self._temp_dir / name
        project.mkdir(parents=True, exist_ok=True)
        (project / "tools").mkdir(exist_ok=True)
        (project / "envy.lua").write_text('-- @envy bin "tools"\nPACKAGES = {}\n')
        return project

    def test_cd_into_project_adds_bin_to_path(self) -> None:
        project = self._make_envy_project("fish-proj1")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho $PATH'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_cd_out_removes_path(self) -> None:
        project = self._make_envy_project("fish-proj2")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd /tmp\necho $PATH'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(str(project / "tools"), result.stdout)

    def test_cd_between_projects_swaps_path(self) -> None:
        proj_a = self._make_envy_project("fish-projA")
        proj_b = self._make_envy_project("fish-projB")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{proj_a}"\ncd "{proj_b}"\necho $PATH'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(proj_b / "tools"), result.stdout)
        self.assertNotIn(str(proj_a / "tools"), result.stdout)

    def test_envy_project_root_set(self) -> None:
        project = self._make_envy_project("fish-proj-root")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho $ENVY_PROJECT_ROOT'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(project), result.stdout.strip())

    def test_deep_bin_dir_reaches_path(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "fish-deep")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho $PATH[1]'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(bin_dir), _real(result.stdout.strip()))

    def test_deep_bin_dir_project_root_is_the_manifest_dir(self) -> None:
        project, _ = _write_deep_project(self._temp_dir, "fish-deep-root")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho $ENVY_PROJECT_ROOT'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(project), _real(result.stdout.strip()))

    def test_an_intermediate_of_a_deep_bin_dir_is_not_a_project(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "fish-deep-mid")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project / "a" / "b"}"\n'
            f"echo $ENVY_PROJECT_ROOT\necho $PATH[1]"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        root, first = result.stdout.strip().split("\n")
        self.assertEqual(_real(project), _real(root))
        self.assertEqual(_real(bin_dir), _real(first))

    def test_deep_bin_dir_leaves_path_on_the_way_out(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "fish-deep-out")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f'cd "{self._temp_dir}"\necho (string join : $PATH)'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(_real(bin_dir), _path_entries(result.stdout))

    # --- where a manifest's header ends ---

    def test_root_false_below_the_first_code_line_is_not_a_directive(self) -> None:
        parent = self._make_envy_project("fish-hdr-below")
        child = _write_project(parent, "sub", _ROOT_FALSE_BELOW_CODE)
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{child}"\necho $ENVY_PROJECT_ROOT'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(child), result.stdout.strip())

    def test_root_false_under_a_long_preamble_is_still_a_directive(self) -> None:
        parent = self._make_envy_project("fish-hdr-preamble")
        child = _write_project(parent, "sub", _ROOT_FALSE_AFTER_PREAMBLE)
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{child}"\necho $ENVY_PROJECT_ROOT'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(parent), result.stdout.strip())

    def test_bin_under_a_long_preamble_reaches_path(self) -> None:
        project = _write_project(self._temp_dir, "fish-hdr-bin", _BIN_AFTER_PREAMBLE)
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\necho $PATH'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_the_walk_matches_discover(self) -> None:
        for project in (
            _write_git_boundary_project(self._temp_dir, "fish-git"),
            _write_project(self._temp_dir, "fish-lone", _ROOT_FALSE),
        ):
            with self.subTest(project=project.name):
                result = self._run_fish_hook_test(
                    f'source "{self._hook_path}"\n'
                    f'cd "{project}"\n'
                    f'echo $ENVY_PROJECT_ROOT'
                )
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual(str(project), result.stdout.strip())

    def test_pin_predating_activate_never_runs_the_launcher(self) -> None:
        projects = _write_pinned_projects(self._temp_dir, "fish-pin")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\n'
            + "".join(f'cd "{p}"\n' for p in projects.values())
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        for version, project in projects.items():
            self.assertEqual(_PINS[version], (project / "tools" / "ran").exists(), version)
            self.assertIn(f"envy: entering {project.name}", result.stderr)

    @staticmethod
    def _hook_test_env() -> dict[str, str]:
        """Clean environment for hook tests — strip ENVY_SHELL_* to avoid leaking host config."""
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(("ENVY_SHELL_", "ENVY_ACTIVATE_")):
                del env[key]
        return env

    def _run_fish_hook_test(self, script: str) -> subprocess.CompletedProcess[str]:
        return test_config.run(
            ["fish", "-c", script],
            capture_output=True,
            text=True,
            timeout=30,
            env=self._hook_test_env(),
        )

    # --- v2: enter/leave messages ---

    def test_entering_message_on_cd_into_project(self) -> None:
        project = self._make_envy_project("fish-msg-enter")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering fish-msg-enter", result.stderr)
        self.assertIn("tools added to PATH", result.stderr)

    def test_leaving_message_on_cd_out(self) -> None:
        project = self._make_envy_project("fish-msg-leave")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd /tmp\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: leaving fish-msg-leave", result.stderr)
        self.assertIn("PATH restored", result.stderr)

    def test_switching_projects_prints_leave_and_enter(self) -> None:
        proj_a = self._make_envy_project("fish-sw-A")
        proj_b = self._make_envy_project("fish-sw-B")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{proj_a}"\ncd "{proj_b}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        leave_pos = result.stderr.index("leaving fish-sw-A")
        enter_pos = result.stderr.index("entering fish-sw-B")
        self.assertLess(leave_pos, enter_pos)

    def test_no_duplicate_message_within_project(self) -> None:
        project = self._make_envy_project("fish-nodup")
        sub = project / "src"
        sub.mkdir()
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd "{sub}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, result.stderr.count("entering fish-nodup"))

    def test_initial_activation_prints_message(self) -> None:
        project = self._make_envy_project("fish-init-msg")
        result = self._run_fish_hook_test(
            f'cd "{project}"\nsource "{self._hook_path}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering fish-init-msg", result.stderr)

    # --- v2: raccoon prompt ---

    def test_raccoon_in_prompt_when_in_project(self) -> None:
        project = self._make_envy_project("fish-raccoon")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\nfish_prompt'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d", result.stdout)

    def test_raccoon_removed_on_leave(self) -> None:
        project = self._make_envy_project("fish-raccoon-rm")
        result = self._run_fish_hook_test(
            f'source "{self._hook_path}"\ncd "{project}"\ncd /tmp\n'
            f"echo $_ENVY_PROMPT_ACTIVE"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("1", result.stdout.strip())

    def test_raccoon_disabled_via_env_var(self) -> None:
        project = self._make_envy_project("fish-raccoon-off")
        result = self._run_fish_hook_test(
            f"set -gx ENVY_SHELL_NO_ICON 1\n"
            f'source "{self._hook_path}"\ncd "{project}"\nfish_prompt'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("\U0001f99d", result.stdout)

    # --- v5: display control env vars ---

    def test_messages_suppressed_via_env_var(self) -> None:
        """ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1 suppresses enter/leave text."""
        project = self._make_envy_project("fish-no-announce")
        result = self._run_fish_hook_test(
            f"set -gx ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE 1\n"
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f"echo $PATH\nfish_prompt"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)
        self.assertIn("\U0001f99d", result.stdout)
        self.assertNotIn("envy: entering", result.stderr)

    def test_messages_suppressed_but_icon_shown(self) -> None:
        project = self._make_envy_project("fish-ann-no-icon-yes")
        result = self._run_fish_hook_test(
            f"set -gx ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE 1\n"
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f"fish_prompt"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("envy: entering", result.stderr)
        self.assertIn("\U0001f99d", result.stdout)

    def test_icon_suppressed_but_messages_shown(self) -> None:
        project = self._make_envy_project("fish-icon-no-ann-yes")
        result = self._run_fish_hook_test(
            f"set -gx ENVY_SHELL_NO_ICON 1\n"
            f'source "{self._hook_path}"\ncd "{project}"\n'
            f"fish_prompt"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy: entering", result.stderr)
        self.assertNotIn("\U0001f99d", result.stdout)

    # --- the user's own prompt ---

    def test_the_prompt_sees_the_last_commands_status(self) -> None:
        project = self._make_envy_project("fish-status")
        result = self._run_fish_hook_test(
            "function fish_prompt; echo st=$status pipe=(string join , $pipestatus); end\n"
            f'cd /tmp\nsource "{self._hook_path}"\nfish_prompt\n'
            f'cd "{project}"\nfalse\nfish_prompt\nfalse | true\nfish_prompt\n'
            "cd /tmp\nfalse\nfish_prompt\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            ["st=0 pipe=0", "\U0001f99d st=1 pipe=1", "\U0001f99d st=0 pipe=1,0", "st=1 pipe=1"],
            result.stdout.splitlines(),
        )

    def test_a_prompt_defined_after_the_hook_survives_leaving(self) -> None:
        """A terminal opens in a project, then config.fish loads starship: its prompt stays,
        and has the icon once a later entry finds it there."""
        project = self._make_envy_project("fish-later")
        result = self._run_fish_hook_test(
            f'cd "{project}"\nsource "{self._hook_path}"\n'
            "function fish_prompt; echo NEW; end\n"
            f'cd /tmp\nfish_prompt\ncd "{project}"\nfish_prompt\ncd /tmp\nfish_prompt\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(["NEW", "\U0001f99d NEW", "NEW"], result.stdout.splitlines())

    def test_a_prompt_wrapping_the_hooks_neither_recurses_nor_doubles_the_icon(self) -> None:
        """virtualenv's activate.fish copies fish_prompt, calls the copy from its own, and
        puts the copy back on deactivate."""
        project = self._make_envy_project("fish-venv")
        (project / "sub").mkdir()
        result = self._run_fish_hook_test(
            "function fish_prompt; echo BASE; end\n"
            f'source "{self._hook_path}"\ncd "{project}"\n'
            "functions -c fish_prompt _old_fish_prompt\n"
            "function fish_prompt; printf '(venv) '; _old_fish_prompt; end\n"
            "cd sub\nfish_prompt\n"
            "functions -e fish_prompt\nfunctions -c _old_fish_prompt fish_prompt\n"
            "functions -e _old_fish_prompt\n"
            f'fish_prompt\ncd "{project}"\nfish_prompt\ncd /tmp\nfish_prompt\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        lines = result.stdout.splitlines()
        self.assertEqual("(venv) BASE", lines[0].replace("\U0001f99d ", ""))
        self.assertEqual(1, lines[0].count("\U0001f99d"))
        self.assertEqual(["\U0001f99d BASE", "\U0001f99d BASE", "BASE"], lines[1:])


@unittest.skipUnless(shutil.which("pwsh"), "pwsh not installed")
class TestPowerShellHook(EnvyTestCase):
    """Test PowerShell shell hook behavior."""

    @classmethod
    def setUpClass(cls) -> None:
        """Warm up pwsh to avoid cold-start timeouts on resource-constrained runners."""
        test_config.run_pwsh(  # every test's own suite runs this, all at once
            ["pwsh", "-NoProfile", "-NonInteractive", "-Command", "$null"],
            capture_output=True,
            timeout=60,
        )

    def setUp(self) -> None:
        # .resolve() converts Windows 8.3 short names (RUNNER~1) to long names
        # (runneradmin) so Python paths match PowerShell's Resolve-Path output.
        self._temp_dir = self.make_temp_dir("_temp_dir").resolve()
        self._cache_dir = self._temp_dir / "cache"
        self._envy = test_config.get_envy_executable()

        project_dir = self._temp_dir / "setup-project"
        bin_dir = self._temp_dir / "setup-bin"
        env = test_config.get_test_env()
        env["ENVY_CACHE_ROOT"] = str(self._cache_dir)
        test_config.run(
            [str(self._envy), "init", str(project_dir), str(bin_dir), "--platform", test_config.HOST_PLATFORMS],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        self._hook_path = self._cache_dir / "shell" / "hook.ps1"
        assert self._hook_path.exists(), f"Hook not found at {self._hook_path}"

    def tearDown(self) -> None:
        if hasattr(self, "_temp_dir") and self._temp_dir.exists():
            shutil.rmtree(self._temp_dir, ignore_errors=True)

    @staticmethod
    def _hook_test_env() -> dict[str, str]:
        """Clean environment for hook tests — strip ENVY_SHELL_* to avoid leaking host config."""
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(("ENVY_SHELL_", "ENVY_ACTIVATE_")):
                del env[key]
        return env

    def _run_pwsh_hook_test(self, script: str) -> subprocess.CompletedProcess[str]:
        """Run a PowerShell script that dot-sources the hook and tests behavior.

        Retries on a pwsh .NET-runtime startup crash (a nondeterministic infra
        flake, see test_config.is_pwsh_runtime_crash); genuine failures are
        returned as-is.
        """
        return test_config.run_pwsh(
            ["pwsh", "-NoProfile", "-NonInteractive", "-Command", script],
            capture_output=True,
            text=True,
            timeout=30,
            env=self._hook_test_env(),
        )

    def _make_envy_project(self, name: str, bin_val: str = "tools") -> Path:
        """Create a minimal envy project directory."""
        project = self._temp_dir / name
        project.mkdir(parents=True, exist_ok=True)
        (project / "tools").mkdir(exist_ok=True)
        (project / "envy.lua").write_text(
            f'-- @envy bin "{bin_val}"\nPACKAGES = {{}}\n'
        )
        return project

    def test_cd_into_project_adds_bin_to_path(self) -> None:
        project = self._make_envy_project("ps-proj1")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_cd_into_subdirectory_keeps_path(self) -> None:
        project = self._make_envy_project("ps-proj2")
        sub = project / "src"
        sub.mkdir()
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{sub}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_cd_out_removes_bin_from_path(self) -> None:
        project = self._make_envy_project("ps-proj3")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{self._temp_dir}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(str(project / "tools"), result.stdout)

    def test_cd_between_projects_swaps_path(self) -> None:
        proj_a = self._make_envy_project("ps-projA")
        proj_b = self._make_envy_project("ps-projB")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{proj_a}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{proj_b}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(proj_b / "tools"), result.stdout)
        self.assertNotIn(str(proj_a / "tools"), result.stdout)

    def test_envy_project_root_set(self) -> None:
        project = self._make_envy_project("ps-proj4")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:ENVY_PROJECT_ROOT"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(project), result.stdout.strip())

    def test_envy_project_root_unset_when_leaving(self) -> None:
        project = self._make_envy_project("ps-proj5")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{self._temp_dir}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'if ($env:ENVY_PROJECT_ROOT) {{ Write-Output "root=$env:ENVY_PROJECT_ROOT" }}'
            f' else {{ Write-Output "root=unset" }}'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual("root=unset", result.stdout.strip())

    def test_deep_bin_dir_reaches_path(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "ps-deep")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output ($env:PATH -split [System.IO.Path]::PathSeparator)[0]"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(bin_dir), _real(result.stdout.strip()))

    def test_deep_bin_dir_project_root_is_the_manifest_dir(self) -> None:
        project, _ = _write_deep_project(self._temp_dir, "ps-deep-root")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:ENVY_PROJECT_ROOT"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(_real(project), _real(result.stdout.strip()))

    def test_an_intermediate_of_a_deep_bin_dir_is_not_a_project(self) -> None:
        """`a\\b` holds no envy.lua, so the walk climbs past it to the real manifest."""
        project, bin_dir = _write_deep_project(self._temp_dir, "ps-deep-mid")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project / "a" / "b"}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:ENVY_PROJECT_ROOT\n"
            f"Write-Output ($env:PATH -split [System.IO.Path]::PathSeparator)[0]"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        root, first = result.stdout.strip().splitlines()
        self.assertEqual(_real(project), _real(root))
        self.assertEqual(_real(bin_dir), _real(first))

    def test_deep_bin_dir_leaves_path_on_the_way_out(self) -> None:
        project, bin_dir = _write_deep_project(self._temp_dir, "ps-deep-out")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{self._temp_dir}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(_real(bin_dir), _path_entries(result.stdout))

    def test_missing_bin_directive_no_path_change(self) -> None:
        project = self._temp_dir / "ps-no-bin"
        project.mkdir(parents=True)
        (project / "envy.lua").write_text("PACKAGES = {}\n")
        sep = os.pathsep
        result = self._run_pwsh_hook_test(
            f'$env:PATH = "/usr/bin{sep}/bin"\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(f"/usr/bin{sep}/bin", result.stdout.strip())

    def test_disable_env_var(self) -> None:
        project = self._make_envy_project("ps-proj-disable")
        sep = os.pathsep
        result = self._run_pwsh_hook_test(
            f'$env:ENVY_SHELL_HOOK_DISABLE = "1"\n'
            f'$env:PATH = "/usr/bin{sep}/bin"\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(str(project / "tools"), result.stdout)

    def test_nested_root_false_finds_ancestor(self) -> None:
        parent = self._make_envy_project("ps-parent-proj")
        child = parent / "sub"
        child.mkdir(parents=True, exist_ok=True)
        (child / "tools").mkdir(exist_ok=True)
        (child / "envy.lua").write_text(
            '-- @envy root "false"\n-- @envy bin "tools"\nPACKAGES = {}\n'
        )
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{child}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:ENVY_PROJECT_ROOT"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(parent), result.stdout)

    # --- where a manifest's header ends ---
    #
    # Compared exactly, not with assertIn: the child's path has the parent's as a prefix, so
    # a containment check passes for either answer.

    def test_root_false_below_the_first_code_line_is_not_a_directive(self) -> None:
        parent = self._make_envy_project("ps-hdr-below")
        child = _write_project(parent, "sub", _ROOT_FALSE_BELOW_CODE)
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{child}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:ENVY_PROJECT_ROOT"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(child), result.stdout.strip())

    def test_root_false_under_a_long_preamble_is_still_a_directive(self) -> None:
        parent = self._make_envy_project("ps-hdr-preamble")
        child = _write_project(parent, "sub", _ROOT_FALSE_AFTER_PREAMBLE)
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{child}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:ENVY_PROJECT_ROOT"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(parent), result.stdout.strip())

    def test_bin_under_a_long_preamble_reaches_path(self) -> None:
        project = _write_project(self._temp_dir, "ps-hdr-bin", _BIN_AFTER_PREAMBLE)
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    def test_the_walk_matches_discover(self) -> None:
        for project in (
            _write_git_boundary_project(self._temp_dir, "ps-git"),
            _write_project(self._temp_dir, "ps-lone", _ROOT_FALSE),
        ):
            with self.subTest(project=project.name):
                result = self._run_pwsh_hook_test(
                    f'. "{self._hook_path}"\n'
                    f'Set-Location "{project}"\n'
                    f'$global:_ENVY_LAST_PWD = $null\n'
                    f'_envy_hook\n'
                    f'Write-Output $env:ENVY_PROJECT_ROOT'
                )
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual(str(project), result.stdout.strip())

    def test_pin_predating_activate_never_runs_the_launcher(self) -> None:
        projects = _write_pinned_projects(self._temp_dir, "ps-pin")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            + "".join(f'Set-Location "{p}"; _envy_hook\n' for p in projects.values())
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        for version, project in projects.items():
            self.assertEqual(_PINS[version], (project / "tools" / "ran").exists(), version)
            self.assertIn(f"envy: entering {project.name}", result.stderr)

    def test_initial_activation_inside_project(self) -> None:
        """Dot-sourcing hook while already in a project activates immediately."""
        project = self._make_envy_project("ps-proj-init")
        result = self._run_pwsh_hook_test(
            f'Set-Location "{project}"\n. "{self._hook_path}"\nWrite-Output $env:PATH'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)

    # --- v2: enter/leave messages ---

    def test_entering_message_on_cd_into_project(self) -> None:
        project = self._make_envy_project("ps-msg-enter")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        # PowerShell Write-Host goes to stdout in non-interactive mode
        combined = result.stdout + result.stderr
        self.assertIn("envy: entering ps-msg-enter", combined)
        self.assertIn("tools added to PATH", combined)

    def test_leaving_message_on_cd_out(self) -> None:
        project = self._make_envy_project("ps-msg-leave")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{self._temp_dir}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertIn("envy: leaving ps-msg-leave", combined)
        self.assertIn("PATH restored", combined)

    def test_switching_projects_prints_leave_and_enter(self) -> None:
        proj_a = self._make_envy_project("ps-sw-A")
        proj_b = self._make_envy_project("ps-sw-B")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{proj_a}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{proj_b}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        leave_pos = combined.index("leaving ps-sw-A")
        enter_pos = combined.index("entering ps-sw-B")
        self.assertLess(leave_pos, enter_pos)

    def test_no_duplicate_message_within_project(self) -> None:
        project = self._make_envy_project("ps-nodup")
        sub = project / "src"
        sub.mkdir()
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{sub}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertEqual(1, combined.count("entering ps-nodup"))

    def test_initial_activation_prints_message(self) -> None:
        project = self._make_envy_project("ps-init-msg")
        result = self._run_pwsh_hook_test(
            f'Set-Location "{project}"\n. "{self._hook_path}"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertIn("envy: entering ps-init-msg", combined)

    # --- v2: raccoon prompt ---

    def test_raccoon_in_prompt_when_in_project(self) -> None:
        project = self._make_envy_project("ps-raccoon")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $global:_ENVY_PROMPT_ACTIVE"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual("True", result.stdout.strip())

    def test_raccoon_removed_on_leave(self) -> None:
        project = self._make_envy_project("ps-raccoon-rm")
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{self._temp_dir}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $global:_ENVY_PROMPT_ACTIVE"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual("False", result.stdout.strip())

    def test_raccoon_disabled_via_env_var(self) -> None:
        project = self._make_envy_project("ps-raccoon-off")
        result = self._run_pwsh_hook_test(
            f'$env:ENVY_SHELL_NO_ICON = "1"\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"prompt"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertNotIn("\U0001f99d", combined)

    # --- v5: display control env vars ---

    def test_messages_suppressed_via_env_var(self) -> None:
        """ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE=1 suppresses enter/leave text."""
        project = self._make_envy_project("ps-no-announce")
        result = self._run_pwsh_hook_test(
            f'$env:ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE = "1"\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $env:PATH\n"
            f"Write-Output $global:_ENVY_PROMPT_ACTIVE"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(str(project / "tools"), result.stdout)
        self.assertIn("True", result.stdout)
        combined = result.stdout + result.stderr
        self.assertNotIn("envy: entering", combined)

    def test_messages_suppressed_but_icon_shown(self) -> None:
        project = self._make_envy_project("ps-ann-no-icon-yes")
        result = self._run_pwsh_hook_test(
            f'$env:ENVY_SHELL_NO_ENTER_EXIT_ANNOUNCE = "1"\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"Write-Output $global:_ENVY_PROMPT_ACTIVE"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertNotIn("envy: entering", combined)
        self.assertIn("True", result.stdout)

    def test_icon_suppressed_but_messages_shown(self) -> None:
        project = self._make_envy_project("ps-icon-no-ann-yes")
        result = self._run_pwsh_hook_test(
            f'$env:ENVY_SHELL_NO_ICON = "1"\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f"prompt"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertIn("envy: entering", combined)
        self.assertNotIn("\U0001f99d", combined)

    # --- v6: one-time UTF-8 capability hint ---

    def test_utf8_hint_shown_once_when_icon_wanted_but_console_not_utf8(self) -> None:
        """Non-UTF-8 console + icon wanted: nudge exactly once per session, not on every entry."""
        project = self._make_envy_project("ps-utf8-hint")
        result = self._run_pwsh_hook_test(
            f"$env:LANG = ''; $env:LC_ALL = ''; $env:LC_CTYPE = ''\n"
            f"[Console]::OutputEncoding = [System.Text.Encoding]::ASCII\n"
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{self._temp_dir}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        # Entered twice (with a leave between), but the nudge fires only once.
        self.assertEqual(1, combined.count("raccoon icon hidden"))
        self.assertIn("UTF8Encoding", combined)

    def test_utf8_hint_suppressed_when_icon_disabled(self) -> None:
        """ENVY_SHELL_NO_ICON=1 means the icon is unwanted — never nudge about it."""
        project = self._make_envy_project("ps-utf8-hint-off")
        result = self._run_pwsh_hook_test(
            f'$env:ENVY_SHELL_NO_ICON = "1"\n'
            f"$env:LANG = ''; $env:LC_ALL = ''; $env:LC_CTYPE = ''\n"
            f"[Console]::OutputEncoding = [System.Text.Encoding]::ASCII\n"
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            f"$global:_ENVY_LAST_PWD = $null\n"
            f"_envy_hook\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        combined = result.stdout + result.stderr
        self.assertNotIn("raccoon icon hidden", combined)

    # --- the user's own prompt, and paths ---

    def test_the_prompt_sees_the_last_commands_status(self) -> None:
        """Entering a project runs its launcher, whose exit code is not the user's."""
        project = _write_pinned_projects(self._temp_dir, "ps-status")["0.0.0"]
        result = self._run_pwsh_hook_test(
            'function global:prompt { $ok = $?; "ok=$ok code=$LASTEXITCODE" }\n'
            f'. "{self._hook_path}"\n'
            f'Set-Location "{project}"\n'
            "$global:LASTEXITCODE = 7\n"
            "Write-Error 'x' -ErrorAction Ignore\n"
            "prompt\n"
            "$global:LASTEXITCODE = 0\n"
            "prompt\n"
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertTrue((project / "tools" / "ran").exists(), "the launcher never ran")
        self.assertEqual(["ok=False code=7", "ok=True code=0"],
                         [ln[ln.index("ok="):] for ln in result.stdout.splitlines()])

    def test_the_first_prompt_under_strict_mode_prints_no_error(self) -> None:
        """Strict, reading $LASTEXITCODE is an error until some program has run."""
        result = self._run_pwsh_hook_test(
            "Set-StrictMode -Version Latest\nfunction global:prompt { 'P> ' }\n"
            f'Set-Location "{self._temp_dir}"\n. "{self._hook_path}"\nprompt\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual("P> ", result.stdout.rstrip("\r\n"))
        self.assertEqual("", result.stderr)

    def test_the_walk_ends_at_the_filesystem_root(self) -> None:
        """Split-Path may give a root as its own parent."""
        result = self._run_pwsh_hook_test(
            f'. "{self._hook_path}"\n'
            "Set-Location ([IO.Path]::GetPathRoot((Get-Location).Path))\n"
            '_envy_hook\nWrite-Output "key=$env:ENVY_ACTIVATE_KEY"\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual("key=", result.stdout.strip())

    def test_the_icon_is_a_raccoon(self) -> None:
        project = self._make_envy_project("ps-icon")
        result = self._run_pwsh_hook_test(
            "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new()\n"
            f'. "{self._hook_path}"\nSet-Location "{project}"\nprompt\n'
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("\U0001f99d ", result.stdout)
        self.assertIn("envy: entering ps-icon \u2014 tools added to PATH", result.stderr)

    def test_brackets_in_a_path_are_no_wildcard(self) -> None:
        """Enter, re-activate after an install, leave: with `[ ]` in the project's path and
        in the cache's."""
        project = self._temp_dir / "a[b]c"
        env = _init_project(project, self._temp_dir / "cache[x]y")
        script = (
            f'. "{self._hook_path}"\n'
            "$before = $env:PATH\n"
            f"Set-Location -LiteralPath '{project}'\n_envy_hook\n"
            "Write-Output $env:PATH $env:ENVY_ACTIVATE_KEY\n"
            "$gen = [IO.FileInfo]::new($env:ENVY_ACTIVATE_GENFILE); $gen.Directory.Create()\n"
            "[IO.File]::WriteAllText($gen.FullName, '999')\n_envy_hook\n"
            "Write-Output $env:ENVY_ACTIVATE_GEN\n"
            f"Set-Location '{self._temp_dir}'\n_envy_hook\n"
            'Write-Output "restored=$($env:PATH -eq $before) key=$env:ENVY_ACTIVATE_KEY"\n'
        )
        result = test_config.run_pwsh(
            ["pwsh", "-NoProfile", "-NonInteractive", "-Command", script],
            capture_output=True, text=True, timeout=30, env=env,
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        path, key, gen, left = result.stdout.splitlines()
        self.assertEqual(_real(project / "tools"), _path_entries(path)[0], result.stderr)
        self.assertEqual(str(project), key)
        self.assertEqual("999", gen)
        self.assertEqual("restored=True key=", left)
        self.assertNotIn("cannot restore", result.stderr)


class TestWindowsPowerShellHook(EnvyTestCase):
    """5.1 comes with Windows, and reads the same hook.ps1."""

    def test_no_escape_only_powershell_6_knows(self) -> None:
        """5.1 prints "`u{2014}" as u{2014}; it reads raw non-ASCII bytes in the ANSI code
        page, so those stay in comments."""
        hook = self.project_root / "src" / "resources" / "shell_hook.ps1"
        code = [ln for ln in hook.read_text(encoding="utf-8").splitlines()
                if not ln.lstrip().startswith("#")]
        self.assertEqual([], [ln for ln in code if "`u{" in ln or not ln.isascii()])

    @unittest.skipUnless(sys.platform == "win32", "Windows PowerShell")
    def test_the_icon_and_dash_print(self) -> None:
        project = self.work.resolve() / "ps5"
        env = _init_project(project, self.cache_root)
        result = test_config.run(
            ["powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
             "-Command",
             "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new()\n"
             f". '{self.cache_root / 'shell' / 'hook.ps1'}'\n"
             f"Set-Location -LiteralPath '{project}'\nprompt\n"],
            capture_output=True, text=True, timeout=60, env=env,
        )
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertIn("\U0001f99d ", result.stdout)
        self.assertNotIn("u{", result.stdout + result.stderr)


    @unittest.skipUnless(sys.platform == "win32", "Windows PowerShell")
    def test_strict_mode_activates(self) -> None:
        """5.1 has no $IsWindows, and strict, reading a variable nobody set is an error."""
        project = self.work.resolve() / "ps5strict"
        env = _init_project(project, self.cache_root)
        result = test_config.run(
            ["powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
             "-Command",
             "Set-StrictMode -Version Latest\n"
             f". '{self.cache_root / 'shell' / 'hook.ps1'}'\n"
             f"Set-Location -LiteralPath '{project}'\nprompt | Out-Null\n"
             "Write-Output $env:ENVY_ACTIVATE_KEY\n"],
            capture_output=True, text=True, timeout=60, env=env,
        )
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(str(project), result.stdout.strip(), result.stderr)
        self.assertNotIn("IsWindows", result.stderr)


class TestHookUpdateAnnouncement(EnvyTestCase):
    """An update is one line naming the shells, not a line apiece for one restart."""

    def test_a_refresh_says_so_once(self) -> None:
        first = self.run_envy("cache")
        self.assertEqual(0, first.returncode, first.stderr)
        self.assertNotIn("Shell hook", first.stderr, "first write is not an update")

        hooks = sorted((self.cache_root / "shell").glob("hook.*"))
        self.assertEqual(4, len(hooks), hooks)
        for hook in hooks:
            hook.write_text(hook.read_text(encoding="utf-8") + "# drifted\n",
                            encoding="utf-8")

        again = self.run_envy("cache")
        self.assertEqual(0, again.returncode, again.stderr)
        said = [ln for ln in again.stderr.splitlines() if "Shell hook" in ln]
        self.assertEqual(1, len(said), again.stderr)
        self.assertIn("Shell hooks updated (bash, zsh, fish, ps1)", said[0])


if __name__ == "__main__":
    unittest.main()

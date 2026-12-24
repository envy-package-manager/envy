"""Functional tests for envy's Lua file verbs: `envy.remove`, `envy.write`, `envy.mkdir`.

`envy.remove` deletes through the same native parallel path as the vendor wipe and the cache's
own cleanup -- one syscall per entry over tree_list's walk -- with
std::filesystem::remove_all behind it for whatever does not come away. These pin the
semantics that path has to keep: a symlink is unlinked and never followed, and a
missing path is not an error. `envy.write` creates parents, writes bytes untranslated,
and sets the exec bit on request; `envy.mkdir` tolerates an existing directory.
"""

from __future__ import annotations

import os
import stat
import subprocess
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

POSIX_ONLY = unittest.skipIf(sys.platform == "win32", "POSIX symlinks")
POSIX_MODES = unittest.skipIf(sys.platform == "win32", "POSIX file modes")
RUNNING_AS_ROOT = sys.platform != "win32" and os.geteuid() == 0


class TestEnvyRemove(EnvyTestCase):
    def remove(self, target: Path):
        return self.run_lua(f'envy.remove("{self.lua_path(target)}")\n')

    def test_removes_a_directory_tree(self):
        """More files than one work slice, so the parallel pass actually runs."""
        root = self.make_temp_dir("tree")
        for i in range(200):
            directory = root / f"d{i % 7}" / f"e{i % 3}"
            directory.mkdir(parents=True, exist_ok=True)
            (directory / f"f{i}.txt").write_text("x\n", encoding="utf-8")

        run = self.remove(root)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertFalse(root.exists())

    def test_removes_a_single_file(self):
        target = self.work / "lonely.txt"
        target.write_text("x\n", encoding="utf-8")

        self.assertEqual(0, self.remove(target).returncode)
        self.assertFalse(target.exists())

    def test_removing_a_missing_path_is_not_an_error(self):
        missing = self.work / "never-existed"
        run = self.remove(missing)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertFalse(missing.exists())

    @POSIX_ONLY
    def test_a_symlinked_directory_is_unlinked_not_followed(self):
        """Following it would delete a tree the caller never named."""
        target = self.make_temp_dir("target")
        (target / "precious.txt").write_text("not yours\n", encoding="utf-8")
        link = self.work / "link"
        link.symlink_to(target)

        run = self.remove(link)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertFalse(link.is_symlink(), "the link itself should be gone")
        self.assertTrue(
            (target / "precious.txt").exists(),
            "removing a symlink followed it and deleted the target's contents",
        )


class TestEnvyWriteMkdir(EnvyTestCase):
    def test_write_creates_parents_and_keeps_bytes_exact(self):
        """Binary mode: CRLF and NUL survive; a second write replaces the first."""
        target, cmd = self.work / "a" / "b" / "out.bin", self.work / "c" / "tool.cmd"
        empty = self.work / "empty"
        t = self.lua_path(target)
        run = self.run_lua(
            f'envy.write("{t}", "stale", {{ executable = true }})\n'
            f'envy.write("{t}", "x\\r\\ny\\0z\\n", {{ executable = false }})\n'
            f'envy.write("{self.lua_path(cmd)}", "@echo off\\r\\n", {{ executable = true }})\n'
            f'envy.write("{self.lua_path(empty)}", "")\n'
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(b"x\r\ny\0z\n", target.read_bytes())
        self.assertEqual(b"@echo off\r\n", cmd.read_bytes())  # executable: a no-op on Windows
        self.assertEqual(b"", empty.read_bytes())
        if sys.platform != "win32":
            self.assertEqual(0, target.stat().st_mode & 0o111, "a rewrite keeps no exec bit")

    def test_non_ascii_paths_are_utf8(self):
        """Lua strings are UTF-8; on Windows they must not pass through the ANSI code page."""
        target = self.work / "café" / "naïve.txt"
        run = self.run_lua(
            f'envy.mkdir("{self.lua_path(target.parent)}")\n'
            f'envy.write("{self.lua_path(target)}", "x")\n'
            f'assert(envy.is_file("{self.lua_path(target)}"))\n'
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(b"x", target.read_bytes())

    @POSIX_MODES  # Windows' MAX_PATH bites first
    def test_a_name_near_name_max_still_writes(self):
        """The temp file's name must not embed the destination's."""
        target = self.work / ("a" * 244)
        run = self.run_lua(f'envy.write("{self.lua_path(target)}", "x")\n')
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(b"x", target.read_bytes())

    @POSIX_MODES
    def test_a_failed_write_keeps_the_old_file(self):
        """A file-size limit fails the write at flush; the old content must survive."""
        target = self.work / "kept.txt"
        t = self.lua_path(target)
        self.assertEqual(0, self.run_lua(f'envy.write("{t}", "old")\n').returncode)
        script = self.work / "big.lua"
        script.write_text(f'envy.write("{t}", string.rep("x", 3 << 20))\n', encoding="utf-8")
        run = test_config.run(  # 1-2 MiB, as TSan must write 512 KiB of its own to start
            test_config.after_sh("trap '' XFSZ; ulimit -f 2048", [
                self.envy, "--cache-root", self.cache_root, "lua", script]),
            capture_output=True,
        )
        self.assertEqual(1, run.returncode, run.stderr)
        self.assertIn("envy.write: cannot write", run.stderr)
        self.assertEqual(b"old", target.read_bytes())
        self.assertEqual([], [p.name for p in self.work.glob(".envy-tmp-*")])

    @POSIX_MODES
    def test_executable_write_runs(self):
        launcher = self.work / "bin" / "hello"
        run = self.run_lua(
            f'envy.write("{self.lua_path(launcher)}", "#!/bin/sh\\necho hi\\n", '
            "{ executable = true })\n"
        )
        self.assertEqual(0, run.returncode, run.stderr)
        mode = launcher.stat().st_mode
        self.assertEqual(stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH, mode & 0o111)
        self.assertTrue(os.access(launcher, os.X_OK))
        out = subprocess.run([str(launcher)], capture_output=True, text=True, check=True)
        self.assertEqual("hi\n", out.stdout)

    def test_mkdir_creates_nested_and_tolerates_existing(self):
        nested = self.work / "x" / "y" / "z"
        n = self.lua_path(nested)
        run = self.run_lua(f'envy.mkdir("{n}")\nenvy.mkdir("{n}")\n')
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(nested.is_dir())

    def test_errors_are_lua_errors_and_bad_options_write_nothing(self):
        """pcall catches every one, with its cause; a rejected call leaves no file behind."""
        blocker = self.work / "blocker"
        blocker.write_text("file\n", encoding="utf-8")
        out = self.lua_path(self.work / "never.txt")
        b, w = self.lua_path(blocker), self.lua_path(self.work)
        cases = [
            (f'envy.write("{out}", 42)', "envy.write: expected a string, got number"),
            (f'envy.write("{out}", "x", true)', "envy.write: opts must be a table"),
            (f'envy.write("{out}", "x", {{ mode = "0755" }})', "unknown key 'mode'"),
            (f'envy.write("{out}", "x", {{ executable = "yes" }})', "executable must be a"),
            (f'envy.write("{b}/f", "x")', "envy.write: cannot write"),
            (f'envy.write("{w}", "x")', "envy.write: cannot write"),  # a directory is there
            (f'envy.mkdir("{b}")', "envy.mkdir: cannot create"),
            (f'envy.mkdir("{b}/sub")', "envy.mkdir: cannot create"),
            (f'envy.copy("{b}", "{b}/sub/x")', "blocker/sub"),
            (f'envy.move("{b}", "{b}/sub/x")', "blocker/sub"),
        ]
        for call, message in cases:
            with self.subTest(call=call):
                self.assertPathContains(self.lua_error(call), message)
        self.assertFalse((self.work / "never.txt").exists())

    @POSIX_MODES
    @unittest.skipIf(RUNNING_AS_ROOT, "root searches unreadable directories anyway")
    def test_mkdir_names_the_cause_when_the_parent_is_unreadable(self):
        locked = self.make_temp_dir("locked")
        locked.chmod(0)
        self.addCleanup(locked.chmod, 0o755)  # LIFO: runs before make_temp_dir's rmtree
        err = self.lua_error(f'envy.mkdir("{self.lua_path(locked / "sub")}")')
        self.assertIn("envy.mkdir: cannot create", err)
        self.assertIn("Permission denied", err)

    def test_install_phase_resolves_relative_to_stage(self):
        """The issue's launcher: one call, no tmp detour, no chmod process."""
        spec = self.write_spec(
            "tool.lua",
            """IDENTITY = "local.tool@r0"
FETCH = function() end
INSTALL = function(install_dir, stage_dir)
  envy.mkdir("scratch/deep")
  envy.write("scratch/note.txt", "staged")
  assert(envy.is_dir(envy.path.join(stage_dir, "scratch", "deep")))
  assert(envy.is_file(envy.path.join(stage_dir, "scratch", "note.txt")))
  envy.write(envy.path.join(install_dir, "bin", "tool"), "#!/bin/sh\\necho hi\\n",
             { executable = true })
end
""",
        )
        manifest = test_config.write_spec_manifest(self.work, [("local.tool@r0", spec.name)])
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)

        (entry,) = self.pkg_entries("local.tool@r0")
        tool = entry / "pkg" / "bin" / "tool"
        self.assertEqual(b"#!/bin/sh\necho hi\n", tool.read_bytes())
        self.assertFalse((entry / "pkg" / "scratch").exists(), "relative paths are stage's")
        if sys.platform != "win32":
            self.assertTrue(os.access(tool, os.X_OK))


class TestEmptyPath(EnvyTestCase):
    """nil, a missing argument, a table and "" all reach a file verb as an empty path, which
    joined to the phase's directory is that directory."""

    ARGS = '{ {}, { nil }, { "" }, { {} } }'

    def test_every_verb_refuses_it_in_a_phase(self):
        spec = self.write_spec(
            "s.lua",
            f"""IDENTITY = "local.s@v1"
FETCH = function() end
INSTALL = function()
  envy.write("sentinel", "x")
  local function refused(name, fn, ...)
    local ok, err = pcall(fn, ...)
    assert(envy.exists("sentinel"), name .. " deleted the stage dir")
    assert(not ok, name .. " took an empty path")
    assert(tostring(err):find(name .. ": empty path", 1, true), tostring(err))
  end
  for _, name in ipairs({{ "remove", "exists", "is_file", "is_dir", "mkdir", "write" }}) do
    for _, args in ipairs({self.ARGS}) do
      refused("envy." .. name, envy[name], args[1], name == "write" and "x" or nil)
    end
  end
  for _, name in ipairs({{ "copy", "move", "extract", "extract_all" }}) do
    refused("envy." .. name, envy[name], nil, "out")
    refused("envy." .. name, envy[name], "sentinel", nil)
  end
  refused("envy.json.read", envy.json.read, nil)
end
""",
        )
        run = self.install(
            test_config.write_spec_manifest(self.work, [("local.s@v1", spec.name)])
        )
        self.assertEqual(0, run.returncode, run.stderr)

    def test_a_setup_pair_never_deletes_the_project(self):
        """A SETUP pair's relative paths are the project's."""
        project = self.make_temp_dir("project")
        spec = self.write_spec(
            "s.lua",
            'IDENTITY = "local.s@v1"\nUSER_MANAGED = true\n'
            "SETUP = { main = { CHECK = function() return false end,\n"
            "  INSTALL = function(_, options) envy.remove(options.stale_dir) end } }\n",
        )
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "local.s@v1", source = "{self.lua_path(spec)}",'
            ' setup = { "main" } } }\n',
            directory=project,
        )
        run = self.install(manifest)
        self.assertTrue(manifest.exists(), "envy.remove(nil) deleted the project")
        self.assertNotEqual(0, run.returncode, run.stdout)
        self.assertIn("envy.remove: empty path", run.stderr)


class TestCopyIntoItself(EnvyTestCase):
    def test_it_is_refused_before_anything_is_written(self):
        """It used to copy its own copy until the path was too long, and leave the nest."""
        tree = self.work / "d"
        (tree / "sub").mkdir(parents=True)
        (tree / "sub" / "f").write_text("x", encoding="utf-8")
        before = sorted(tree.rglob("*"))
        d = self.lua_path(tree)
        for src, dst in (
            (d, f"{d}/inner"),
            (d, f"{d}/new/deeper"),
            (f"{d}/sub", f"{d}/sub/inner"),
            (f"{d}/sub/../sub", f"{d}/sub"),
        ):
            with self.subTest(src=src, dst=dst):
                self.assertIn(
                    "envy.copy: cannot copy", self.lua_error(f'envy.copy("{src}", "{dst}")')
                )
                self.assertEqual(before, sorted(tree.rglob("*")))

        sibling = self.run_lua(f'envy.copy("{d}/sub", "{d}/sub2")\n')
        self.assertEqual(0, sibling.returncode, sibling.stderr)
        self.assertTrue((tree / "sub2" / "f").is_file())


@POSIX_ONLY
class TestLinksAreKept(EnvyTestCase):
    """A tree's symlinks copy as links, as `cp -R` and vendoring do: following them turned
    versioned libraries into triplicates, missed dangling ones and never ended on a loop."""

    LINKS = {
        "lib/libz.so": "libz.so.1.3",
        "lib/current": "../share",
        "lib/dangling": "not/here",
        "lib/loop": ".",
    }

    def tree(self) -> Path:
        root = self.make_temp_dir("tree")
        (root / "lib").mkdir()
        (root / "share").mkdir()
        (root / "lib" / "libz.so.1.3").write_text("z", encoding="utf-8")
        (root / "share" / "doc").write_text("doc", encoding="utf-8")
        for name, target in self.LINKS.items():
            (root / name).symlink_to(target)
        return root

    def assertCopied(self, dst: Path):
        self.assertEqual(self.LINKS, {n: os.readlink(dst / n) for n in self.LINKS})
        self.assertEqual("z", (dst / "lib" / "libz.so.1.3").read_text(encoding="utf-8"))
        self.assertEqual("doc", (dst / "share" / "doc").read_text(encoding="utf-8"))

    def copy(self, src: Path, dst: Path):
        run = self.run_lua(
            f'envy.copy("{self.lua_path(src)}", "{self.lua_path(dst)}")\n', timeout=20
        )
        self.assertEqual(0, run.returncode, run.stderr)

    def test_a_copied_tree_keeps_its_links_and_merges_over_what_is_there(self):
        src, dst = self.tree(), self.work / "out"
        self.copy(src, dst)
        self.assertCopied(dst)

        # Again, over files where links go, links where files go, and a stranger.
        (dst / "lib" / "libz.so").unlink()
        (dst / "lib" / "libz.so").write_text("a file", encoding="utf-8")
        elsewhere = self.work / "elsewhere"
        elsewhere.write_text("untouched", encoding="utf-8")
        (dst / "share" / "doc").unlink()
        (dst / "share" / "doc").symlink_to(elsewhere)
        (dst / "mine").write_text("mine", encoding="utf-8")
        self.copy(src, dst)
        self.assertCopied(dst)
        self.assertEqual("mine", (dst / "mine").read_text(encoding="utf-8"))
        self.assertEqual("untouched", elsewhere.read_text(encoding="utf-8"))

    def test_a_directory_replaces_a_link_or_file_of_its_name(self):
        src, dst, outside = self.tree(), self.make_temp_dir("out"), self.make_temp_dir("outside")
        (dst / "lib").symlink_to(outside, target_is_directory=True)
        (dst / "share").write_text("a file", encoding="utf-8")
        self.copy(src, dst)
        self.assertCopied(dst)
        self.assertEqual([], list(outside.iterdir()), "written through the link")

    def test_a_link_named_as_the_source_is_followed(self):
        src, link = self.tree(), self.work / "link"
        link.symlink_to(src)
        self.copy(link, self.work / "out")
        self.assertFalse((self.work / "out").is_symlink())
        self.assertCopied(self.work / "out")

    @unittest.skipIf(RUNNING_AS_ROOT, "root writes anywhere")
    def test_read_only_directories_fill_before_they_close(self):
        src = self.tree()
        (src / "share").chmod(0o555)
        self.addCleanup((src / "share").chmod, 0o755)
        dst = self.work / "out"
        self.copy(src, dst)
        self.addCleanup((dst / "share").chmod, 0o755)
        self.assertCopied(dst)
        self.assertEqual(0o555, stat.S_IMODE((dst / "share").stat().st_mode))

    def test_a_link_moves_as_itself(self):
        src, into = self.tree(), self.make_temp_dir("into")
        for name in self.LINKS:
            with self.subTest(name):
                run = self.run_lua(
                    f'envy.move("{self.lua_path(src / name)}", "{self.lua_path(into)}")\n'
                )
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertFalse((src / name).is_symlink())
                self.assertEqual(self.LINKS[name], os.readlink(into / Path(name).name))


if __name__ == "__main__":
    unittest.main()

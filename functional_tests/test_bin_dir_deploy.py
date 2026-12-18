"""What install's bin-dir step warns about, sweeps and refuses, and what a write it cannot
make leaves behind.

A bin dir is committed and checked out everywhere, so every host stamps both OSs' files:
most of this runs on every host. What needs Windows' file locking or a case-sensitive file
system says so.
"""

from __future__ import annotations

import os
import shutil
import stat
import subprocess
import sys
import time
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyRun, EnvyTestCase
from .test_product_run import WINDOWS, _ProductRunBase

HOST = test_config.HOST_PLATFORMS
MANAGED = b"# envy-managed\n"  # the marker alone makes a file envy's
PRE_SHIM_BAT = b'@echo off\r\nrem envy-managed schema "7"\r\n'
ASIDE = ".envy-tmp-old-"

# A tool that stays up until told to stop: a shim running it is a running image.
_HOLD_PY = """import pathlib, sys, time
pathlib.Path(sys.argv[1]).write_text("up")
stop = pathlib.Path(sys.argv[2])
for _ in range(600):
    if stop.exists():
        break
    time.sleep(0.1)
"""


def stale(shim: bytes) -> bytes:
    """The shim of another product_shim.c: its stamp's last digest character differs."""
    b = bytearray(shim)
    b[0x30] ^= 1
    return bytes(b)


class _BinDirBase(EnvyTestCase):
    envy_watchdog_timeout = 120

    def setUp(self):
        super().setUp()
        self.manifest = self.work / "envy.lua"
        self.configure()

    def configure(self, products: str = '{ tool = "tool" }', bin: str = "envy-bin",
                  platforms: str = "all", deploy: str = "true", extra: str = "",
                  prelude: str = "") -> None:
        """envy.lua with one user-managed package providing `products`."""
        spec = self.write_spec("tool.lua", (
            f'{prelude}IDENTITY = "local.tool@r1"\nUSER_MANAGED = true\n'
            f"PRODUCTS = {products}\n"
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n"))
        self.manifest.write_text(
            f'-- @envy bin "{bin}"\n-- @envy platforms "{platforms}"\n'
            f'-- @envy deploy "{deploy}"\n'
            f'PACKAGES = {{ {{ spec = "local.tool@r1", source = "{self.lua_path(spec)}" }} }}\n'
            + extra, encoding="utf-8")
        self.bin = self.manifest.parent / bin

    def sync(self, manifest: Path | None = None) -> EnvyRun:
        return self.run_envy("install", "--sync-only", "--manifest", manifest or self.manifest)

    def synced(self, manifest: Path | None = None) -> EnvyRun:
        r = self.sync(manifest)
        self.assertEqual(0, r.returncode, r.stderr)
        return r

    def listing(self) -> list[str]:
        return sorted(p.name for p in self.bin.iterdir())

    def asides(self) -> list[str]:
        return [n for n in self.listing() if n.startswith(ASIDE)]

    def run_held(self, args: list[str], names: list[str]) -> tuple[int, str, str]:
        """envy `args`, held in its spec's resolution -- before any bin-dir write -- until
        each of `names`, formatted with envy's pid, is a directory in the bin dir. The
        directories go at cleanup. The caller skips under ENVY_TEST_WRAPPER: a wrapper's
        pid is not envy's."""
        go = self.work / "go"
        self.configure(prelude=(
            f'do local deadline = os.time() + 60\n'
            f'  while os.time() < deadline do\n'
            f'    local f = io.open("{self.lua_path(go)}") if f then f:close() break end\n'
            f'  end end\n'))
        p = subprocess.Popen(
            [str(self.envy), "--cache-root", str(self.cache_root), *args,
             "--manifest", str(self.manifest)],
            cwd=self.project_root, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            encoding="utf-8", errors="replace")
        made = [self.bin / n.format(pid=p.pid) for n in names]
        try:
            for d in made:
                d.mkdir()
        finally:
            go.write_text("go")
            out, err = p.communicate(timeout=90)
        for d in made:
            self.addCleanup(d.rmdir)
        return p.returncode, out, err


class TestBinDirWarnings(_BinDirBase):
    """A warning names a file the user wrote, and only one."""

    def test_envys_own_bat_beside_a_new_shim_is_no_shadowed_wrapper(self):
        # The .bat a product had before the shim is envy's: the prune takes it, unnamed.
        self.bin.mkdir()
        (self.bin / "tool.bat").write_bytes(PRE_SHIM_BAT)
        r = self.synced()
        self.assertNotIn("no longer runs", r.stderr)
        self.assertEqual(["envy", "envy.bat", "tool", "tool.exe"], self.listing())

    def test_a_posix_script_shadows_no_wrapper(self):
        # PATHEXT puts only a new .exe ahead of tool.bat; a POSIX-only product writes none.
        self.configure(products='{ tool = { value = "tool", platforms = { "linux" } } }')
        self.bin.mkdir()
        mine = b"@echo mine\r\n"
        (self.bin / "tool.bat").write_bytes(mine)
        r = self.synced()
        self.assertEqual(["envy", "envy.bat", "tool", "tool.bat"], self.listing())
        self.assertNotIn("no longer runs", r.stderr)
        self.assertEqual(mine, (self.bin / "tool.bat").read_bytes())

    def test_restamping_envys_own_files_names_no_replaced_file(self):
        self.synced()
        exe, sh = self.bin / "tool.exe", self.bin / "tool"
        exe.write_bytes(stale(exe.read_bytes()))
        sh.write_bytes(sh.read_bytes() + b"# edited\n")
        r = self.synced()
        self.assertNotIn("which envy did not write", r.stderr)
        actions = {(e.raw["product"], e.raw["platform"]): e.raw["action"]
                   for e in r.events("deploy_script")}
        self.assertEqual({("tool", "posix"): "updated", ("tool", "windows"): "updated"},
                         actions)
        self.assertEqual(test_config.product_shim().read_bytes(), exe.read_bytes())


@unittest.skipIf(shutil.which("git") is None, "git is not on PATH")
class TestBinDirGitIgnore(_BinDirBase):
    """A shim git ignores is named once, as it appears, with the rule that lets it in."""

    def setUp(self):
        super().setUp()
        self.git("init", "-q", cwd=self.work)

    def ignore(self, rules: str) -> None:
        (self.manifest.parent / ".gitignore").write_text(rules, encoding="utf-8")

    @staticmethod
    def warnings(r: EnvyRun) -> list[str]:
        return [line for line in r.stderr.splitlines() if "git ignores" in line]

    def test_one_install_names_one_new_shim(self):
        self.configure(products='{ lint = "lint", tool = "tool" }')
        self.ignore("*.exe\n")
        r = self.synced()
        [warning] = self.warnings(r)
        self.assertIn("git ignores envy-bin/lint.exe", warning)

    def test_a_shim_is_named_as_it_appears_not_after(self):
        self.ignore("*.exe\n")
        self.assertEqual(1, len(self.warnings(self.synced())))
        self.assertEqual([], self.warnings(self.synced()), "unchanged: said already")

    def test_a_bin_dir_under_an_ignored_directory_is_the_projects_choice(self):
        self.configure(bin="out/bin")
        self.ignore("*.exe\nout/\n")
        self.assertEqual([], self.warnings(self.synced()))

    def test_an_ignored_posix_script_is_no_shims_concern(self):
        # A POSIX script git ignores was ignored before any shim replaced a .bat.
        self.ignore("envy-bin/tool\n")
        self.assertEqual([], self.warnings(self.synced()))

    def test_the_rule_the_warning_names_lets_the_shim_in(self):
        # A root bin dir anchors its rule at the root; a nested one at itself. The second
        # project's path is not ASCII: libgit2 takes it, and gives its work tree, as UTF-8.
        for project, bin, where in (("root", ".", "/"),
                                    ("caf\u00e9-\u65e5\u672c", "tools/bin", "tools/bin/")):
            with self.subTest(project=project):
                root = self.work / project
                root.mkdir()
                self.git("init", "-q", cwd=root)
                self.manifest = root / "envy.lua"
                self.configure(bin=bin)
                self.ignore("*.exe\n")
                r = self.synced()
                rule, shim = f"!{where}*.exe", f"{where.lstrip('/')}tool.exe"
                self.assertEqual(1, len(self.warnings(r)), r.stderr)
                self.assertIn(f"git ignores {shim}, so commits leave Windows checkouts "
                              f"without it; add '{rule}' to .gitignore", r.stderr)

                self.ignore(f"*.exe\n{rule}\n")
                (self.bin / "tool.exe").unlink()
                self.assertEqual([], self.warnings(self.synced()))
                check = test_config.run(["git", "check-ignore", "-q", shim], cwd=root,
                                        capture_output=True)
                self.assertEqual(1, check.returncode, "git itself still ignores the shim")


class TestBinDirGitProbeNeverFails(_BinDirBase):
    def test_a_git_dir_libgit2_cannot_open_is_no_repository(self):
        (self.work / ".git").write_text("gitdir: nowhere\n", encoding="utf-8")
        (self.work / ".gitignore").write_text("*.exe\n", encoding="utf-8")
        r = self.synced()
        self.assertNotIn("git ignores", r.stderr)
        self.assertIn("tool.exe", self.listing())

    @unittest.skipIf(shutil.which("git") is None, "git is not on PATH")
    def test_a_bare_repository_has_no_work_tree_to_ignore_in(self):
        self.git("init", "-q", "--bare", cwd=self.work)  # the project dir is the repo
        (self.work / ".gitignore").write_text("*.exe\n", encoding="utf-8")
        r = self.synced()
        self.assertNotIn("git ignores", r.stderr)
        self.assertIn("tool.exe", self.listing())


class TestBinDirSweep(_BinDirBase):
    """The sweep takes envy's own files no entry names, and nothing else."""

    def test_an_aside_goes_and_a_writers_temp_stays(self):
        # An aside is a moved-aside file once nothing runs it; any other temp is a
        # concurrent writer's, mid-rename, envy's whole script. A directory at either name
        # is no file of envy's.
        self.bin.mkdir()
        for name in (f"{ASIDE}1.0", ".envy-tmp-1.0"):
            (self.bin / name).write_bytes(MANAGED)
        (self.bin / f"{ASIDE}2.0").mkdir()
        self.synced()
        self.assertEqual([".envy-tmp-1.0", f"{ASIDE}2.0", "envy", "envy.bat", "tool",
                          "tool.exe"], self.listing())

    def test_a_pre_shim_bat_waits_for_a_pruning_install(self):
        # A variant manifest shares envy.lua's bin dir and deployment off writes no shim:
        # neither prunes the .bat, which may be all a Windows checkout has.
        variant = self.work / "ci.lua"
        variant.write_text(self.manifest.read_text(encoding="utf-8"), encoding="utf-8")
        self.bin.mkdir()
        legacy = self.bin / "tool.bat"
        legacy.write_bytes(PRE_SHIM_BAT)
        self.synced(variant)
        self.assertEqual(PRE_SHIM_BAT, legacy.read_bytes())
        self.configure(deploy="false")
        self.synced()
        self.assertEqual(PRE_SHIM_BAT, legacy.read_bytes())
        self.configure()
        self.synced()
        self.assertFalse(legacy.exists())

    def test_an_envy_exe_is_no_launcher(self):
        # envy.bat is the launcher; envy.exe of envy's would shadow it and is no entry's.
        self.bin.mkdir()
        (self.bin / "envy.exe").write_bytes(MANAGED)
        self.synced()
        self.assertEqual(["envy", "envy.bat", "tool", "tool.exe"], self.listing())

    def test_an_upper_case_exe_is_a_windows_file(self):
        # Deployment off: no prune, no rename; only '@envy platforms' decides, and only
        # Windows' is this host's when it is Windows.
        self.configure(platforms=HOST, deploy="false")
        self.bin.mkdir()
        (self.bin / "TOOL.EXE").write_bytes(MANAGED)
        self.synced()
        self.assertEqual(HOST == "windows", (self.bin / "TOOL.EXE").exists())

    def test_a_users_file_differing_by_case_keeps_its_name(self):
        # Only envy's files follow a product's spelling: a case-sensitive host keeps both.
        self.bin.mkdir()
        (self.bin / "case-probe").write_bytes(b"")
        if (self.bin / "CASE-PROBE").exists():
            self.skipTest("case-insensitive file system: Tool would be tool")
        (self.bin / "case-probe").unlink()
        mine = b"#!/bin/sh\necho mine\n"
        (self.bin / "Tool").write_bytes(mine)
        r = self.synced()
        self.assertNotIn("which envy did not write", r.stderr)
        self.assertEqual(mine, (self.bin / "Tool").read_bytes())
        self.assertIn(b"envy-managed", (self.bin / "tool").read_bytes())


class TestBinDirRefresh(_BinDirBase):
    def test_another_command_restores_a_commands_missing_entry(self):
        # A COMMANDS name no package provides gets its entries back from any command, as a
        # product's do.
        self.configure(extra='COMMANDS = { hello = { "x" } }\n')
        self.synced()
        for name in ("hello", "hello.exe"):
            (self.bin / name).unlink()
        r = self.run_envy("product", "tool", "--manifest", self.manifest)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertTrue((self.bin / "hello").exists())
        self.assertEqual(test_config.product_shim().read_bytes(),
                         (self.bin / "hello.exe").read_bytes())

    @unittest.skipIf(os.environ.get("ENVY_TEST_WRAPPER"), "the wrapper's pid is not envy's")
    def test_a_refresh_that_cannot_write_warns_and_the_command_answers(self):
        # Directories hold every temp name this envy would write tool.exe through.
        self.synced()
        (self.bin / "tool.exe").unlink()
        code, out, err = self.run_held(["product", "tool"],
                                       [f".envy-tmp-{{pid}}.{seq}" for seq in range(512)])
        self.assertEqual(0, code, err)
        self.assertEqual("tool", out.strip())
        self.assertIn("warning: bin dir not updated: ", err)
        self.assertIn("no temp file for", err)
        self.assertNotIn("tool.exe", self.listing())

    def test_concurrent_commands_restore_every_missing_entry(self):
        # Parallel build steps each run a command, and each refreshes the bin dir: one
        # writes what another reads or writes. Every command answers, every entry ends
        # whole, no writer's temp stays, and an aside goes with the next sweep. No loser
        # warns: a reader never blocks another's rename, on Windows either.
        self.configure(products='{ a = "a", b = "b", c = "c", d = "d" }')
        self.synced()
        shim = test_config.product_shim().read_bytes()
        for _ in range(3):
            for p in self.bin.iterdir():
                if p.name not in ("envy", "envy.bat"):
                    p.unlink()
            procs = [subprocess.Popen(
                [str(self.envy), "--cache-root", str(self.cache_root), "product", "a",
                 "--manifest", str(self.manifest)],
                cwd=self.project_root, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                encoding="utf-8", errors="replace") for _ in range(6)]
            errs = [p.communicate(timeout=90)[1] for p in procs]  # all, then judge
            for p, err in zip(procs, errs):
                self.assertEqual(0, p.returncode, err)
                self.assertNotIn("bin dir not updated", err)
            self.assertEqual(["a", "a.exe", "b", "b.exe", "c", "c.exe", "d", "d.exe",
                              "envy", "envy.bat"],
                             [n for n in self.listing() if not n.startswith(ASIDE)])
            for name in ("a.exe", "b.exe", "c.exe", "d.exe"):
                self.assertEqual(shim, (self.bin / name).read_bytes(), name)
        self.synced()
        self.assertEqual([], self.asides())


class TestBinDirWriteFailures(_BinDirBase):
    """A file envy cannot replace stays whole, and install says which."""

    def stale_shim(self) -> tuple[Path, bytes]:
        self.synced()
        exe = self.bin / "tool.exe"
        old = stale(exe.read_bytes())
        exe.write_bytes(old)
        return exe, old

    @unittest.skipIf(os.environ.get("ENVY_TEST_WRAPPER"), "the wrapper's pid is not envy's")
    def test_a_second_write_that_fails_puts_the_moved_file_back(self):
        # Directories hold every temp name this envy would write tool.exe through. Windows
        # refuses an exclusive create over a directory (EACCES): the stale shim moves
        # aside, the write fails again, and the shim moves back. POSIX sees EEXIST, which
        # moves nothing. Either way the install fails, naming the file, and leaves it be.
        exe, old = self.stale_shim()
        code, _, err = self.run_held(["install", "--sync-only"],
                                     [f".envy-tmp-{{pid}}.{seq}" for seq in range(512)])
        self.assertNotEqual(0, code, err)
        self.assertIn("no temp file for", err)
        self.assertIn("tool.exe", err)
        self.assertEqual(old, exe.read_bytes())
        self.assertEqual([], self.asides())

    @unittest.skipUnless(WINDOWS, "Windows refuses to replace a read-only file")
    @unittest.skipIf(os.environ.get("ENVY_TEST_WRAPPER"), "the wrapper's pid is not envy's")
    def test_a_file_with_no_free_aside_name_fails_whole(self):
        # move_aside tries 64 names, each one a dead envy of this pid might have left, on
        # each of the write's 8 tries: held, every name all of them could draw.
        exe, old = self.stale_shim()
        exe.chmod(stat.S_IREAD)
        self.addCleanup(exe.chmod, stat.S_IREAD | stat.S_IWRITE)
        code, _, err = self.run_held(["install", "--sync-only"],
                                     [f"{ASIDE}{{pid}}.{seq}" for seq in range(2048)])
        self.assertNotEqual(0, code, err)
        self.assertPathContains(err, f"cannot write {exe}")
        self.assertEqual(old, exe.read_bytes())
        self.assertEqual([], [n for n in self.asides() if (self.bin / n).is_file()])

    @unittest.skipUnless(WINDOWS, "Windows won't delete or rename a file open without "
                                  "FILE_SHARE_DELETE")
    def test_a_dropped_entry_envy_can_neither_delete_nor_move_stays_and_is_named(self):
        self.configure(products='{ gone = "gone", tool = "tool" }')
        self.synced()
        gone = self.bin / "gone.exe"
        self.configure()
        with open(gone, "rb"):  # CPython opens without FILE_SHARE_DELETE
            r = self.synced()
        self.assertPathContains(r.stderr, f"Failed to remove obsolete script {gone}")
        self.assertEqual(["envy", "envy.bat", "gone.exe", "tool", "tool.exe"], self.listing())
        self.synced()
        self.assertEqual(["envy", "envy.bat", "tool", "tool.exe"], self.listing())

    @unittest.skipUnless(WINDOWS, "Windows won't rename or replace a file open without "
                                  "FILE_SHARE_DELETE")
    def test_a_shim_envy_can_neither_replace_nor_move_fails_the_install(self):
        exe, old = self.stale_shim()
        with open(exe, "rb"):  # CPython opens without FILE_SHARE_DELETE
            r = self.sync()
        self.assertNotEqual(0, r.returncode, r.stderr)
        self.assertPathContains(r.stderr, f"cannot write {exe}")
        self.assertEqual(old, exe.read_bytes())
        self.assertEqual([], self.asides())
        self.synced()
        self.assertEqual(test_config.product_shim().read_bytes(), exe.read_bytes())


@unittest.skipUnless(WINDOWS, "Windows won't delete a running image, but renames it")
class TestRunningShimSweep(_ProductRunBase):
    def test_a_running_shim_no_entry_names_moves_aside_and_goes_later(self):
        hold = self.tree / "hold.py"
        hold.write_text(_HOLD_PY, encoding="utf-8")
        products = (f'{{ tool = {{ command = {{ "{self.lua_path(Path(sys.executable))}", '
                    f'"{self.lua_path(hold)}" }} }} }}')
        proj = self.project("held", {"h.lua": self.user_spec("local.h@r1", products)},
                            ['{ spec = "local.h@r1", source = "h.lua" }'])
        tools, exe = proj / "tools", self.wrapper(proj)
        install = ["install", "--sync-only", "--manifest", proj / "envy.lua"]
        up, stop = self.tree / "up", self.tree / "stop"
        p = subprocess.Popen([str(exe), str(up), str(stop)], env=self.env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            for _ in range(600):
                if up.exists() or p.poll() is not None:
                    break
                time.sleep(0.1)
            self.assertTrue(up.exists(), "the tool never started")
            (proj / "h.lua").write_text(
                self.user_spec("local.h@r1", products.replace("{ tool =", "{ other =")),
                encoding="utf-8")
            r = self.run_envy(*install, env=self.env)
            self.assertEqual(0, r.returncode, r.stderr)
            self.assertNotIn("Failed to remove", r.stderr)
            self.assertFalse(exe.exists())
            self.assertTrue((tools / "other.exe").exists())
            self.assertEqual(1, len([n for n in os.listdir(tools) if n.startswith(ASIDE)]))
            removed = [e.raw["product"] for e in r.events("deploy_script")
                       if e.raw["action"] == "removed"]
            self.assertEqual(["tool"], removed)
        finally:
            stop.write_text("stop")
            _, err = p.communicate(timeout=60)
        self.assertEqual(0, p.returncode, err)

        # Windows on ARM64 keeps an x64 image mapped a moment past its exit (see
        # test_config.rmtree): an install that soon leaves the aside for the next.
        for delay in (0.05, 0.1, 0.2, 0.4, 0.8, 1.6, 3.2, None):
            r = self.run_envy(*install, env=self.env)
            self.assertEqual(0, r.returncode, r.stderr)
            left = [n for n in os.listdir(tools) if n.startswith(ASIDE)]
            if not left or delay is None:
                break
            time.sleep(delay)
        self.assertEqual([], left)


if __name__ == "__main__":
    unittest.main()

"""What the Windows product shim hands envy, and the processes on either side of it.

The shim sets ENVY_SHIM, ENVY_SHIM_CMDLINE and ENVY_SHIM_CWD and starts System32's cmd on
its own bin dir's envy.bat. envy takes the variables out of its environment, goes back to
the caller's directory and runs `bin <name>`. The shim outlives Ctrl-C, which the tool
gets; the tool's exit code is the shim's.
"""

from __future__ import annotations

import ctypes
import json
import os
import shutil
import subprocess
import sys
import unittest
from ctypes import wintypes
from pathlib import Path

from .test_product_run import WINDOWS, _ProductRunBase
from .test_product_shim import TRICKY

# Writes `up`, then waits for Ctrl-C: 42 if one came, 3 if none did.
_WAIT_PY = """import pathlib, sys, time
pathlib.Path(sys.argv[1]).write_text("up")
try:
    time.sleep(30)
except KeyboardInterrupt:
    sys.exit(42)
sys.exit(3)
"""

# Runs in a console of its own: starts the shim, presses Ctrl-C once the tool is up, and
# prints the shim's exit code. Its handler is a function, which no child inherits.
_CTRL_C_PY = """import ctypes, json, pathlib, subprocess, sys, time
k = ctypes.WinDLL("kernel32", use_last_error=True)
keep = ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_uint)(lambda kind: 1)
k.SetConsoleCtrlHandler(keep, 1)
shim, up = sys.argv[1], pathlib.Path(sys.argv[2])
p = subprocess.Popen([shim, str(up)], stdin=subprocess.DEVNULL)
for _ in range(600):
    if up.exists() or p.poll() is not None:
        break
    time.sleep(0.1)
sent = bool(k.GenerateConsoleCtrlEvent(0, 0))  # CTRL_C_EVENT, to this console
try:
    rc = p.wait(60)
except subprocess.TimeoutExpired:
    p.kill()
    rc = "hung"
print(json.dumps({"up": up.exists(), "sent": sent, "rc": rc}))
"""


class _Limits(ctypes.Structure):
    """JOBOBJECT_BASIC_LIMIT_INFORMATION."""
    _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64),
                ("PerJobUserTimeLimit", ctypes.c_int64), ("LimitFlags", wintypes.DWORD),
                ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t),
                ("ActiveProcessLimit", wintypes.DWORD), ("Affinity", ctypes.c_size_t),
                ("PriorityClass", wintypes.DWORD), ("SchedulingClass", wintypes.DWORD)]


@unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
class TestShimHandoff(_ProductRunBase):
    """envy's half: the variables, the directory, the name, the re-exec."""

    def setUp(self) -> None:
        super().setUp()
        py, dump = self.lua_path(Path(sys.executable)), self.lua_path(self.dumper)
        products = f'{{ tool = {{ command = {{ "{py}", "{dump}", "m" }} }} }}'
        self.proj = self.project("p", {"p.lua": self.user_spec("local.p@r1", products)},
                                 ['{ spec = "local.p@r1", source = "p.lua" }'])
        self.here = self.tree / "here"
        self.here.mkdir()

    def as_the_shim(self, cmdline: str, **variables: str) -> subprocess.CompletedProcess:
        """envy.bat run from `here` as the shim runs it: no args, its variables set."""
        env = {**self.env, "ENVY_SHIM": str(self.wrapper(self.proj)),
               "ENVY_SHIM_CMDLINE": cmdline, **variables}
        return self.call(["cmd", "/d", "/c", self.launcher(self.proj)], env=env,
                         cwd=self.here)

    def dumped(self, r: subprocess.CompletedProcess) -> dict:
        self.assertEqual(0, r.returncode, r.stderr)
        return json.loads(r.stdout)

    def test_envy_runs_the_tool_in_the_directory_the_shim_names(self):
        # cmd starts in system32 for a UNC caller: envy, not cmd, puts the tool back.
        there = self.tree / "there"
        there.mkdir()
        out = self.dumped(self.as_the_shim("tool x", ENVY_SHIM_CWD=str(there)))
        self.assertEqual(["x"], out["argv"])
        self.assertSamePath(there, out["cwd"])

    def test_a_callers_directory_gone_since_leaves_the_tool_where_cmd_started(self):
        out = self.dumped(self.as_the_shim("tool x", ENVY_SHIM_CWD=str(self.tree / "gone")))
        self.assertEqual(["x"], out["argv"])
        self.assertSamePath(self.here, out["cwd"])

    def test_a_shim_path_naming_no_file_names_the_product_still(self):
        # The stored name is looked up; a path that finds nothing keeps its own name.
        elsewhere = self.tree / "nowhere" / "tool.exe"
        out = self.dumped(self.as_the_shim('tool "a b"', ENVY_SHIM=str(elsewhere)))
        self.assertEqual(["a b"], out["argv"])

    def test_nothing_the_shim_or_launcher_sets_reaches_the_tool(self):
        # Were the launcher's flag to leak, the tool's own call of a product of its project
        # would find envy.bat "started by itself" and refuse.
        out = self.tool(self.proj, "--call", self.wrapper(self.proj), "inner")
        self.assertEqual(["inner"], out["called"].get("argv"), out["called"])
        for name in ("ENVY_SHIM", "ENVY_SHIM_CMDLINE", "ENVY_SHIM_CWD", "ENVY_LAUNCHING",
                     "ENVY_CURL", "ENVY_TAR", "ENVY_CERTUTIL"):
            self.assertNotIn(name, out["env"])
            self.assertNotIn(name, out["called"]["env"])

    def test_the_callers_args_survive_a_reexec(self):
        # envy re-execs with the argv the shim's variables stand for: they are gone by then.
        r = self.call([self.wrapper(self.proj), *TRICKY],
                      env={**self.env, "ENVY_TEST_SELF_VERSION": "9.9.9"})
        out = self.dumped(r)
        self.assertIn("reexec: switching to envy", r.stderr)
        self.assertEqual(TRICKY, out["argv"])

    def test_a_shim_runs_its_own_launcher_never_a_namesake(self):
        # A caller's directory may hold a cmd.exe or an envy.bat; neither is the shim's.
        # Not a shim as the cmd.exe: one that ran would start its own, and so on forever.
        decoy = self.tree / "decoy"
        decoy.mkdir()
        system32 = Path(os.environ["SystemRoot"]) / "System32"
        shutil.copy(system32 / "whoami.exe", decoy / "cmd.exe")  # refuses cmd's switches
        (decoy / "envy.bat").write_bytes(b"@echo DECOY 1>&2\r\n@exit /b 99\r\n")
        env = {k: v for k, v in self.env.items()  # the caller's directory is searched
               if k.lower() != "nodefaultcurrentdirectoryinexepath"}
        r = self.call([self.wrapper(self.proj), "x"], env=env, cwd=decoy)
        self.assertNotIn("DECOY", r.stderr)
        self.assertEqual(["x"], self.dumped(r)["argv"])


@unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
class TestShimProcess(_ProductRunBase):
    """The shim's own process: Ctrl-C, and a cmd it can't start."""

    def waiting_project(self) -> Path:
        wait = self.tree / "wait.py"
        wait.write_text(_WAIT_PY, encoding="utf-8")
        py = self.lua_path(Path(sys.executable))
        products = f'{{ tool = {{ command = {{ "{py}", "{self.lua_path(wait)}" }} }} }}'
        return self.project("w", {"w.lua": self.user_spec("local.w@r1", products)},
                            ['{ spec = "local.w@r1", source = "w.lua" }'])

    def test_ctrl_c_reaches_the_tool_and_its_exit_code_is_the_shims(self):
        # Killed by Ctrl-C, the shim would exit 0xC000013A under a tool still running;
        # ignoring it by flag, it would hand the flag down and the tool would never stop.
        proj = self.waiting_project()
        helper = self.tree / "ctrl_c.py"
        helper.write_text(_CTRL_C_PY, encoding="utf-8")
        up = self.tree / "up"
        r = self.call([sys.executable, helper, self.wrapper(proj), up],
                      creationflags=subprocess.CREATE_NO_WINDOW)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual({"up": True, "sent": True, "rc": 42}, json.loads(r.stdout), r.stderr)

    def test_a_shim_that_cannot_start_cmd_says_so(self):
        # A job of one process: CreateProcess fails, as it would for any cmd that can't run.
        proj = self.waiting_project()
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateJobObjectW.restype = wintypes.HANDLE
        k.CreateJobObjectW.argtypes = (ctypes.c_void_p, wintypes.LPCWSTR)
        k.SetInformationJobObject.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p,
                                              wintypes.DWORD)
        k.OpenProcess.restype = wintypes.HANDLE
        k.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
        k.AssignProcessToJobObject.argtypes = (wintypes.HANDLE, wintypes.HANDLE)
        k.CloseHandle.argtypes = (wintypes.HANDLE,)
        resume = ctypes.WinDLL("ntdll").NtResumeProcess
        resume.argtypes = (wintypes.HANDLE,)

        job = k.CreateJobObjectW(None, None)
        self.assertTrue(job, ctypes.get_last_error())
        self.addCleanup(k.CloseHandle, job)
        limits = _Limits(LimitFlags=0x8, ActiveProcessLimit=1)  # ..._LIMIT_ACTIVE_PROCESS
        self.assertTrue(k.SetInformationJobObject(job, 2, ctypes.byref(limits),
                                                  ctypes.sizeof(limits)))
        up = self.tree / "up"
        p = subprocess.Popen([str(self.wrapper(proj)), str(up)], env=self.env,
                             creationflags=0x4,  # CREATE_SUSPENDED
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            h = k.OpenProcess(0x0800 | 0x0100 | 0x0001, False, p.pid)  # resume, quota, kill
            self.assertTrue(h, ctypes.get_last_error())
            try:
                self.assertTrue(k.AssignProcessToJobObject(job, h), ctypes.get_last_error())
                self.assertEqual(0, resume(h))
            finally:
                k.CloseHandle(h)
            out, err = p.communicate(timeout=60)
        finally:
            if p.poll() is None:
                p.kill()
                p.communicate()
        self.assertEqual(1, p.returncode)
        self.assertEqual(b"envy: product shim cannot start envy.bat\r\n", err)
        self.assertEqual(b"", out)
        self.assertFalse(up.exists())


if __name__ == "__main__":
    unittest.main()

"""A Windows account without the symlink right, for real: envy's own probe finds it.

ENVY_TEST_NO_SYMLINKS answers before any probe; these runs reach CreateSymbolicLinkW. envy
runs under this process's token with every privilege deleted -- what a standard account
holds -- so the right is gone however the suite was started. Under Developer Mode an
unprivileged link needs no right at all, and the same runs must then make real links.
"""

from __future__ import annotations

import hashlib
import io
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyRun, EnvyTestCase

if sys.platform == "win32":
    import ctypes
    import msvcrt
    import winreg
    from ctypes import wintypes

    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _adv = ctypes.WinDLL("advapi32", use_last_error=True)

    class _STARTUPINFOW(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR),
            ("lpDesktop", wintypes.LPWSTR), ("lpTitle", wintypes.LPWSTR),
            ("dwX", wintypes.DWORD), ("dwY", wintypes.DWORD),
            ("dwXSize", wintypes.DWORD), ("dwYSize", wintypes.DWORD),
            ("dwXCountChars", wintypes.DWORD), ("dwYCountChars", wintypes.DWORD),
            ("dwFillAttribute", wintypes.DWORD), ("dwFlags", wintypes.DWORD),
            ("wShowWindow", wintypes.WORD), ("cbReserved2", wintypes.WORD),
            ("lpReserved2", ctypes.c_void_p), ("hStdInput", wintypes.HANDLE),
            ("hStdOutput", wintypes.HANDLE), ("hStdError", wintypes.HANDLE),
        ]

    class _PROCESS_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE),
            ("dwProcessId", wintypes.DWORD), ("dwThreadId", wintypes.DWORD),
        ]

    _k32.GetCurrentProcess.restype = wintypes.HANDLE
    _k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]
    _k32.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _adv.OpenProcessToken.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE)]
    _adv.CreateRestrictedToken.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
        ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p, ctypes.POINTER(wintypes.HANDLE)]
    _adv.CreateProcessAsUserW.argtypes = [
        wintypes.HANDLE, wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p,
        ctypes.c_void_p, wintypes.BOOL, wintypes.DWORD, ctypes.c_void_p, wintypes.LPCWSTR,
        ctypes.POINTER(_STARTUPINFOW), ctypes.POINTER(_PROCESS_INFORMATION)]

    _TOKEN_ALL_ACCESS = 0xF01FF
    _DISABLE_MAX_PRIVILEGE = 0x1
    _CREATE_UNICODE_ENVIRONMENT = 0x400
    _STARTF_USESTDHANDLES = 0x100
    _ERROR_PRIVILEGE_NOT_HELD = 1314

    def _unprivileged_token():
        own = wintypes.HANDLE()
        if not _adv.OpenProcessToken(
                _k32.GetCurrentProcess(), _TOKEN_ALL_ACCESS, ctypes.byref(own)):
            raise ctypes.WinError(ctypes.get_last_error())
        restricted = wintypes.HANDLE()
        ok = _adv.CreateRestrictedToken(
            own, _DISABLE_MAX_PRIVILEGE, 0, None, 0, None, 0, None, ctypes.byref(restricted))
        _k32.CloseHandle(own)
        if not ok:
            raise ctypes.WinError(ctypes.get_last_error())
        return restricted

    def _run_unprivileged(argv: list[str], env: dict[str, str], cwd: Path,
                          timeout_s: float = 120.0) -> subprocess.CompletedProcess:
        """`argv` under a copy of this token holding no privilege but SeChangeNotify."""
        token = _unprivileged_token()
        block = ctypes.create_unicode_buffer(
            "".join(f"{k}={v}\0" for k, v in env.items()) + "\0")
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            handles = [msvcrt.get_osfhandle(f.fileno()) for f in (out, err)]
            for h in handles:
                os.set_handle_inheritable(h, True)
            si = _STARTUPINFOW(cb=ctypes.sizeof(_STARTUPINFOW),
                               dwFlags=_STARTF_USESTDHANDLES,
                               hStdOutput=handles[0], hStdError=handles[1])
            pi = _PROCESS_INFORMATION()
            cmd = ctypes.create_unicode_buffer(subprocess.list2cmdline(argv))
            ok = _adv.CreateProcessAsUserW(
                token, None, cmd, None, None, True, _CREATE_UNICODE_ENVIRONMENT, block,
                str(cwd), ctypes.byref(si), ctypes.byref(pi))
            error = ctypes.get_last_error()
            _k32.CloseHandle(token)
            if not ok and error == _ERROR_PRIVILEGE_NOT_HELD:
                raise unittest.SkipTest("this account cannot start a restricted child")
            if not ok:
                raise ctypes.WinError(error)
            try:
                if _k32.WaitForSingleObject(pi.hProcess, int(timeout_s * 1000)) != 0:
                    _k32.TerminateProcess(pi.hProcess, 1)  # no envy outlives its test
                    _k32.WaitForSingleObject(pi.hProcess, 5000)
                    raise AssertionError(f"{argv} ran past {timeout_s}s")
                code = wintypes.DWORD()
                _k32.GetExitCodeProcess(pi.hProcess, ctypes.byref(code))
            finally:
                _k32.CloseHandle(pi.hProcess)
                _k32.CloseHandle(pi.hThread)
            out.seek(0)
            err.seek(0)
            return subprocess.CompletedProcess(
                argv, code.value,
                out.read().decode("utf-8", "replace"), err.read().decode("utf-8", "replace"))

    def _developer_mode() -> bool:
        try:
            with winreg.OpenKey(
                    winreg.HKEY_LOCAL_MACHINE,
                    r"SOFTWARE\Microsoft\Windows\CurrentVersion\AppModelUnlock") as key:
                return winreg.QueryValueEx(key, "AllowDevelopmentWithoutDevLicense")[0] == 1
        except OSError:
            return False


def _links_tar() -> bytes:
    """root/real.txt and root/sub/link.txt -> ../real.txt."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
        info = tarfile.TarInfo("root/real.txt")
        info.size = 5
        tar.addfile(info, io.BytesIO(b"real\n"))
        link = tarfile.TarInfo("root/sub/link.txt")
        link.type = tarfile.SYMTYPE
        link.linkname = "../real.txt"
        tar.addfile(link)
    return buf.getvalue()


@unittest.skipUnless(sys.platform == "win32", "the symlink right is a Windows account's")
class TestAccountWithoutTheSymlinkRight(EnvyTestCase):
    def setUp(self):
        super().setUp()
        self.developer_mode = _developer_mode()

    def run_unprivileged(self, *args) -> EnvyRun:
        self._run_count += 1
        trace = self.work / f"trace-{self._run_count}.jsonl"
        env = test_config.get_test_env()
        env.pop("ENVY_TEST_NO_SYMLINKS", None)
        result = _run_unprivileged(
            [str(self.envy), "--cache-root", str(self.cache_root), f"--trace=file:{trace}",
             *(str(a) for a in args)],
            env, self.project_root)
        return EnvyRun(result, trace)

    def staged_manifest(self, identity: str, data: bytes) -> Path:
        archive = self.work / f"{identity}.tar"
        archive.write_bytes(data)
        spec = self.write_spec(
            f"{identity}.lua",
            f'IDENTITY = "{identity}"\n'
            f'FETCH = {{ source = "{self.lua_path(archive)}", '
            f'sha256 = "{hashlib.sha256(data).hexdigest()}" }}\n'
            "STAGE = { strip = 1 }\n",
        )
        return test_config.write_spec_manifest(self.work, [(identity, spec)])

    def test_the_harness_child_holds_no_symlink_right(self):
        """The harness itself: its child runs, and links only under Developer Mode."""
        result = _run_unprivileged(
            [sys.executable, "-c",
             "import os,sys; os.symlink('t', sys.argv[1])", str(self.work / "l")],
            test_config.get_test_env(), self.work)
        self.assertEqual(int(not self.developer_mode), result.returncode, result.stderr)

    def test_an_archive_link_is_refused_or_made_never_stubbed(self):
        identity = "local.unpriv_archive@v1"
        run = self.run_unprivileged("install", "--manifest",
                                    self.staged_manifest(identity, _links_tar()))
        pkg = [e / "pkg" for e in self.pkg_entries(identity)]
        if self.developer_mode:
            self.assertEqual(0, run.returncode, run.stderr)
            self.assertTrue((pkg[0] / "sub" / "link.txt").is_symlink())
            return
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn(f"{identity}: cannot create symbolic link sub/link.txt -> ../real.txt: "
                      "this Windows account may not create symbolic links", run.stderr)
        self.assertIn("Developer Mode", run.stderr)
        for entry in self.pkg_entries(identity):
            self.assertFalse((entry / "envy-complete").exists(), entry)
            self.assertEqual([], list((entry / "pkg").glob("*")), entry)

    @unittest.skipIf(shutil.which("git") is None, "git binary not available")
    def test_a_checkout_link_is_refused_or_made_never_written_as_a_file(self):
        repo = self.make_git_repo({"real.txt": "real\n"}, label="links")
        blob = test_config.run(["git", "hash-object", "-w", "--stdin"], input="../real.txt",
                               cwd=str(repo), capture_output=True, text=True)
        self.assertEqual(0, blob.returncode, blob.stderr)
        self.git("update-index", "--add", "--cacheinfo",
                 f"120000,{blob.stdout.strip()},sub/link.txt", cwd=repo)
        self.git("commit", "-m", "link", cwd=repo)
        sha = self.git("rev-parse", "HEAD", cwd=repo).stdout.strip()
        identity = "local.unpriv_git@v1"
        spec = self.write_spec(
            "unpriv_git.lua",
            f'IDENTITY = "{identity}"\n'
            f'FETCH = {{ source = "{self.lua_path(repo)}", ref = "{sha}" }}\n',
        )
        manifest = test_config.write_spec_manifest(self.work, [(identity, spec)])

        run = self.run_unprivileged("install", "--manifest", manifest)
        if self.developer_mode:
            self.assertEqual(0, run.returncode, run.stderr)
            pkg = self.pkg_entries(identity)[0] / "pkg"
            self.assertTrue((pkg / "links.git" / "sub" / "link.txt").is_symlink())
            return
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn(f"{identity}: cannot create symbolic link sub/link.txt: "
                      "this Windows account may not create symbolic links", run.stderr)
        for entry in self.pkg_entries(identity):
            self.assertFalse((entry / "envy-complete").exists(), entry)

    def test_a_link_free_payload_installs_all_the_same(self):
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
            info = tarfile.TarInfo("root/plain.txt")
            info.size = 6
            tar.addfile(info, io.BytesIO(b"plain\n"))
        identity = "local.unpriv_plain@v1"
        run = self.run_unprivileged("install", "--manifest",
                                    self.staged_manifest(identity, buf.getvalue()))
        self.assertEqual(0, run.returncode, run.stderr)
        pkg = self.pkg_entries(identity)[0] / "pkg"
        self.assertEqual("plain\n", (pkg / "plain.txt").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()

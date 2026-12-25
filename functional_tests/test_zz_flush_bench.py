"""TEMPORARY: prints what the flush before `envy-complete` costs on CI's disks."""

import ctypes
import os
import shutil
import statistics
import sys
import tarfile
import time
from concurrent.futures import ThreadPoolExecutor

from .env import EnvyTestCase


class TestFlushBench(EnvyTestCase):
    envy_watchdog_timeout = 240

    def report(self, text: str) -> None:
        sys.stderr.write(f"\nFLUSHBENCH {sys.platform} {text}\n")
        sys.stderr.flush()

    def test_install(self):
        for files, kb, packages in ((5, 4, 12), (2000, 30, 1)):
            payload = self.make_temp_dir("payload")
            for i in range(files):
                (payload / f"{i}").write_bytes(os.urandom(kb * 1024))
            entries = []
            for p in range(packages):
                spec = self.write_spec(f"p{p}.lua", f'''IDENTITY = "local.p{p}@v1"
FETCH = {{ source = "{self.lua_path(payload)}" }}
INSTALL = function(i, s, f, t, o) envy.copy(s, i) end
''')
                entries.append(f'{{ spec = "local.p{p}@v1", source = "{spec.name}" }}')
            manifest = self.write_manifest("PACKAGES = {" + ",".join(entries) + "}")
            for _ in range(3):
                start = time.monotonic()
                run = self.install(manifest)
                wall = time.monotonic() - start
                self.assertEqual(0, run.returncode, run.stderr)
                ms = [e.raw["duration_ms"] for e in run.events("cache_entry_flushed")]
                self.report(f"install {packages} x {files} files x {kb} KB: wall {wall:.2f} s, "
                            f"flush median {statistics.median(ms):.0f} max {max(ms)} ms")
                shutil.rmtree(self.cache_root)
                self.cache_root.mkdir()

    def test_does_extraction_keep_read_only(self):
        payload = self.work / "ro.txt"
        payload.write_text("x")
        payload.chmod(0o444)
        with tarfile.open(self.work / "ro.tar.gz", "w:gz") as tf:
            tf.add(payload, arcname="ro.txt")
            mode = tf.getmembers()[0].mode
        payload.chmod(0o644)
        run = self.run_envy("extract", self.work / "ro.tar.gz", self.work / "x")
        self.assertEqual(0, run.returncode, run.stderr)
        got = (self.work / "x" / "ro.txt").stat().st_mode
        self.report(f"extract: archived {mode:o}, extracted {got & 0o777:o}")

    def test_windows_strategies(self):
        if sys.platform != "win32":
            self.skipTest("Windows only")
        import msvcrt
        nt = ctypes.WinDLL("ntdll").NtFlushBuffersFileEx
        k32 = ctypes.WinDLL("kernel32").FlushFileBuffers
        nt.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong,
                       ctypes.c_void_p]
        nt.restype = ctypes.c_long
        k32.argtypes = [ctypes.c_void_p]

        def touch(how, path):
            fd = os.open(path, os.O_RDWR | os.O_BINARY)
            handle = msvcrt.get_osfhandle(fd)
            status = (ctypes.c_uint64 * 2)()
            if how == "full":
                assert k32(handle)
            elif how != "open only":
                rc = nt(handle, {"data only": 1, "no sync": 2}[how], None, 0, status)
                assert rc >= 0, hex(rc & 0xffffffff)
            os.close(fd)

        for files, kb, rounds in ((5, 4, 10), (1000, 30, 1)):
            for how in ("open only", "data only", "no sync", "full"):
                for threads in (4, 16):
                    took, last = [], []
                    for _ in range(rounds):
                        root = self.make_temp_dir("tree")
                        paths = [root / str(i) for i in range(files)]
                        for path in paths:
                            path.write_bytes(os.urandom(kb * 1024))
                        start = time.monotonic()
                        with ThreadPoolExecutor(threads) as pool:
                            list(pool.map(lambda p: touch(how, p), paths))
                        middle = time.monotonic()
                        touch("full", paths[0])
                        end = time.monotonic()
                        took.append((end - start) * 1000)
                        last.append((end - middle) * 1000)
                    self.report(f"{files} files x {kb} KB, {how} x {threads}: median "
                                f"{statistics.median(took):.0f} max {max(took):.0f} ms, of "
                                f"which the last flush {statistics.median(last):.0f}")

    def test_strategies(self):
        if sys.platform != "linux":
            self.skipTest("Linux only")
        libc = ctypes.CDLL(None, use_errno=True)

        def fsync(path):
            fd = os.open(path, os.O_RDONLY)
            os.fsync(fd)
            os.close(fd)

        def flush(how, root, paths):
            if how == "syncfs":
                fd = os.open(root, os.O_RDONLY)
                self.assertEqual(0, libc.syncfs(fd))
                os.close(fd)
                return
            with ThreadPoolExecutor(int(how)) as pool:
                list(pool.map(fsync, paths))

        for files, kb, rounds in ((5, 4, 20), (100, 30, 6), (2000, 30, 2)):
            for how in ("syncfs", "4", "16"):
                took = []
                for _ in range(rounds):
                    root = self.make_temp_dir("tree")
                    paths = [root / str(i) for i in range(files)]
                    for path in paths:
                        path.write_bytes(os.urandom(kb * 1024))
                    start = time.monotonic()
                    flush(how, root, paths)
                    took.append((time.monotonic() - start) * 1000)
                self.report(f"{files} files x {kb} KB, "
                            f"{how if how == 'syncfs' else 'fsync x ' + how}: "
                            f"median {statistics.median(took):.1f} max {max(took):.1f} ms")

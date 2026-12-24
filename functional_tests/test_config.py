"""Shared configuration for functional tests."""

import atexit
import errno
import functools
import os
import select
import shlex
import shutil
import signal
import socketserver
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

def rmtree(path: Path, sleep=time.sleep) -> None:
    """shutil.rmtree that clears the read-only bits it trips over; a missing path is fine.

    Windows on ARM64 keeps an x64 image -- a product shim -- mapped for a moment after it
    exits, as its emulator caches the translation; deleting it is denied until then.
    """

    def retry_writable(fn, failed, _exc):
        for p in (os.path.dirname(failed), failed):
            try:
                os.chmod(p, stat.S_IRWXU)
            except OSError:
                pass
        delays = (0.05, 0.1, 0.2, 0.4, 0.8, 1.6, 3.2) if sys.platform == "win32" else ()
        for delay in (*delays, None):
            try:
                fn(failed)
                return
            except FileNotFoundError:
                return
            except PermissionError:
                if delay is None:
                    raise
                sleep(delay)

    if os.path.lexists(path):
        shutil.rmtree(path, onexc=retry_writable)


_RUN_ROOT_PREFIX = "envy-ft-"


def _run_root_is_live(root: Path) -> bool:
    """Whether the run that made `root` may still be using it."""
    try:
        pid = int(root.name[len(_RUN_ROOT_PREFIX):].split("-", 1)[0])
    except ValueError:
        return True  # not a name this module wrote
    if pid == os.getpid():
        return True
    if sys.platform == "win32":  # no cheap liveness probe: os.kill would terminate it
        return time.time() - root.stat().st_mtime < 12 * 3600
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def _contain_temp() -> Path:
    """One temp root per run, for Python and every child: envy's own downloads (the
    launcher's, re-exec's) land there too. Removed at exit; a killed run's, next run."""
    for stale in Path(tempfile.gettempdir()).glob(f"{_RUN_ROOT_PREFIX}*"):
        if not _run_root_is_live(stale):
            rmtree(stale)
    root = Path(tempfile.mkdtemp(prefix=f"{_RUN_ROOT_PREFIX}{os.getpid()}-"))
    for var in ("TMPDIR", "TEMP", "TMP"):
        os.environ[var] = str(root)
    tempfile.tempdir = str(root)
    atexit.register(rmtree, root)
    return root


def _long_paths_enabled(winreg=None) -> bool:
    """Whether HKLM's LongPathsEnabled is 1; a missing or unreadable value is not."""
    if winreg is None:
        import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r"SYSTEM\CurrentControlSet\Control\FileSystem") as key:
            return winreg.QueryValueEx(key, "LongPathsEnabled")[0] == 1
    except OSError:
        return False


def _require_long_paths(platform: str = sys.platform, enabled=_long_paths_enabled) -> None:
    """Tests build trees past MAX_PATH (260), which Python creates and deletes only when
    Windows long paths are on. Stop before the first one fails, saying how to fix it."""
    if platform == "win32" and not enabled():
        sys.exit(
            "functional tests need Windows long paths (LongPathsEnabled is not 1).\n"
            "Enable them once from an elevated PowerShell, then rerun in a new terminal:\n"
            "  New-ItemProperty -Path HKLM:\\SYSTEM\\CurrentControlSet\\Control\\FileSystem "
            "-Name LongPathsEnabled -Value 1 -PropertyType DWORD -Force")


def _no_background_git() -> None:
    """Every git commit forks a detached `maintenance run --auto`; one still writing into a
    fixture's .git when the test deletes it fails the cleanup."""
    n = int(os.environ.get("GIT_CONFIG_COUNT", "0"))
    os.environ[f"GIT_CONFIG_KEY_{n}"] = "maintenance.auto"
    os.environ[f"GIT_CONFIG_VALUE_{n}"] = "false"
    os.environ["GIT_CONFIG_COUNT"] = str(n + 1)


_require_long_paths()
os.environ.pop("ENVY_CACHE_MODE_OVERRIDE", None)  # the developer's own, set for every project
RUN_TEMP_ROOT = _contain_temp()
_no_background_git()

# Subprocess text mode kwargs - use UTF-8 to avoid cp1252 decode errors on Windows
SUBPROCESS_TEXT_MODE = {"text": True, "encoding": "utf-8", "errors": "replace"}


def _is_envy_cmd(cmd) -> bool:
    """Return True if cmd invokes the built envy itself, not a copy or a launcher."""
    if not cmd:
        return False
    return Path(cmd if isinstance(cmd, str) else cmd[0]) == get_envy_executable()


def _wrap_cmd(cmd):
    """Prepend ENVY_TEST_WRAPPER to a command list if set (envy commands only)."""
    wrapper = os.environ.get("ENVY_TEST_WRAPPER")
    if wrapper and _is_envy_cmd(cmd):
        return shlex.split(wrapper) + list(cmd)
    return cmd


def floored_timeout(timeout: float, env=os.environ) -> float:
    """`timeout`, or ENVY_TEST_TIMEOUT where larger: how long to wait for what must happen."""
    try:
        return max(timeout, float(env.get("ENVY_TEST_TIMEOUT", "0")))
    except ValueError:
        return timeout


_TEXT_FILE_BUSY_DELAYS = (0.01, 0.02, 0.04, 0.08, 0.16, 0.32, 0.64)


def _outwait_text_file_busy(spawn, sleep=time.sleep):
    """`spawn()`, retried on ETXTBSY: a child a sibling thread forks while a test writes an
    executable holds its write fd until exec; Linux won't run it till then."""
    for delay in (*_TEXT_FILE_BUSY_DELAYS, None):
        try:
            return spawn()
        except OSError as e:
            if e.errno != errno.ETXTBSY or delay is None:
                raise
            sleep(delay)


def run(*args, **kwargs) -> subprocess.CompletedProcess[str]:
    """Wrapper for subprocess.run with UTF-8 encoding and optional command wrapping.

    A `timeout` is floored at ENVY_TEST_TIMEOUT: a budget sized for a fast host must not
    fail a slow runner (valgrind) whose watchdog would wait it out."""
    if kwargs.get("timeout") is not None:
        kwargs["timeout"] = floored_timeout(kwargs["timeout"])
    kwargs.setdefault("encoding", "utf-8")
    kwargs.setdefault("errors", "replace")
    if "text" not in kwargs and "encoding" in kwargs:
        kwargs["text"] = True
    args = list(args)
    if args and not kwargs.get("shell"):
        args[0] = _wrap_cmd(args[0])
    return _outwait_text_file_busy(lambda: subprocess.run(*args, **kwargs))


def after_sh(setup: str, cmd) -> list[str]:
    """`cmd` as run by a shell that first ran `setup`: its limits, traps and descriptors
    (POSIX). preexec_fn would run Python in a fork of the threaded runner."""
    return ["/bin/sh", "-c", f'{setup}; exec "$@"', "sh", *map(str, cmd)]


def serve_in_thread(server: socketserver.BaseServer) -> threading.Thread:
    """Run `server.serve_forever` on a started daemon thread and return the thread.

    shutdown() waits for the loop's next poll; at the 0.5s default, every stub server's
    teardown cost the suite half a second.
    """
    thread = threading.Thread(
        target=server.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True
    )
    thread.start()
    return thread


def describe_exit(result: subprocess.CompletedProcess) -> str:
    """Human-readable exit status: the signal name when killed, else the code."""
    rc = result.returncode
    if rc >= 0:
        return f"exit {rc}"
    try:
        return f"killed by {signal.Signals(-rc).name}"
    except ValueError:
        return f"killed by signal {-rc}"


def is_pwsh_runtime_crash(result: subprocess.CompletedProcess) -> bool:
    """True if pwsh's .NET runtime died instead of running the script to a verdict.

    pwsh intermittently dies on resource-constrained CI runners (observed on
    linux-arm64 under ASAN). Three CoreCLR failure modes seen:
    - death by signal, usually SIGSEGV, with no output whatsoever
    - "Unhandled exception ... The given assembly name was invalid" (SIGABRT)
    - a bare "Stack overflow." (SIGABRT)

    All are nondeterministic and unrelated to the behavior under test. The signal
    check is the one that generalizes: pwsh reports a script's verdict through its
    own exit code, so a genuine hook failure always terminates normally with a
    non-negative code. Death by signal therefore means the runtime went down
    without producing a verdict at all -- including the SIGSEGV case, which writes
    nothing to stderr and so is invisible to the text signatures below. A crash in
    a program the script invokes (envy, say) does not reach here: pwsh survives it
    and exits normally with a non-negative code.

    Retrying these cannot mask a real bug: a deterministic crash still fails once
    the retries are exhausted.
    """
    if result.returncode == 0:
        return False
    # POSIX-only arm: Windows reports no negative codes, so this never fires there.
    if result.returncode < 0:
        return True
    stderr = result.stderr or ""
    if "Unhandled exception" in stderr and (
        "FileLoadException" in stderr or "assembly" in stderr
    ):
        return True
    return "Stack overflow." in stderr


def run_pwsh(cmd, retries: int = 3, delay: float = 0.5, **kwargs):
    """Run a pwsh command, retrying .NET-runtime crashes.

    Each launch gets its own XDG_CACHE_HOME, where pwsh keeps its JIT startup profile.
    Concurrent launches sharing that file corrupt it, and every later launch then aborts
    with "The given assembly name was invalid" (PowerShell#26528); the suite's parallel
    pwsh tests did exactly that to the runner's ~/.cache/powershell, and to a developer's.

    See is_pwsh_runtime_crash; genuine failures are returned as-is. When every
    attempt hits the runtime-crash signature, pwsh itself is broken on this
    runner — that is environmental, not the behavior under test, so the test is
    skipped rather than failed. A real hook failure exits cleanly with the wrong
    output (never a managed-runtime abort), so it is never skipped here.

    The retry line reports the exit status, not just stderr: the SIGSEGV mode
    prints nothing, so a stderr-only message logged a blank reason.
    """
    base = kwargs.pop("env", None)
    last = ""
    for attempt in range(retries):
        with tempfile.TemporaryDirectory(prefix="pwsh-cache-") as cache:
            env = {**(os.environ if base is None else base), "XDG_CACHE_HOME": cache}
            result = run(cmd, env=env, **kwargs)
        if not is_pwsh_runtime_crash(result):
            return result
        detail = (result.stderr or "").strip()[:120]
        last = f"{describe_exit(result)}: {detail}".strip(": ")
        sys.stderr.write(
            f"pwsh runtime crash (attempt {attempt + 1}/{retries}), retrying: {last}\n"
        )
        time.sleep(delay)
    raise unittest.SkipTest(
        f"pwsh .NET runtime crashes on this runner ({retries}/{retries} attempts, "
        f"last: {last}); skipping pwsh-dependent test"
    )


def popen(*args, **kwargs) -> subprocess.Popen[str]:
    """Wrapper for subprocess.Popen with UTF-8 encoding and optional command wrapping."""
    kwargs.setdefault("encoding", "utf-8")
    kwargs.setdefault("errors", "replace")
    if "text" not in kwargs and "encoding" in kwargs:
        kwargs["text"] = True
    args = list(args)
    if args and not kwargs.get("shell"):
        args[0] = _wrap_cmd(args[0])
    return _outwait_text_file_busy(lambda: subprocess.Popen(*args, **kwargs))


# Popen can start a session but not hand it a terminal: a fresh, single-threaded
# interpreter claims the pty with TIOCSCTTY as session leader, then becomes `cmd`.
_CLAIM_TTY_AND_EXEC = (
    "import fcntl, os, sys, termios\n"
    "fcntl.ioctl(0, termios.TIOCSCTTY, 0)\n"
    "os.execvp(sys.argv[1], sys.argv[1:])\n"
)


def popen_on_controlling_tty(cmd, tty: int, **kwargs) -> subprocess.Popen:
    """`cmd`, wrapped like popen, in its own session with pty secondary `tty` as stdio and
    controlling terminal, as a shell runs it (POSIX). pty.fork would fork the runner."""
    return subprocess.Popen(
        [sys.executable, "-c", _CLAIM_TTY_AND_EXEC, *_wrap_cmd(list(cmd))],
        stdin=tty,
        stdout=tty,
        stderr=tty,
        start_new_session=True,
        **kwargs,
    )


def pty_spawn(argv, *, stdout: bool = False, controlling_tty: bool = False, **kwargs):
    """(process, primary, secondary): `argv` like popen, stderr (and stdout, or all stdio as
    its controlling tty) on a new pty. Ours stays open: macOS drops unread output at last close."""
    import pty

    primary, secondary = pty.openpty()
    try:
        proc = (
            popen_on_controlling_tty(argv, secondary, **kwargs)
            if controlling_tty
            else popen(
                argv,
                stdin=subprocess.DEVNULL,
                stdout=secondary if stdout else subprocess.DEVNULL,
                stderr=secondary,
                **kwargs,
            )
        )
    except BaseException:
        os.close(primary)
        os.close(secondary)
        raise
    return proc, primary, secondary


def pty_read(proc: subprocess.Popen, primary: int, timeout: float) -> bytes | None:
    """What `proc` paints within `timeout`: None if nothing yet, b"" once it has exited and
    every byte is read. Our open secondary means no EOF; the child's exit is it."""
    deadline = time.monotonic() + max(timeout, 0)
    while True:
        exited = proc.poll() is not None  # anything it wrote is buffered by now
        if not exited and time.monotonic() >= deadline:
            return None
        if select.select([primary], [], [], 0 if exited else 0.05)[0]:
            return os.read(primary, 65536)
        if exited:
            return b""


def pty_collect(proc, primary: int, secondary: int, timeout: float) -> tuple[int | None, bytes]:
    """(returncode, every byte painted) once the child exits; closes both ends. A child
    still running at `timeout` is killed and reported as None."""
    deadline = time.monotonic() + timeout
    chunks: list[bytes] = []
    try:
        while chunk := pty_read(proc, primary, deadline - time.monotonic()):
            chunks.append(chunk)
        if chunk is None:
            proc.kill()
            proc.wait()
            return None, b"".join(chunks)
        # Not returncode: the end of the output can beat the exit poll() reports.
        return proc.wait(), b"".join(chunks)
    finally:
        os.close(secondary)
        os.close(primary)


# This host's '@envy platforms' value, for tests indifferent to which OSs they serve.
HOST_PLATFORMS = "windows" if sys.platform == "win32" else "posix"

# Required manifest header: install refuses to stamp a bin dir without '@envy platforms'.
MANIFEST_HEADER = f'-- @envy bin "envy-bin"\n-- @envy platforms "{HOST_PLATFORMS}"\n'


def set_manifest_platforms(manifest: Path, platforms: str) -> None:
    """Replace the manifest's single '@envy platforms' line with `platforms`."""
    lines = manifest.read_text(encoding="utf-8").splitlines(keepends=True)
    hits = [i for i, l in enumerate(lines) if l.startswith("-- @envy platforms ")]
    assert len(hits) == 1, f"{manifest} declares platforms {len(hits)} times"
    lines[hits[0]] = f'-- @envy platforms "{platforms}"\n'
    manifest.write_text("".join(lines), encoding="utf-8")


def make_manifest(packages_content: str) -> str:
    """MANIFEST_HEADER, then `packages_content` (which should start 'PACKAGES = {')."""
    return MANIFEST_HEADER + packages_content


def spec_entry(identity, source, setup=None, options=None, needed_by=None) -> str:
    """Render one PACKAGES entry pointing at a local spec file.

    `options` is a Lua table literal (e.g. '{ version = "1.0" }'), matching what
    a manifest author would write.
    """
    fields = [f'spec = "{identity}"', f'source = "{Path(source).as_posix()}"']
    if setup:
        fields.append("setup = {" + ", ".join(f'"{s}"' for s in setup) + "}")
    if options:
        fields.append(f"options = {options}")
    if needed_by:
        fields.append(f'needed_by = "{needed_by}"')
    return "  { " + ", ".join(fields) + " },"


def write_spec_manifest(manifest_dir, entries) -> Path:
    """Write an envy.lua pulling in local spec files; returns its path.

    Each entry is either a rendered string from spec_entry() or an
    (identity, source) pair. This is the manifest-driven way to run specs
    through the engine via the public `envy install`, so tests need no
    test-only CLI surface.
    """
    lines = [e if isinstance(e, str) else spec_entry(*e) for e in entries]
    body = "PACKAGES = {\n" + "\n".join(lines) + "\n}\n"
    path = Path(manifest_dir) / "envy.lua"
    path.write_text(make_manifest(body), encoding="utf-8")
    return path


def parse_export_line(line):
    """Parse an export output line '<hash>  <path>' -> (hash, Path)."""
    parts = line.strip().split("  ", 1)
    if len(parts) != 2:
        raise ValueError(f"Expected '<hash>  <path>', got: {line}")
    return parts[0], Path(parts[1])


_cached_executable: dict[str, Path] = {}


def _get_executable(name: str, label: str) -> Path:
    if cached := _cached_executable.get(name):
        return cached

    root = Path(__file__).parent.parent / "out" / "build"
    exe = root / (f"{name}.exe" if sys.platform == "win32" else name)

    if not exe.exists():
        raise RuntimeError(
            f"{label} not found at {exe}. "
            "Build with: ./build.sh (or ./build.bat on Windows)"
        )

    if sys.platform != "win32" and not os.access(exe, os.X_OK):
        raise RuntimeError(f"{label} at {exe} is not executable")

    _cached_executable[name] = exe
    return exe


def sanitizer() -> str:
    """The sanitizer envy carries (asan, ubsan, tsan), as the build's owner declares it
    in ENVY_TEST_SANITIZER -- CI sets it per shard. Empty if none."""
    return os.environ.get("ENVY_TEST_SANITIZER", "")


def get_envy_executable() -> Path:
    """Path to the built envy: the shipped artifact, instrumented on a sanitizer build."""
    return _get_executable("envy", "envy binary")


def product_shim() -> Path:
    """The Windows product shim the built envy embeds: x64 MSVC builds it, any other
    toolchain copies src/resources/product_shim.exe, both beside envy."""
    return get_envy_executable().parent / "product_shim.exe"


def get_test_env() -> dict[str, str]:
    """Get environment variables for running tests."""
    env = os.environ.copy()

    # Sanitizers not supported on Windows
    if sys.platform == "win32":
        return env

    root = Path(__file__).parent.parent

    # Point sanitizers to suppression files
    tsan_supp = root / "tsan.supp"
    if tsan_supp.exists():
        env.setdefault("TSAN_OPTIONS", f"suppressions={tsan_supp}")

    asan_supp = root / "asan.supp"
    if asan_supp.exists():
        env.setdefault("ASAN_OPTIONS", f"suppressions={asan_supp}")

    return env


# Cache-root sandboxing: redirect the platform default, or self-deploy writes the
# developer's real cache. Four modules grew their own copy; one now, so a new tier lands once.


def sandbox_home_env(home: Path, base: dict[str, str] | None = None) -> dict[str, str]:
    """`base` (default get_test_env()) with every default-cache variable under `home`.

    Drops ENVY_CACHE_ROOT: an override short-circuits the very tiers a sandbox exists to
    make observable. Creates `home`, since a caller that forgot left the resolution
    pointing at a directory that never appeared.
    """
    env = dict(base if base is not None else get_test_env())
    env.pop("ENVY_CACHE_ROOT", None)
    home.mkdir(parents=True, exist_ok=True)
    env["HOME"] = str(home)
    env["USERPROFILE"] = str(home)
    env["XDG_CACHE_HOME"] = str(home / "cache")
    env["LOCALAPPDATA"] = str(home / "AppData" / "Local")
    return env


def sandbox_user_wide_root(env: dict[str, str]) -> Path:
    """The user-wide cache root a sandbox_home_env() environment resolves to.

    Computed, not approximated, and per platform_posix.cpp/platform_win.cpp: a sandbox
    necessarily puts HOME inside the test tree, so "not under the test directory" is not
    the assertion available -- the exact path is, and only it holds on all three platforms.
    """
    if sys.platform == "win32":
        return Path(env["LOCALAPPDATA"]) / "envy"
    if sys.platform == "darwin":
        return Path(env["HOME"]) / "Library" / "Caches" / "envy"
    return Path(env["XDG_CACHE_HOME"]) / "envy"


def lock_exclusive(path: Path) -> int:
    """Take the fcntl lock envy takes on `path`, as another envy would; returns the fd.

    Closing the fd releases it. POSIX only: Windows envy locks with LockFileEx.
    """
    import fcntl

    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o666)
    fcntl.lockf(fd, fcntl.LOCK_EX)
    return fd


def seed_cached_envy(cache_root: Path, version: str) -> Path:
    """Put an envy binary at <cache_root>/envy/<version>/, as self-deploy would.

    The launchers and reexec look here before downloading, so this is how a test says
    "the user already has this version" without running a download to create it.
    """
    version_dir = cache_root / "envy" / version
    version_dir.mkdir(parents=True, exist_ok=True)
    binary = version_dir / ("envy.exe" if sys.platform == "win32" else "envy")
    # Copy beside it, then rename over it: writing in place fails with ETXTBSY while an
    # envy that just ran from this path is still being torn down (slow under TSan).
    staged = binary.with_name(binary.name + ".seed")
    shutil.copy2(get_envy_executable(), staged)
    if sys.platform != "win32":
        staged.chmod(staged.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    os.replace(staged, binary)
    return binary


@functools.cache  # the binary can't change mid-run
def get_envy_version() -> str:
    """The version baked into the built envy."""
    result = run(
        [str(get_envy_executable()), "version"],
        capture_output=True,
        text=True,
        timeout=10,
    )
    for line in result.stderr.splitlines():
        if line.startswith("envy version "):
            return line.split()[2]
    raise RuntimeError("Could not parse envy version from: " + result.stderr)

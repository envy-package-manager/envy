"""Functional tests for version re-exec (trampoline).

Tests the behavior where a globally-installed envy detects a version mismatch
against the manifest's @envy version, downloads the correct version to a temp
directory, installs it into the cache, deletes the download and re-execs the
cache copy -- which every later run then takes from the fast path.

Uses file:// mirror to avoid needing an HTTP server. The built envy itself is
packaged into a tar.gz/zip archive that the re-exec download code fetches via
libcurl's file:// support.
"""

from __future__ import annotations

import hashlib
import os
import platform as plat
import shutil
import stat
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .trace_parser import TraceParser

_OS_NAME = (
    "windows"
    if sys.platform == "win32"
    else "darwin"
    if sys.platform == "darwin"
    else "linux"
)
_ARCH = plat.machine().lower()
if _ARCH in ("aarch64", "arm64"):
    _ARCH = "arm64"
elif _ARCH == "amd64":
    _ARCH = "x86_64"
_EXT = ".zip" if sys.platform == "win32" else ".tar.gz"
_BINARY_NAME = "envy.exe" if sys.platform == "win32" else "envy"


def _create_envy_archive(archive_path: Path, envy_binary: Path) -> None:
    """Create a tar.gz (POSIX) or zip (Windows) archive containing the envy binary."""
    if sys.platform == "win32":
        with zipfile.ZipFile(archive_path, "w") as zf:
            zf.write(envy_binary, "envy.exe")
    else:
        with tarfile.open(archive_path, "w:gz") as tar:
            tar.add(envy_binary, arcname="envy")


def _create_empty_archive(archive_path: Path) -> None:
    """Create a valid archive that does NOT contain an envy binary."""
    if sys.platform == "win32":
        with zipfile.ZipFile(archive_path, "w") as zf:
            zf.writestr("not-envy.txt", "this is not the binary you are looking for")
    else:
        import io

        with tarfile.open(archive_path, "w:gz") as tar:
            data = b"this is not the binary you are looking for"
            info = tarfile.TarInfo(name="not-envy.txt")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))


class _ReexecTestBase(EnvyTestCase):
    """Shared setup for reexec tests."""

    def setUp(self) -> None:
        self._temp_dir = self.make_temp_dir("_temp_dir").resolve()
        self._envy = test_config.get_envy_executable()

        self._project = self._temp_dir / "project"
        self._project.mkdir()

        self._cache_dir = self._temp_dir / "cache"
        self._cache_dir.mkdir()

        self._releases_dir = self._temp_dir / "releases"
        self._releases_dir.mkdir()

    def tearDown(self) -> None:
        if hasattr(self, "_temp_dir") and self._temp_dir.exists():
            shutil.rmtree(self._temp_dir, ignore_errors=True)

    def _setup_reexec_project(
        self,
        version: str = "1.2.3",
        *,
        mirror: str | None = None,
        sums: str | None = None,
        pin: str | None = None,
        binary: Path | None = None,
    ) -> str:
        """Create a project with version requirement and file:// mirror.

        sums controls what the mirror publishes at v<version>/SHA256SUMS: "good" writes the
        real digest, "wrong" writes a digest that no archive matches, "absent" omits the
        file. pin overrides the manifest's `@envy sha256sums` value; when sums is not
        "absent" and pin is None, the manifest pins whatever was published. Returns the
        published sums file's own hash.
        """
        release_dir = self._releases_dir / f"v{version}"
        release_dir.mkdir(parents=True, exist_ok=True)

        archive_name = f"envy-{_OS_NAME}-{_ARCH}{_EXT}"
        _create_envy_archive(release_dir / archive_name, binary or self._envy)

        published_pin = ""
        if sums is not None and sums != "absent":
            # Hash the archive on disk: the tar.gz header carries an mtime, so rebuilding it
            # would produce different bytes than the ones actually served.
            digest = (
                "f" * 64
                if sums == "wrong"
                else hashlib.sha256((release_dir / archive_name).read_bytes()).hexdigest()
            )
            body = f"{digest}  {archive_name}\n".encode()
            (release_dir / "SHA256SUMS").write_bytes(body)
            published_pin = hashlib.sha256(body).hexdigest()

        mirror_url = mirror or f"file://{self._releases_dir}"
        manifest = f'-- @envy version "{version}"\n'
        manifest += f'-- @envy mirror "{mirror_url}"\n'
        if pin is not None:
            manifest += f'-- @envy sha256sums "{pin}"\n'
        elif sums is not None:
            manifest += f'-- @envy sha256sums "{published_pin or "a" * 64}"\n'
        manifest += f'-- @envy bin "tools"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
        manifest += "PACKAGES = {}\n"
        (self._project / "envy.lua").write_text(manifest)

        (self._project / "tools").mkdir(exist_ok=True)
        return published_pin

    def _get_env(self, **overrides: str) -> dict[str, str]:
        env = test_config.get_test_env()
        env["ENVY_CACHE_ROOT"] = str(self._cache_dir)
        # Start clean: remove all reexec-related env vars
        for key in (
            "ENVY_REEXEC",
            "ENVY_NO_REEXEC",
            "ENVY_TEST_SELF_VERSION",
            "ENVY_MIRROR",
        ):
            env.pop(key, None)
        env.update(overrides)
        return env

    def _mode_override_env(self, mode: str) -> dict[str, str]:
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9", ENVY_CACHE_MODE_OVERRIDE=mode)
        return test_config.sandbox_home_env(self._temp_dir / "home", env)

    def _run_envy(self, args: list[str | Path], **kwargs):
        return test_config.run(
            [str(self._envy), *(str(a) for a in args)],
            capture_output=True,
            text=True,
            timeout=30,
            **kwargs,
        )

    def _cached_binary_path(self, version: str = "1.2.3") -> Path:
        return self._cache_dir / "envy" / version / _BINARY_NAME


class TestReexecDecision(_ReexecTestBase):
    """Tests for when re-exec should and should not trigger."""

    def test_no_envy_version_in_manifest_skips_reexec(self) -> None:
        """Manifest without @envy version should never trigger re-exec."""
        (self._project / "envy.lua").write_text(test_config.MANIFEST_HEADER + "PACKAGES = {}\n")
        (self._project / "tools").mkdir(exist_ok=True)

        # Even with a fake version mismatch, no re-exec should happen
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_dev_build_skips_reexec(self) -> None:
        """Dev builds (0.0.0) should never re-exec, even with version mismatch."""
        self._setup_reexec_project("1.2.3")
        # Don't set ENVY_TEST_SELF_VERSION — a dev build is version 0.0.0
        env = self._get_env()
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse(
            self._cached_binary_path("1.2.3").exists(),
            "Dev build (0.0.0) should never download/re-exec",
        )

    def test_version_match_skips_reexec(self) -> None:
        """When self version equals manifest version, no re-exec."""
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="1.2.3")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse(
            self._cached_binary_path("1.2.3").exists(),
            "Cached binary should not exist when versions match",
        )

    # The pinned envy refuses a typo like `cache-locl` (it used to mean the shared cache, rc
    # 0); any other envy warns, as the key may postdate it (#448).

    def _typo_project(self, pin: str | None) -> None:
        header = f'-- @envy version "{pin}"\n' if pin else ""
        (self._project / "tools").mkdir(exist_ok=True)
        (self._project / "envy.lua").write_text(
            header + '-- @envy bin "tools"\n-- @envy cache-locl "out/.envy"\n'
            f'-- @envy platforms "{test_config.HOST_PLATFORMS}"\nPACKAGES = {{}}\n'
        )

    def test_the_pinned_envy_refuses_an_unknown_directive(self) -> None:
        self._typo_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="1.2.3")
        # `cache` reads no manifest under an override, which _get_env sets.
        sandbox = test_config.sandbox_home_env(self._project / "home", env)
        for args, run_env in ((["install"], env), (["cache", "--root"], sandbox)):
            with self.subTest(args=args):
                result = self._run_envy(args, cwd=self._project, env=run_env)
                self.assertNotEqual(0, result.returncode, f"stdout: {result.stdout}")
                self.assertIn("unknown '@envy' directive 'cache-locl'", result.stderr)

    def test_any_other_envy_warns_about_an_unknown_directive(self) -> None:
        # 0.0.0 named, not assumed: CI's ubsan build is stamped 0.6.0.
        for pin, self_version, extra in ((None, "1.2.3", {}), ("0.0.0", "0.0.0", {}),
                                         ("1.2.4", "1.2.3", {"ENVY_NO_REEXEC": "1"})):
            with self.subTest(pin=pin, self_version=self_version):
                self._typo_project(pin)
                env = self._get_env(ENVY_TEST_SELF_VERSION=self_version, **extra)
                result = self._run_envy(["install"], cwd=self._project, env=env)
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertIn("unknown '@envy' directive 'cache-locl'", result.stderr)

    def test_no_reexec_env_suppresses(self) -> None:
        """ENVY_NO_REEXEC=1 should prevent re-exec even on version mismatch."""
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9", ENVY_NO_REEXEC="1")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse(
            self._cached_binary_path("1.2.3").exists(),
            "ENVY_NO_REEXEC should suppress download/re-exec",
        )


class TestReexecDownload(_ReexecTestBase):
    """Tests for the download + re-exec chain."""

    envy_watchdog_timeout = 30  # macOS vets each new program it starts, one at a time

    def test_version_mismatch_downloads_and_reexecs(self) -> None:
        """Full chain: mismatch → download → extract → re-exec → child succeeds.

        Exit code 0 proves re-exec worked: if re-exec failed, the version
        mismatch would produce a non-zero exit code.
        """
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_only_the_child_writes_the_trace_file(self) -> None:
        """One writer per trace stream, whatever exec means on this platform.

        Windows' exec is a spawn that waits, so this process kept the file open across it:
        the child truncated and rewrote it from zero while the parent's handle still sat at
        its own offset, and the parent's queued records then landed over the child's -- or
        past its EOF, behind a NUL-filled hole no parser can read. Both tiers exec, and
        only the cached one is prompt enough to lose the race every time.
        """
        for tier in ("cached", "downloaded"):
            with self.subTest(tier=tier):
                shutil.rmtree(self._cache_dir, ignore_errors=True)
                self._cache_dir.mkdir()
                self._setup_reexec_project("1.2.3")
                if tier == "cached":
                    test_config.seed_cached_envy(self._cache_dir, "1.2.3")

                trace = self._temp_dir / f"{tier}.jsonl"
                result = self._run_envy(
                    [f"--trace=file:{trace}", "install"],
                    cwd=self._project,
                    env=self._get_env(ENVY_TEST_SELF_VERSION="9.9.9"),
                )
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

                events = TraceParser(trace).parse()  # raises on a torn or padded line
                starts = [e for e in events if e.event == "trace_start"]
                self.assertEqual(1, len(starts), "two processes wrote the trace file")
                # A record older than the header is one this process wrote before the
                # child opened the file, landed at a stale offset over the child's own.
                self.assertEqual(
                    [],
                    [e.event for e in events if e.ts < starts[0].ts],
                    "parent records survive in the child's stream",
                )

    def test_cached_binary_reused_no_redownload(self) -> None:
        """Pre-populated cache should be used without downloading again."""
        self._setup_reexec_project("1.2.3")
        test_config.seed_cached_envy(self._cache_dir, "1.2.3")

        # Delete the release archive so download would fail if attempted
        shutil.rmtree(self._releases_dir)

        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_an_unusable_cached_binary_falls_through_to_the_download(self) -> None:
        """`exists()` is too weak for a path about to be handed to exec.

        A directory, a file truncated to zero and one without its exec bit all satisfy it,
        types beside them or not; exec then fails where the download would have worked.
        """
        variants = [("directory", False), ("empty-executable", True)]
        if sys.platform != "win32":
            variants.append(("not-executable", True))
        for label, types in variants:
            with self.subTest(unusable=label, types=types):
                shutil.rmtree(self._cache_dir, ignore_errors=True)
                self._setup_reexec_project("1.2.3")

                cached = self._cached_binary_path("1.2.3")
                cached.parent.mkdir(parents=True, exist_ok=True)
                if label == "directory":
                    cached.mkdir()
                elif label == "empty-executable":
                    cached.write_bytes(b"")
                    if sys.platform != "win32":
                        cached.chmod(cached.stat().st_mode | stat.S_IXUSR)
                else:
                    shutil.copy2(self._envy, cached)
                    cached.chmod(0o644)
                if types:
                    (cached.parent / "envy.lua").write_bytes(b"")

                env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
                result = self._run_envy(["install"], cwd=self._project, env=env)
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")


class TestReexecDownloadCleanup(_ReexecTestBase):
    """A download installs itself before it runs; its temp dir never outlives the run."""

    def _tmp_env(self) -> tuple[Path, dict[str, str]]:
        tmp = self.make_temp_dir("tmp")
        tmp_vars = dict.fromkeys(("TMPDIR", "TEMP", "TMP"), str(tmp))
        return tmp, self._get_env(ENVY_TEST_SELF_VERSION="9.9.9", **tmp_vars)

    def _self_installing_stand_in(self) -> Path:
        """Asked to self-deploy, installs itself as 1.2.3 under the --cache-root its pass
        names (and nowhere else); otherwise names the path it ran from."""
        stand_in = self.make_temp_dir("stand-in") / _BINARY_NAME
        stand_in.write_text(
            "#!/bin/sh\n"
            'case "$*" in *"cache --self-deploy"*) ;; *) echo "RAN-FROM $0" >&2; exit ;; esac\n'
            'self="$0"; cr=""\n'
            'while [ $# -gt 0 ]; do case "$1" in --cache-root) cr="$2"; shift ;; esac; shift; done\n'
            '[ -n "$cr" ] || exit 2\n'
            'mkdir -p "$cr/envy/1.2.3" && cp "$self" "$cr/envy/1.2.3/envy" &&\n'
            '  : > "$cr/envy/1.2.3/envy.lua"\n'
        )
        stand_in.chmod(0o755)
        return stand_in

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_the_download_installs_itself_and_the_cache_copy_runs(self) -> None:
        self._setup_reexec_project("1.2.3", binary=self._self_installing_stand_in())
        tmp, env = self._tmp_env()

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(f"RAN-FROM {self._cached_binary_path('1.2.3')}", result.stderr)
        self.assertEqual([], list(tmp.iterdir()))

        shutil.rmtree(self._releases_dir)  # the next run must not need the mirror
        again = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, again.returncode, f"stderr: {again.stderr}")

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_a_local_project_installs_the_download_into_its_own_tree(self) -> None:
        self._setup_reexec_project("1.2.3", binary=self._self_installing_stand_in())
        manifest = self._project / "envy.lua"
        manifest.write_text('-- @envy cache-local "local-cache"\n' + manifest.read_text())
        tmp, env = self._tmp_env()
        env = test_config.sandbox_home_env(self._temp_dir / "home", env)

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        local = self._project / "local-cache" / "envy" / "1.2.3" / _BINARY_NAME
        self.assertIn(f"RAN-FROM {local}", result.stderr)
        self.assertEqual([], list(tmp.iterdir()))

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_a_mode_override_decides_where_the_download_installs(self) -> None:
        self._setup_reexec_project("1.2.3", binary=self._self_installing_stand_in())
        manifest = self._project / "envy.lua"
        plain = manifest.read_text()
        for mode, header in (("shared", '-- @envy cache-local "out/.envy"\n'), ("local", "")):
            with self.subTest(mode=mode):
                manifest.write_text(header + plain)
                env = self._mode_override_env(mode)
                tree = (test_config.sandbox_user_wide_root(env) if mode == "shared"
                        else self._project / ".envy" / "cache")

                result = self._run_envy(["install"], cwd=self._project, env=env)

                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                installed = tree / "envy" / "1.2.3" / _BINARY_NAME
                self.assertIn(f"RAN-FROM {installed}", result.stderr)
                self.assertFalse((self._project / "out").exists())
                shutil.rmtree(self._temp_dir / "home")  # else `local` borrows its copy

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_init_into_a_new_directory_installs_the_download(self) -> None:
        """The target does not exist yet, so it cannot anchor the pass."""
        release_dir = self._releases_dir / "v1.2.3"
        release_dir.mkdir(parents=True)
        _create_envy_archive(
            release_dir / f"envy-{_OS_NAME}-{_ARCH}{_EXT}", self._self_installing_stand_in()
        )
        tmp, env = self._tmp_env()
        env["ENVY_MIRROR"] = f"file://{self._releases_dir}"
        target = self._temp_dir / "fresh"

        result = self._run_envy(
            ["init", target, target / "tools", "--envy-version", "1.2.3",
             "--platform", test_config.HOST_PLATFORMS],
            env=env,
        )

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(f"RAN-FROM {self._cached_binary_path('1.2.3')}", result.stderr)
        self.assertEqual([], list(tmp.iterdir()))

    def test_a_download_that_cannot_land_runs_and_keeps_only_itself(self) -> None:
        """This build installs itself as its own version, never as the pinned 1.2.3."""
        for sums in (None, "good"):
            with self.subTest(sums=sums):
                self._setup_reexec_project("1.2.3", sums=sums)
                tmp, env = self._tmp_env()

                result = self._run_envy(["install"], cwd=self._project, env=env)

                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                (download,) = tmp.iterdir()
                self.assertEqual([_BINARY_NAME], [p.name for p in download.iterdir()])
                self.assertFalse(self._cached_binary_path("1.2.3").exists())

    # Valgrind forks where posix_spawn vforks, so the failed child runs valgrind's whole exit
    # (a leak check of envy's heap) past the timeout; the next test covers exec failure.
    @unittest.skipIf(os.environ.get("ENVY_TEST_WRAPPER"), "slow failed spawns under valgrind")
    def test_a_garbage_download_fails_cleanly_and_caches_nothing(self) -> None:
        garbage = self.make_temp_dir("garbage") / _BINARY_NAME
        garbage.write_bytes(b"\0not an executable\0" * 64)
        garbage.chmod(0o755)
        self._setup_reexec_project("1.2.3", binary=garbage)

        tmp, env = self._tmp_env()

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(1, result.returncode, f"stderr: {result.stderr}")  # not an abort
        self.assertFalse(self._cached_binary_path("1.2.3").exists())
        self.assertEqual([], list(tmp.iterdir()), "a download that cannot run stays behind")

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_a_download_whose_exec_fails_is_removed(self) -> None:
        """Some libcs report a failed spawn only as exit 127, so the exec cleans up too."""
        stand_in = self.make_temp_dir("stand-in") / _BINARY_NAME
        stand_in.write_text('#!/bin/sh\nprintf "\\0garbage" > "$0"\nexit 127\n')
        stand_in.chmod(0o755)
        self._setup_reexec_project("1.2.3", binary=stand_in)
        tmp, env = self._tmp_env()

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(1, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual([], list(tmp.iterdir()))

    def test_a_failed_download_leaves_no_temp(self) -> None:
        for label in ("tampered", "unpublished"):
            with self.subTest(label=label):
                self._setup_reexec_project("1.2.3", sums="wrong" if label == "tampered" else None)
                if label == "unpublished":
                    shutil.rmtree(self._releases_dir / "v1.2.3")
                tmp, env = self._tmp_env()

                result = self._run_envy(["install"], cwd=self._project, env=env)

                self.assertNotEqual(0, result.returncode)
                self.assertEqual([], list(tmp.iterdir()))


class TestReexecAttestation(_ReexecTestBase):
    """`@envy sha256sums` must gate the re-exec download, not just the bootstrap script.

    Re-exec is the other way a project acquires an envy binary, so leaving it unattested
    would let a hostile mirror win simply by being reached through a binary that is already
    installed rather than through the shell script.
    """

    def test_attested_download_reexecs(self) -> None:
        self._setup_reexec_project("1.2.3", sums="good")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_tampered_archive_aborts_before_extract(self) -> None:
        """SHA256SUMS names a digest the archive does not have."""
        self._setup_reexec_project("1.2.3", sums="wrong")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertNotEqual(0, result.returncode)
        self.assertIn("attestation", result.stderr.lower())
        # Nothing may reach the cache: a re-exec'd binary self-deploys, so an unattested
        # archive that got as far as extract would install itself for every later run.
        self.assertFalse(self._cached_binary_path("1.2.3").exists())

    def test_sums_file_not_matching_the_pin_aborts(self) -> None:
        """Mirror rewrote both archive and SHA256SUMS; only the manifest pin catches it."""
        self._setup_reexec_project("1.2.3", sums="good", pin="b" * 64)
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertNotEqual(0, result.returncode)
        self.assertIn("sha256sums", result.stderr.lower())
        self.assertFalse(self._cached_binary_path("1.2.3").exists())

    def test_missing_sums_file_aborts_when_pinned(self) -> None:
        self._setup_reexec_project("1.2.3", sums="absent", pin="c" * 64)
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertNotEqual(0, result.returncode)
        self.assertIn("SHA256SUMS", result.stderr)
        self.assertFalse(self._cached_binary_path("1.2.3").exists())

    def test_unpinned_manifest_never_fetches_sums(self) -> None:
        """Opt-in: no pin means no extra request, so old mirrors keep working."""
        self._setup_reexec_project("1.2.3")  # no sums published, no pin
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")


@unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
class TestReexecProductRun(_ReexecTestBase):
    """A wrapper whose envy re-execs: the tool runs from the pinned envy."""

    def _publish_stand_in(self) -> None:
        """The pinned "envy": marks stderr, then runs this build. The marker proves the
        re-exec, not log text an exec may drop."""
        stand_in = self._temp_dir / "stand-in" / _BINARY_NAME
        stand_in.parent.mkdir()
        stand_in.write_text(f'#!/bin/sh\necho REEXEC-MARKER >&2\nexec "{self._envy}" "$@"\n')
        stand_in.chmod(stand_in.stat().st_mode | stat.S_IXUSR)
        self._setup_reexec_project("1.2.3", binary=stand_in)

    def test_run_activate_reexecs_even_when_the_activation_is_current(self) -> None:
        """Reusing the caller's activation must not skip the version pin."""
        self._publish_stand_in()
        env = self._get_env(
            ENVY_TEST_SELF_VERSION="9.9.9",
            ENVY_ACTIVATE_SCHEMA="1",
            ENVY_ACTIVATE_VARS="X",
            ENVY_ACTIVATE_ROOT=str(self._project.resolve()),
            ENVY_ACTIVATE_GEN="0",  # no genfile yet reads as "0": current
        )
        result = self._run_envy(["run", "--activate", "sh", "-c", "echo RAN"],
                                cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("REEXEC-MARKER", result.stderr)
        self.assertEqual("RAN", result.stdout.strip())

    def test_bare_state_clean_reexecs(self) -> None:
        """Bare `state clean` reads only the header, and the header pins the envy."""
        self._publish_stand_in()
        (self._project / ".envy" / "state" / "acme.gone").mkdir(parents=True)
        result = self._run_envy(["state", "clean"], cwd=self._project,
                                env=self._get_env(ENVY_TEST_SELF_VERSION="9.9.9"))
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("REEXEC-MARKER", result.stderr)
        self.assertFalse((self._project / ".envy" / "state").exists())

    def test_the_tool_keeps_stdout_across_the_reexec(self) -> None:
        """--run points stdout at stderr while it works; it must come back first."""
        self._publish_stand_in()

        payload = self._temp_dir / "tool.sh"
        payload.write_text("#!/bin/sh\necho TOOL-STDOUT\n")
        payload.chmod(payload.stat().st_mode | stat.S_IXUSR)
        (self._project / "tool.lua").write_text(
            'IDENTITY = "local.tool@r1"\nUSER_MANAGED = true\n'
            f'PRODUCTS = {{ tool = "{payload.as_posix()}" }}\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n"
        )
        manifest = self._project / "envy.lua"
        manifest.write_text(manifest.read_text().replace(
            "PACKAGES = {}",
            'PACKAGES = { { spec = "local.tool@r1", source = "tool.lua" } }'))

        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["bin", "tool"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("REEXEC-MARKER", result.stderr)
        self.assertEqual("TOOL-STDOUT", result.stdout.strip())


    def test_a_printed_value_keeps_stdout_across_the_reexec(self) -> None:
        """product, package and export hold stdout at stderr too, until the pinned envy."""
        self._publish_stand_in()
        (self._project / "tool.lua").write_text(
            'IDENTITY = "local.tool@r1"\nEXPORTABLE = true\n'
            'PRODUCTS = { tool = "payload" }\nFETCH = function() end\n'
            "INSTALL = function(install_dir)\n"
            '  io.open(install_dir .. "/payload", "w"):close() end\n'
        )
        manifest = self._project / "envy.lua"
        manifest.write_text(manifest.read_text().replace(
            "PACKAGES = {}",
            'PACKAGES = { { spec = "local.tool@r1", source = "tool.lua" } }'))
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        for args in (["product", "tool"], ["package", "local.tool"],
                     ["export", "-o", str(self._temp_dir / "out")]):
            with self.subTest(args=args):
                result = self._run_envy(args, cwd=self._project, env=env)
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual(1, len(result.stdout.splitlines()), result.stdout)
                self.assertIn("local.tool@r1", result.stdout)


class TestReexecErrors(_ReexecTestBase):
    """Tests for error conditions."""

    def test_download_failure_produces_error_with_version(self) -> None:
        """Bad mirror URL should produce a clear error mentioning the version."""
        manifest = '-- @envy version "1.2.3"\n'
        manifest += '-- @envy mirror "file:///nonexistent/path"\n'
        manifest += f'-- @envy bin "tools"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
        manifest += "PACKAGES = {}\n"
        (self._project / "envy.lua").write_text(manifest)
        (self._project / "tools").mkdir(exist_ok=True)

        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertNotEqual(0, result.returncode)
        self.assertIn("1.2.3", result.stderr)

    def test_archive_missing_binary_produces_error(self) -> None:
        """Archive that extracts but doesn't contain 'envy' binary should error."""
        version = "4.5.6"
        release_dir = self._releases_dir / f"v{version}"
        release_dir.mkdir(parents=True)

        archive_name = f"envy-{_OS_NAME}-{_ARCH}{_EXT}"
        _create_empty_archive(release_dir / archive_name)

        manifest = f'-- @envy version "{version}"\n'
        manifest += f'-- @envy mirror "file://{self._releases_dir}"\n'
        manifest += f'-- @envy bin "tools"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
        manifest += "PACKAGES = {}\n"
        (self._project / "envy.lua").write_text(manifest)
        (self._project / "tools").mkdir(exist_ok=True)

        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertNotEqual(0, result.returncode)
        self.assertIn("archive did not contain expected binary", result.stderr)


class TestReexecMirrorPriority(_ReexecTestBase):
    """Tests for mirror resolution priority: ENVY_MIRROR env > meta.mirror > default."""

    @unittest.skipIf(sys.platform == "win32", "cmd has no empty-but-set variable")
    def test_an_empty_envy_mirror_is_unset(self) -> None:
        """An empty ENVY_MIRROR was the mirror itself: re-exec fetched `/v1.2.3/...`."""
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9", ENVY_MIRROR="")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_a_trailing_slash_on_the_mirror_is_dropped(self) -> None:
        """`releases//v1.2.3` is a distinct, missing S3 key; the launchers strip it too."""
        requests: list[str] = []  # under a prefix: http.server collapses a leading `//`
        base = self.serve_directory(self._releases_dir.parent, requests)
        self._setup_reexec_project("1.2.3", mirror=f"{base}/{self._releases_dir.name}/")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertTrue(requests, "nothing was downloaded")
        self.assertEqual([], [r for r in requests if "//" in r])

    def test_envy_mirror_env_overrides_manifest_mirror(self) -> None:
        """ENVY_MIRROR env var should take priority over manifest @envy mirror."""
        self._setup_reexec_project("1.2.3")

        # Set up a second releases directory for ENVY_MIRROR
        alt_releases = self._temp_dir / "alt-releases"
        release_dir = alt_releases / "v1.2.3"
        release_dir.mkdir(parents=True)
        archive_name = f"envy-{_OS_NAME}-{_ARCH}{_EXT}"
        _create_envy_archive(release_dir / archive_name, self._envy)

        # Delete the original releases so manifest mirror would fail
        shutil.rmtree(self._releases_dir)

        env = self._get_env(
            ENVY_TEST_SELF_VERSION="9.9.9",
            ENVY_MIRROR=f"file://{alt_releases}",
        )
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")


class TestReexecEnvLeakage(_ReexecTestBase):
    """Tests that env vars don't leak through the re-exec boundary."""

    @unittest.skipIf(sys.platform == "win32", "POSIX env leak tests")
    def test_envy_reexec_does_not_leak_to_child_commands(self) -> None:
        """After re-exec, ENVY_REEXEC should not be visible to spawned processes.

        Use 'envy run sh -c printenv' to inspect the child's environment.
        If ENVY_REEXEC leaked, nested envy invocations would skip their own
        version checks, which would be wrong.
        """
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(
            ["run", "sh", "-c", "printenv | grep ENVY_REEXEC || true"],
            cwd=self._project,
            env=env,
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(
            "ENVY_REEXEC",
            result.stdout,
            "ENVY_REEXEC leaked to child process environment",
        )

    @unittest.skipIf(sys.platform == "win32", "POSIX env leak tests")
    def test_envy_test_self_version_does_not_propagate(self) -> None:
        """ENVY_TEST_SELF_VERSION should be stripped from the re-exec'd child's env.

        If it leaked, the child would see the fake version and attempt another
        re-exec (blocked by ENVY_REEXEC, but still wrong in principle).
        """
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")

        result = self._run_envy(
            ["run", "sh", "-c", "printenv | grep ENVY_TEST_SELF_VERSION || true"],
            cwd=self._project,
            env=env,
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(
            "ENVY_TEST_SELF_VERSION",
            result.stdout,
            "ENVY_TEST_SELF_VERSION leaked to child process environment",
        )


class TestReexecInit(_ReexecTestBase):
    """`envy init --envy-version` re-execs before writing anything.

    Every version init stamps -- the manifest directive, the bootstrap fallback, the
    extracted types -- is the running binary's, so the requested version has to be the one
    doing the writing. There is no manifest yet, so the flag is the only source.
    """

    MARKER = "REEXEC-MARKER"

    def _publish(self, version: str = "1.2.3") -> None:
        release_dir = self._releases_dir / f"v{version}"
        release_dir.mkdir(parents=True, exist_ok=True)
        _create_envy_archive(release_dir / f"envy-{_OS_NAME}-{_ARCH}{_EXT}", self._envy)

    def _make_marker(self) -> Path:
        """A stand-in `envy` that reports its argv instead of initializing anything.

        Which binary ran the init is the whole claim here, and log lines cannot carry it:
        `reexec: switching to envy at ...` is queued on the tui thread and lost when execve
        replaces the process. A stand-in that leaves its own trace is race-free.
        """
        marker = self.make_temp_dir("marker") / "envy"
        marker.write_text(f'#!/bin/sh\necho "{self.MARKER} $*"\n')
        marker.chmod(0o755)
        return marker

    def _publish_marker(self, version: str = "1.2.3") -> None:
        release_dir = self._releases_dir / f"v{version}"
        release_dir.mkdir(parents=True, exist_ok=True)
        _create_envy_archive(
            release_dir / f"envy-{_OS_NAME}-{_ARCH}{_EXT}", self._make_marker()
        )

    def _init_target(self) -> tuple[Path, Path]:
        target = self._temp_dir / "fresh"
        return target, target / "tools"

    def _init_env(self) -> dict[str, str]:
        # ENVY_MIRROR rather than --mirror: the flag's value is written verbatim into a
        # manifest directive, which rejects the backslashes a Windows file:// URL carries.
        return self._get_env(
            ENVY_TEST_SELF_VERSION="9.9.9",
            ENVY_MIRROR=f"file://{self._releases_dir}",
        )

    def _init(self, *extra: str):
        target, tools = self._init_target()
        return target, self._run_envy(
            ["init", target, tools, *extra, "--platform", test_config.HOST_PLATFORMS], env=self._init_env()
        )

    def test_unpublished_envy_version_fails(self) -> None:
        """The one assertion only a real fetch can satisfy, on every platform.

        A success-path init writes the same tree whether or not the parent re-execs -- the
        stand-in tests below prove the handoff, but they need a POSIX shell script. Asking
        for a version the mirror does not carry can only pass if the parent truly went
        looking for it, so this is what keeps the feature covered on Windows.
        """
        self._publish("1.2.3")  # a release exists, just not the one asked for

        target, result = self._init("--envy-version", "9.8.7")

        self.assertNotEqual(0, result.returncode)
        self.assertIn("9.8.7", result.stderr)
        self.assertFalse(target.exists(), "the re-exec precedes every mkdir")

    def test_envy_version_downloads_and_initializes(self) -> None:
        """End to end against a real binary: the requested version need not be present."""
        self._publish("1.2.3")

        target, result = self._init("--envy-version", "1.2.3")

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertTrue((target / "envy.lua").exists())

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_downloaded_version_is_the_one_that_inits(self) -> None:
        """The whole point: this binary must not be the one writing the project."""
        self._publish_marker("1.2.3")

        target, result = self._init("--envy-version", "1.2.3")

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(f"{self.MARKER} init", result.stdout)
        self.assertFalse(
            (target / "envy.lua").exists(),
            "the requested version was handed the init, so this binary wrote nothing",
        )

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_flag_does_not_travel_to_the_child(self) -> None:
        """Every release predating the flag rejects it, so the child must never see it.

        The child re-runs argv verbatim otherwise, and an unknown option is a usage error
        there -- which would make '--envy-version' work only against releases that already
        have it.
        """
        self._publish_marker("1.2.3")

        _, result = self._init("--envy-version", "1.2.3", "--pin-sums")

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(f"{self.MARKER} init", result.stdout)
        self.assertNotIn("--envy-version", result.stdout)
        self.assertNotIn("1.2.3", result.stdout)  # the value went with the flag
        self.assertIn("--pin-sums", result.stdout)  # everything else is forwarded intact

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_cached_envy_version_needs_no_mirror(self) -> None:
        """Cache hit: nothing is published, so a download attempt would fail outright.

        The flag assertion is not redundant with the download path's: each path throws its
        own reexec_request, so only this catches a fast path that forgets to carry the
        options the child must not see -- and it is the path a second init takes.
        """
        cached = self._cached_binary_path("1.2.3")
        cached.parent.mkdir(parents=True)
        shutil.copy2(self._make_marker(), cached)

        _, result = self._init("--envy-version", "1.2.3", "--pin-sums")

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(f"{self.MARKER} init", result.stdout)
        self.assertNotIn("--envy-version", result.stdout)
        self.assertIn("--pin-sums", result.stdout)

    @unittest.skipIf(sys.platform == "win32", "POSIX stand-in script")
    def test_no_envy_version_never_reexecs(self) -> None:
        """Omitted means "this binary": init has no manifest version to disagree with."""
        self._publish_marker("1.2.3")

        target, result = self._init()

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(self.MARKER, result.stdout)
        self.assertTrue((target / "envy.lua").exists())

    def test_invalid_envy_version_rejected_before_writing(self) -> None:
        """The version becomes a cache path component, so traversal never gets that far."""
        target, tools = self._init_target()

        result = self._run_envy(
            ["init", target, tools, "--envy-version", "..", "--platform", test_config.HOST_PLATFORMS],
            env=self._init_env(),
        )

        self.assertNotEqual(0, result.returncode)
        self.assertIn("invalid version string", result.stderr)
        self.assertFalse(target.exists())


class TestReexecCachePath(_ReexecTestBase):
    """Tests for cache path resolution during re-exec."""

    def test_manifest_cache_directive_used_for_fast_path(self) -> None:
        """@envy cache-local selects the tree the re-exec fast path looks in.

        Relative and anchored to the manifest, which is all cache-local can be now; an
        absolute cache root is ENVY_CACHE_ROOT's job.
        """
        version = "1.2.3"
        custom_cache = self._project / "out" / ".envy"
        custom_cache.mkdir(parents=True)

        # Pre-populate the custom cache with the test binary
        cached_dir = custom_cache / "envy" / version
        cached_dir.mkdir(parents=True)
        cached_binary = cached_dir / _BINARY_NAME
        shutil.copy2(self._envy, cached_binary)
        if sys.platform != "win32":
            cached_binary.chmod(
                cached_binary.stat().st_mode
                | stat.S_IXUSR
                | stat.S_IXGRP
                | stat.S_IXOTH
            )

        # Manifest points cache into the project; delete releases so a download would fail
        manifest = f'-- @envy version "{version}"\n'
        manifest += f'-- @envy mirror "file://{self._releases_dir}"\n'
        manifest += '-- @envy cache-local "out/.envy"\n'
        manifest += f'-- @envy bin "tools"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
        manifest += "PACKAGES = {}\n"
        (self._project / "envy.lua").write_text(manifest)
        (self._project / "tools").mkdir(exist_ok=True)
        shutil.rmtree(self._releases_dir)

        # Don't set ENVY_CACHE_ROOT — let the manifest cache directive win
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        env.pop("ENVY_CACHE_ROOT", None)
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_a_shared_mode_override_moves_the_fast_path(self) -> None:
        """Pinned, so the user-wide copy counts only as the project's own resolved root."""
        self._setup_reexec_project("1.2.3", sums="good")
        manifest = self._project / "envy.lua"
        manifest.write_text('-- @envy cache-local "out/.envy"\n' + manifest.read_text())
        shutil.rmtree(self._releases_dir)  # a download would fail
        env = self._mode_override_env("shared")
        test_config.seed_cached_envy(test_config.sandbox_user_wide_root(env), "1.2.3")

        result = self._run_envy(["install"], cwd=self._project, env=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse((self._project / "out").exists())

    def test_a_mode_override_never_trips_the_version_guard(self) -> None:
        """An envy too old for the variable follows its manifest; the user's global setting
        must not refuse every project that pins one."""
        self._setup_reexec_project("0.1.0")
        for mode in ("local", "shared"):
            with self.subTest(mode=mode):
                result = self._run_envy(
                    ["install"], cwd=self._project, env=self._mode_override_env(mode))
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_cli_cache_root_overrides_manifest_cache(self) -> None:
        """--cache-root CLI flag should take priority over manifest cache directive."""
        version = "1.2.3"
        cli_cache = self._temp_dir / "cli-cache"
        cli_cache.mkdir()

        # Pre-populate the CLI cache with the test binary
        cached_dir = cli_cache / "envy" / version
        cached_dir.mkdir(parents=True)
        cached_binary = cached_dir / _BINARY_NAME
        shutil.copy2(self._envy, cached_binary)
        if sys.platform != "win32":
            cached_binary.chmod(
                cached_binary.stat().st_mode
                | stat.S_IXUSR
                | stat.S_IXGRP
                | stat.S_IXOTH
            )

        # Manifest points cache at a DIFFERENT tree, which does not have the binary
        manifest = f'-- @envy version "{version}"\n'
        manifest += f'-- @envy mirror "file:///nonexistent"\n'
        manifest += '-- @envy cache-local "out/bad-cache"\n'
        manifest += f'-- @envy bin "tools"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
        manifest += "PACKAGES = {}\n"
        (self._project / "envy.lua").write_text(manifest)
        (self._project / "tools").mkdir(exist_ok=True)

        # --cache-root should override both ENVY_CACHE_ROOT and manifest
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        env.pop("ENVY_CACHE_ROOT", None)
        result = self._run_envy(
            ["--cache-root", cli_cache, "install"],
            cwd=self._project,
            env=env,
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")


class TestReexecEnvCleanup(_ReexecTestBase):
    """Tests that ENVY_REEXEC is consumed even when no re-exec is needed."""

    @unittest.skipIf(sys.platform == "win32", "POSIX env cleanup tests")
    def test_envy_reexec_consumed_when_versions_match(self) -> None:
        """ENVY_REEXEC should be unset even if no re-exec is triggered.

        A prior re-exec sets ENVY_REEXEC=1 in the child. The child's
        reexec_if_needed unsets it so it doesn't leak to further commands
        (e.g., envy run → child process).
        """
        self._setup_reexec_project("1.2.3")
        # Version matches, but ENVY_REEXEC is set (as if we were re-exec'd)
        env = self._get_env(ENVY_TEST_SELF_VERSION="1.2.3", ENVY_REEXEC="1")

        result = self._run_envy(
            ["run", "sh", "-c", "printenv | grep ENVY_REEXEC || true"],
            cwd=self._project,
            env=env,
        )
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn(
            "ENVY_REEXEC",
            result.stdout,
            "ENVY_REEXEC should be consumed even when versions match",
        )


class TestReexecAcrossCommands(_ReexecTestBase):
    """Tests that re-exec works across all manifest-aware commands."""

    def test_reexec_with_install(self) -> None:
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_reexec_with_sync(self) -> None:
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["install"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    @unittest.skipIf(sys.platform == "win32", "POSIX run tests")
    def test_reexec_with_run(self) -> None:
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["run", "echo", "hello"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("hello", result.stdout)

    def test_reexec_with_product(self) -> None:
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["product"], cwd=self._project, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_reexec_with_package(self) -> None:
        """Package command reaches package logic after re-exec.

        The error 'not found in manifest' proves re-exec succeeded and
        the child reached package resolution (past the reexec check).
        """
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(["package", "nonexistent"], cwd=self._project, env=env)
        self.assertNotEqual(0, result.returncode)
        self.assertIn("not found in manifest", result.stderr)

    @unittest.skipIf(sys.platform == "win32", "POSIX exit code tests")
    def test_reexec_preserves_exit_code(self) -> None:
        """The exit code from the re-exec'd child should propagate back."""
        self._setup_reexec_project("1.2.3")
        env = self._get_env(ENVY_TEST_SELF_VERSION="9.9.9")
        result = self._run_envy(
            ["run", "sh", "-c", "exit 42"], cwd=self._project, env=env
        )
        self.assertEqual(42, result.returncode)


if __name__ == "__main__":
    unittest.main()

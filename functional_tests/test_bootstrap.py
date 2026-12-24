"""Bootstrap script integration tests.

Tests the bootstrap pipeline: parse manifest → download envy → cache → exec.
Uses a mock HTTP server serving the real envy binary.
"""

from __future__ import annotations

import hashlib
import http.server
import io
import json
import os
import platform as plat
import re
import shutil
import signal
import socket
import socketserver
import stat
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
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

# Inline fixture contents
FIXTURES = {
    "simple.lua": """-- @envy version "1.2.3"

PACKAGES = {
    "local.example@v1",
}
""",
    "missing_version.lua": """-- This manifest has no @envy version directive
-- @envy cache-local "custom/cache"

PACKAGES = {
    "local.example@v1",
}
""",
    "whitespace_variants.lua": """--   @envy   version   "1.0.0"
--\t@envy\tcache-local\t"tab/separated"

PACKAGES = {
    "local.example@v1",
}
""",
    "relative_cache.lua": """-- @envy version "1.2.3"
-- @envy cache-local "relcache"

PACKAGES = {
    "local.example@v1",
}
""",
    "all_directives.lua": """-- @envy version "2.0.0"
-- @envy cache-local "out/.envy"
-- @envy mirror "https://internal.corp/envy-releases"

PACKAGES = {
    "local.example@v1",
}
""",
    # The header ends at the first line of code, so neither directive below is one. Matches
    # parse_envy_meta; the launcher that read them would fetch a version the binary it execs
    # never asked for, from a mirror the binary would never use.
    "below_first_code_line.lua": """-- @envy version "1.2.3"

PACKAGES = {
    "local.example@v1",
}
-- @envy version "9.9.9"
-- @envy mirror "http://127.0.0.1:1/never-contacted"
""",
    # Indented, and behind a blank line and a plain comment: still the header. The bash
    # launcher used to anchor its match at column 0 and miss this, while parse_envy_meta
    # took it. `version` sits *under* the tab-indented lines on purpose: envy.bat gave its
    # `for /f` a space-only `delims=`, which left the tab in the first token and ended the
    # header there, so a version above them would have passed a broken parser.
    "indented_directives.lua": """-- a plain comment

\t-- a tab-indented comment
\t-- @envy bin "tools"
  -- @envy version "3.2.1"

PACKAGES = {
    "local.example@v1",
}
""",
    # A CRLF checkout. `\r` is in POSIX [[:space:]], so the blank line still reads as blank
    # and the header does not end early; the value stops at its closing quote either way.
    "crlf_directives.lua": (
        '-- @envy version "5.4.3"\r\n'
        "\r\n"
        "PACKAGES = {\r\n"
        '    "local.example@v1",\r\n'
        "}\r\n"
    ),
    # A `;`-led line is code -- Lua's empty statement prefixing a statement -- so the header
    # ends on it and the version below is not a directive. envy.bat's `for /f` reads `;` as a
    # comment marker unless handed `eol=`, and skipped the line instead of stopping on it, so
    # the 9.9.9 underneath won and the launcher fetched a release the binary never asked for.
    "semicolon_ends_header.lua": (
        '-- @envy version "1.2.3"\n' ";PACKAGES = {}\n" '-- @envy version "9.9.9"\n'
    ),
    # No line of code anywhere, so the header runs to end of file and the scan's early exit
    # never fires. Also the no-trailing-newline case.
    "header_only.lua": '-- @envy version "6.5.4"',
    # A block comment's continuation line does not start with `--`, so it ends the header the
    # same way any other line of code would, and the directive beneath it is not one.
    # parse_envy_meta agrees; pinned on both sides so the two cannot drift apart.
    "block_comment_ends_header.lua": (
        "--[[ a block comment\n"
        "  still inside it ]]\n"
        '-- @envy version "9.9.9"\n'
        "\n"
        "PACKAGES = {\n"
        '    "local.example@v1",\n'
        "}\n"
    ),
    # Inside the block, though, the line does start with `--`, so it parses. A quirk, shared
    # by both parsers; pinned so it stays deliberate rather than becoming a surprise.
    "directive_inside_block_comment.lua": (
        "--[[\n"
        '-- @envy version "7.6.5"\n'
        "]]\n"
        "\n"
        "PACKAGES = {\n"
        '    "local.example@v1",\n'
        "}\n"
    ),
    # A directive past the 20th line. Both launchers used to cap the scan there and fall
    # through to a resolved version, silently disagreeing with the binary's own reading.
    "long_preamble.lua": (
        "-- Some projects open their manifest with a license header.\n"
        + "".join(f"-- preamble line {i}\n" if i % 5 else "\n" for i in range(1, 26))
        + """-- @envy version "4.5.6"

PACKAGES = {
    "local.example@v1",
}
"""
    ),
}


class EnvyServer:
    """Simple HTTP server that serves the envy binary as tar.gz (Unix) or zip (Windows)."""

    def __init__(self, binary_path: Path):
        self.binary_path = binary_path
        self.binary_content = binary_path.read_bytes()
        self.server: socketserver.TCPServer | None = None
        self.thread: threading.Thread | None = None
        self.port: int = 0
        self.request_paths: list[str] = []
        self.request_agents: list[str] = []

        # Pre-create tar.gz archive for Unix
        tar_buffer = io.BytesIO()
        with tarfile.open(fileobj=tar_buffer, mode="w:gz") as tar:
            info = tarfile.TarInfo(name="envy")
            info.size = len(self.binary_content)
            info.mode = 0o755
            tar.addfile(info, io.BytesIO(self.binary_content))
        self.tar_gz_content = tar_buffer.getvalue()

        # Pre-create zip archive for Windows
        zip_buffer = io.BytesIO()
        with zipfile.ZipFile(zip_buffer, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("envy.exe", self.binary_content)
        self.zip_content = zip_buffer.getvalue()

        # Attestation knobs. corrupt_archive flips the served archive bytes while leaving
        # SHA256SUMS alone (a mirror that tampers with one object); sums_body replaces the
        # sums file itself (a mirror that tampers with both, which only the manifest's pin
        # can catch); serve_sums=False models a mirror missing the file entirely.
        self.host_archive_name = f"envy-{_OS_NAME}-{_ARCH}{_EXT}"
        self.corrupt_archive = False
        self.serve_sums = True
        self.sums_body: bytes | None = None
        # What `GET /latest` answers. None models upstream GitHub, which publishes no such
        # object; bytes model a mirror written by `envy mirror-envy`. Deliberately bytes and
        # not str: the real object carries no trailing newline, and cmd's `set /p` reading a
        # file without a line terminator is exactly the step under test on Windows.
        self.latest_body: bytes | None = None

    @property
    def pristine_archive(self) -> bytes:
        return self.zip_content if sys.platform == "win32" else self.tar_gz_content

    @property
    def published_sums(self) -> bytes:
        """What the mirror serves at v<version>/SHA256SUMS."""
        if self.sums_body is not None:
            return self.sums_body
        digest = hashlib.sha256(self.pristine_archive).hexdigest()
        return f"{digest}  {self.host_archive_name}\n".encode()

    @property
    def sums_pin(self) -> str:
        """The value an `@envy sha256sums` directive would carry for this mirror."""
        return hashlib.sha256(self.published_sums).hexdigest()

    def start(self) -> int:
        """Start the server and return the port number."""
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                parent.request_paths.append(self.path)
                parent.request_agents.append(self.headers.get("User-Agent", ""))
                if self.path == "/latest":
                    if parent.latest_body is None:
                        self.send_response(404)
                        self.end_headers()
                        return
                    content, content_type = parent.latest_body, "text/plain"
                elif self.path.endswith("SHA256SUMS"):
                    if not parent.serve_sums:
                        self.send_response(404)
                        self.end_headers()
                        return
                    content, content_type = parent.published_sums, "text/plain"
                else:
                    match self.path.rsplit(".", 1)[-1]:
                        case "gz" if self.path.endswith(".tar.gz"):
                            content, content_type = (
                                parent.tar_gz_content,
                                "application/gzip",
                            )
                        case "zip":
                            content, content_type = parent.zip_content, "application/zip"
                        case _:
                            self.send_response(404)
                            self.end_headers()
                            return
                    if parent.corrupt_archive:
                        content = content + b"corrupted"
                self.send_response(200)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(content)))
                self.end_headers()
                self.wfile.write(content)

            def log_message(self, format: str, *args: object) -> None:
                pass

        self.server = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = test_config.serve_in_thread(self.server)
        return self.port

    def stop(self) -> None:
        """Stop the server."""
        if self.server:
            self.server.shutdown()
            self.server.server_close()


class RedirectChainServer:
    """Stands in for GitHub's /releases/latest, which answers only with a redirect.

    `paths` is served in order: every hop 301s to the next, the last answers 200. Two hops
    before the tag page is the shape a renamed or transferred repo produces, and the reason
    reading hop 1's trailing path segment resolves the literal string `latest`.
    """

    def __init__(self, paths: list[str]):
        self.paths = paths
        self.requested: list[str] = []
        self.server: socketserver.TCPServer | None = None
        self.thread: threading.Thread | None = None
        self.port: int = 0

    def start(self) -> int:
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                parent.requested.append(self.path)
                if self.path not in parent.paths:
                    self.send_response(404)
                    self.end_headers()
                    return
                hop = parent.paths.index(self.path)
                if hop + 1 < len(parent.paths):
                    self.send_response(301)
                    self.send_header("Location", parent.url_for(parent.paths[hop + 1]))
                    self.end_headers()
                    return
                body = b"<html>release page</html>"
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, format: str, *args: object) -> None:
                pass

        self.server = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = test_config.serve_in_thread(self.server)
        return self.port

    def url_for(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    @property
    def entry_url(self) -> str:
        """What a bootstrap script carries stamped in as LATEST_URL."""
        return self.url_for(self.paths[0])

    @property
    def missing_url(self) -> str:
        """A URL this server 404s, standing in for unreachable GitHub."""
        return self.url_for("/no-such-repo/releases/latest")

    def stop(self) -> None:
        if self.server:
            self.server.shutdown()
            self.server.server_close()


class BootstrapIntegrationTest(EnvyTestCase):
    """Integration tests for the bootstrap scripts."""

    # These cases spawn a bootstrap that downloads and re-execs a real envy; the 5s default
    # watchdog trips first and os._exit(1)s the whole run, which also makes the 30s
    # subprocess timeouts below unreachable.
    envy_watchdog_timeout = 60

    @classmethod
    def setUpClass(cls) -> None:
        cls._project_root = Path(__file__).resolve().parent.parent
        cls._envy_binary = test_config.get_envy_executable()
        cls._bootstrap_unix = cls._project_root / "src/resources/envy"
        cls._bootstrap_windows = cls._project_root / "src/resources/envy.bat"

    def setUp(self) -> None:
        if sys.platform == "win32":
            self.assertTrue(
                self._bootstrap_windows.exists(),
                f"Windows bootstrap script not found at {self._bootstrap_windows}",
            )
        else:
            self.assertTrue(
                self._bootstrap_unix.exists(),
                f"Unix bootstrap script not found at {self._bootstrap_unix}",
            )

        self._temp_dir = self.make_temp_dir("_temp_dir")
        self._server = EnvyServer(self._envy_binary)
        self._port = self._server.start()
        # Every stamped script points LATEST_URL here instead of at github.com, so a test
        # can assert either that the chain resolved a tag or -- for the tiers that must not
        # need the network at all -- that this server was never asked anything.
        self._github = RedirectChainServer(
            [
                "/oldowner/envy/releases/latest",
                "/envy-package-manager/envy/releases/latest",
                "/envy-package-manager/envy/releases/tag/v4.5.6",
            ]
        )
        self._github.start()

    def tearDown(self) -> None:
        if hasattr(self, "_github"):
            self._github.stop()
        if hasattr(self, "_server"):
            self._server.stop()
        if hasattr(self, "_temp_dir") and self._temp_dir.exists():
            # Set ENVY_TEST_KEEP_TEMP to inspect the mock-aws invocation log and the staged
            # tree after a failure. Tests embed the log in their assertion messages, so the
            # default is still to leave nothing behind.
            if os.environ.get("ENVY_TEST_KEEP_TEMP"):
                sys.stderr.write(f"\nENVY_TEST_KEEP_TEMP: kept {self._temp_dir}\n")
                return
            shutil.rmtree(self._temp_dir, ignore_errors=True)

    # --- mock AWS CLI -------------------------------------------------------------
    #
    # The bootstrap's s3:// branch shells out to `aws`. Rather than reach S3, drop a mock
    # first on PATH that logs its argv and serves objects from a local tree. The log is the
    # proof the mock (and not a real aws) ran.

    def _install_mock_aws(self, prelude: str = "") -> tuple[Path, Path, Path]:
        """Create the mock aws CLI; on Windows it runs the batch lines `prelude` first.
        Returns (bindir, s3root, logfile)."""
        bindir = self._temp_dir / "mockbin"
        s3root = self._temp_dir / "s3root"
        logfile = self._temp_dir / "aws-invocations.log"
        bindir.mkdir(parents=True)
        s3root.mkdir(parents=True)

        # Argument positions are fixed by the bootstrap's own call shape
        # (`aws s3 cp --only-show-errors <uri> <dest>`); a mock that assumes them fails
        # loudly if that shape ever changes.
        (bindir / "aws").write_text(
            "#!/bin/sh\n"
            'printf "%s\\n" "$*" >> "$MOCK_AWS_LOG"\n'
            '[ "$1" = "s3" ] && [ "$2" = "cp" ] || { echo "mock aws: unexpected argv: $*" >&2; exit 64; }\n'
            'uri="$4"; dest="$5"\n'
            'key="${uri#*://}"; key="${key#*/}"\n'
            'src="$MOCK_AWS_ROOT/$key"\n'
            '[ -f "$src" ] || { echo "mock aws: NoSuchKey: $key" >&2; exit 1; }\n'
            'if [ "$dest" = "-" ]; then cat "$src"; else cp "$src" "$dest"; fi\n'
        )
        (bindir / "aws").chmod(0o755)

        (bindir / "aws.bat").write_text(
            "@echo off\r\n"
            + prelude +
            "setlocal EnableDelayedExpansion\r\n"
            '>>"%MOCK_AWS_LOG%" echo %*\r\n'
            'if not "%~1"=="s3" (echo mock aws: unexpected argv: %* >&2 & exit /b 64)\r\n'
            'if not "%~2"=="cp" (echo mock aws: unexpected argv: %* >&2 & exit /b 64)\r\n'
            'set "URI=%~4"\r\n'
            'set "DEST=%~5"\r\n'
            'set "KEY=!URI:*://=!"\r\n'
            "for /f \"tokens=1,* delims=/\" %%a in (\"!KEY!\") do set \"KEY=%%b\"\r\n"
            'set "SRC=%MOCK_AWS_ROOT%\\!KEY:/=\\!"\r\n'
            'if not exist "!SRC!" (echo mock aws: NoSuchKey: !KEY! >&2 & exit /b 1)\r\n'
            'copy /y "!SRC!" "!DEST!" >nul || exit /b 1\r\n'
        )

        return bindir, s3root, logfile

    def _mock_aws_env(self, bindir: Path, s3root: Path, logfile: Path) -> dict[str, str]:
        """PATH-prepend the mock and poison real AWS access.

        If PATH injection ever regresses, `aws` resolves to the runner image's real CLI --
        preinstalled on every GitHub hosted runner. The poisoned endpoint and config paths
        make that physically unable to reach S3 instead of merely failing the assertions
        after a live request.
        """
        env = {
            "PATH": f"{bindir}{os.pathsep}{os.environ.get('PATH', '')}",
            "MOCK_AWS_LOG": str(logfile),
            "MOCK_AWS_ROOT": str(s3root),
            "AWS_ENDPOINT_URL": "http://127.0.0.1:1",
            "AWS_ENDPOINT_URL_S3": "http://127.0.0.1:1",
            "AWS_CONFIG_FILE": str(self._temp_dir / "no-such-aws-config"),
            "AWS_SHARED_CREDENTIALS_FILE": str(self._temp_dir / "no-such-aws-creds"),
            "AWS_EC2_METADATA_DISABLED": "1",
            "AWS_MAX_ATTEMPTS": "1",
            "AWS_ACCESS_KEY_ID": "",
            "AWS_SECRET_ACCESS_KEY": "",
            "AWS_SESSION_TOKEN": "",
            "AWS_PROFILE": "",
        }
        return env

    def _seed_s3_release(self, s3root: Path, prefix: str, version: str) -> None:
        """Write the host-platform archive plus a `latest` file under a bucket prefix."""
        base = s3root / prefix if prefix else s3root
        (base / f"v{version}").mkdir(parents=True, exist_ok=True)
        content = (
            self._server.zip_content
            if sys.platform == "win32"
            else self._server.tar_gz_content
        )
        (base / f"v{version}" / f"envy-{_OS_NAME}-{_ARCH}{_EXT}").write_bytes(content)
        (base / "latest").write_text(version)

    def _get_bootstrap_script(self) -> Path:
        if sys.platform == "win32":
            return self._bootstrap_windows
        return self._bootstrap_unix

    @staticmethod
    def _write_verbatim(path: Path, text: str) -> Path:
        """Write LF-terminated text as bytes, defeating Python's newline translation.

        `write_text` would emit CRLF on Windows. Neither envy nor a checked-out repo does
        for a *manifest*: envy writes them byte for byte and consumer repos carry `* -text`
        to keep git from touching them. Anything cmd.exe or `for /f` does differently with
        LF has to be caught here or not at all.

        The launchers are the exception -- see _stamp_bootstrap.

        The encoding is explicit for the same reason: this helper's contract is exact bytes.
        """
        path.write_bytes(text.encode("utf-8"))
        return path

    def _stamp_bootstrap(
        self,
        dest: Path,
        fallback_version: str = "1.2.3",
        latest_url: str | None = None,
        min_directive_version: str | None = None,
        splice: tuple[str, str] | None = None,  # (anchor, replacement); anchor occurs once
    ) -> Path:
        """Write the bootstrap script with every placeholder `envy init` fills in.

        LATEST_URL defaults to a path the redirect stub 404s, which is what an unreachable
        github.com looks like to the script. It used to be left unstamped, so the
        GitHub-redirect tier failed on a nonsense URL and its parsing was never covered.
        DEFAULT_MIRROR points at the stub too: no test should resolve through it, so any
        that does fails loudly on a 404 naming the URL instead of quietly succeeding.
        """
        # Explicit utf-8: read_text() otherwise decodes with locale.getpreferredencoding(),
        # which is cp1252 on a Windows runner outside UTF-8 mode.
        content = self._get_bootstrap_script().read_text(encoding="utf-8")
        content = content.replace("@@ENVY_VERSION@@", fallback_version)
        content = content.replace("@@LATEST_URL@@", latest_url or self._github.missing_url)
        content = content.replace(
            "@@DOWNLOAD_URL@@", self._github.url_for("/upstream-not-a-mirror")
        )
        # Left unstamped by default. The guard's own shape test then skips it, which is the
        # behavior an unstamped template must have -- reaching shell arithmetic with
        # '@@MIN_DIRECTIVE_VERSION@@' would abort under `set -e`.
        if min_directive_version is not None:
            content = content.replace(
                "@@MIN_DIRECTIVE_VERSION@@", min_directive_version
            )
        if splice is not None:
            self.assertEqual(1, content.count(splice[0]), f"anchor gone: {splice[0]!r}")
            content = content.replace(*splice)
        # CRLF, matching util_write_script(): this harness stamps the template itself rather
        # than running `envy init`, so it must reproduce that or test a file envy never writes.
        if sys.platform == "win32":
            content = content.replace("\n", "\r\n")
        self._write_verbatim(dest, content)
        if sys.platform != "win32":
            dest.chmod(dest.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        return dest

    def _setup_test_project(
        self,
        fixture_name: str,
        fallback_version: str = "1.2.3",
        latest_url: str | None = None,
    ) -> Path:
        """Set up a test project with manifest and bootstrap script."""
        project_dir = self._temp_dir / "project"
        bin_dir = project_dir / "tools"
        project_dir.mkdir(parents=True)
        bin_dir.mkdir(parents=True)

        # Write fixture content from inline string
        self._write_verbatim(project_dir / "envy.lua", FIXTURES[fixture_name])

        return self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy"),
            fallback_version,
            latest_url,
        )

    def _run_bootstrap(
        self,
        bootstrap_script: Path,
        args: list[str],
        cache_dir: Path | None = None,
        env_overrides: dict[str, str] | None = None,
        set_mirror: bool = True,
        set_cache_root: bool = True,
        cwd: Path | None = None,
        drop_env: tuple[str, ...] = (),
    ) -> subprocess.CompletedProcess[str]:
        """Run the bootstrap script and return the result.

        set_mirror=False drops ENVY_MIRROR entirely, which is what a manifest-mirror test
        needs now that env wins over the manifest. It must be dropped rather than set to "":
        cmd.exe has no concept of an empty-but-defined variable, so `if defined` would
        disagree with bash's `${VAR:-}` and the two scripts would diverge under test.

        set_cache_root=False does the same for ENVY_CACHE_ROOT, which a manifest-cache test
        needs for the same reason, and redirects every platform's default-root variable into
        the temp tree so a resolution that falls all the way through lands somewhere
        observable instead of in the developer's real cache.
        """
        env = os.environ.copy()
        if set_mirror:
            env["ENVY_MIRROR"] = f"http://127.0.0.1:{self._port}"
        else:
            env.pop("ENVY_MIRROR", None)
        if set_cache_root:
            env["ENVY_CACHE_ROOT"] = str(cache_dir or self._temp_dir / "cache")
        else:
            env = test_config.sandbox_home_env(self._temp_dir / "home", env)
        if env_overrides:
            env.update(env_overrides)
        # Deleted, never set to "": cmd.exe has no empty-but-defined variable, so `if
        # defined` and bash's `${VAR:-}` would disagree and the two launchers diverge.
        for name in drop_env:
            env.pop(name, None)

        # A product shim runs as itself: cmd would read its args as cmd syntax. /s keeps
        # the script's path quoted, `&` or `^` in it included.
        if sys.platform == "win32" and bootstrap_script.suffix != ".exe":
            cmd = f'cmd.exe /s /c ""{bootstrap_script}" {subprocess.list2cmdline(args)}"'
        else:
            cmd = [str(bootstrap_script), *args]

        return test_config.run(
            cmd,
            capture_output=True,
            text=True,
            env=env,
            cwd=cwd or bootstrap_script.parent.parent,
            timeout=30,
        )

    def test_bootstrap_downloads_and_executes(self) -> None:
        """Test that bootstrap downloads envy and executes it."""
        bootstrap = self._setup_test_project("simple.lua")
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        # envy version outputs to stderr
        self.assertIn("envy version", result.stderr)

    @unittest.skipIf(sys.platform == "win32", "the bash product script")
    def test_a_product_scripts_first_call_downloads_envy(self) -> None:
        """A fresh clone's first tool call downloads envy; stdout and argv stay intact."""
        project = self._setup_test_project("simple.lua").parent.parent
        payload = self._temp_dir / "payload"
        payload.mkdir()
        (payload / "tool").write_text('#!/bin/sh\nprintf "[%s]" "$@"\nexit 7\n')
        (payload / "tool").chmod(0o755)
        self._write_verbatim(
            project / "t.lua",
            'IDENTITY = "local.t@r1"\nPRODUCTS = { tool = "bin/tool" }\n'
            "FETCH = function() end\n"
            f'INSTALL = function(d) envy.copy("{payload.as_posix()}", d .. "/bin") end\n',
        )
        self._write_verbatim(  # the served binary's own version, which it self-deploys as
            project / "envy.lua",
            f'-- @envy version "{test_config.get_envy_version()}"\n-- @envy bin "tools"\n'
            'PACKAGES = { { spec = "local.t@r1", source = "t.lua" } }\n',
        )
        wrapper = project / "tools" / "tool"
        script = (self._project_root / "src/resources/product_script").read_text(
            encoding="utf-8"
        )
        self._write_verbatim(wrapper, script.replace("@@PRODUCT_NAME@@", "tool"))
        wrapper.chmod(0o755)

        for call in ("downloads", "cached"):
            with self.subTest(call=call):
                result = self._run_bootstrap(wrapper, ["a b", "", "--"])
                self.assertEqual(7, result.returncode, result.stderr)
                self.assertEqual("[a b][][--]", result.stdout)
                self.assertEqual(call == "downloads", "Downloading envy" in result.stderr)
                self.assertEqual(1, len(self._archive_requests()))

    @unittest.skipUnless(sys.platform == "win32", "the Windows product shim")
    def test_a_product_shims_first_call_downloads_envy(self) -> None:
        """A fresh clone's first tool call through its shim: the download's install pass
        inherits the shim's variables and must leave the run to the installed envy."""
        project = self._setup_test_project("simple.lua").parent.parent
        tool, runs = self._temp_dir / "tool.py", self._temp_dir / "runs"
        tool.write_text(f"import json, sys\nopen({str(runs)!r}, 'a').write('x')\n"
                        "print(json.dumps(sys.argv[1:]))\nsys.exit(7)\n")
        py, script = Path(sys.executable).as_posix(), tool.as_posix()
        self._write_verbatim(
            project / "t.lua",
            'IDENTITY = "local.t@r1"\nUSER_MANAGED = true\n'
            f'PRODUCTS = {{ tool = {{ command = {{ "{py}", "{script}" }} }} }}\n'
            "SETUP = { main = { CHECK = function() return true end,\n"
            "                   INSTALL = function() end } }\n",
        )
        self._write_verbatim(  # the served binary's own version, which it self-deploys as
            project / "envy.lua",
            f'-- @envy version "{test_config.get_envy_version()}"\n-- @envy bin "tools"\n'
            'PACKAGES = { { spec = "local.t@r1", source = "t.lua" } }\n',
        )
        shim = project / "tools" / "tool.exe"
        shutil.copy(test_config.product_shim(), shim)
        args = ["a b", "", "--", "a&b", "%PATH%"]

        for n, call in enumerate(("downloads", "cached"), 1):
            with self.subTest(call=call):
                result = self._run_bootstrap(shim, args)
                self.assertEqual(7, result.returncode, result.stderr)
                self.assertEqual(args, json.loads(result.stdout))
                self.assertEqual("x" * n, runs.read_text(), "the tool ran in the install pass")
                self.assertEqual(call == "downloads", "Downloading envy" in result.stderr)
                self.assertNotIn("WARNING", result.stderr)
                self.assertEqual(1, len(self._archive_requests()))

    # A loadable project: the anchor tests below run a real subcommand, so the manifest has
    # to carry '@envy bin' the way every other fixture here deliberately does not.
    _ANCHORED_MANIFEST = '-- @envy version "1.2.3"\n-- @envy bin "tools"\nPACKAGES = {}\n'

    def _anchored_project(self, name: str) -> Path:
        """A second project the launcher must not resolve, and its directory."""
        root = self._temp_dir / name
        (root / "tools").mkdir(parents=True)
        self._write_verbatim(root / "envy.lua", self._ANCHORED_MANIFEST)
        return root

    def _resolved_manifest(self, result, trace: Path) -> str:
        """The manifest path the re-exec'd binary settled on, per its own trace.

        Asserting on the trace rather than stdout because the bootstrap's whole job is to
        hand off: what the binary decided after the exec is the only thing under test.
        """
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertTrue(trace.exists(), f"no trace written; stderr: {result.stderr}")
        events = [e for e in TraceParser(trace).parse() if e.event == "manifest_resolved"]
        self.assertTrue(events, f"no manifest_resolved event; stderr: {result.stderr}")
        return events[0].raw["path"]

    def test_bootstrap_anchors_the_binary_on_its_own_directory(self) -> None:
        """The launcher's project must survive the exec, whatever CWD invoked it.

        Runs the download tier deliberately: the cached-binary tier and this one exec
        separately, and only one of them carried the injected --project at first.
        """
        bootstrap = self._setup_test_project("simple.lua")
        self._write_verbatim(
            bootstrap.parent.parent / "envy.lua", self._ANCHORED_MANIFEST
        )
        elsewhere = self._anchored_project("elsewhere")

        trace = self._temp_dir / "anchor.jsonl"
        result = self._run_bootstrap(
            bootstrap, [f"--trace=file:{trace}", "product"], cwd=elsewhere
        )

        self.assertPathEndsWith(self._resolved_manifest(result, trace), "project/envy.lua")

    def test_bootstrap_anchor_yields_to_a_typed_one(self) -> None:
        """The injection is a default: it leads, so the caller's own --project wins."""
        bootstrap = self._setup_test_project("simple.lua")
        self._write_verbatim(
            bootstrap.parent.parent / "envy.lua", self._ANCHORED_MANIFEST
        )
        elsewhere = self._anchored_project("elsewhere")

        trace = self._temp_dir / "anchor-typed.jsonl"
        result = self._run_bootstrap(
            bootstrap,
            [f"--trace=file:{trace}", "--project", str(elsewhere), "product"],
        )

        self.assertPathEndsWith(
            self._resolved_manifest(result, trace), "elsewhere/envy.lua"
        )

    @unittest.skipUnless(
        sys.platform == "win32",
        "exercises the Windows envy.bat native curl.exe/tar.exe path",
    )
    def test_bootstrap_succeeds_without_powershell(self) -> None:
        """Bootstrap must not depend on PowerShell to download and extract.

        Machine policy (WDAC/AppLocker constrained-language mode, disabled module
        autoloading, a tampered PSModulePath) can block the Microsoft.PowerShell.Archive
        script module that `Expand-Archive` lives in, while compiled binaries still run.
        The bootstrap prefers native curl.exe/tar.exe; PowerShell is only a fallback,
        run from System32 by path like them, so no PATH entry can stand in for it: every
        request coming from curl is the tripwire. curl.exe and tar.exe come from System32
        by path: product shims of those names, first on PATH in an activated shell, would
        start this launcher again.
        """
        bootstrap = self._setup_test_project("simple.lua")

        sabotage = self._temp_dir / "sabotage"
        sabotage.mkdir()
        for name in ("curl.exe", "tar.exe"):
            shutil.copy(test_config.product_shim(), sabotage / name)
        scrubbed_path = f"{sabotage}{os.pathsep}{os.environ.get('PATH', '')}"

        result = self._run_bootstrap(
            bootstrap, ["version"], env_overrides={"PATH": scrubbed_path}
        )

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)
        # Confirms the download happened over the network (via curl.exe), not a cache hit.
        self.assertTrue(
            any(p.endswith(".zip") for p in self._server.request_paths),
            f"expected a .zip download request, got: {self._server.request_paths}",
        )
        self._assert_only_curl_asked()

    def _assert_only_curl_asked(self) -> None:
        agents = self._server.request_agents
        self.assertTrue(agents and all(a.startswith("curl/") for a in agents), agents)

    @unittest.skipUnless(sys.platform == "win32", "envy.bat's own guard")
    def test_a_launcher_started_by_its_own_launch_refuses(self) -> None:
        """A product shim shadowing a command envy.bat runs starts envy.bat again before
        envy: the inner one stops rather than download, and so recurse, without end. The
        flag names the script, in any case, and its path's cmd syntax is no syntax."""
        bootstrap = self._setup_test_project("simple.lua")
        caret = self._temp_dir / "R&D ^x" / "tools" / "envy.bat"
        caret.parent.mkdir(parents=True)
        shutil.copy(bootstrap.parent.parent / "envy.lua", caret.parent.parent)
        shutil.copy(bootstrap, caret)
        for launcher in (bootstrap, caret):
            with self.subTest(launcher=launcher):
                result = self._run_bootstrap(
                    launcher, ["version"], env_overrides={"ENVY_LAUNCHING": str(launcher).upper()}
                )
                self.assertEqual(1, result.returncode, result.stderr)
                self.assertIn("envy.bat started itself", result.stderr)
                self.assertEqual([], self._server.request_paths)

    @unittest.skipUnless(sys.platform == "win32", "envy.bat's System32 tools")
    def test_products_named_like_the_launchers_tools_never_run_for_it(self) -> None:
        """An activated shell puts the bin dir first on PATH, where products named curl, tar
        or certutil are shims of this very launcher. envy.bat runs System32's own: a cold,
        attested launch runs envy, and never itself, with curl asking for everything."""
        bootstrap = self._setup_attested_project(self._server.sums_pin)
        for name in ("curl.exe", "tar.exe", "certutil.exe", "powershell.exe"):
            shutil.copy(test_config.product_shim(), bootstrap.parent / name)
        path = os.pathsep.join((str(bootstrap.parent), os.environ["PATH"]))

        result = self._run_bootstrap(bootstrap, ["version"], env_overrides={"PATH": path})

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("started itself", result.stderr)
        self.assertIn("envy version", result.stderr)
        self.assertTrue(any(p.endswith("SHA256SUMS") for p in self._server.request_paths))
        self._assert_only_curl_asked()

    @unittest.skipIf(sys.platform == "win32", "the bash launcher's tools")
    def test_products_named_like_the_bash_launchers_tools_never_run_for_it(self) -> None:
        """An activated shell puts the bin dir first on PATH, where a product named curl or
        tar is this very launcher: running one would start the launch over, without end.
        Attested or unpinned, a cold launch runs the host's, and envy gets PATH back."""
        names = ("uname", "mktemp", "curl", "tar", "sed", "cut", "head", "tr", "rm", "chmod",
                 "sha256sum", "shasum", "openssl", "xattr", "aws")
        script = (self._project_root / "src/resources/product_script").read_text("utf-8")
        self._server.latest_body = b"1.2.3"
        ran = self._temp_dir / "ran"
        note = (f'echo "${{0##*/}}" >> "{ran}"\n'  # ends a launch that does start over
                f'if [ "$(/usr/bin/wc -l < "{ran}")" -gt 20 ]; then exit 1; fi\n')
        for header in (f'-- @envy version "1.2.3"\n-- @envy sha256sums "{self._server.sums_pin}"\n',
                       ""):
            with self.subTest(header=header):
                bootstrap = self._stamp_bootstrap(
                    self._write_project_with_header(header + '-- @envy bin "tools"'))
                for name in names:
                    text = script.replace("@@PRODUCT_NAME@@", name)
                    self._write_verbatim(bootstrap.parent / name,
                                         text.replace("set -Eeuo pipefail\n", note, 1))
                    (bootstrap.parent / name).chmod(0o755)
                path = os.pathsep.join((str(bootstrap.parent), os.environ["PATH"]))
                self._server.request_paths.clear()
                result = self._run_bootstrap(
                    bootstrap,
                    ["run", sys.executable, "-c", "import os; print(os.environ['PATH'])"],
                    # A version-stamped envy would go on to download the pin itself.
                    env_overrides={"PATH": path, "ENVY_NO_REEXEC": "1"},
                    cache_dir=self.make_temp_dir("cache"),
                )
                self.assertFalse(ran.exists(), "a product ran for the launcher")
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertTrue(result.stdout.strip().endswith(":" + path), result.stdout)
                archives = [p for p in self._server.request_paths if p.endswith(_EXT)]
                self.assertEqual(1, len(archives), self._server.request_paths)

    @unittest.skipUnless(sys.platform == "win32", "envy.bat's PowerShell fallback")
    def test_the_powershell_fallbacks_run_system32s(self) -> None:
        """curl failing, envy.bat falls back to PowerShell -- System32's, never a namesake
        ahead on PATH or in the caller's directory -- to resolve the latest version (an
        unpinned project) and to download."""
        fake = self._temp_dir / "fake"
        fake.mkdir()
        ran = self._temp_dir / "namesake-ran"
        for name in ("powershell.bat", "powershell.cmd"):  # an .exe would have to be one
            (fake / name).write_bytes(f'@echo x>"{ran}"\r\n@exit /b 1\r\n'.encode())
        path = os.pathsep.join((str(fake), os.environ["PATH"]))
        for manifest in ("simple.lua", "missing_version.lua"):
            with self.subTest(manifest=manifest):
                bootstrap = self._setup_test_project(manifest, fallback_version="9.9.9")
                result = self._run_bootstrap(
                    bootstrap, ["version"], cwd=fake,
                    env_overrides={"PATH": path, "ENVY_MIRROR": "http://127.0.0.1:1/none"})
                shutil.rmtree(bootstrap.parent.parent)
                namesake_ran = ran.exists()
                ran.unlink(missing_ok=True)
                self.assertNotEqual(0, result.returncode, result.stderr)
                self.assertFalse(namesake_ran, "a namesake powershell ran")

    def test_envy_bat_names_powershell_by_path_alone(self) -> None:
        """The fallbacks this host can't force -- sums, extract, hash -- read the same."""
        text = self._bootstrap_windows.read_text(encoding="utf-8")
        bare = re.findall(r"(?im)^(?!\s*rem\b).*?(?<![\\\w])powershell(?:\.exe)?\s+-", text)
        self.assertEqual([], bare)

    def test_a_cold_launch_carries_any_argument(self) -> None:
        """envy.bat looks through its arguments once it has downloaded envy: an unquoted `)`
        or an empty one ends neither that scan nor the script."""
        bootstrap = self._setup_test_project("simple.lua")
        show = "import sys; print(sys.argv[1:])"
        script = self._write_verbatim(bootstrap.parent.parent / "show.py", show)
        args = ["foo(1).zip", "a b)", "", "/?", "x=y"]
        manifest = bootstrap.parent.parent / "envy.lua"
        self._write_verbatim(manifest, '-- @envy version "1.2.3"\n-- @envy bin "tools"\n')
        result = self._run_bootstrap(
            bootstrap, ["run", sys.executable, str(script), *args])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertTrue(any(p.endswith(_EXT) for p in self._server.request_paths))
        self.assertEqual(repr(args), result.stdout.strip())

    @unittest.skipUnless(sys.platform == "win32", "envy.bat's :private_dir")
    def test_a_temp_that_takes_no_directory_fails_the_download_plainly(self) -> None:
        """Every name free, every mkdir refused: three tries, then a plain error."""
        bootstrap = self._setup_test_project("simple.lua")
        blocker = self._temp_dir / "a-file"
        blocker.write_bytes(b"")
        tmp = blocker / "tmp"  # under a file: nothing exists there, and nothing can
        result = self._run_bootstrap(
            bootstrap, ["version"], env_overrides=dict.fromkeys(("TEMP", "TMP"), str(tmp))
        )
        self.assertEqual(1, result.returncode, result.stderr)
        self.assertIn(f"ERROR: Could not create a temp directory under {tmp}", result.stderr)
        self.assertEqual([], self._archive_requests())

    @unittest.skipUnless(sys.platform == "win32", "envy.bat's own guard")
    def test_another_projects_launcher_runs_under_this_ones_launch(self) -> None:
        """`aws` may be another project's product, whose shim starts that project's
        envy.bat with this launch's flag inherited: it is not this script, so it runs. Its
        manifest stops it at the pin check, past the guard, before any envy binary."""
        other = self._temp_dir / "other"
        (other / "tools").mkdir(parents=True)
        self._write_verbatim(
            other / "envy.lua", '-- @envy version "other-project"\n\nPACKAGES = {}\n'
        )
        launcher = self._stamp_bootstrap(other / "tools" / "envy.bat")
        manifest = (
            '-- @envy version "5.6.7"\n'
            '-- @envy mirror "s3://fake-bucket/releases"\n\nPACKAGES = {}\n'
        )
        result, logfile = self._run_s3_bootstrap(
            manifest, aws_prelude=f'"%ComSpec%" /d /c ""{launcher}" version"\r\n'
        )
        self.assertNotIn("started itself", result.stderr)
        self.assertIn("got 'other-project'", result.stderr)
        log = self._mock_log(logfile)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}\nlog: {log}")
        self.assertIn("envy version", result.stderr)

    def test_bootstrap_caches_binary(self) -> None:
        """Test that bootstrap uses cached binary when present."""
        bootstrap = self._setup_test_project("simple.lua")
        cache_dir = self._temp_dir / "cache"

        # First run downloads (to temp, envy would self-deploy but we simulate it)
        result1 = self._run_bootstrap(bootstrap, ["version"], cache_dir)
        self.assertEqual(0, result1.returncode, f"stderr: {result1.stderr}")
        self.assertIn("Downloading envy", result1.stderr)
        self.assertIn("envy version", result1.stderr)

        # Manually populate cache to simulate envy self-deployment
        cached_binary = (
            cache_dir
            / "envy"
            / "1.2.3"
            / ("envy.exe" if sys.platform == "win32" else "envy")
        )
        cached_binary.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(self._envy_binary, cached_binary)
        if sys.platform != "win32":
            cached_binary.chmod(cached_binary.stat().st_mode | stat.S_IXUSR)

        # Second run uses cache (no download message)
        result2 = self._run_bootstrap(bootstrap, ["version"], cache_dir)
        self.assertEqual(0, result2.returncode, f"stderr: {result2.stderr}")
        self.assertNotIn("Downloading", result2.stderr)
        self.assertIn("envy version", result2.stderr)

    # --- the download's temp dir --------------------------------------------------
    #
    # A cold launcher has the download install itself (`cache --self-deploy`) and runs the
    # cache copy, so nothing is left in TMPDIR to pile up across versions and clones.

    def _scratch_tmp(self) -> tuple[Path, dict[str, str]]:
        """A TMPDIR of the test's own, so whatever a launcher leaves there is observable."""
        tmp = self._temp_dir / "tmp"
        tmp.mkdir()
        return tmp, dict.fromkeys(("TMPDIR", "TEMP", "TMP"), str(tmp))

    def _pin_served_version(self, bootstrap: Path) -> str:
        """Pin the served binary's own version: the one its self-deploy installs as."""
        version = test_config.get_envy_version()
        self._write_verbatim(
            bootstrap.parent.parent / "envy.lua",
            f'-- @envy version "{version}"\nPACKAGES = {{}}\n',
        )
        return version

    @staticmethod
    def _running_binary(stderr: str) -> Path:
        """The path `envy version` reports itself running from."""
        for line in stderr.splitlines():
            if line.startswith("envy version ") and line.endswith(")"):
                return Path(line[line.index("(") + 1 : -1])
        raise AssertionError(f"no version line in: {stderr}")

    def test_a_cold_bootstrap_runs_the_cache_copy_and_leaves_no_temp(self) -> None:
        bootstrap = self._setup_test_project("simple.lua")
        version = self._pin_served_version(bootstrap)
        tmp, env = self._scratch_tmp()

        result = self._run_bootstrap(bootstrap, ["version"], env_overrides=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("Downloading envy", result.stderr)
        self.assertNotIn("WARNING", result.stderr)
        cached = self._temp_dir / "cache" / "envy" / version / self._envy_binary.name
        self.assertEqual(cached.resolve(), self._running_binary(result.stderr).resolve())
        self.assertEqual([], list(tmp.iterdir()))

    @unittest.skipIf(sys.platform == "win32", "POSIX signals")
    def test_an_interrupted_download_leaves_no_temp(self) -> None:
        bootstrap = self._setup_test_project("simple.lua")
        for name in ("SIGINT", "SIGTERM", "SIGHUP"):
            with self.subTest(signal=name), socket.create_server(("127.0.0.1", 0)) as silent:
                silent.settimeout(20)
                tmp = self.make_temp_dir("tmp")
                env = {**os.environ, "TMPDIR": str(tmp),
                       "ENVY_CACHE_ROOT": str(self._temp_dir / "cache"),
                       "ENVY_MIRROR": f"http://127.0.0.1:{silent.getsockname()[1]}"}
                proc = subprocess.Popen([str(bootstrap), "version"], env=env,
                                        start_new_session=True, stderr=subprocess.DEVNULL)
                self.addCleanup(proc.kill)
                with silent.accept()[0] as asked:  # curl's request, never answered
                    asked.recv(1)
                    self.assertEqual(1, len(os.listdir(tmp)))
                    os.killpg(proc.pid, getattr(signal, name))  # as Ctrl-C and a hangup do
                    self.assertNotEqual(0, proc.wait(timeout=20))
                deadline = time.monotonic() + 5  # its `rm` can outlast a killed bash
                while os.listdir(tmp) and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertEqual([], os.listdir(tmp))

    def test_a_download_that_cannot_install_runs_and_keeps_only_itself(self) -> None:
        """An unwritable cache: the download runs from temp, minus its archive and sums."""
        blocker = self._temp_dir / "a-file"
        blocker.write_bytes(b"")  # a cache root beneath a file can never be created
        for pin in (None, self._server.sums_pin):
            with self.subTest(pinned=pin is not None):
                bootstrap = self._setup_attested_project(pin, test_config.get_envy_version())
                tmp = self.make_temp_dir("tmp")
                env = dict.fromkeys(("TMPDIR", "TEMP", "TMP"), str(tmp))

                result = self._run_bootstrap(
                    bootstrap, ["version"], cache_dir=blocker / "cache", env_overrides=env
                )

                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertNotIn("WARNING", result.stderr)
                running = self._running_binary(result.stderr).resolve()
                self.assertEqual(tmp.resolve(), running.parent.parent)
                self.assertEqual([running.parent.name], [p.name for p in tmp.iterdir()])
                self.assertEqual([running.name], [p.name for p in running.parent.iterdir()])

    @staticmethod
    def _cmd_random(seed: int, count: int) -> list[int]:
        """cmd's %RANDOM% draws: MSVC rand() seeded with the second cmd started."""
        state, draws = seed & 0xFFFFFFFF, []
        for _ in range(count):
            state = (state * 214013 + 2531011) & 0xFFFFFFFF
            draws.append((state >> 16) & 0x7FFF)
        return draws

    @unittest.skipUnless(sys.platform == "win32", "cmd's %RANDOM%")
    def test_launchers_started_together_never_share_a_temp_name(self) -> None:
        """Every cmd started in one second draws the same %RANDOM% sequence.

        So the Nth launcher of a busy second -- parallel CI jobs, a build fanning out --
        finds N-1 of its names taken. Taking every name the next seconds' launchers could
        draw stands in for that crowd: an unpinned cold launch, which resolves a version
        through both lookups and then downloads, must step past them all and touch none.
        """
        # The premise: were cmd to draw otherwise, the names below would guard nothing.
        before = int(time.time())
        drawn = subprocess.run(
            ["cmd.exe", "/d", "/c", "echo %RANDOM% %RANDOM%"],
            capture_output=True, text=True, check=True,
        ).stdout.split()
        self.assertIn(
            [int(d) for d in drawn],
            [self._cmd_random(s, 2) for s in range(before, int(time.time()) + 1)],
            "cmd's %RANDOM% is no longer rand() seeded with its start second",
        )

        version = test_config.get_envy_version()
        github = RedirectChainServer(
            [
                "/envy-package-manager/envy/releases/latest",
                f"/envy-package-manager/envy/releases/tag/v{version}",
            ]
        )
        github.start()
        self.addCleanup(github.stop)
        bootstrap = self._setup_test_project(
            "missing_version.lua", fallback_version="9.9.9", latest_url=github.entry_url
        )
        tmp, env = self._scratch_tmp()

        # Directories and files alike: a launcher writing a temp file it never claimed
        # clobbers, then deletes, a neighbor's.
        taken: dict[Path, bytes | None] = {}
        first = int(time.time())
        last = first + 20
        for seed in range(first, last):
            draws = self._cmd_random(seed, 40)
            for a, b in zip(draws, draws[1:]):  # every offset: earlier draws shift pairs
                taken[tmp / f"envy-{a}{b}"] = None
                for kind in ("latest", "effective"):
                    taken[tmp / f"envy-{kind}-{a}{b}.txt"] = b"a neighbor's\n"
        for path, body in taken.items():
            if body is None:
                path.mkdir(exist_ok=True)
            else:
                path.write_bytes(body)
        self.assertLess(int(time.time()), last - 1, "taking names outran their seconds")

        result = self._run_bootstrap(bootstrap, ["version"], env_overrides=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v{version}/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )
        for path, body in taken.items():
            if body is None:
                self.assertEqual([], list(path.iterdir()), path)
            else:
                self.assertEqual(body, path.read_bytes(), path)
        self.assertEqual(set(taken), set(tmp.iterdir()))

    def test_a_cold_bootstrap_repairs_a_truncated_cached_binary(self) -> None:
        """Types beside a binary that cannot run are not an install; the pass replaces it."""
        bootstrap = self._setup_test_project("simple.lua")
        version = self._pin_served_version(bootstrap)
        tmp, env = self._scratch_tmp()
        cached = self._temp_dir / "cache" / "envy" / version / self._envy_binary.name
        cached.parent.mkdir(parents=True)
        self._write_empty_executable(cached)
        (cached.parent / "envy.lua").write_bytes(b"")

        result = self._run_bootstrap(bootstrap, ["version"], env_overrides=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(cached.resolve(), self._running_binary(result.stderr).resolve())
        self.assertEqual([], list(tmp.iterdir()))

    def test_a_cold_local_project_installs_into_its_own_tree_from_anywhere(self) -> None:
        """The pass is anchored on the launcher, not the cwd, like the command after it."""
        version = test_config.get_envy_version()
        project, script = self._local_cache_project("cold-local", version=version)
        tmp, env = self._scratch_tmp()

        result = self._run_local(script, ["cache", "--root"], cwd=self._temp_dir, env_overrides=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual([], list(tmp.iterdir()))
        local = project / "out" / ".envy" / "envy" / version / self._envy_binary.name
        self.assertTrue(local.is_file())
        self.assertFalse((self._sandbox_user_wide_root() / "envy").exists())

    def test_a_cache_root_override_never_gets_the_launchers_install(self) -> None:
        """Under --cache-root the launcher's own tree is not asked for."""
        bootstrap = self._setup_test_project("simple.lua")
        self._pin_served_version(bootstrap)
        other = self._temp_dir / "other-cache"

        result = self._run_bootstrap(bootstrap, ["--cache-root", str(other), "version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse((self._temp_dir / "cache" / "envy").exists())

    def test_a_manifest_envy_rejects_gets_no_install(self) -> None:
        """envy places itself (#448): a --cache-root pass would put a binary in `./cache`."""
        version = test_config.get_envy_version()
        dest = self._write_project_with_header(
            f'-- @envy version "{version}"\n-- @envy cache-local "./cache"\n'
        )
        bootstrap = self._stamp_bootstrap(dest, version)

        result = self._run_local(bootstrap, ["cache", "--root"])

        self.assertNotEqual(0, result.returncode, f"stdout: {result.stdout}")
        self.assertIn("cache-local", result.stderr)
        self.assertFalse((dest.parent.parent / "cache").exists(), "installed where envy refuses")

    def test_a_launcher_that_disagrees_with_envy_says_so(self) -> None:
        """An install that lands elsewhere names both roots, then runs and keeps nothing."""
        bootstrap = self._setup_test_project("simple.lua")
        version = self._pin_served_version(bootstrap)
        tmp, env = self._scratch_tmp()
        anchor, moved = (
            ("\n:cache_resolved\n", '\n:cache_resolved\nset "ENVY_CACHE=!ENVY_CACHE!\\elsewhere"\n')
            if sys.platform == "win32"
            else ('\nif [[ -z "$ENVY_VERSION" ]]; then\n',
                  '\nENVY_CACHE="$ENVY_CACHE/elsewhere"\nif [[ -z "$ENVY_VERSION" ]]; then\n')
        )
        self._stamp_bootstrap(bootstrap, version, splice=(anchor, moved))

        result = self._run_bootstrap(bootstrap, ["version"], env_overrides=env)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn(f"installed itself in {self._temp_dir / 'cache'},", result.stderr)
        self.assertIn("elsewhere", result.stderr)
        installed = self._temp_dir / "cache" / "envy" / version / self._envy_binary.name
        self.assertEqual(installed.resolve(), self._running_binary(result.stderr).resolve())
        self.assertEqual([], list(tmp.iterdir()))

    def test_another_project_never_gets_this_launchers_install(self) -> None:
        version = test_config.get_envy_version()
        project, script = self._local_cache_project("this-one", version=version)
        other = self._temp_dir / "other"
        other.mkdir()
        self._write_verbatim(other / "envy.lua", "PACKAGES = {}\n")

        result = self._run_local(script, [f"--project={other}", "cache", "--root"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse((project / "out").exists())

    def _leave_local_cache(self, args: list[str]) -> None:
        project, script = self._local_cache_project("leave-local", test_config.get_envy_version())

        result = self._run_local(script, args)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse((project / "out").exists(), "the abandoned tree got a binary")

    def test_leaving_a_local_cache_installs_nothing_there(self) -> None:
        self._leave_local_cache(["-q", "cache", "--shared"])  # a global flag ahead of `cache`

    def test_leaving_a_local_cache_by_a_valued_flag_installs_nothing_there(self) -> None:
        self._leave_local_cache(["cache", "--shared=true"])

    def _shared_project(self, name: str, version: str) -> Path:
        """A project on the user-wide cache, and its launcher."""
        project = self._temp_dir / name
        (project / "tools").mkdir(parents=True)
        self._write_verbatim(
            project / "envy.lua",
            f'-- @envy version "{version}"\n-- @envy bin "tools"\nPACKAGES = {{}}\n',
        )
        return self._stamp_bootstrap(
            project / "tools" / ("envy.bat" if sys.platform == "win32" else "envy"), version
        )

    def test_leaving_the_shared_cache_installs_nothing_there(self) -> None:
        version = test_config.get_envy_version()
        script = self._shared_project("leave-shared", version)

        result = self._run_local(script, ["--verbose", "cache", "--local"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertFalse((self._sandbox_user_wide_root() / "envy" / version).exists())

    def test_a_cold_bootstrap_keeps_the_hook_restart_notice(self) -> None:
        """The pass leaves hooks to a cache-resolving command (not `version`), which says
        restart."""
        script = self._shared_project("hooks", test_config.get_envy_version())
        hook = self._sandbox_user_wide_root() / "shell" / "hook.zsh"
        hook.parent.mkdir(parents=True)
        hook.write_text("stale\n")

        result = self._run_local(script, ["cache", "--root"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("restart your shell", result.stderr)

    def test_bootstrap_relative_cache_anchors_to_manifest(self) -> None:
        """A relative cache directive resolves against the manifest, not the caller's cwd.

        find_manifest already walks from the script's own directory, so CACHE was the one
        thing left that drifted with the cwd -- into a fresh tree that refetches every
        package. Seed the manifest-anchored tree and run from an unrelated directory: only
        a correct resolution finds the seeded binary, and anything else downloads.
        """
        bootstrap = self._setup_test_project("relative_cache.lua")
        project_dir = bootstrap.parent.parent
        cached_binary = (
            project_dir
            / "relcache"
            / "envy"
            / "1.2.3"
            / ("envy.exe" if sys.platform == "win32" else "envy")
        )
        cached_binary.parent.mkdir(parents=True)
        shutil.copy(self._envy_binary, cached_binary)
        if sys.platform != "win32":
            cached_binary.chmod(cached_binary.stat().st_mode | stat.S_IXUSR)

        elsewhere = self._temp_dir / "elsewhere"
        elsewhere.mkdir()
        result = self._run_bootstrap(
            bootstrap, ["version"], set_cache_root=False, cwd=elsewhere
        )

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)
        self.assertNotIn("Downloading", result.stderr)
        self.assertFalse(
            (elsewhere / "relcache").exists(),
            "cache tree was anchored to the cwd",
        )

    def test_bootstrap_rejects_an_absolute_cache_local(self) -> None:
        """An absolute '@envy cache-local' is an error, not a path taken verbatim.

        cache-local names a project-local tree, so it is a relative literal by definition;
        an absolute cache root is ENVY_CACHE_ROOT's job. The launcher does not validate --
        recognizing the forms it rejects would need the very parser this change deleted --
        so it anchors, misses, and the binary it execs produces the error. That the error
        arrives at all is the contract; which layer authored it is not.

        Driven through `cache --root`, a command that resolves the project's cache. A
        manifest-free command like `version` does *not* fail here: it never reads the
        manifest, so an unrelated bad directive cannot break it.
        """
        project_dir = self._temp_dir / "project"
        bin_dir = project_dir / "tools"
        bin_dir.mkdir(parents=True)

        cache = self._temp_dir / "absolute-cache"
        value = str(cache).replace("\\", "\\\\")
        self._write_verbatim(
            project_dir / "envy.lua",
            f'-- @envy version "1.2.3"\n'
            f'-- @envy cache-local "{value}"\n'
            f"\nPACKAGES = {{}}\n",
        )
        bootstrap = self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy"), "1.2.3"
        )

        # Seed the binary where an absolute directive would have put it, so the test fails
        # loudly if the value is ever honored again instead of rejected.
        cached_binary = (
            cache / "envy" / "1.2.3" / ("envy.exe" if sys.platform == "win32" else "envy")
        )
        cached_binary.parent.mkdir(parents=True)
        shutil.copy(self._envy_binary, cached_binary)
        if sys.platform != "win32":
            cached_binary.chmod(cached_binary.stat().st_mode | stat.S_IXUSR)

        result = self._run_bootstrap(
            bootstrap, ["cache", "--root"], set_cache_root=False
        )

        self.assertNotEqual(0, result.returncode, f"stdout: {result.stdout}")
        self.assertIn("cache-local", result.stderr)

    def _write_project_with_header(self, header: str) -> Path:
        """A fresh project under its own name with `header` as its manifest's header."""
        project_dir = Path(self.make_temp_dir("project"))
        (project_dir / "tools").mkdir()
        self._write_verbatim(project_dir / "envy.lua", header + "\nPACKAGES = {}\n")
        return project_dir / "tools" / ("envy.bat" if sys.platform == "win32" else "envy")

    def _write_project_with_cache_local(self, version: str) -> Path:
        return self._write_project_with_header(
            f'-- @envy version "{version}"\n-- @envy cache-local "out/.envy"\n'
        )

    def test_bootstrap_refuses_an_envy_that_predates_the_cache_directives(self) -> None:
        """An older envy ignores cache-local and would silently use the shared cache.

        The worst failure mode in this area: the project asks for a hermetic tree, the old
        binary drops the unknown directive, installs everything into the user's home, and
        exits 0. This is a regression guard, since cache-posix *was* understood by old
        binaries -- so the launcher has to refuse before it downloads anything.
        """
        dest = self._write_project_with_cache_local("0.1.9")
        bootstrap = self._stamp_bootstrap(dest, "0.1.9", min_directive_version="0.2.0")

        result = self._run_bootstrap(
            bootstrap, ["cache", "--root"], set_cache_root=False
        )

        self.assertNotEqual(0, result.returncode, f"stdout: {result.stdout}")
        self.assertIn("cache-local", result.stderr)
        self.assertNotIn("Downloading", result.stderr)

    def test_bootstrap_allows_an_envy_at_the_minimum_version(self) -> None:
        """The guard is 'older than', not 'other than'."""
        dest = self._write_project_with_cache_local("0.2.0")
        bootstrap = self._stamp_bootstrap(dest, "0.2.0", min_directive_version="0.2.0")

        result = self._run_bootstrap(bootstrap, ["version"], set_cache_root=False)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_bootstrap_compares_version_fields_numerically(self) -> None:
        """0.10.0 is newer than 0.2.0; a string compare says otherwise."""
        dest = self._write_project_with_cache_local("0.10.0")
        bootstrap = self._stamp_bootstrap(dest, "0.10.0", min_directive_version="0.2.0")

        result = self._run_bootstrap(bootstrap, ["version"], set_cache_root=False)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_bootstrap_lets_a_dev_build_through_the_version_guard(self) -> None:
        """0.0.0 is built from a working tree, so its support cannot be read off a number.

        reexec_should() in src/reexec.cpp lets a 0.0.0 self through for the same reason.
        """
        dest = self._write_project_with_cache_local("0.0.0")
        bootstrap = self._stamp_bootstrap(dest, "0.0.0", min_directive_version="0.2.0")

        result = self._run_bootstrap(bootstrap, ["version"], set_cache_root=False)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

    def test_bootstrap_uses_fallback_when_version_missing(self) -> None:
        """Test that bootstrap resolves a version when @envy version is missing.

        With no envy held, no mirror `latest` or GitHub, that is FALLBACK_VERSION.
        The mock server serves any .tar.gz path, so whichever version is resolved works.
        """
        bootstrap = self._setup_test_project(
            "missing_version.lua", fallback_version="9.9.9"
        )
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)

    def _hold_envy(self, versions: dict[str, bytes | None]) -> Path:
        """A cache holding each version: the real envy for None, else these bytes."""
        cache_dir = self._temp_dir / "cache"
        for version, content in versions.items():
            exe = cache_dir / "envy" / version / ("envy.exe" if sys.platform == "win32" else "envy")
            exe.parent.mkdir(parents=True)
            if content is None:
                shutil.copy(self._envy_binary, exe)
            else:
                exe.write_bytes(content)
            exe.chmod(exe.stat().st_mode | stat.S_IXUSR)
        return cache_dir

    def test_an_unpinned_project_runs_the_newest_envy_held(self) -> None:
        # By field, not by text, and past what could not run. The broken ones would fail.
        cache_dir = self._hold_envy({"5.9.0": b"broken", "5.10.0": None, "5.10.0-rc1": b"broken",
                                     "6.0.0": b"", "notes": b"broken"})
        (cache_dir / "envy" / "7.0.0").mkdir()
        bootstrap = self._setup_test_project("missing_version.lua", fallback_version="9.9.9")
        result = self._run_bootstrap(bootstrap, ["version"], cache_dir)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("Downloading", result.stderr)
        self.assertIn("envy version", result.stderr)

    def test_a_pin_wins_over_a_newer_envy_held(self) -> None:
        cache_dir = self._hold_envy({"1.2.3": None, "7.7.7": b"broken"})
        bootstrap = self._setup_test_project("simple.lua")
        result = self._run_bootstrap(bootstrap, ["version"], cache_dir)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertNotIn("Downloading", result.stderr)
        self.assertIn("envy version", result.stderr)

    def test_a_cache_that_lost_its_envy_downloads_one(self) -> None:
        cache_dir = self._temp_dir / "cache"
        (cache_dir / "envy" / "0.0.1").mkdir(parents=True)
        bootstrap = self._setup_test_project("missing_version.lua", fallback_version="9.9.9")
        result = self._run_bootstrap(bootstrap, ["version"], cache_dir)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("Downloading", result.stderr)
        self.assertIn("envy version", result.stderr)

    def test_bootstrap_refuses_a_malformed_pinned_version(self) -> None:
        """A pin envy would reject stops the launcher before any network (#448)."""
        for line in ('-- @envy version " 1.2.3 "', '-- @envy version "1.2"',
                     '-- @envy version "1.2.3/../9.9.9"', '-- @envy version ""',
                     '-- @envy version "1.2.3', "-- @envy version 1.2.3"):
            with self.subTest(line=line):
                self._server.request_paths.clear()
                bootstrap = self._stamp_bootstrap(self._write_project_with_header(line + "\n"))
                result = self._run_bootstrap(bootstrap, ["version"])

                self.assertNotEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertIn("@envy version", result.stderr)
                self.assertNotIn("Downloading", result.stderr)
                self.assertEqual([], self._server.request_paths)
                self.assertEqual([], self._github.requested)

    def test_bootstrap_refuses_what_envy_rejects_before_any_network(self) -> None:
        """Each line, after a valid pin, is one envy refuses; the launcher must refuse it first."""
        lines = ['--@envy mirror "https://m"', '-- @envy mirror"https://m"',
                 '-- @envy Mirror "https://m"', '-- @envy cache_local "c"', '-- @envyish "c"',
                 '-- @envy mirror "" -- later', '-- @envy cache-local " c"',
                 '-- @envy bin "tools"\n-- @envy bin "tools"']
        if sys.platform != "win32":  # delayed expansion eats `!` before envy.bat can see it
            lines.append('-- @envy cache-local "c!"')
        for line in lines:
            with self.subTest(line=line):
                self._server.request_paths.clear()
                bootstrap = self._stamp_bootstrap(
                    self._write_project_with_header(f'-- @envy version "1.2.3"\n{line}\n')
                )
                result = self._run_bootstrap(bootstrap, ["version"])

                self.assertNotEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertIn("'@envy' directive", result.stderr)
                self.assertEqual([], self._server.request_paths)
                self.assertEqual([], self._github.requested)

    def test_bootstrap_refuses_a_repeated_sums_pin(self) -> None:
        """A second `sha256sums` -- empty or not -- replaced the pin and skipped attestation."""
        pin = f'-- @envy version "1.2.3"\n-- @envy sha256sums "{self._server.sums_pin}"\n'
        for again in ('-- @envy sha256sums ""', f'-- @envy sha256sums "{self._server.sums_pin}"'):
            with self.subTest(again=again):
                self._server.request_paths.clear()
                bootstrap = self._stamp_bootstrap(
                    self._write_project_with_header(pin + again + "\n")
                )
                result = self._run_bootstrap(bootstrap, ["version"])

                self.assertNotEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertIn("sha256sums", result.stderr)
                self.assertEqual([], self._server.request_paths)

    def test_bootstrap_requests_correct_architecture(self) -> None:
        """Test that bootstrap constructs the download URL with the correct arch."""
        bootstrap = self._setup_test_project("simple.lua")
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

        expected = f"/v1.2.3/envy-{_OS_NAME}-{_ARCH}{_EXT}"
        self.assertEqual(1, len(self._server.request_paths))
        self.assertEqual(expected, self._server.request_paths[0])

    # --- where the header ends ---------------------------------------------------------
    #
    # The launchers read the same header parse_envy_meta does: comments and blank lines, up
    # to the first line of code, with no line cap. The cap they used to apply cut both ways
    # -- it dropped directives under a long preamble and honored directive-shaped comments
    # sitting in the body -- and either way the launcher resolved a version or a mirror the
    # binary it execs would not.

    def test_bootstrap_ignores_a_version_below_the_first_code_line(self) -> None:
        bootstrap = self._setup_test_project("below_first_code_line.lua")
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v1.2.3/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_ignores_a_mirror_below_the_first_code_line(self) -> None:
        """The body directive names an unroutable mirror, so honoring it is visible.

        With ENVY_MIRROR dropped, resolution falls to DEFAULT_MIRROR, which the fixture
        stamps at the redirect stub's 404 path -- so the failure names the URL that was
        actually used, and a body comment steering the bootstrap fetch cannot hide.
        """
        bootstrap = self._setup_test_project("below_first_code_line.lua")
        result = self._run_bootstrap(bootstrap, ["version"], set_mirror=False)

        self.assertNotEqual(0, result.returncode, f"stdout: {result.stdout}")
        self.assertIn("upstream-not-a-mirror", result.stderr)
        self.assertNotIn("127.0.0.1:1/", result.stderr)

    def test_bootstrap_parses_an_indented_directive(self) -> None:
        bootstrap = self._setup_test_project(
            "indented_directives.lua", fallback_version="9.9.9"
        )
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v3.2.1/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_parses_a_directive_past_the_twentieth_line(self) -> None:
        bootstrap = self._setup_test_project(
            "long_preamble.lua", fallback_version="9.9.9"
        )
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v4.5.6/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_parses_a_crlf_manifest(self) -> None:
        """A CRLF checkout must not carry `\\r` into the version or end the header early."""
        bootstrap = self._setup_test_project(
            "crlf_directives.lua", fallback_version="9.9.9"
        )
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v5.4.3/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_ends_the_header_at_a_semicolon_led_line(self) -> None:
        """Lua's empty statement is code, so the version under it is not a directive.

        A distinct fallback from either directive, so a scan that took neither is not
        mistaken for one that stopped in the right place.
        """
        bootstrap = self._setup_test_project(
            "semicolon_ends_header.lua", fallback_version="8.8.8"
        )
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v1.2.3/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_parses_a_manifest_that_is_only_a_header(self) -> None:
        """No code line and no trailing newline: the header runs to end of file."""
        bootstrap = self._setup_test_project("header_only.lua", fallback_version="9.9.9")
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v6.5.4/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_ends_the_header_at_a_block_comment_continuation(self) -> None:
        """`  still inside it ]]` starts no `--`, so it ends the header like any code line.

        The directive under it is therefore not one, and resolution falls through to the
        stamped fallback -- which is what the binary does with the same bytes.
        """
        bootstrap = self._setup_test_project(
            "block_comment_ends_header.lua", fallback_version="1.2.3"
        )
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v1.2.3/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_reads_a_directive_inside_a_block_comment(self) -> None:
        """The line starts with `--`, so both parsers take it. Pinned, not endorsed."""
        bootstrap = self._setup_test_project(
            "directive_inside_block_comment.lua", fallback_version="9.9.9"
        )
        self._server.request_paths.clear()
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v7.6.5/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    # --- version resolution over the network ---------------------------------------
    #
    # Priority: `@envy version` > the newest held > $MIRROR/latest > the GitHub redirect
    # > FALLBACK_VERSION. Only the two network tiers can resolve a string that is not a
    # version, and a `v<that>/` URL 404s at download time -- reported as a 403 by any mirror
    # bucket without s3:ListBucket.

    def _archive_requests(self) -> list[str]:
        return [p for p in self._server.request_paths if p.endswith(_EXT)]

    def test_bootstrap_follows_a_multi_hop_releases_latest_redirect(self) -> None:
        """The tag lives at the end of the chain, not in the first Location header.

        Renaming a repo or moving it between orgs makes GitHub answer /releases/latest with
        a redirect to the *new* /releases/latest, so hop 1's trailing path segment is the
        literal string `latest`. Reading it produced a `vlatest/` download URL.
        """
        bootstrap = self._setup_test_project(
            "missing_version.lua",
            fallback_version="9.9.9",
            latest_url=self._github.entry_url,
        )
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v4.5.6/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )
        # Every hop, so a script that stopped early cannot pass by coincidence.
        self.assertEqual(self._github.paths, self._github.requested)

    def test_bootstrap_rejects_a_redirect_that_never_reaches_a_tag(self) -> None:
        """A chain ending somewhere other than /releases/tag/vX.Y.Z resolves nothing."""
        stub = RedirectChainServer(["/envy-package-manager/envy/releases/latest"])
        stub.start()
        self.addCleanup(stub.stop)

        bootstrap = self._setup_test_project(
            "missing_version.lua", fallback_version="9.9.9", latest_url=stub.entry_url
        )
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("implausible envy version 'latest'", result.stderr)
        self.assertEqual(
            [f"/v9.9.9/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_rejects_a_nonsense_mirror_latest(self) -> None:
        """A mirror `latest` holding something that is not a version is not a version."""
        self._server.latest_body = b"latest"
        bootstrap = self._setup_test_project(
            "missing_version.lua", fallback_version="9.9.9"
        )
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("implausible envy version 'latest'", result.stderr)
        self.assertEqual(
            [f"/v9.9.9/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )

    def test_bootstrap_resolves_from_an_https_mirror_latest(self) -> None:
        """An https mirror answers for itself, so github is never consulted.

        The body carries no trailing newline, matching what `envy mirror-envy` publishes.
        """
        self._server.latest_body = b"4.4.4"
        bootstrap = self._setup_test_project(
            "missing_version.lua",
            fallback_version="9.9.9",
            latest_url=self._github.entry_url,
        )
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v4.4.4/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._archive_requests()
        )
        self.assertEqual([], self._github.requested)

    def test_bootstrap_with_a_pinned_version_never_contacts_github(self) -> None:
        """`@envy version` resolves with no network at all beyond the download itself."""
        bootstrap = self._setup_test_project(
            "simple.lua", latest_url=self._github.entry_url
        )
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            [f"/v1.2.3/envy-{_OS_NAME}-{_ARCH}{_EXT}"], self._server.request_paths
        )
        self.assertEqual([], self._github.requested)

    # --- s3:// mirrors ------------------------------------------------------------

    def _run_s3_bootstrap(
        self,
        manifest: str,
        *,
        version: str = "5.6.7",
        prefix: str = "releases",
        seed: bool = True,
        extra_env: dict[str, str] | None = None,
        aws_prelude: str = "",
    ) -> tuple[subprocess.CompletedProcess[str], Path]:
        bindir, s3root, logfile = self._install_mock_aws(aws_prelude)
        if seed:
            self._seed_s3_release(s3root, prefix, version)

        project_dir = self._temp_dir / "project"
        bin_dir = project_dir / "tools"
        bin_dir.mkdir(parents=True)
        self._write_verbatim(project_dir / "envy.lua", manifest)

        dest = self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy"), "0.0.1"
        )

        env = self._mock_aws_env(bindir, s3root, logfile)
        if extra_env:
            env.update(extra_env)
        result = self._run_bootstrap(dest, ["version"], env_overrides=env, set_mirror=False)
        return result, logfile

    def _mock_log(self, logfile: Path) -> str:
        # Asserted separately from its contents: a missing log means PATH injection failed
        # and a real aws ran, which is a different bug from a wrong object key.
        self.assertTrue(
            logfile.exists(),
            "mock aws was never invoked -- PATH injection failed and a real aws CLI may "
            "have run",
        )
        return logfile.read_text()

    def test_bootstrap_s3_mirror_downloads_via_aws_cli(self) -> None:
        """An s3:// mirror shells out to aws, never to curl."""
        manifest = (
            '-- @envy version "5.6.7"\n'
            '-- @envy mirror "s3://fake-bucket/releases"\n\nPACKAGES = {}\n'
        )
        result, logfile = self._run_s3_bootstrap(manifest)
        log = self._mock_log(logfile)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}\nlog: {log}")
        self.assertIn("envy version", result.stderr)
        self.assertIn(
            f"s3://fake-bucket/releases/v5.6.7/envy-{_OS_NAME}-{_ARCH}{_EXT}", log
        )
        # Proves the http branch was not taken as well.
        self.assertEqual([], self._server.request_paths)

    def test_bootstrap_s3_mirror_resolves_version_from_mirror_latest(self) -> None:
        """With no @envy version, the mirror's own `latest` answers -- not github.com."""
        manifest = (
            '-- @envy mirror "s3://fake-bucket/releases"\n\nPACKAGES = {}\n'
        )
        result, logfile = self._run_s3_bootstrap(manifest)
        log = self._mock_log(logfile)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}\nlog: {log}")
        self.assertIn("s3://fake-bucket/releases/latest", log)
        self.assertIn(
            f"s3://fake-bucket/releases/v5.6.7/envy-{_OS_NAME}-{_ARCH}{_EXT}", log
        )
        self.assertNotIn("0.0.1", log)  # the stamped fallback was not used

    def test_bootstrap_s3_mirror_bucket_root_prefix(self) -> None:
        """A bucket-root mirror produces keys with no leading prefix and no double slash."""
        manifest = (
            '-- @envy version "5.6.7"\n'
            '-- @envy mirror "s3://fake-bucket"\n\nPACKAGES = {}\n'
        )
        result, logfile = self._run_s3_bootstrap(manifest, prefix="")
        log = self._mock_log(logfile)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}\nlog: {log}")
        self.assertIn(f"s3://fake-bucket/v5.6.7/envy-{_OS_NAME}-{_ARCH}{_EXT}", log)
        self.assertNotIn("//v5.6.7", log)

    def test_bootstrap_s3_mirror_trailing_slash_does_not_double(self) -> None:
        """A trailing slash on the mirror must not mint a distinct //-containing key."""
        manifest = (
            '-- @envy version "5.6.7"\n'
            '-- @envy mirror "s3://fake-bucket/releases/"\n\nPACKAGES = {}\n'
        )
        result, logfile = self._run_s3_bootstrap(manifest)
        log = self._mock_log(logfile)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}\nlog: {log}")
        self.assertNotIn("releases//", log)

    def test_bootstrap_s3_mirror_missing_object_fails_clearly(self) -> None:
        """A missing object reports the URL rather than falling through to exec."""
        manifest = (
            '-- @envy version "9.9.9"\n'
            '-- @envy mirror "s3://fake-bucket/releases"\n\nPACKAGES = {}\n'
        )
        result, logfile = self._run_s3_bootstrap(manifest, seed=False)
        self._mock_log(logfile)

        self.assertNotEqual(0, result.returncode)
        self.assertIn("Failed to download envy", result.stderr)

    def test_bootstrap_env_mirror_overrides_manifest_mirror(self) -> None:
        """ENVY_MIRROR beats @envy mirror, matching the runtime resolver in reexec.cpp."""
        bindir, s3root, logfile = self._install_mock_aws()
        project_dir = self._temp_dir / "project"
        bin_dir = project_dir / "tools"
        bin_dir.mkdir(parents=True)
        # The manifest points at a bucket the mock cannot serve; the env var points at the
        # http server. If the manifest won, aws would be invoked and the run would fail.
        self._write_verbatim(
            project_dir / "envy.lua",
            '-- @envy version "1.2.3"\n'
            '-- @envy mirror "s3://wrong-bucket/nope"\n\nPACKAGES = {}\n',
        )
        dest = self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy")
        )

        result = self._run_bootstrap(
            dest, ["version"], env_overrides=self._mock_aws_env(bindir, s3root, logfile)
        )

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)
        self.assertFalse(
            logfile.exists(),
            f"aws was invoked, so the manifest mirror won over ENVY_MIRROR: "
            f"{logfile.read_text() if logfile.exists() else ''}",
        )
        self.assertNotEqual([], self._server.request_paths)

    @unittest.skipIf(
        sys.platform == "win32", "PATH minimization to exclude a real aws.exe is fragile"
    )
    def test_bootstrap_s3_mirror_without_aws_reports_missing_cli(self) -> None:
        """s3:// without the AWS CLI must say so, not fail obscurely."""
        project_dir = self._temp_dir / "project"
        bin_dir = project_dir / "tools"
        bin_dir.mkdir(parents=True)
        self._write_verbatim(
            project_dir / "envy.lua",
            '-- @envy version "1.2.3"\n'
            '-- @envy mirror "s3://fake-bucket/releases"\n\nPACKAGES = {}\n',
        )
        dest = self._stamp_bootstrap(bin_dir / "envy")

        # AWS CLI v2 installs to /usr/local/bin, so a minimal PATH excludes it while still
        # providing the coreutils the script needs.
        result = self._run_bootstrap(
            dest, ["version"], env_overrides={"PATH": "/usr/bin:/bin"}, set_mirror=False
        )

        self.assertNotEqual(0, result.returncode)
        self.assertIn("aws CLI was not found", result.stderr)

    def test_bootstrap_fails_without_manifest(self) -> None:
        """Test that bootstrap fails gracefully when envy.lua is not found."""
        project_dir = self._temp_dir / "no-manifest"
        bin_dir = project_dir / "tools"
        project_dir.mkdir(parents=True)
        bin_dir.mkdir(parents=True)

        bootstrap_dest = self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy"), "1.0.0"
        )

        env = os.environ.copy()
        env["ENVY_MIRROR"] = f"http://127.0.0.1:{self._port}"
        env["ENVY_CACHE_ROOT"] = str(self._temp_dir / "cache")

        if sys.platform == "win32":
            cmd = ["cmd.exe", "/c", str(bootstrap_dest), "version"]
        else:
            cmd = [str(bootstrap_dest), "version"]

        result = test_config.run(
            cmd, capture_output=True, text=True, env=env, cwd=project_dir, timeout=30
        )

        self.assertNotEqual(0, result.returncode)
        self.assertIn("envy.lua", result.stderr.lower())

    # --- attestation (@envy sha256sums) ------------------------------------------
    #
    # The chain: the manifest pins SHA256SUMS's own hash, SHA256SUMS names the archive's
    # hash, the archive is what gets executed. Break any link and the bootstrap must refuse
    # to exec rather than degrade to an unverified download.

    def _setup_attested_project(
        self,
        pin: str | None,
        version: str | None = "1.2.3",
    ) -> Path:
        """Write a manifest with an optional sums pin, plus the bootstrap script."""
        project_dir = self._temp_dir / "project"
        bin_dir = project_dir / "tools"
        bin_dir.mkdir(parents=True, exist_ok=True)

        lines = []
        if version is not None:
            lines.append(f'-- @envy version "{version}"')
        if pin is not None:
            lines.append(f'-- @envy sha256sums "{pin}"')
        self._write_verbatim(
            project_dir / "envy.lua", "\n".join(lines) + "\n\nPACKAGES = {}\n"
        )

        return self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy")
        )

    def test_bootstrap_attests_a_matching_archive(self) -> None:
        bootstrap = self._setup_attested_project(self._server.sums_pin)
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)
        # Proves the sums file was actually consulted, not that verification was skipped.
        self.assertTrue(
            any(p.endswith("SHA256SUMS") for p in self._server.request_paths),
            f"SHA256SUMS was never fetched: {self._server.request_paths}",
        )

    def test_bootstrap_rejects_a_tampered_archive(self) -> None:
        """Mirror serves modified archive bytes but an untouched SHA256SUMS."""
        self._server.corrupt_archive = True
        bootstrap = self._setup_attested_project(self._server.sums_pin)

        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertNotEqual(0, result.returncode)
        self.assertIn("attestation", result.stderr.lower())
        # The whole point: nothing ran. A corrupted archive that still extracted and exec'd
        # would make the check decorative.
        self.assertNotIn("envy version", result.stderr)

    def test_bootstrap_rejects_a_tampered_sums_file(self) -> None:
        """Mirror rewrites the archive *and* SHA256SUMS; only the manifest pin catches it."""
        pin = self._server.sums_pin  # captured before the mirror is rewritten
        self._server.corrupt_archive = True
        corrupted = self._server.pristine_archive + b"corrupted"
        digest = hashlib.sha256(corrupted).hexdigest()
        self._server.sums_body = (
            f"{digest}  {self._server.host_archive_name}\n".encode()
        )

        bootstrap = self._setup_attested_project(pin)
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertNotEqual(0, result.returncode)
        self.assertIn("sha256sums", result.stderr.lower())
        self.assertNotIn("envy version", result.stderr)

    def test_bootstrap_rejects_sums_without_an_entry_for_this_platform(self) -> None:
        self._server.sums_body = (
            f"{'a' * 64}  envy-some-other-platform.tar.gz\n".encode()
        )
        bootstrap = self._setup_attested_project(self._server.sums_pin)

        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertNotEqual(0, result.returncode)
        self.assertIn("no entry", result.stderr.lower())

    def test_bootstrap_fails_when_pinned_sums_are_unavailable(self) -> None:
        """A mirror without SHA256SUMS cannot satisfy a pin, so the run must stop."""
        self._server.serve_sums = False
        bootstrap = self._setup_attested_project(self._server.sums_pin)

        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertNotEqual(0, result.returncode)
        self.assertIn("SHA256SUMS", result.stderr)
        self.assertNotIn("envy version", result.stderr)

    def test_bootstrap_rejects_a_pin_without_a_pinned_version(self) -> None:
        """A sums pin names one release, so a dynamically resolved version cannot use it.

        Fails before any network traffic: silently skipping verification would be worse
        than having no pin, because the manifest still advertises attestation.
        """
        bootstrap = self._setup_attested_project(self._server.sums_pin, version=None)

        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertNotEqual(0, result.returncode)
        self.assertIn("@envy version", result.stderr)
        self.assertEqual([], self._server.request_paths)

    def test_bootstrap_without_a_pin_does_not_fetch_sums(self) -> None:
        """Attestation is opt-in: an unpinned manifest keeps working, and pays nothing."""
        self._server.serve_sums = False  # would 404 if the script asked for it
        bootstrap = self._setup_attested_project(None)

        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)
        self.assertFalse(
            any(p.endswith("SHA256SUMS") for p in self._server.request_paths),
            f"unpinned bootstrap fetched SHA256SUMS: {self._server.request_paths}",
        )

    def test_bootstrap_accepts_an_uppercase_pin(self) -> None:
        """certutil and Get-FileHash emit uppercase, so a hand-pasted pin often is."""
        bootstrap = self._setup_attested_project(self._server.sums_pin.upper())
        result = self._run_bootstrap(bootstrap, ["version"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertIn("envy version", result.stderr)

    # --- borrowing an envy binary from the user-wide cache --------------------------
    # A local cache constrains *writes*: a local tree reads the user-wide one for a binary.

    _LOCAL_CACHE_BIN = "tools"

    def _local_cache_project(
        self,
        name: str,
        version: str = "1.2.3",
        extra_directives: str = "",
        markers: tuple[str, ...] = (),
        **stamp_kwargs,
    ) -> tuple[Path, Path]:
        """A `cache-local` project and its launcher. Returns (project_dir, script)."""
        project = self._temp_dir / name
        bin_dir = project / self._LOCAL_CACHE_BIN
        bin_dir.mkdir(parents=True)
        header = f'-- @envy version "{version}"\n' if version else ""
        self._write_verbatim(
            project / "envy.lua",
            header
            + f'-- @envy bin "{self._LOCAL_CACHE_BIN}"\n'
            + '-- @envy cache-local "out/.envy"\n'
            + extra_directives
            + "PACKAGES = {}\n",
        )
        for marker in markers:
            self._write_verbatim(project / marker, "")
        script = self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy"),
            version or "1.2.3",
            **stamp_kwargs,
        )
        return project, script

    def _sandbox_user_wide_root(self) -> Path:
        """The user-wide root `_run_bootstrap(set_cache_root=False)` resolves to."""
        return test_config.sandbox_user_wide_root(
            test_config.sandbox_home_env(self._temp_dir / "home")
        )

    def _run_local(self, script: Path, args: list[str], **kwargs):
        return self._run_bootstrap(script, args, set_cache_root=False, **kwargs)

    def test_cache_shared_borrows_an_existing_envy_and_leaves_no_local_tree(self) -> None:
        """The reported case: opting a fresh clone out of its local cache costs nothing.

        The launcher used to miss the empty local tree, download 20 MB, self-deploy it into
        the very directory the user was abandoning, and then download it a second time on
        the next command because the shared tree still lacked it.
        """
        project, script = self._local_cache_project("optout")
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")

        result = self._run_local(script, ["cache", "--shared"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual([], self._archive_requests(), "downloaded an envy it already had")
        self.assertNotIn("Downloading envy", result.stderr)
        self.assertFalse(
            (project / "out").exists(),
            "opting out of the local cache created the local cache",
        )
        self.assertTrue((project / ".envy-cache-shared").is_file())

    def test_cache_shared_with_a_new_version_lands_in_the_user_wide_tree(self) -> None:
        """One download, into the tree the project is about to start using."""
        project, script = self._local_cache_project("optout-newver", version="2.5.0")
        user_wide = self._sandbox_user_wide_root()
        test_config.seed_cached_envy(user_wide, "1.2.3")  # some other version

        result = self._run_local(script, ["cache", "--shared"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, len(self._archive_requests()), self._server.request_paths)
        deployed = user_wide / "envy" / test_config.get_envy_version()
        self.assertTrue(deployed.is_dir(), f"nothing deployed under {user_wide}")
        self.assertFalse((project / "out").exists())

    def test_a_local_project_self_deploys_from_the_borrowed_binary(self) -> None:
        """Borrowing is read-only; the local tree still ends up self-contained.

        This is what keeps a populated `out/.envy` tarball runnable on a box with no
        user-wide cache at all.
        """
        project, script = self._local_cache_project("borrow")
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")

        result = self._run_local(script, ["cache", "--root"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual([], self._archive_requests())
        local_deploy = (
            project / "out" / ".envy" / "envy" / test_config.get_envy_version()
        )
        self.assertTrue(local_deploy.is_dir(), f"expected a deploy at {local_deploy}")

    def test_a_sums_pin_fails_closed_and_downloads(self) -> None:
        """A pinned project must not run bytes it never attested.

        The cache fast path never re-hashes, and the user-wide tree is written by every
        other project on the box -- so the pin, not the tree, is the trust boundary.
        """
        _, script = self._local_cache_project(
            "pinned",
            extra_directives=f'-- @envy sha256sums "{self._server.sums_pin}"\n',
        )
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")

        result = self._run_local(script, ["cache", "--root"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, len(self._archive_requests()), self._server.request_paths)
        self.assertTrue(
            any(p.endswith("SHA256SUMS") for p in self._server.request_paths),
            f"pinned bootstrap skipped attestation: {self._server.request_paths}",
        )

    # --- ENVY_CACHE_MODE_OVERRIDE: the launcher has to look where envy installs itself ---

    def _run_mode(self, script: Path, mode: str, args: list[str]):
        return self._run_local(script, args, env_overrides={"ENVY_CACHE_MODE_OVERRIDE": mode})

    def test_a_shared_mode_override_downloads_once_into_the_user_wide_tree(self) -> None:
        """A launcher blind to the override looked in `out/.envy` while envy installed itself
        user-wide: with a sums pin barring the borrow, every single run downloaded again."""
        pin = f'-- @envy sha256sums "{self._server.sums_pin}"\n'
        # The served binary's own version: the one it deploys as, so a second run can hit.
        version = test_config.get_envy_version()
        for name, extra in (("mode-shared", ""), ("mode-shared-pinned", pin)):
            with self.subTest(project=name):
                self._server.request_paths.clear()
                test_config.rmtree(self._sandbox_user_wide_root())
                project, script = self._local_cache_project(
                    name, version=version, extra_directives=extra)

                for run in ("first", "second"):
                    result = self._run_mode(script, "shared", ["cache", "--root"])
                    self.assertEqual(0, result.returncode, f"{run}: {result.stderr}")
                    self.assertEqual(
                        str(self._sandbox_user_wide_root()), result.stdout.strip(), run)
                    self.assertNotIn("this launcher looks in", result.stderr, run)
                    self.assertEqual(1, len(self._archive_requests()), run)
                self.assertFalse((project / "out").exists(), "the local tree was created")

    def test_a_shared_mode_override_runs_the_user_wide_envy(self) -> None:
        """Pinned included: shared is this project's own root now, not a borrowed one."""
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")
        project, script = self._local_cache_project(
            "mode-shared-seeded",
            extra_directives=f'-- @envy sha256sums "{self._server.sums_pin}"\n')

        result = self._run_mode(script, "shared", ["cache", "--root"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual([], self._server.request_paths)
        self.assertFalse((project / "out").exists())

    def test_an_unpinned_project_runs_the_newest_envy_the_mode_override_reaches(self) -> None:
        """Blind to the override, the launcher finds `out/.envy` empty and asks the mirror."""
        for held in ("5.9.0", "5.10.0"):
            test_config.seed_cached_envy(self._sandbox_user_wide_root(), held)
        (self._sandbox_user_wide_root() / "envy" / "5.9.0").joinpath(
            "envy.exe" if sys.platform == "win32" else "envy").write_bytes(b"broken")
        project, script = self._local_cache_project("mode-unpinned", version="")

        result = self._run_mode(script, "shared", ["cache", "--root"])

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(self._sandbox_user_wide_root()), result.stdout.strip())
        self.assertEqual([], self._server.request_paths)
        self.assertFalse((project / "out").exists())

    def test_a_local_mode_override_downloads_once_into_the_project(self) -> None:
        """A manifest with no cache directives; nothing may reach the user-wide tree."""
        script = self._write_project_with_header(
            f'-- @envy version "{test_config.get_envy_version()}"\n-- @envy bin "tools"\n')
        self._stamp_bootstrap(script, "1.2.3")
        project = script.parent.parent

        for run in ("first", "second"):
            result = self._run_mode(script, "local", ["cache", "--root"])
            self.assertEqual(0, result.returncode, f"{run}: {result.stderr}")
            self.assertEqual(
                (project / ".envy" / "cache").resolve(), Path(result.stdout.strip()).resolve())
            self.assertEqual(1, len(self._archive_requests()), run)
        self.assertFalse(self._sandbox_user_wide_root().exists())

    def test_a_recorded_mode_outranks_the_mode_override(self) -> None:
        """`envy cache --local` through the launcher, then every later run under the override."""
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")
        project, script = self._local_cache_project("mode-marker")

        result = self._run_mode(script, "shared", ["cache", "--local"])
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertTrue((project / ".envy-cache-local").is_file())

        result = self._run_mode(script, "shared", ["cache", "--root"])
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(
            (project / "out" / ".envy").resolve(), Path(result.stdout.strip()).resolve())
        self.assertEqual([], self._archive_requests())

    def test_a_bad_mode_override_is_refused_before_any_download(self) -> None:
        project, script = self._local_cache_project("mode-bad")
        result = self._run_mode(script, "sometimes", ["cache", "--root"])
        self.assertNotEqual(0, result.returncode, result.stdout)
        self.assertIn("ENVY_CACHE_MODE_OVERRIDE must be", result.stderr)
        self.assertEqual([], self._server.request_paths)
        self.assertFalse((project / "out").exists())

    def test_a_cache_root_flag_does_not_hide_the_mode_override(self) -> None:
        """The launcher doesn't parse `--cache-root`: the project's mode still says where it
        finds envy, so a bad value fails here as a bad marker pair does. ENVY_CACHE_ROOT it
        does read, and then never looks at the mode."""
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")
        project, script = self._local_cache_project("mode-and-root")
        explicit = self._temp_dir / "explicit"
        for flag in (["--cache-root", str(explicit)], [f"--cache-root={explicit}"]):
            with self.subTest(flag=flag):
                result = self._run_mode(script, "bogus", [*flag, "cache", "--root"])
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertIn("ENVY_CACHE_MODE_OVERRIDE must be", result.stderr)

                result = self._run_mode(script, "shared", [*flag, "cache", "--root"])
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual(str(explicit), result.stdout.strip())
        self.assertEqual([], self._server.request_paths)
        self.assertFalse((project / "out").exists())

        test_config.seed_cached_envy(explicit, "1.2.3")
        result = self._run_bootstrap(
            script, ["cache", "--root"], cache_dir=explicit,
            env_overrides={"ENVY_CACHE_MODE_OVERRIDE": "bogus"})
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(str(explicit), result.stdout.strip())

    def test_a_mode_override_never_trips_the_version_guard(self) -> None:
        """One global variable must not break every project pinned to an older envy, which
        just follows its manifest. The guard stays for what the project itself declares."""
        for mode in ("local", "shared"):
            with self.subTest(mode=mode):
                script = self._write_project_with_header(
                    '-- @envy version "0.1.0"\n-- @envy bin "tools"\n')
                self._stamp_bootstrap(script, "0.1.0", min_directive_version="0.2.0")
                result = self._run_mode(script, mode, ["version"])
                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")

                script = self._write_project_with_cache_local("0.1.0")
                self._stamp_bootstrap(script, "0.1.0", min_directive_version="0.2.0")
                result = self._run_mode(script, mode, ["version"])
                self.assertNotEqual(0, result.returncode, result.stdout)
                self.assertIn("cache-local", result.stderr)

    def test_an_override_names_exactly_one_tree(self) -> None:
        """`ENVY_CACHE_ROOT` must not be quietly widened to two trees."""
        _, script = self._local_cache_project("override")
        test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")
        empty = self._temp_dir / "empty-override"
        empty.mkdir()

        result = self._run_bootstrap(script, ["cache", "--root"], cache_dir=empty)

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual(1, len(self._archive_requests()), self._server.request_paths)

    def test_a_corrupt_local_binary_falls_through_instead_of_aborting(self) -> None:
        """`[[ -x ]]` is true for a directory and for a truncated file that kept the bit.

        Testing it alone handed both to exec, which fails with 126 and takes the whole
        launcher down rather than falling through to another candidate.
        """
        for label, make in (
            ("directory", lambda p: p.mkdir(parents=True)),
            ("empty-executable", self._write_empty_executable),
        ):
            with self.subTest(corrupt=label):
                project, script = self._local_cache_project(f"corrupt-{label}")
                test_config.seed_cached_envy(self._sandbox_user_wide_root(), "1.2.3")
                bad = (
                    project
                    / "out"
                    / ".envy"
                    / "envy"
                    / "1.2.3"
                    / ("envy.exe" if sys.platform == "win32" else "envy")
                )
                bad.parent.mkdir(parents=True, exist_ok=True)
                make(bad)

                result = self._run_local(script, ["cache", "--root"])

                self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                self.assertEqual([], self._archive_requests())
                self._server.request_paths.clear()

    @staticmethod
    def _write_empty_executable(path: Path) -> None:
        path.write_bytes(b"")
        if sys.platform != "win32":
            path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    @unittest.skipIf(sys.platform == "win32", "POSIX HOME semantics")
    def test_a_local_project_runs_with_no_user_wide_root_at_all(self) -> None:
        """The tarball case: populate a local tree, move it to a box with no HOME.

        `set -u` used to abort the launcher here, because the platform default was expanded
        unconditionally rather than only where shared mode needs it.
        """
        project, script = self._local_cache_project("airgapped")
        test_config.seed_cached_envy(project / "out" / ".envy", "1.2.3")

        result = self._run_local(
            script,
            ["cache", "--root"],
            drop_env=("HOME", "XDG_CACHE_HOME", "USERPROFILE", "LOCALAPPDATA"),
        )

        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        self.assertEqual([], self._archive_requests())

    def test_a_recorded_local_mode_refuses_a_pre_marker_envy(self) -> None:
        """The guard keyed on directives alone, and a marker leaves none behind.

        `envy cache --local` puts a project on its own tree with nothing in the manifest to
        show for it, so an envy that predates the markers would read the same manifest,
        resolve the *shared* cache, and exit 0.
        """
        project = self._temp_dir / "marker-only"
        bin_dir = project / self._LOCAL_CACHE_BIN
        bin_dir.mkdir(parents=True)
        self._write_verbatim(
            project / "envy.lua",
            '-- @envy version "0.1.0"\n'
            f'-- @envy bin "{self._LOCAL_CACHE_BIN}"\n'
            "PACKAGES = {}\n",
        )
        self._write_verbatim(project / ".envy-cache-local", "")
        script = self._stamp_bootstrap(
            bin_dir / ("envy.bat" if sys.platform == "win32" else "envy"),
            "0.1.0",
            min_directive_version="0.2.0",
        )

        result = self._run_local(script, ["cache", "--root"])

        self.assertNotEqual(0, result.returncode)
        self.assertIn("marker", result.stderr)
        self.assertEqual([], self._archive_requests(), "refused, but downloaded anyway")

    def test_a_local_project_never_writes_to_the_user_wide_cache(self) -> None:
        """The invariant, asserted rather than reasoned about.

        Every write site under a local run is supposed to land in the project's own tree.
        Shell hooks were the one that did not, and a snapshot is what catches the next one.
        """
        project, script = self._local_cache_project("invariant")
        user_wide = self._sandbox_user_wide_root()
        test_config.seed_cached_envy(user_wide, "1.2.3")

        def snapshot() -> dict[str, tuple[int, int]]:
            return {
                str(p.relative_to(user_wide)): (p.stat().st_size, p.stat().st_mtime_ns)
                for p in sorted(user_wide.rglob("*"))
                if p.is_file()
            }

        before = snapshot()
        for args in (["cache", "--root"], ["cache"], ["shell", "zsh"], ["--version"]):
            with self.subTest(args=args):
                # Exit code is not the point -- `shell zsh` legitimately fails when no hook
                # has ever been written. Touching this tree is the point.
                self._run_local(script, args)
                self.assertEqual(before, snapshot(), f"{args} wrote to {user_wide}")

        self.assertFalse((user_wide / "shell").exists(), "hooks written from a local tree")
        self.assertFalse(
            (project / "out" / ".envy" / "shell").exists(),
            "hooks written into the project tree",
        )


if __name__ == "__main__":
    unittest.main()

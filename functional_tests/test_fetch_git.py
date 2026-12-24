"""Functional tests for git repository fetching.

Tests git repository support with ref specification (tags, branches, SHAs),
error handling, and basic integration scenarios.
"""

import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from urllib.parse import urlsplit
import unittest

from . import test_config
from .env import EnvyTestCase
from .git_server import GitServer


class HeldGitServer(GitServer):
    """Answers nobody until `go` is set; `asked` once somebody has connected."""

    def __init__(self, root: Path):
        self.asked, self.go = threading.Event(), threading.Event()
        super().__init__(root)

    def _serve(self, conn: socket.socket) -> None:
        self.asked.set()
        self.go.wait(test_config.floored_timeout(30))
        super()._serve(conn)


def _is_macos_ci_sanitizer_build() -> bool:
    """Check if running on macOS CI with sanitizers (where timing issues occur)."""
    if sys.platform != "darwin":
        return False
    if not os.environ.get("GITHUB_ACTIONS"):
        return False
    # CI sanitizer shards have "func-asan" or "func-tsan" in their names
    # and the test runner sets suppression env vars
    return bool(os.environ.get("TSAN_OPTIONS") or os.environ.get("ASAN_OPTIONS"))


class TestFetchGit(EnvyTestCase):
    """Tests for git repository fetching via fetch command."""

    # Real clones from github.com/googlesource.com; network latency exceeds the
    # default per-test watchdog. Relaxed budget still catches true hangs.
    envy_watchdog_timeout = 60

    def setUp(self):
        super().setUp()
        self.specs_dir = self.make_temp_dir("specs_dir")
        self.trace_flag = ["--trace"] if os.environ.get("ENVY_TEST_TRACE") else []

    def _network_env(self) -> dict[str, str]:
        """For a live clone: envy's own retries ride out a transient 5xx or reset from the
        host, as in production, where the harness default of one attempt would fail."""
        return {**os.environ, "ENVY_CACHE_DIR": str(self.cache_root),
                "ENVY_FETCH_ATTEMPTS": "3"}

    # ========================================================================
    # Basic Success Cases
    # ========================================================================

    def test_clone_public_https_tag(self):
        """Clone a public HTTPS repository with a valid tag."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "ninja"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/ninja-build/ninja.git",
                    str(dest),
                    "--ref",
                    "v1.13.2",
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
            self.assertTrue(dest.exists(), f"Destination {dest} should exist")
            self.assertTrue((dest / "README.md").exists(), "README.md should exist")
            self.assertTrue((dest / "src").is_dir(), "src directory should exist")

            # Verify .git directory is present (kept for packages that need it)
            self.assertTrue(
                (dest / ".git").exists(), ".git directory should be present"
            )

    def test_https_reached_through_insteadof_gets_ca_certificates(self):
        """CI rewrites ssh to https with insteadOf: certificates follow the rewritten url."""
        home = self.make_temp_dir("home")
        (home / ".gitconfig").write_text(
            '[url "https://github.com/"]\n\tinsteadOf = git@github.com:\n', encoding="utf-8"
        )
        env = {**self._network_env(), "HOME": str(home), "USERPROFILE": str(home),
               "XDG_CONFIG_HOME": str(home / ".config")}
        result = test_config.run(
            [str(self.envy), "git-resolve", "git@github.com:ninja-build/ninja.git", "v1.13.2"],
            capture_output=True,
            text=True,
            env=env,
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertRegex(result.stdout.strip(), r"^[0-9a-f]{40}$")

    def test_clone_public_https_branch(self):
        """Clone a public HTTPS repository with a branch ref."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "ninja"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/ninja-build/ninja.git",
                    str(dest),
                    "--ref",
                    "master",  # ninja's default branch
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
            self.assertTrue(dest.exists())
            self.assertTrue(
                (dest / ".git").exists(), ".git directory should be present"
            )

    @unittest.skipIf(
        _is_macos_ci_sanitizer_build(),
        "SecureTransport has timing issues with googlesource.com under CI sanitizers",
    )
    def test_clone_googlesource_shallow_fallback(self):
        """Clone from googlesource.com which requires full clone fallback.

        googlesource.com servers have compatibility issues with libgit2's
        shallow clone. This test verifies the automatic fallback to full clone.
        """
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "gn"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://gn.googlesource.com/gn.git",
                    str(dest),
                    "--ref",
                    "main",
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
            self.assertTrue(dest.exists(), f"Destination {dest} should exist")
            self.assertTrue((dest / "README.md").exists(), "README.md should exist")
            self.assertTrue((dest / "src").is_dir(), "src directory should exist")
            self.assertTrue(
                (dest / ".git").exists(), ".git directory should be present"
            )

    def test_verify_file_contents_correct(self):
        """Verify that cloned repository has correct file contents."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "ninja"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/ninja-build/ninja.git",
                    str(dest),
                    "--ref",
                    "v1.13.2",
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertEqual(result.returncode, 0)

            # Check specific file content
            readme = dest / "README.md"
            self.assertTrue(readme.exists())
            content = readme.read_text()
            self.assertIn("Ninja", content)

            # Check directory structure
            self.assertTrue((dest / "src" / "ninja.cc").exists())
            self.assertTrue((dest / "configure.py").exists())

    # ========================================================================
    # Error Cases
    # ========================================================================

    def _serve(self, on_connect) -> int:
        """A localhost TCP server handing each connection to on_connect; returns its port."""
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        held: list[socket.socket] = []

        def accept():
            while True:
                try:
                    held.append(listener.accept()[0])
                except OSError:
                    return
                on_connect(held[-1])

        threading.Thread(target=accept, daemon=True).start()

        def close():
            listener.close()
            for conn in held:
                conn.close()

        self.addCleanup(close)
        return listener.getsockname()[1]

    def _retry_reasons(self, url: str, git_timeout_ms: int = 1000) -> list[str]:
        """Fetch url, failing, with one retry allowed: why envy retried."""
        try:
            run = self.run_envy(
                "fetch", url, self.work / "out", "--ref", "main",
                env={**os.environ, "ENVY_GIT_TIMEOUT_MS": str(git_timeout_ms),
                     "ENVY_FETCH_ATTEMPTS": "2", "ENVY_FETCH_RETRY_BASE_MS": "1"},
                timeout=30,
            )
        except subprocess.TimeoutExpired:
            self.fail(f"envy hung on {url}")
        self.assertNotEqual(0, run.returncode)
        return [e.raw["reason"] for e in run.events("download_retry")]

    @staticmethod
    def _reset(conn: socket.socket) -> None:
        """Read the TLS ClientHello, then reset. The pause lets the client block in its
        read first: libgit2 rereads after any error, and a reread after a reset is end of
        stream, so a reset that beat the first read would arrive as EOF."""
        try:
            conn.recv(65536)
            time.sleep(0.5)
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            conn.close()
        except OSError:
            pass

    def test_stalled_server_is_retried_as_a_timeout(self):
        """A server that accepts and then says nothing must not hold a fetch forever:
        libgit2's own default is no timeout at all."""
        port = self._serve(lambda conn: None)
        self.assertEqual(["timeout"], self._retry_reasons(f"git://127.0.0.1:{port}/x.git"))

    def test_stalled_https_server_is_retried_as_a_timeout(self):
        """The same over https, through libgit2_https_transport_patch: WinHTTP (Windows)
        ignored the timeout, and worded it in the UI language when told; mbedTLS
        (elsewhere) relabeled it an SSL error, which is fatal. The server never answers
        the TLS handshake, so no certificate is needed."""
        port = self._serve(lambda conn: None)
        self.assertEqual(["timeout"], self._retry_reasons(f"https://127.0.0.1:{port}/x.git"))

    @unittest.skipIf(sys.platform == "win32",
                     "WinHTTP raises every failure but a timeout as GIT_ERROR_OS: fatal")
    def test_https_reset_is_retried_as_a_transfer_failure(self):
        """mbedTLS relabeled the socket stream's failures SSL errors, so a mirror that
        reset an https fetch was never retried."""
        port = self._serve(self._reset)
        self.assertEqual(["transfer"], self._retry_reasons(f"https://127.0.0.1:{port}/x.git",
                                                           git_timeout_ms=10000))

    def test_a_missing_local_repository_is_named_at_once(self):
        """Not retried for a minute and a half as an "unsupported URL protocol"."""
        (self.work / "file.git").write_text("not a directory")
        for name in ("typo.git", "file.git"):
            repo = self.work / name
            spec = self.write_spec(
                "local_git.lua", 'IDENTITY = "local.local_git@v1"\n'
                f'FETCH = {{ source = "{self.lua_path(repo)}", ref = "{"0" * 40}" }}\n')
            manifest = test_config.write_spec_manifest(
                self.work, [("local.local_git@v1", spec)])
            for args in (["fetch", repo, self.work / "out", "--ref", "main"],
                         ["install", "--manifest", manifest], ["git-resolve", repo, "main"]):
                with self.subTest(repo=name, command=args[0]):
                    run = self.run_envy(*args, env={
                        **os.environ, "ENVY_FETCH_ATTEMPTS": "2",
                        "ENVY_FETCH_RETRY_BASE_MS": "1"})
                    self.assertNotEqual(0, run.returncode)
                    self.assertEqual([], run.events("download_retry"))
                    self.assertPathContains(run.stderr, f"no git repository at {repo}")

    def test_nonexistent_repository(self):
        """Non-existent repository URL should fail."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "output"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/this-org-does-not-exist-12345/repo.git",
                    str(dest),
                    "--ref",
                    "main",
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertNotEqual(result.returncode, 0)
            stderr_lower = result.stderr.lower()
            self.assertTrue(
                "clone failed" in stderr_lower or "failed" in stderr_lower,
                f"Expected clone error, got: {result.stderr}",
            )

    def test_valid_repo_nonexistent_ref(self):
        """Valid repository but non-existent ref should fail."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "ninja"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/ninja-build/ninja.git",
                    str(dest),
                    "--ref",
                    "this-ref-does-not-exist-12345",
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertNotEqual(result.returncode, 0)
            self.assertGreater(len(result.stderr), 0)

    def test_missing_ref_flag(self):
        """Git URL without --ref flag should fail."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "output"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/ninja-build/ninja.git",
                    str(dest),
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertNotEqual(result.returncode, 0)
            self.assertIn("ref", result.stderr.lower())

    def fetch_into(self, dest: Path, repo: Path, ref: str):
        return test_config.run(
            [str(self.envy), "fetch", str(repo), str(dest), "--ref", ref],
            capture_output=True,
            text=True,
        )

    def test_a_directory_with_files_in_it_is_refused(self):
        """A clone once began by deleting whatever the destination held."""
        repo = self.make_git_repo({"g.txt": "from git"})
        dest = self.make_temp_dir("mine")
        (dest / "notes").mkdir()
        (dest / "notes" / "n.txt").write_text("precious")
        for ref in ("nosuch", "main"):
            with self.subTest(ref):
                result = self.fetch_into(dest, repo, ref)
                self.assertNotEqual(0, result.returncode, result.stderr)
                self.assertEqual("precious", (dest / "notes" / "n.txt").read_text())
                self.assertIn("not an empty directory", result.stderr)

    def test_a_failed_clone_leaves_the_destination_as_it_was(self):
        """So correcting the ref and running it again is not refused."""
        repo = self.make_git_repo({"g.txt": "from git"})
        empty = self.make_temp_dir("empty")
        for dest, was_there in ((empty, True), (empty / "new", False)):
            with self.subTest(was_there=was_there):
                self.assertNotEqual(0, self.fetch_into(dest, repo, "nosuch").returncode)
                self.assertEqual(was_there, dest.exists())
                self.assertEqual([], list(dest.glob("*")))
        result = self.fetch_into(empty, repo, "main")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual("from git", (empty / "g.txt").read_text())

    def test_a_second_clone_into_one_place_leaves_the_first_alone(self):
        """Two `make -j` targets, say: the second once deleted the first's clone, and the
        first then deleted the second's."""
        repo = self.make_git_repo({"g.txt": "from git"})
        for name, was_there in (("empty", True), ("new", False)):
            with self.subTest(was_there=was_there):
                dest = self.work / name
                if was_there:
                    dest.mkdir()
                server = HeldGitServer(repo.parent)
                self.addCleanup(server.close)
                self.addCleanup(server.go.set)
                first = subprocess.Popen(
                    [str(self.envy), "fetch", f"git://127.0.0.1:{server.port}/{repo.name}",
                     str(dest), "--ref", "main"], stderr=subprocess.PIPE, text=True)
                self.addCleanup(first.communicate)
                self.addCleanup(first.kill)
                self.assertTrue(server.asked.wait(test_config.floored_timeout(20)))
                second = self.fetch_into(dest, repo, "main")
                self.assertNotEqual(0, second.returncode, "the first already has it")
                self.assertIn("another envy fetch is cloning into", second.stderr)
                server.go.set()
                stderr = first.communicate(timeout=test_config.floored_timeout(20))[1]
                self.assertEqual(0, first.returncode, stderr)
                self.assertEqual({".git", "g.txt"}, {p.name for p in dest.iterdir()})

    def test_a_refused_clone_deletes_nothing(self):
        """Not even what an interrupted one left, which only a clone that may go ahead clears."""
        repo = self.make_git_repo({"g.txt": "from git"})
        dest = self.make_temp_dir("mine")
        left = dest / ".envy-tmp-clone" / "half"
        left.parent.mkdir()
        left.write_text("a clone")
        (dest / "n.txt").write_text("precious")
        self.assertNotEqual(0, self.fetch_into(dest, repo, "main").returncode)
        self.assertEqual({".envy-tmp-clone", "n.txt"}, {p.name for p in dest.iterdir()})
        self.assertEqual("a clone", left.read_text())

        (dest / "n.txt").unlink()
        result = self.fetch_into(dest, repo, "main")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual({".git", "g.txt"}, {p.name for p in dest.iterdir()})

    # ========================================================================
    # Edge Cases
    # ========================================================================

    def test_clone_to_path_with_spaces(self):
        """Clone to a destination path containing spaces."""
        with tempfile.TemporaryDirectory() as temp_dir:
            dest = Path(temp_dir) / "path with spaces" / "ninja build"

            result = test_config.run(
                [
                    str(self.envy),
                    "fetch",
                    "https://github.com/ninja-build/ninja.git",
                    str(dest),
                    "--ref",
                    "v1.13.2",
                ],
                capture_output=True,
                text=True,
                env=self._network_env(),
            )

            self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
            self.assertTrue(dest.exists())
            self.assertTrue((dest / "README.md").exists())

    # ========================================================================
    # Integration with Spec System
    # ========================================================================

    def test_spec_with_git_source(self):
        """Spec manifest with git source + ref loads correctly."""
        spec_content = """-- Test spec with git source
IDENTITY = "test.ninja@v1"

FETCH = { source = "https://github.com/ninja-build/ninja.git", ref = "v1.13.2" }

function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)
    -- Nothing needed - source is already fetched by git
end
"""
        spec_path = self.cache_root / "ninja_recipe.lua"
        spec_path.write_text(spec_content)

        manifest = test_config.write_spec_manifest(
            self.cache_root, [("test.ninja@v1", spec_path)]
        )
        result = test_config.run(
            [
                str(self.envy),
                f"--cache-root={self.cache_root}",
                *self.trace_flag,
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
            env=self._network_env(),
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertIn("test.ninja@v1", result.stderr)

    # ========================================================================
    # Parallel Git Fetching
    # ========================================================================

    def test_parallel_git_fetch(self):
        """Spec with multiple git sources fetches concurrently (programmatic)."""
        # Programmatic fetch with multiple git repos (should parallelize)
        spec = """IDENTITY = "local.fetch_git_parallel@v1"

function FETCH(tmp_dir, options)
    envy.fetch({
        {source = "https://github.com/ninja-build/ninja.git", ref = "v1.13.2"},
        {source = "https://github.com/google/re2.git", ref = "2024-07-02"}
    }, {dest = tmp_dir})
    envy.commit_fetch({"ninja.git", "re2.git"})
end

function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)
    local repos = {"ninja.git", "re2.git"}
    for _, repo in ipairs(repos) do
        local git_head = fetch_dir .. "/" .. repo .. "/.git/HEAD"
        local f = io.open(git_head, "r")
        if not f then
            error("Parallel git fetch failed: repo not found: " .. repo)
        end
        f:close()
    end
end
"""
        spec_path = self.specs_dir / "fetch_git_parallel.lua"
        spec_path.write_text(spec, encoding="utf-8")

        manifest = test_config.write_spec_manifest(
            self.specs_dir, [("local.fetch_git_parallel@v1", spec_path)]
        )
        result = test_config.run(
            [
                str(self.envy),
                f"--cache-root={self.cache_root}",
                *self.trace_flag,
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
            env=self._network_env(),
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertIn("local.fetch_git_parallel@v1", result.stderr)

    def test_parallel_git_fetch_declarative(self):
        """Spec with multiple git sources fetches concurrently (declarative)."""
        # Declarative fetch with multiple repos triggers parallel fetch
        spec = """IDENTITY = "local.fetch_git_parallel_declarative@v1"

FETCH = {
  {
    source = "https://github.com/ninja-build/ninja.git",
    ref = "v1.13.2"
  },
  {
    source = "https://github.com/google/re2.git",
    ref = "2024-07-02"
  }
}

function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)
    local repos = {"ninja.git", "re2.git"}
    for _, repo in ipairs(repos) do
        local git_head = stage_dir .. "/" .. repo .. "/.git/HEAD"
        local f = io.open(git_head, "r")
        if not f then
            error("Parallel git fetch failed: repo not found: " .. repo)
        end
        f:close()
    end
end
"""
        spec_path = self.specs_dir / "fetch_git_parallel_declarative.lua"
        spec_path.write_text(spec, encoding="utf-8")

        manifest = test_config.write_spec_manifest(
            self.specs_dir, [("local.fetch_git_parallel_declarative@v1", spec_path)]
        )
        result = test_config.run(
            [
                str(self.envy),
                f"--cache-root={self.cache_root}",
                *self.trace_flag,
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
            env=self._network_env(),
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertIn("local.fetch_git_parallel_declarative@v1", result.stderr)


class TestGitThroughAProxy(EnvyTestCase):
    """http(s)_proxy carries git as it does every other download: behind a proxy no host
    resolves, so a git source that ignored it could never be fetched."""

    def test_fetch_and_resolve_reach_the_proxy(self):
        schemes = {"https": "CONNECT nohost.invalid:443",
                   "http": "GET http://nohost.invalid/r.git/info/refs"}
        for scheme, asks in schemes.items():
            url = f"{scheme}://nohost.invalid/r.git"
            for args in (["fetch", url, self.work / f"out-{scheme}", "--ref", "main"],
                         ["git-resolve", url, "main"]):
                with self.subTest(command=args[0], scheme=scheme):
                    proxy, seen = self.refusing_proxy()
                    env = {k: v for k, v in test_config.get_test_env().items()
                           if k.lower() not in ("no_proxy", "http_proxy", "https_proxy")}
                    run = self.run_envy(*args, env={**env, "http_proxy": proxy,
                                                    "https_proxy": proxy})
                    self.assertNotEqual(0, run.returncode)
                    self.assertTrue(any(line.startswith(asks) for line in seen),
                                    f"proxy saw {seen}; {run.stderr}")

    def through(self, url: str, **proxies: str) -> str:
        """What `envy fetch` of the repo at `url` says with only `proxies` set."""
        env = {k: v for k, v in test_config.get_test_env().items()
               if k.lower() not in ("no_proxy", "http_proxy", "https_proxy", "all_proxy")}
        run = self.run_envy("fetch", url, self.work / "out", "--ref", "main",
                            env={**env, **proxies})
        self.assertNotEqual(0, run.returncode)
        return run.stderr

    def test_no_proxy_covers_what_it_covers_for_other_downloads(self):
        """As curl reads it: blanks separate names too, a name covers what is below it, and
        a network covers its addresses."""
        server, _ = self.refusing_proxy(status=404)
        nohost = "http://git.nohost.invalid"
        reserved = "http://192.0.2.1"  # WinHTTP sends no proxy a request to this host itself
        for no_proxy, host, direct in (("localhost, 127.0.0.1", server, True),
                                       ("localhost 127.0.0.1", server, True),
                                       ("127.0.0.0/8", server, True),
                                       ("192.0.2.0/33", reserved, False),
                                       ("10.0.0.0/8,2.0.2.1", reserved, False),
                                       ("NoHost.invalid", nohost, True),
                                       (".nohost.invalid", nohost, True),
                                       ("*", nohost, True),
                                       ("host.invalid,git", nohost, False)):
            with self.subTest(no_proxy=no_proxy, host=host):
                proxy, seen = self.refusing_proxy()
                err = self.through(f"{host}/r.git", http_proxy=proxy, no_proxy=no_proxy)
                self.assertEqual(direct, not seen, f"proxy saw {seen}; {err}")

    @unittest.skipIf(sys.platform == "win32", "names there have no case")
    def test_an_uppercase_http_proxy_is_no_setting(self):
        """A CGI server sets HTTP_PROXY from a request's Proxy header, so curl ignores it."""
        proxy, seen = self.refusing_proxy()
        self.through("http://nohost.invalid/r.git", HTTP_PROXY=proxy)
        self.assertEqual([], seen)

    def test_a_socks_proxy_is_refused_by_name(self):
        proxy, seen = self.refusing_proxy()
        address = proxy.replace("http:", "socks5h:")
        for scheme in ("http", "https"):
            with self.subTest(scheme):
                err = self.through(f"{scheme}://nohost.invalid/r.git",
                                   **{f"{scheme}_proxy": address})
                self.assertIn("git here needs an http:// proxy, not socks5h://", err)
        self.assertEqual([], seen)

    @unittest.skipIf(shutil.which("git") is None, "git binary not available")
    def test_an_http_proxy_answers_for_the_server(self):
        repo = self.work / "r.git"
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(repo)]
        repo.mkdir()
        (repo / "file.txt").write_text("through the proxy", encoding="utf-8")
        for args in (["init", "-q", "-b", "main"], ["add", "."], ["commit", "-q", "-m", "m"]):
            subprocess.run([*git, *args], check=True)
        root = self.work

        class Proxy(BaseHTTPRequestHandler):  # serves nohost.invalid as git's own server does
            def relay(self):
                url = urlsplit(self.path)
                assert url.netloc == "nohost.invalid", self.path
                sent = self.rfile.read(int(self.headers.get("Content-Length") or 0))
                env = {**os.environ, "GIT_PROJECT_ROOT": str(root), "GIT_HTTP_EXPORT_ALL": "1",
                       "REQUEST_METHOD": self.command, "PATH_INFO": url.path,
                       "QUERY_STRING": url.query, "CONTENT_LENGTH": str(len(sent)),
                       "CONTENT_TYPE": self.headers.get("Content-Type", "")}
                head, _, body = subprocess.run(
                    ["git", "http-backend"], input=sent, env=env, stdout=subprocess.PIPE,
                    check=True).stdout.partition(b"\r\n\r\n")
                self.send_response(200)
                for line in head.decode().splitlines():
                    self.send_header(*line.split(": ", 1))
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            do_GET = do_POST = relay  # noqa: N815 -- http.server's names

            def log_message(self, *_args):
                return

        env = {k: v for k, v in test_config.get_test_env().items()
               if k.lower() not in ("no_proxy", "http_proxy", "https_proxy")}
        out = self.work / "out"
        run = self.run_envy("fetch", "http://nohost.invalid/r.git", out, "--ref", "main",
                            env={**env, "http_proxy": self.serve_handler(Proxy)})
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("through the proxy", (out / "file.txt").read_text(encoding="utf-8"))


@unittest.skipIf(shutil.which("git") is None, "git binary not available")
class TestCheckoutBytes(EnvyTestCase):
    """One package key is one set of bytes, so a checkout is what the commit holds and its
    own .gitattributes asks for, whatever line endings the host's git config wants."""

    IDENTITY = "local.git_bytes@v1"

    def install_with(self, home: Path) -> dict[str, bytes]:
        """The payload a fresh cache gets on a host whose HOME is `home`."""
        self.cache_root = self.make_temp_dir("cache")
        env = {**test_config.get_test_env(), "HOME": str(home), "USERPROFILE": str(home),
               "XDG_CONFIG_HOME": str(home / ".config")}
        run = self.install(self.manifest, env=env)
        self.assertEqual(0, run.returncode, run.stderr)
        tree = self.pkg_entries(self.IDENTITY)[0] / "pkg" / "bytes.git"
        return {n: (tree / n).read_bytes() for n in ("run.sh", "run.bat", "data.bin")}

    def test_the_hosts_git_config_changes_no_byte(self):
        repo = self.make_git_repo({".gitattributes": "* text=auto\n*.bat text eol=crlf\n"
                                                     "*.bin -text\n"}, label="bytes")
        (repo / "run.sh").write_bytes(b"#!/bin/sh\necho hi\n")
        (repo / "run.bat").write_bytes(b"@echo hi\r\n")
        (repo / "data.bin").write_bytes(b"a\nb\r\nc\n")
        self.git("add", "-A", cwd=repo)
        self.git("commit", "-m", "bytes", cwd=repo)
        sha = self.git("rev-parse", "HEAD", cwd=repo).stdout.strip()
        spec = self.write_spec(
            "git_bytes.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            f'FETCH = {{ source = "{self.lua_path(repo)}", ref = "{sha}" }}\n')
        self.manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])

        want = {"run.sh": b"#!/bin/sh\necho hi\n", "run.bat": b"@echo hi\r\n",
                "data.bin": b"a\nb\r\nc\n"}
        for label, files in {
            "nothing": {},
            "autocrlf": {".gitconfig": "[core]\n\tautocrlf = true\n"},
            "eol": {".gitconfig": "[core]\n\teol = crlf\n"},
            "attributesFile": {".gitconfig": "[core]\n\tattributesFile = ~/attrs\n",
                               "attrs": "* text eol=crlf\n"},
            "default attributes": {".config/git/attributes": "* text eol=crlf\n"},
        }.items():
            with self.subTest(host=label):
                home = self.make_temp_dir("home")
                for rel, text in files.items():
                    (home / rel).parent.mkdir(parents=True, exist_ok=True)
                    (home / rel).write_text(text, encoding="utf-8")
                self.assertEqual(want, self.install_with(home))


if __name__ == "__main__":
    unittest.main()

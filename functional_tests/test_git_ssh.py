"""Git over ssh runs the host's own `ssh`, chosen and spoken to as git does.

Most tests put a stand-in for ssh in its place: it records how it was called, then plays
the far end by running `git upload-pack` on a local repo, so they run on every platform.
TestRealSshd talks to a throwaway sshd through the real thing.
"""

from __future__ import annotations

import getpass
import json
import os
import shutil
import socket
import subprocess
import sys
import time
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_fetch_git_submodules import _git, _Repos
from .test_script_processes import alive

# `mode` names what this far end does. Its argv is what envy passed; the last is a command
# line for a POSIX shell.
STAND_IN = """
import json, os, pathlib, shlex, subprocess, sys, time
root, label, mode, *argv = sys.argv[1:]
calls = pathlib.Path(root, "calls")
calls.mkdir(exist_ok=True)
(calls / f"{time.time_ns()}-{os.getpid()}").write_text(json.dumps({
    "label": label, "pid": os.getpid(), "argv": argv,
    "askpass": os.environ.get("SSH_ASKPASS_REQUIRE")}))

def die(code, text):
    sys.stderr.write(text + "\\n")
    sys.exit(code)

if mode == "denied":
    die(255, "git@example.test: Permission denied (publickey).")
if mode == "unreachable":
    die(255, "ssh: connect to host example.test port 22: Connection refused")
if mode == "stranger":
    die(255, "No ED25519 host key is known.\\nHost key verification failed.")
if mode == "silent":
    time.sleep(60)
program, path = shlex.split(argv[-1])
assert program == "git-upload-pack", program
upload = ["git", "upload-pack", str(pathlib.Path(root, "repos", path.lstrip("/")))]
if mode == "cut":
    out = subprocess.run(upload, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE).stdout
    sys.stdout.buffer.write(out[:len(out) // 2])
    sys.stdout.buffer.flush()
    die(255, "client_loop: send disconnect: Broken pipe")
sys.exit(subprocess.call(upload))
"""


class GitSshCase(EnvyTestCase):
    def setUp(self):
        super().setUp()
        self.root = self.make_temp_dir("far-end")
        (self.root / "repos").mkdir()
        self.script = self.root / "stand_in.py"
        self.script.write_text(STAND_IN, encoding="utf-8")
        self.env = test_config.sandbox_home_env(self.root / "home", dict(os.environ))
        self.env["XDG_CONFIG_HOME"] = str(self.root / "home" / ".config")
        for var in ("GIT_SSH", "GIT_SSH_COMMAND", "GIT_SSH_VARIANT"):
            self.env.pop(var, None)
        self.env.update(ENVY_FETCH_ATTEMPTS="2", ENVY_FETCH_RETRY_BASE_MS="1")

    def make_repo(self, name: str, files: dict[str, bytes]) -> str:
        """A repo at repos/<name>; returns its one commit."""
        repo = self.root / "repos" / name
        repo.mkdir(parents=True)
        _git("init", "-q", "-b", "main", cwd=repo)
        for file, content in files.items():
            (repo / file).write_bytes(content)
        _git("add", "-A", cwd=repo)
        _git("commit", "-q", "-m", "one", cwd=repo)
        return _git("rev-parse", "HEAD", cwd=repo)

    def stand_in(self, label: str = "it", mode: str = "serve") -> str:
        """A command line that runs the stand-in."""
        return " ".join(f'"{Path(p).as_posix()}"' for p in
                        (sys.executable, self.script, self.root)) + f" {label} {mode}"

    def stand_in_program(self, name: str, label: str) -> Path:
        """The stand-in as a program of its own, in a directory of its own."""
        directory = self.root / f"bin-{label}"
        directory.mkdir()
        if sys.platform == "win32":
            path = directory / f"{name}.bat"
            path.write_text(f"@{self.stand_in(label)} %*\r\n", encoding="utf-8")
        else:
            path = directory / name
            path.write_text(f'#!/bin/sh\nexec {self.stand_in(label)} "$@"\n',
                            encoding="utf-8")
            path.chmod(0o755)
        return path

    def calls(self) -> list[dict]:
        directory = self.root / "calls"
        if not directory.exists():
            return []
        return [json.loads(p.read_text()) for p in sorted(directory.iterdir())]

    def fetch(self, url: str, *extra, ref: str = "main", **env):
        out = self.make_temp_dir("out") / "clone"
        run = self.run_envy("fetch", url, out, "--ref", ref, *extra,
                            env={**self.env, **env})
        return run, out

    def failure(self, mode: str, **env):
        """Fetch from a far end in `mode`: the run, and why envy retried."""
        self.make_repo("r", {"a.txt": b"a\n"})
        run, _ = self.fetch("ssh://git@example.test/r",
                            GIT_SSH_COMMAND=self.stand_in(mode=mode), **env)
        self.assertNotEqual(0, run.returncode)
        return run, [e.raw["reason"] for e in run.events("download_retry")]


@unittest.skipIf(shutil.which("git") is None, "git binary not available")
class TestGitSsh(GitSshCase):
    def test_ssh_on_path_is_told_not_to_prompt(self):
        blob = os.urandom(3_000_000)  # more than any pipe holds
        self.make_repo("my %PATH% repo", {"blob": blob})  # which cmd would expand
        bin_dir = self.stand_in_program("ssh", "path").parent
        path = str(bin_dir) + os.pathsep + self.env["PATH"]

        run, out = self.fetch("ssh://git@example.test:2222/my%20%25PATH%25%20repo", PATH=path)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(blob, (out / "blob").read_bytes())

        call, = self.calls()
        self.assertEqual(["-p", "2222", "git@example.test", "git-upload-pack '/my %PATH% repo'"],
                         call["argv"][-4:])
        self.assertIn("-oBatchMode=yes", call["argv"])
        self.assertEqual("never", call["askpass"])

    def test_the_command_is_chosen_as_git_chooses_it(self):
        sha = self.make_repo("org/repo", {"a.txt": b"a\n"})
        env = {**self.env, "PATH": str(self.stand_in_program("ssh", "path").parent) +
               os.pathsep + self.env["PATH"]}

        def used() -> str:
            run = self.run_envy("git-resolve", "git@example.test:org/repo", "main", env=env)
            self.assertEqual(0, run.returncode, run.stderr)
            self.assertEqual(sha, run.stdout.strip())
            return self.calls()[-1]["label"]

        env["GIT_SSH_COMMAND"] = " "
        self.assertEqual("path", used())
        del env["GIT_SSH_COMMAND"]
        env["GIT_SSH"] = str(self.stand_in_program("other", "program"))
        self.assertEqual("program", used())
        command = self.stand_in("config").replace("\\", "\\\\").replace('"', '\\"')
        (self.root / "home" / ".gitconfig").write_text(
            f'[core]\n\tsshCommand = "{command}"\n', encoding="utf-8")
        self.assertEqual("config", used())
        env["GIT_SSH_COMMAND"] = self.stand_in("command")
        self.assertEqual("command", used())
        # Nothing is known of these three, so nothing but git's own arguments is passed.
        for call in self.calls()[1:]:
            self.assertEqual(["git@example.test", "git-upload-pack 'org/repo'"],
                             call["argv"])

    def test_a_source_needs_no_dot_git(self):
        sha = self.make_repo("specs", {"spec.lua": b"""IDENTITY = "local.tool@v1"
FETCH = { { source = "ssh://git@example.test/payload", ref = "main" },
          { source = "git@example.test:other", ref = "main" } }
INSTALL = function(install_dir, stage_dir)
  envy.copy(stage_dir .. "/payload/payload.txt", install_dir .. "/payload.txt")
  envy.copy(stage_dir .. "/other/other.txt", install_dir .. "/other.txt")
end
"""})
        self.make_repo("payload", {"payload.txt": b"payload\n"})
        self.make_repo("other", {"other.txt": b"other\n"})
        manifest = self.write_manifest(
            'PACKAGES = { { spec = "local.tool@v1", source = "git@example.test:specs", '
            f'ref = "{sha}" }} }}')
        run = self.install(manifest, env={**self.env, "GIT_SSH_COMMAND": self.stand_in()})
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"git-upload-pack 'specs'", "git-upload-pack '/payload'",
                          "git-upload-pack 'other'"},
                         {c["argv"][-1] for c in self.calls()})

    def test_submodules_follow_over_ssh(self):
        shutil.rmtree(self.root / "repos")
        (self.root / "repos").mkdir()
        repos = _Repos(self.root / "repos")
        for url in ("ssh://git@example.test/dsuper.git", "git@example.test:dsuper.git"):
            with self.subTest(url):
                run, out = self.fetch(url, "--submodules", ref=repos.dsuper_sha,
                                      GIT_SSH_COMMAND=self.stand_in())
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual("v1\n", (out / "deps/lib/lib.txt").read_text())
                self.assertEqual("leaf\n",
                                 (out / "deps/lib/vendor/leaf/leaf.txt").read_text())

    def test_a_refusal_is_final_and_in_sshs_words(self):
        run, retries = self.failure("denied")
        self.assertIn("Permission denied (publickey).", run.stderr)
        self.assertEqual([], retries)
        self.assertEqual(1, len(self.calls()))

    def test_a_missing_repository_is_final(self):
        run, _ = self.fetch("ssh://git@example.test/nowhere",
                            GIT_SSH_COMMAND=self.stand_in())
        self.assertNotEqual(0, run.returncode)
        self.assertIn("does not appear to be a git repository", run.stderr)
        self.assertEqual(1, len(self.calls()))

    def test_an_unknown_host_says_how_to_trust_it(self):
        run, retries = self.failure("stranger")
        self.assertIn("Host key verification failed.", run.stderr)
        self.assertIn("`ssh git@example.test`", run.stderr)
        self.assertEqual([], retries)

    def test_an_unreachable_host_is_retried(self):
        run, retries = self.failure("unreachable")
        self.assertIn("Connection refused", run.stderr)
        self.assertEqual(["connect"], retries)

    def test_a_command_is_split_as_sh_splits_it(self):
        """On Windows too, where no sh is at hand to do it."""
        sha = self.make_repo("r", {"a.txt": b"a\n"})
        command = self.stand_in("'two words'").replace('"', "'")
        run = self.run_envy("git-resolve", "git@example.test:r", "main",
                            env={**self.env, "GIT_SSH_COMMAND": command})
        self.assertEqual(sha, run.stdout.strip(), run.stderr)
        self.assertEqual("two words", self.calls()[-1]["label"])

    @unittest.skipIf(sys.platform == "win32", "a .bat is no plink")
    def test_a_quoted_program_is_known_by_its_name(self):
        self.make_repo("r", {"a.txt": b"a\n"})
        tools = self.root / "PuTTY Tools"
        self.stand_in_program("plink", "it").parent.rename(tools)
        for command in (f'"{tools}/plink" -i key', f"{tools}/plink".replace(" ", "\\ ")):
            with self.subTest(command):
                run = self.run_envy("git-resolve", "ssh://git@example.test:2222/r", "main",
                                    env={**self.env, "GIT_SSH_COMMAND": command})
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual(["-ssh", "-batch", "-P", "2222"], self.calls()[-1]["argv"][-6:-2])

    def test_variables_are_named_as_the_platform_names_them(self):
        """In any case on Windows, in one case elsewhere."""
        self.make_repo("r", {"a.txt": b"a\n"})
        env = {**self.env, "GIT_SSH": str(self.stand_in_program("other", "program")),
               "Git_Ssh_Command": self.stand_in("command")}
        run = self.run_envy("git-resolve", "git@example.test:r", "main", env=env)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("command" if sys.platform == "win32" else "program",
                         self.calls()[-1]["label"])

    def test_a_dropped_connection_is_retried(self):
        run, retries = self.failure("cut")
        self.assertIn("Broken pipe", run.stderr)
        self.assertEqual(["transfer"], retries)

    def test_silence_times_out_and_ends_ssh(self):
        run, retries = self.failure("silent", ENVY_GIT_TIMEOUT_MS="1000")
        self.assertIn("timed out", run.stderr)
        self.assertEqual(["timeout"], retries)
        if sys.platform != "win32":  # where `alive` cannot tell
            for call in self.calls():
                self.await_condition(lambda: not alive(call["pid"]), "ssh end", timeout=5)

    @unittest.skipIf(sys.platform == "win32", "Windows has places to look besides PATH")
    @unittest.skipIf(os.environ.get("ENVY_TEST_WRAPPER"), "the wrapper needs PATH")
    def test_no_ssh_says_what_to_install(self):
        empty = self.make_temp_dir("empty")
        run, _ = self.fetch("ssh://git@example.test/r", PATH=str(empty))
        self.assertNotEqual(0, run.returncode)
        self.assertIn("git over ssh runs `ssh`, which is not on PATH", run.stderr)
        self.assertIn("install the OpenSSH client", run.stderr)

    def test_nothing_runs_for_a_url_ssh_would_misread(self):
        for url in ("ssh://-oProxyCommand=id/r", "ssh://h$(id)/r", "ssh://h/r%0Aid",
                    "ssh://[::1]junk/r"):
            with self.subTest(url):
                run, _ = self.fetch(url, GIT_SSH_COMMAND=self.stand_in())
                self.assertNotEqual(0, run.returncode)
                self.assertIn(url, run.stderr)
        self.assertEqual([], self.calls())

    def test_scp_urls_are_not_git(self):
        run, _ = self.fetch("scp://git@example.test/r.git",
                            GIT_SSH_COMMAND=self.stand_in())
        self.assertNotEqual(0, run.returncode)
        self.assertEqual([], self.calls())


_SSHD = shutil.which("sshd", path=os.defpath + os.pathsep + "/usr/sbin")


@unittest.skipIf(sys.platform == "win32" or None in
                 (_SSHD, *map(shutil.which, ("git", "ssh", "ssh-keygen"))), "needs an sshd")
class TestRealSshd(GitSshCase):
    """Host and user keys are ed25519, and the host is an alias from ssh's config."""

    def setUp(self):
        super().setUp()
        for key in ("host", "user", "stranger"):
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f",
                            self.root / key], check=True)
        shutil.copy(self.root / "user.pub", self.root / "authorized")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        self.known = self.root / "known"
        self.known.write_text(f"[127.0.0.1]:{port} " +
                              (self.root / "host.pub").read_text())
        (self.root / "sshd_config").write_text(f"""
Port {port}
ListenAddress 127.0.0.1
HostKey {self.root}/host
AuthorizedKeysFile {self.root}/authorized
PidFile none
StrictModes no
PasswordAuthentication no
KbdInteractiveAuthentication no
""")
        self.write_client_config(port, "user")
        self.port = port
        log = self.root / "sshd.log"
        with log.open("wb") as err:
            sshd = subprocess.Popen([_SSHD, "-D", "-e", "-f", self.root / "sshd_config"],
                                    stdin=subprocess.DEVNULL, stderr=err)
        self.addCleanup(sshd.wait)
        self.addCleanup(sshd.terminate)
        deadline = time.monotonic() + test_config.floored_timeout(10)
        while b"Server listening" not in log.read_bytes():
            if sshd.poll() is not None:  # as in a container that never set one up
                self.skipTest(f"sshd does not run here: {log.read_text().strip()}")
            self.assertLess(time.monotonic(), deadline, "sshd never listened")
            time.sleep(0.01)
        self.env["GIT_SSH_COMMAND"] = f"ssh -F '{self.root}/ssh_config'"

    def write_client_config(self, port: int, key: str) -> None:
        (self.root / "ssh_config").write_text(f"""
Host box
  HostName 127.0.0.1
  Port {port}
  User {getpass.getuser()}
  IdentityFile {self.root}/{key}
  IdentitiesOnly yes
  IdentityAgent none
  UserKnownHostsFile {self.known}
  GlobalKnownHostsFile /dev/null
""")

    def test_fetch_and_resolve(self):
        blob = os.urandom(1_000_000)
        sha = self.make_repo("r", {"blob": blob})
        url = f"ssh://box{self.root}/repos/r"
        run, out = self.fetch(url, ref=sha)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(blob, (out / "blob").read_bytes())
        run = self.run_envy("git-resolve", url, "main", env=self.env)
        self.assertEqual(sha, run.stdout.strip(), run.stderr)

    def test_a_hostile_path_is_only_a_path(self):
        name = "it's $(touch pwned) `touch pwned`; touch pwned #!x \"q\" \\"
        sha = self.make_repo(name, {"a.txt": b"a\n"})
        run = self.run_envy("git-resolve", f"box:{self.root}/repos/{name}", "main",
                            env=self.env)
        self.assertEqual(sha, run.stdout.strip(), run.stderr)
        self.assertFalse((Path.home() / "pwned").exists())

    def test_a_key_the_host_does_not_know(self):
        self.write_client_config(self.port, "stranger")
        run, _ = self.fetch(f"ssh://box{self.root}/repos/r")
        self.assertNotEqual(0, run.returncode)
        self.assertIn("Permission denied (publickey).", run.stderr)
        self.assertEqual([], run.events("download_retry"))

    def test_the_users_config_may_trust_new_hosts(self):
        """envy adds no policy of its own to StrictHostKeyChecking, as git doesn't."""
        self.known.write_text("")
        config = self.root / "ssh_config"
        config.write_text(config.read_text() + "  StrictHostKeyChecking accept-new\n")
        sha = self.make_repo("r", {"a.txt": b"a\n"})
        run = self.run_envy("git-resolve", f"ssh://box{self.root}/repos/r", "main",
                            env=self.env)
        self.assertEqual(sha, run.stdout.strip(), run.stderr)

    def test_a_host_the_user_does_not_know(self):
        self.known.write_text("")
        run, _ = self.fetch(f"ssh://box{self.root}/repos/r")
        self.assertNotEqual(0, run.returncode)
        self.assertIn("Host key verification failed.", run.stderr)
        self.assertIn("`ssh box`", run.stderr)
        self.assertEqual([], run.events("download_retry"))


if __name__ == "__main__":
    unittest.main()

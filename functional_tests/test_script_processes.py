"""What envy's scripts inherit from it, and what of them outlives it.

A script that keeps writing after envy is gone writes into the next envy's package, which
is then complete, trusted and wrong. So a signal, or a script that fails, takes everything
the script started with it.
"""

from __future__ import annotations

import os
import select
import signal
import socket
import subprocess
import sys
import time
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

BASH = "/bin/bash"
ENDING_SIGNALS = ("SIGHUP", "SIGINT", "SIGQUIT", "SIGTERM")

# Work one signal to the script's process group does not end: jobs that lead groups of their
# own, as ninja's and timeout(1)'s do; shells that start their next command as the last one
# is killed, as make's recipes do; and one that never stops starting them.
STUBBORN = {
    "own groups": "set -m; for i in 1 2 3 4; do sleep 60 & done; set +m",
    "next command": "for i in {1..16}; do (sleep 60 || sleep 60) & done",
    "forker": "(for i in {1..400}; do sleep 60 & done; wait) &",
}
CURSOR_SHOW, CURSOR_HIDE = b"\x1b[?25h", b"\x1b[?25l"


def alive(pid: int) -> bool:
    """A zombie is dead: a container without an init never reaps an orphan."""
    if sys.platform == "linux":
        try:
            stat = Path(f"/proc/{pid}/stat").read_text()
        except OSError:
            return False
        return stat.rpartition(")")[2].split()[0] not in "ZX"
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


@unittest.skipIf(sys.platform == "win32", "POSIX signals and process groups")
class ScriptProcessCase(EnvyTestCase):
    envy_watchdog_timeout = 60

    def setUp(self):
        super().setUp()
        self.tmp = self.make_temp_dir("tmp")
        self.pids = self.work / "pids"
        self.started = self.work / "started"

    def manifest(self, body: str, *, setup: bool = False) -> Path:
        kind = "USER_MANAGED = true" if setup else "FETCH = function() end"
        spec = self.write_spec("s.lua", f'IDENTITY = "local.s@v1"\n{kind}\n{body}\n')
        entry = test_config.spec_entry("local.s@v1", spec, setup=["main"] if setup else None)
        return test_config.write_spec_manifest(self.work, [entry])

    def pair(self, script: str) -> Path:
        """A user-managed package whose one SETUP pair installs with `script`."""
        return self.manifest(
            "SETUP = { main = {\n"
            '  CHECK = function() return envy.exists("/nonexistent") end,\n'
            f"  INSTALL = [==[{script}]==],\n"
            "} }",
            setup=True,
        )

    def lingering(self, then: str) -> str:
        """Script text: a shell and its background child, both recorded, then `then`."""
        return (
            f"sleep 900 & echo $! >> '{self.pids}'\n"
            f"echo $$ >> '{self.pids}'\n"
            f"touch '{self.started}'\n{then}\n"
        )

    def argv(self, manifest: Path) -> list[str]:
        return [str(self.envy), "--cache-root", str(self.cache_root),
                "install", "--manifest", str(manifest)]

    def env(self, **extra) -> dict[str, str]:
        # A signal ends envy with its threads mid-work: what they hold is not a leak.
        return {**os.environ, "TMPDIR": str(self.tmp),
                "VALGRIND_OPTS": "--errors-for-leak-kinds=none", **extra}

    def recorded(self) -> list[int]:
        pids = [int(p) for p in self.pids.read_text().split()]
        self.addCleanup(self._reap, pids)
        return pids

    def held(self, work: str) -> str:
        """Script text: `work` started, all of it holding a pipe that assertReleased reads."""
        pipe = self.work / "pipe"
        pipe.unlink(missing_ok=True)
        os.mkfifo(pipe)
        self.pipe = os.open(pipe, os.O_RDONLY | os.O_NONBLOCK)
        self.addCleanup(os.close, self.pipe)
        return f"exec 9>'{pipe}'\n{work}\nsleep 0.1; touch '{self.started}'\n"

    def assertReleased(self):
        ended = select.select([self.pipe], [], [], 10.0)[0]  # it is never written to
        self.assertTrue(ended, "something the script started is still running")

    @staticmethod
    def _reap(pids: list[int]) -> None:
        for pid in filter(alive, pids):  # only a failing test leaves any
            os.kill(pid, signal.SIGKILL)

    def assertGone(self, pids: list[int]):
        self.await_condition(lambda: not any(map(alive, pids)),
                             f"all of {pids} end with envy", timeout=1.0)

    def signal_mid_script(self, manifest: Path, name: str) -> tuple[int, bytes, float]:
        """Signal envy alone once the script runs: (exit code, stderr, seconds to exit)."""
        self.started.unlink(missing_ok=True)
        self.pids.unlink(missing_ok=True)
        proc = subprocess.Popen(
            self.argv(manifest), env=self.env(), cwd=self.work,
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
        )
        try:
            self.await_condition(self.started.exists, "the script start")
            sent = time.monotonic()
            proc.send_signal(getattr(signal, name))
            returncode = proc.wait(timeout=20)
            took = time.monotonic() - sent
        finally:
            proc.kill()
            pids = self.recorded() if self.pids.exists() else []
        self.assertGone(pids)
        with proc.stderr:
            return returncode, proc.stderr.read(), took


class TestNothingOutlivesASignal(ScriptProcessCase):
    def check(self, manifest: Path):
        for name in ENDING_SIGNALS:
            with self.subTest(signal=name):
                code, stderr, _ = self.signal_mid_script(manifest, name)
                self.assertEqual(128 + getattr(signal, name), code, stderr)
                self.assertEqual([], os.listdir(self.tmp), "left in TMPDIR")
                self.assertNotIn(b"\x00", stderr)
                self.assertNotIn(b"\x1b", stderr, "terminal codes in a log")

    def test_a_phase_script(self):
        self.check(self.manifest(f"INSTALL = [==[{self.lingering('wait')}]==]"))

    def test_whatever_group_it_is_in_and_however_fast_it_forks(self):
        for name, work in STUBBORN.items():
            with self.subTest(work=name):
                script = self.held(work) + "wait"
                code, stderr, _ = self.signal_mid_script(
                    self.manifest(f"INSTALL = [==[{script}]==]"), "SIGINT")
                self.assertEqual(128 + signal.SIGINT, code, stderr)
                self.assertReleased()

    def test_what_a_nested_envy_was_running(self):
        """The inner envy's script leads a session the outer one did not make."""
        nested = self.make_temp_dir("nested")
        spec = nested / "n.lua"
        spec.write_text('IDENTITY = "local.n@v1"\nFETCH = function() end\n'
                        f"INSTALL = [==[{self.held('sleep 60 &')}wait]==]\n")
        inner = test_config.write_spec_manifest(
            nested, [test_config.spec_entry("local.n@v1", spec)])
        manifest = self.manifest(
            f"INSTALL = [==['{self.envy}' --cache-root '{self.make_temp_dir('cache2')}'"
            f" install --manifest '{inner}']==]")
        code, stderr, _ = self.signal_mid_script(manifest, "SIGTERM")
        self.assertEqual(128 + signal.SIGTERM, code, stderr)
        self.assertReleased()

    def test_a_script_that_starts_while_envy_is_ending(self):
        """A SETUP script's grace leaves the other workers time to reach their next one."""
        ending, ran = self.work / "ending", self.work / "ran"
        pair = self.write_spec("s.lua", (
            'IDENTITY = "local.s@v1"\nUSER_MANAGED = true\n'
            'SETUP = { main = { CHECK = "false", INSTALL = [==['
            f"trap 'touch \"{ending}\"; sleep 1; exit 1' TERM\n"
            f"touch '{self.started}'; while :; do sleep 0.05; done]==] }} }}\n"))
        late = self.write_spec("t.lua", (
            'IDENTITY = "local.t@v1"\nFETCH = function() end\nINSTALL = function()\n'
            f'  while not envy.exists("{ending}") do end\n'
            f"  envy.run(\"touch '{ran}'\")\nend\n"))
        manifest = test_config.write_spec_manifest(self.work, [
            test_config.spec_entry("local.s@v1", pair, setup=["main"]),
            test_config.spec_entry("local.t@v1", late)])
        code, stderr, _ = self.signal_mid_script(manifest, "SIGTERM")
        self.assertEqual(128 + signal.SIGTERM, code, stderr)
        self.assertTrue(ending.exists(), stderr)
        self.assertFalse(ran.exists(), "started after envy was told to end")
        self.assertEqual([], os.listdir(self.tmp), "left in TMPDIR")

    def test_an_interactive_script(self):
        self.check(self.manifest(
            "INSTALL = function() "
            f"envy.run([==[{self.lingering('wait')}]==], {{ interactive = true }}) end"
        ))

    def test_a_setup_script(self):
        self.check(self.pair(self.lingering("wait")))

    def test_a_setup_script_hears_the_signal_and_may_clean_up(self):
        heard = self.work / "heard"
        manifest = self.pair(
            f"trap 'sleep 0.2; touch \"{heard}\"; exit 1' TERM\n" + self.lingering("wait"))
        code, stderr, _ = self.signal_mid_script(manifest, "SIGTERM")
        self.assertEqual(128 + signal.SIGTERM, code, stderr)
        self.assertTrue(heard.exists(), "killed before its trap finished")

    def test_a_setup_script_that_ignores_the_signal_is_killed(self):
        manifest = self.pair("trap '' TERM\n" + self.lingering("while :; do sleep 1; done"))
        code, stderr, took = self.signal_mid_script(manifest, "SIGTERM")
        self.assertEqual(128 + signal.SIGTERM, code, stderr)
        self.assertLess(took, test_config.floored_timeout(10.0))

    def test_a_stalled_git_fetch(self):
        """macOS hands libgit2 the system's certificates through a file in TMPDIR."""
        with socket.create_server(("127.0.0.1", 0)) as silent:  # accepts, never answers
            url = f"http://127.0.0.1:{silent.getsockname()[1]}/r.git"
            manifest = self.manifest(f'FETCH = {{ source = "{url}", ref = "main" }}')
            proc = subprocess.Popen(
                self.argv(manifest), env=self.env(), cwd=self.work,
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            self.addCleanup(proc.stderr.close)
            self.addCleanup(proc.kill)
            silent.settimeout(20)
            with silent.accept()[0] as asked:
                asked.recv(1)  # the request is out, so the certificates are loaded
                proc.send_signal(signal.SIGTERM)
                self.assertEqual(128 + signal.SIGTERM, proc.wait(timeout=20))
        self.assertEqual([], os.listdir(self.tmp), "left in TMPDIR")

    def test_the_next_install_is_not_written_to(self):
        def body(word: str) -> str:
            writer = "(sleep 1; echo OLD > \"$D/tool\") >/dev/null 2>&1 &"
            return (
                "INSTALL = function(install_dir)\n"
                f"  envy.run([==[{writer if word == 'OLD' else ':'}\n"
                f"touch '{self.started}'; echo {word} > \"$D/tool\"\n"
                f"{'wait' if word == 'OLD' else ':'}]==], {{ env = {{ D = install_dir }} }})\n"
                "end"
            )

        self.signal_mid_script(self.manifest(body("OLD")), "SIGTERM")
        run = self.install(self.manifest(body("NEW")))
        self.assertEqual(0, run.returncode, run.stderr)
        time.sleep(1.2)  # past the orphan's write
        entry, = self.pkg_entries("local.s@v1")
        self.assertEqual("NEW\n", (entry / "pkg" / "tool").read_text())

    def test_an_ignored_hangup_stays_ignored(self):
        """`nohup envy install` survives the terminal it was started from."""
        go = self.work / "go"
        manifest = self.manifest(
            f"INSTALL = [==[touch '{self.started}'; while [ ! -e '{go}' ]; do sleep 0.05; done;"
            " echo x > f]==]")
        proc = subprocess.Popen(
            test_config.after_sh("trap '' HUP", self.argv(manifest)),
            env=self.env(), stderr=subprocess.PIPE)
        self.addCleanup(proc.stderr.close)
        self.addCleanup(proc.kill)
        self.await_condition(self.started.exists, "the script start")
        proc.send_signal(signal.SIGHUP)
        go.touch()
        self.assertEqual(0, proc.wait(timeout=20), "SIGHUP ended envy")


def command_lines() -> dict[int, str]:
    """Every process's, by pid: empty for a zombie."""
    if sys.platform == "linux":
        found = {}
        for proc in Path("/proc").glob("[0-9]*"):
            try:
                found[int(proc.name)] = (proc / "cmdline").read_text(errors="replace")
            except OSError:  # it ended
                pass
        return found
    ps = test_config.run(["ps", "-axo", "pid=,command="], capture_output=True)
    return {int(pid): command for pid, _, command in
            (line.strip().partition(" ") for line in ps.stdout.splitlines())}


# envy's parent and, as a container's first process is, every orphan's: prints the names of
# those a SIGTERM of envy leaves unreaped.
ORPHANS = """
import ctypes, os, subprocess, sys, time
ctypes.CDLL(None).prctl(36, 1)  # PR_SET_CHILD_SUBREAPER
envy = subprocess.Popen(sys.argv[2:])
while not os.path.exists(sys.argv[1]) and envy.poll() is None: time.sleep(0.01)
envy.terminate()
print(envy.wait())
while True:
    try:
        pid = os.waitid(os.P_ALL, 0, os.WEXITED | os.WNOWAIT).si_pid
    except ChildProcessError:
        break
    print(open(f"/proc/{pid}/comm").read().strip())
    os.waitpid(pid, 0)
"""


class TestNothingOutlivesAKill(ScriptProcessCase):
    """No handler runs on SIGKILL, which is how CI timeouts end envy: its watcher does it."""

    def envys(self) -> list[int]:
        """What runs as this test's envy, the watcher included."""
        return [pid for pid, command in command_lines().items()
                if str(self.envy) in command and str(self.cache_root) in command]

    def assertNoEnvys(self):
        self.await_condition(lambda: not self.envys(), "the watcher end with envy")

    def test_whatever_kind_of_script(self):
        wait = self.lingering("wait")
        for name, manifest in (
            ("phase", lambda: self.manifest(f"INSTALL = [==[{wait}]==]")),
            ("setup", lambda: self.pair(wait)),
            ("interactive", lambda: self.manifest(
                f"INSTALL = function() envy.run([==[{wait}]==], {{ interactive = true }}) end")),
        ):
            with self.subTest(kind=name):
                code, stderr, _ = self.signal_mid_script(manifest(), "SIGKILL")
                self.assertEqual(-signal.SIGKILL, code, stderr)
                self.assertNoEnvys()

    def test_whatever_group_it_is_in_and_however_fast_it_forks(self):
        for name, work in STUBBORN.items():
            with self.subTest(work=name):
                self.signal_mid_script(
                    self.manifest(f"INSTALL = [==[{self.held(work)}wait]==]"), "SIGKILL")
                self.assertReleased()

    def test_when_its_whole_group_is_killed(self):
        manifest = self.manifest(f"INSTALL = [==[{self.lingering('wait')}]==]")
        proc = subprocess.Popen(self.argv(manifest), env=self.env(), cwd=self.work,
                                stderr=subprocess.DEVNULL, start_new_session=True)
        self.addCleanup(proc.kill)
        self.await_condition(self.started.exists, "the script start")
        pids = self.recorded()
        os.killpg(proc.pid, signal.SIGKILL)
        proc.wait(timeout=20)
        self.assertGone(pids)

    @unittest.skipUnless(sys.platform == "linux", "no macOS process can change its name")
    def test_when_all_of_its_name_are_killed(self):
        """As `pkill -9 envy` does, but only to this test's."""
        def name(pid: int) -> str:
            return Path(f"/proc/{pid}/comm").read_text()

        manifest = self.manifest(f"INSTALL = [==[{self.lingering('wait')}]==]")
        proc = subprocess.Popen(self.argv(manifest), env=self.env(), cwd=self.work,
                                stderr=subprocess.DEVNULL)
        self.addCleanup(proc.kill)
        self.await_condition(self.started.exists, "the script start")
        pids = self.recorded()
        namesakes = [pid for pid in self.envys() if name(pid) == name(proc.pid)]
        self.assertIn(proc.pid, namesakes)
        for pid in namesakes:
            os.kill(pid, signal.SIGKILL)
        proc.wait(timeout=20)
        self.assertGone(pids)
        self.assertNoEnvys()

    def test_at_once_though_other_scripts_were_about_to_start(self):
        """envy dies between naming a script and forking it: nothing is there to wait for."""
        busy = [test_config.spec_entry(f"local.b{i}@v1", self.write_spec(
            f"b{i}.lua", f'IDENTITY = "local.b{i}@v1"\nFETCH = function() end\n'
                         'INSTALL = function() while true do envy.run(":") end end\n'))
            for i in range(16)]
        script = self.write_spec("s.lua", 'IDENTITY = "local.s@v1"\nFETCH = function() end\n'
                                          f"INSTALL = [==[{self.lingering('wait')}]==]\n")
        manifest = test_config.write_spec_manifest(
            self.work, [test_config.spec_entry("local.s@v1", script), *busy])
        outlived = 0.0
        for round in range(6):  # each has even odds of catching a worker in between
            self.started.unlink(missing_ok=True)
            self.pids.unlink(missing_ok=True)
            proc = subprocess.Popen(self.argv(manifest), env=self.env(), cwd=self.work,
                                    stderr=subprocess.DEVNULL)
            self.addCleanup(proc.kill)
            self.await_condition(self.started.exists, "the script start", proc)
            time.sleep(0.05 + 0.007 * round)
            pids = self.recorded()
            proc.kill()
            proc.wait(timeout=20)
            killed = time.monotonic()
            self.assertGone(pids)
            outlived += time.monotonic() - killed
        self.assertLess(outlived, 3.0, "seconds the scripts outlived envy, over 6 kills")

    def test_spares_whatever_shares_envys_session(self):
        """A SETUP script is in the session and group of the shell that ran envy."""
        for name, session in (("group", ""), ("session", "set -m; ")):
            with self.subTest(shares=name):
                self.started.unlink(missing_ok=True)
                self.pids.unlink(missing_ok=True)
                beside = self.work / "beside"
                proc = subprocess.Popen(
                    [BASH, "-c", f'{session}sleep 900 & echo $! > "{beside}"; set +m; exec "$@"',
                     "sh", *self.argv(self.pair(self.lingering("wait")))],
                    env=self.env(), cwd=self.work, stderr=subprocess.DEVNULL,
                    start_new_session=True)
                self.addCleanup(proc.kill)
                self.await_condition(self.started.exists, "the script start")
                neighbour = int(beside.read_text())
                self.addCleanup(self._reap, [neighbour])
                pids = self.recorded()
                proc.kill()
                proc.wait(timeout=20)
                self.assertGone(pids)
                self.assertNoEnvys()
                self.assertTrue(alive(neighbour), "killed with the script")

    def test_the_watcher_ends_with_envy_and_spares_a_daemon(self):
        run = self.install(self.manifest(f"INSTALL = [==[{self.lingering('echo x > f')}]==]"),
                           env=self.env())
        daemon = self.recorded()[0]
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual([], self.envys(), "envy did not wait for its watcher")
        self.assertTrue(alive(daemon))

    @unittest.skipUnless(sys.platform == "linux", "macOS always has an init")
    def test_a_signal_leaves_no_watcher_to_reap(self):
        manifest = self.manifest(f"INSTALL = [==[{self.lingering('wait')}]==]")
        run = subprocess.run(
            [sys.executable, "-c", ORPHANS, str(self.started), *self.argv(manifest)],
            env=self.env(), cwd=self.work, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, timeout=50)
        code, *orphans = run.stdout.split()
        self.assertEqual(str(128 + signal.SIGTERM), code, run.stderr)
        self.assertNotIn("script-watcher", orphans)

    def test_the_watcher_ends_when_envy_becomes_a_tool(self):
        """`envy bin` installs, then execs: the watcher has nothing left to watch."""
        go, seen = self.work / "go", self.work / "seen"
        tool = f"echo $$ > '{seen}'; while [ ! -e '{go}' ]; do sleep 0.05; done"
        manifest = self.manifest(
            f'INSTALL = "echo x > f"\nPRODUCTS = {{ t = {{ command = {{ "{BASH}", "-c", '
            f"[==[{tool}]==] }} }} }}")
        proc = subprocess.Popen(
            [str(self.envy), "--cache-root", str(self.cache_root), "bin", "--product", "t",
             "--manifest", str(manifest)], env=self.env(), cwd=self.work)
        self.addCleanup(proc.kill)
        self.await_condition(lambda: seen.exists() and seen.read_text(), "the tool start")
        self.assertEqual(proc.pid, int(seen.read_text()), "not an exec")
        self.assertEqual([], self.envys(), "the tool has a child it did not start")
        go.touch()
        self.assertEqual(0, proc.wait(timeout=20))


class TestAFailedScript(ScriptProcessCase):
    def test_takes_what_it_backgrounded_with_it(self):
        lingering = self.lingering("exit 3")
        for body in (f"INSTALL = [==[{lingering}]==]",
                     f"INSTALL = function() envy.run([==[{lingering}]==]) end"):
            with self.subTest(body=body[:20]):
                self.pids.unlink(missing_ok=True)
                run = self.install(self.manifest(body), env=self.env())
                pids = self.recorded()
                self.assertEqual(1, run.returncode, run.stderr)
                self.assertGone(pids)

    def test_whatever_group_it_is_in_and_however_fast_it_forks(self):
        for name, work in STUBBORN.items():
            with self.subTest(work=name):
                self.started.unlink(missing_ok=True)
                manifest = self.manifest(f"INSTALL = [==[{self.held(work)}exit 3]==]")
                run = self.install(manifest, env=self.env())
                self.assertEqual(1, run.returncode, run.stderr)
                self.assertTrue(self.started.exists(), run.stderr)
                self.assertReleased()

    def test_a_script_that_succeeds_keeps_its_daemon(self):
        """docs/lua_api.md: backgrounding from a script that succeeds is allowed."""
        script = self.lingering("echo x > f")
        run = self.install(self.manifest(f"INSTALL = [==[{script}]==]"), env=self.env())
        daemon = self.recorded()[0]
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(alive(daemon))


class TestWhatAScriptInherits(ScriptProcessCase):
    def lua(self, script: str) -> list[str]:
        """exit code, stdout and stderr of `script` under envy.run."""
        run = self.run_lua(
            f"local r = envy.run([==[{script}]==], {{ capture = true, check = false }})\n"
            'print(r.exit_code .. "|" .. r.stdout .. "|" .. r.stderr)\n', env=self.env())
        self.assertEqual(0, run.returncode, run.stderr)
        return run.stderr.removesuffix("\n").split("|")

    def test_sigpipe_ends_a_producer_whose_reader_has_gone(self):
        self.assertEqual(["141", "y\n", ""], self.lua("set -o pipefail; yes | head -1"))

    def test_a_producer_that_ignores_write_errors_still_stops(self):
        spun = self.work / "spun"
        self.lua(f"""perl -e '$SIG{{ALRM}} = sub {{ open F, ">{spun}"; exit }}; alarm 8;"""
                 """ print "y\\n" while 1' | head -1""")
        self.assertFalse(spun.exists(), "spun until its alarm")

    def test_an_interrupt_reaches_a_script_though_envy_was_started_with_it_ignored(self):
        """As under `envy install &`: only a script's own `&` may make a call ignore it."""
        script = f"kill -INT $$\ntouch '{self.work / 'survived'}'; echo x > f"
        for kind, manifest in (
            ("phase", lambda: self.manifest(f"INSTALL = [==[{script}]==]")),
            ("envy.run", lambda: self.manifest(
                f"INSTALL = function() envy.run([==[{script}]==]) end")),
            ("setup", lambda: self.pair(script)),
        ):
            with self.subTest(kind=kind):
                run = test_config.run(
                    test_config.after_sh("trap '' INT", self.argv(manifest())),
                    capture_output=True, env=self.env(), cwd=self.work)
                self.assertEqual(1, run.returncode, run.stderr)
                self.assertFalse((self.work / "survived").exists(), "SIGINT was ignored")

    def test_a_hangup_envy_ignores_stays_ignored_in_its_scripts(self):
        """`nohup envy install`: the build has to survive the terminal too."""
        run = test_config.run(
            test_config.after_sh("trap '' HUP", self.argv(
                self.manifest("INSTALL = [==[kill -HUP $$; echo x > f]==]"))),
            capture_output=True, env=self.env(), cwd=self.work)
        self.assertEqual(0, run.returncode, run.stderr)

    def test_the_callers_descriptor_limit(self):
        script = self.work / "s.lua"
        script.write_text('print(envy.run("ulimit -S -n", { capture = true }).stdout)\n')
        run = test_config.run(
            test_config.after_sh("ulimit -S -n 300", [self.envy, "lua", script]),
            capture_output=True, env=self.env())
        self.assertEqual("300", run.stderr.strip())

    def test_a_missing_directory_or_shell_is_named(self):
        run = self.run_lua('envy.run("echo hi", { cwd = "/nope/buld" })\n', env=self.env())
        self.assertEqual(1, run.returncode)
        self.assertIn("/nope/buld", run.stderr)
        shell = self.work / "notexec"
        shell.write_text("#!/bin/sh\n")
        run = self.run_lua(
            f'envy.run("echo hi", {{ shell = {{ file = "{shell}", ext = ".sh" }} }})\n',
            env=self.env())
        self.assertEqual(1, run.returncode)
        self.assertIn(f"{shell}", run.stderr)


@unittest.skipIf(sys.platform == "win32", "no pty on Windows")
class TestOnATerminal(ScriptProcessCase):
    def on_tty(self, manifest: Path, act) -> tuple[int, bytes]:
        """Install on a controlling terminal, calling act(primary fd) once started."""
        proc, fd, secondary = test_config.pty_spawn(
            self.argv(manifest), controlling_tty=True, cwd=str(self.work),
            env=self.env(TERM="xterm-256color"))
        self.addCleanup(proc.kill)
        self.await_condition(self.started.exists, "the script start")
        act(fd)
        return test_config.pty_collect(proc, fd, secondary, 20)

    def test_a_phase_script_cannot_wait_on_the_terminal(self):
        """It is not in the foreground, so a prompt fails at once instead of hanging."""
        got = self.work / "got"
        manifest = self.manifest(
            f"INSTALL = [==[touch '{self.started}'\n"
            f"if (read -r x < /dev/tty) 2>/dev/null; then echo read; else echo refused; fi > '{got}'\n"
            "echo x > f]==]")
        code, out = self.on_tty(manifest, lambda fd: None)
        self.assertEqual(0, code, out)
        self.assertEqual("refused\n", got.read_text())

    def test_ctrl_c_reaches_a_setup_script_once(self):
        """The terminal signals the whole group; envy passing it on would be a second."""
        heard = self.work / "heard"
        manifest = self.pair(
            f"trap 'echo int >> \"{heard}\"; n=1' INT\n" + self.lingering(
                "while [ -z \"$n\" ]; do sleep 0.05; done; sleep 0.3"))
        code, out = self.on_tty(manifest, lambda fd: os.write(fd, b"\x03"))
        self.assertGone(self.recorded())
        self.assertEqual(128 + signal.SIGINT, code, out)
        self.assertEqual("int\n", heard.read_text())

    def test_interactive_reads_envys_stdin_and_shows_an_unfinished_line(self):
        manifest = self.pair("")
        self.write_spec("s.lua", (
            'IDENTITY = "local.s@v1"\nUSER_MANAGED = true\n'
            "SETUP = { main = { CHECK = function() return false end, INSTALL = function()\n"
            f"  envy.run([==[touch '{self.started}'; [ -t 0 ] && printf 'Accept? [y/N] '\n"
            f"read -r x; echo \"SAW:$x\"]==], {{ interactive = true }})\n"
            "end } }\n"))
        seen = b""

        def answer(fd):
            nonlocal seen
            deadline = time.monotonic() + 10
            while b"Accept? [y/N] " not in seen and time.monotonic() < deadline:
                if select.select([fd], [], [], 0.05)[0]:
                    seen += os.read(fd, 65536)
            os.write(fd, b"yes\n")

        code, out = self.on_tty(manifest, answer)
        self.assertEqual(0, code, seen + out)
        self.assertIn(b"Accept? [y/N] ", seen)
        self.assertIn(b"SAW:yes", out)

    def test_the_cursor_comes_back_when_envy_stops_or_dies(self):
        go = self.work / "go"
        script = (f"touch '{self.started}'; while [ ! -e '{go}' ]; do sleep 0.05; done;"
                  " echo x > f")
        for key, resumes in ((b"\x1a", True), (b"\x1c", False), (b"\x03", False)):
            with self.subTest(key=key):
                self.started.unlink(missing_ok=True)
                go.unlink(missing_ok=True)
                self.cache_root = self.make_temp_dir("cache")
                manifest = self.manifest(f"INSTALL = [==[{script}]==]")
                proc, fd, secondary = test_config.pty_spawn(
                    [BASH, "--norc", "--noprofile", "-i"], controlling_tty=True,
                    cwd=str(self.work), env=self.env(TERM="xterm-256color", PS1="PROMPT>"))
                self.addCleanup(proc.kill)
                seen = b""

                def until(needle, after=0):
                    nonlocal seen
                    deadline = time.monotonic() + 15
                    while needle not in seen[after:]:
                        chunk = test_config.pty_read(proc, fd, deadline - time.monotonic())
                        if not chunk:
                            self.fail(f"never saw {needle!r}: {seen!r}")
                        seen += chunk

                try:
                    until(b"PROMPT>")
                    line = " ".join(f"'{a}'" for a in self.argv(manifest))
                    os.write(fd, line.encode() + b"\n")
                    until(CURSOR_HIDE)
                    self.await_condition(self.started.exists, "the script start")
                    mark = len(seen)
                    os.write(fd, key)
                    until(b"PROMPT>", mark)
                    self.assertGreater(seen.rfind(CURSOR_SHOW), seen.rfind(CURSOR_HIDE), seen)
                    if resumes:
                        go.touch()
                        mark = len(seen)
                        os.write(fd, b"fg; echo rc=$?.\n")
                        until(b"rc=0.", mark)
                        self.assertIn(CURSOR_HIDE, seen[mark:], "the resumed rows show it")
                        self.assertGreater(seen.rfind(CURSOR_SHOW), seen.rfind(CURSOR_HIDE))
                finally:
                    proc.kill()
                    os.close(secondary)
                    os.close(fd)  # first: macOS holds an exit until the pty is drained
                    proc.wait()


if __name__ == "__main__":
    unittest.main()

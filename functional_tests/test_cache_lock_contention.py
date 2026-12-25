"""Cache entry locks under cross-thread and cross-process contention.

The test plays a second envy by taking the same fcntl locks; lock paths come from a
discovery run's trace, and marker files sequence the two sides.
"""

import hashlib
import io
import os
import subprocess
import sys
import tarfile
import threading
import time
import unittest
from functools import partial
from pathlib import Path

from . import test_config
from .env import EnvyTestCase, QuietHTTPHandler
from .trace_parser import TraceParser

USER_MANAGED = (  # no payload, so a spec lock is its only lock; the pair never runs
    "USER_MANAGED = true\n"
    "SETUP = { main = { CHECK = function() return true end, "
    "INSTALL = function() end } }\n"
)


@unittest.skipIf(sys.platform == "win32", "fcntl locks are POSIX")
class TestCacheLockContention(EnvyTestCase):
    envy_watchdog_timeout = 60

    def setUp(self):
        super().setUp()
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            data = b"payload\n"
            info = tarfile.TarInfo(name="root/file.txt")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        self.archive = self.work / "payload.tar.gz"
        self.archive.write_bytes(buf.getvalue())
        self.archive_sha = hashlib.sha256(buf.getvalue()).hexdigest()
        self.go = self.work / "go"

    def spec(self, name: str, build: str = "", deps: str = "") -> Path:
        """A cache-managed local.<name>@v1 whose BUILD runs the Lua in `build`."""
        return self.write_spec(
            f"{name}.lua",
            f'IDENTITY = "local.{name}@v1"\n'
            f"{deps}\n"
            f'FETCH = {{ source = "{self.lua_path(self.archive)}", '
            f'sha256 = "{self.archive_sha}" }}\n'
            "STAGE = { strip = 1 }\n"
            f"BUILD = function() {build} end\n",
        )

    def after_go(self, seconds: float = 0) -> str:
        """BUILD Lua that waits for the test's go marker, then sleeps."""
        go = self.lua_path(self.go)
        return f'envy.run([[while [ ! -e "{go}" ]; do sleep 0.02; done; sleep {seconds}]])'

    def entry(self, name: str, extra: str = "") -> str:
        path = self.lua_path(self.work / f"{name}.lua")
        return f'{{ spec = "local.{name}@v1", source = "{path}"{extra} }}'

    def manifest_of(self, *entries: str) -> Path:
        return self.write_manifest("PACKAGES = {\n" + ",\n".join(entries) + "\n}\n")

    def lock_names(self, manifest: Path) -> dict[str, str]:
        """identity -> lock file name, from an uncontended cold run."""
        cache = self.make_temp_dir("discovery-cache")
        trace = self.work / "discovery.jsonl"
        self.go.touch()
        result = test_config.run(
            [str(self.envy), "--cache-root", str(cache), f"--trace=file:{trace}"]
            + ["install", "--manifest", str(manifest)],
            capture_output=True,
            text=True,
        )
        self.go.unlink()
        self.assertEqual(result.returncode, 0, result.stderr)
        names = {}
        for e in TraceParser(trace).parse():
            if e.event == "lock_acquired":
                names.setdefault(e.spec, Path(e.raw["lock_path"]).name)
        return names

    def start(self, manifest: Path, trace: Path):
        return test_config.popen(
            [str(self.envy), "--cache-root", str(self.cache_root)]
            + [f"--trace=file:{trace}", "install", "--manifest", str(manifest)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )

    @staticmethod
    def first_seq(trace: Path, event: str, spec: str):
        try:  # envy may still be writing it
            events = TraceParser(trace).parse()
        except Exception:
            return None
        return next((e.seq for e in events if e.event == event and e.spec == spec), None)

    def await_seq(self, trace: Path, event: str, spec: str, timeout: float = 10):
        deadline = time.monotonic() + test_config.floored_timeout(timeout)
        while (seq := self.first_seq(trace, event, spec)) is None:
            if time.monotonic() > deadline:
                return None
            time.sleep(0.02)
        return seq

    def test_cross_process_lock_cycle_is_not_a_deadlock(self):
        """envy holds b and asks for a while we hold a and wait on b: the kernel calls that
        a deadlock (one owner per process), though our b waiter never needs a."""
        self.spec("cyc_b", self.after_go(2))
        self.spec("cyc_c", self.after_go())
        cyc_c = self.entry("cyc_c", ', needed_by = "check"')  # cyc_a locks only after go
        self.spec("cyc_a", deps=f"DEPENDENCIES = {{ {cyc_c} }}")
        manifest = self.manifest_of(self.entry("cyc_a"), self.entry("cyc_b"))
        names = self.lock_names(manifest)
        locks = self.cache_root / "locks"

        trace = self.work / "trace.jsonl"
        proc = self.start(manifest, trace)
        self.assertIsNotNone(self.await_seq(trace, "lock_acquired", "local.cyc_b@v1"))

        fd_a = test_config.lock_exclusive(locks / names["local.cyc_a@v1"])
        got_b = threading.Event()

        def wait_on_b():  # parks behind envy's cyc_b, then lets go at once
            os.close(test_config.lock_exclusive(locks / names["local.cyc_b@v1"]))
            got_b.set()

        threading.Thread(target=wait_on_b, daemon=True).start()
        time.sleep(0.3)  # let the waiter park before envy's request closes the cycle
        self.go.touch()
        self.assertTrue(got_b.wait(30), "envy never released cyc_b")
        os.close(fd_a)

        _, err = proc.communicate(timeout=30)
        self.assertEqual(proc.returncode, 0, err)
        self.assertGreater(  # cyc_a waited out the cycle rather than skipping it
            self.first_seq(trace, "lock_acquired", "local.cyc_a@v1"),
            self.first_seq(trace, "lock_released", "local.cyc_b@v1"),
        )

    def test_waiting_on_one_entry_does_not_stall_other_locks(self):
        """While two option variants wait on a spec entry we hold, another spec's lock is
        still granted."""

        def sha_of(name: str) -> str:  # a sha256 routes a spec through the spec cache
            body = f'IDENTITY = "local.{name}@v1"\n' + USER_MANAGED
            path = self.write_spec(f"{name}.lua", body)
            return f', sha256 = "{hashlib.sha256(path.read_bytes()).hexdigest()}"'

        shared, late = sha_of("shared"), sha_of("late")
        self.write_spec(  # reaches for late's spec once the variants are parked on theirs
            "root.lua",
            'IDENTITY = "local.root@v1"\n'
            + USER_MANAGED
            + "local t0 = os.clock()\n"
            "while os.clock() - t0 < 0.5 do end\n"
            f"DEPENDENCIES = {{ {self.entry('late', late)} }}\n",
        )
        manifest = self.manifest_of(
            self.entry("shared", shared + ', options = { v = "a" }'),
            self.entry("shared", shared + ', options = { v = "b" }'),
            self.entry("root"),
        )
        names = self.lock_names(manifest)

        fd = test_config.lock_exclusive(self.cache_root / "locks" / names["local.shared@v1"])
        trace = self.work / "trace.jsonl"
        proc = self.start(manifest, trace)
        late_seq = self.await_seq(trace, "lock_acquired", "local.late@v1")
        os.close(fd)

        _, err = proc.communicate(timeout=30)
        self.assertIsNotNone(late_seq, "late's lock queued behind the held entry")
        self.assertEqual(proc.returncode, 0, err)
        shared_seq = self.first_seq(trace, "lock_acquired", "local.shared@v1")
        self.assertGreater(shared_seq, late_seq)  # late was granted while we held shared

    def test_failed_package_releases_its_lock_at_once(self):
        """A build failing between check and install releases its entry lock then, not when
        the run ends."""
        self.spec("fails", 'error("boom")')
        self.spec("slow", 'envy.run("sleep 2")')
        run = self.install(self.manifest_of(self.entry("fails"), self.entry("slow")))
        self.assertNotEqual(run.returncode, 0)

        def seq_of(event: str, spec: str):
            hits = (e.seq for e in run.events() if e.event == event and e.spec == spec)
            return next(hits, None)

        released = seq_of("lock_released", "local.fails@v1")
        self.assertIsNotNone(released, "the failed package never released its lock")
        self.assertLess(released, seq_of("pkg_outcome", "local.slow@v1"))

    def crossed(self, header, verbs='BUILD = "true"\nINSTALL = function() end', more="",
                rows="") -> None:
        """Two projects on one cold cache: a installs aws and its bootstrap needs jf, b the
        reverse. Each holds its spec long enough that both reach their entry's lock."""
        procs = []
        for name, wants, needs in (("a", "aws", "jf"), ("b", "jf", "aws")):
            root = self.make_temp_dir(f"project-{name}")
            for tool in ("aws", "jf"):
                slow = "local t0 = os.clock()\nwhile os.clock() - t0 < 0.4 do end\n"
                (root / f"{tool}.lua").write_text(
                    (slow if tool == needs else "")
                    + f'IDENTITY = "local.{tool}@v1"\n{verbs}\n'
                    + ("" if "FETCH" in verbs or "USER_MANAGED" in verbs
                       else "FETCH = function() end\n"),
                    encoding="utf-8",
                )
            m = self.write_manifest(
                header(needs)
                + "\nPACKAGES = { "
                + ", ".join(
                    f'{{ spec = "local.{t}@v1", source = "{t}.lua"{more} }}'
                    for t in ("aws", "jf")
                )
                + f"{rows} }}\n",
                directory=root,
            )
            procs.append(test_config.popen(
                [str(self.envy), "--cache-root", str(self.cache_root)]
                + ["install", f"local.{wants}", "--manifest", str(m)],
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            ))
        deadline = time.monotonic() + test_config.floored_timeout(10)
        try:
            for proc in procs:
                _, err = proc.communicate(timeout=max(0.1, deadline - time.monotonic()))
                self.assertEqual(0, proc.returncode, err)
        except subprocess.TimeoutExpired:
            self.fail("the two installs wait on each other's entry locks")
        finally:
            for proc in procs:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()

    def test_crossed_depot_tools_do_not_deadlock(self):
        self.crossed(
            lambda tool: f'PACKAGE_DEPOTS = {{ {{ DEPENDS = {{ "local.{tool}@v1" }},'
            " FETCH = function(ctx) return {} end } }"
        )

    @staticmethod
    def shell_from(tool: str) -> str:
        return (f'DEFAULT_SHELL = {{ DEPENDS = {{ "local.{tool}@v1" }},'
                " SHELL = function() return ENVY_SHELL.SH end }")

    def test_crossed_default_shell_tools_do_not_deadlock(self):
        """Whatever may yet ask for the shell: a string, or a function that runs one."""
        for verbs in (
            'BUILD = "true"\nINSTALL = function() end',
            'BUILD = function() envy.run("true") end\nINSTALL = function() end',
            'INSTALL = function() return "true" end',
        ):
            with self.subTest(verbs=verbs):
                test_config.rmtree(self.cache_root / "packages")
                self.crossed(self.shell_from, verbs)

    def test_crossed_shell_tools_from_a_fetch_only_depot_do_not_deadlock(self):
        """An imported fetch/ still builds, so its string BUILD still needs the shell."""
        verbs = ('FETCH = function(tmp) envy.write(tmp .. "/s", "s");'
                 ' envy.commit_fetch("s") end\n'
                 'BUILD = "true"\nINSTALL = function() end')
        for tool in ("aws", "jf"):
            self.write_spec(f"{tool}.lua", f'IDENTITY = "local.{tool}@v1"\n{verbs}\n')
        m = self.write_manifest(
            'PACKAGES = { { spec = "local.aws@v1", source = "aws.lua" },'
            ' { spec = "local.jf@v1", source = "jf.lua" } }\n')
        out = self.make_temp_dir("depot")
        exported = self.run_envy("export", "-o", out, "--manifest", m)
        self.assertEqual(0, exported.returncode, exported.stderr)
        (out / "depot.txt").write_text(exported.stdout, encoding="utf-8")
        test_config.rmtree(self.cache_root / "packages")
        self.crossed(
            lambda tool: self.shell_from(tool)
            + f'\nPACKAGE_DEPOTS = {{ "{(out / "depot.txt").as_posix()}" }}',
            verbs,
        )

    def test_crossed_shell_tools_with_setup_pairs_do_not_deadlock(self):
        """A pair holds a lock of its own while its script waits for the shell."""
        done = self.make_temp_dir("done").as_posix()
        self.crossed(
            self.shell_from,
            "USER_MANAGED = true\nSETUP = { main = {\n"
            f'  CHECK = function() return envy.exists("{done}/" .. IDENTITY) end,\n'
            "  INSTALL = function()\n"
            '    envy.run("true")\n'
            f'    envy.write("{done}/" .. IDENTITY, "")\n'
            "  end } }",
            ', setup = { "main" }',
        )

    def test_crossed_shell_tools_whose_dependency_has_a_pair_do_not_deadlock(self):
        """Neither payload runs a script; the pair each waits for, lock in hand, does."""
        done = self.make_temp_dir("done").as_posix()
        for tool in ("aws", "jf"):
            self.write_spec(
                f"{tool}_dep.lua",
                f'IDENTITY = "local.{tool}_dep@v1"\nUSER_MANAGED = true\n'
                f'SETUP = {{ main = {{ CHECK = "test -f {done}/{tool}",'
                f' INSTALL = "touch {done}/{tool}" }} }}\n',
            )
        work = self.lua_path(self.work)
        self.crossed(
            self.shell_from,
            f'FETCH = {{ source = "{self.lua_path(self.archive)}" }}\n'
            'local dep = IDENTITY:match("%.(%a+)") .. "_dep"\n'
            'DEPENDENCIES = { { spec = "local." .. dep .. "@v1",'
            f' source = "{work}/" .. dep .. ".lua" }} }}',
            rows="".join(
                f', {{ spec = "local.{t}_dep@v1", source = "{work}/{t}_dep.lua",'
                ' setup = { "main" } }'
                for t in ("aws", "jf")
            ),
        )


    # -- an EXPORTABLE package whose depot archive is no good ----------------

    def exportable(self, tools, verbs: str) -> tuple[Path, dict[str, Path]]:
        """A depot index of local.<tool>@v1 and its archives, out of an emptied cache."""
        for tool in tools:
            self.write_spec(f"{tool}.lua", f'IDENTITY = "local.{tool}@v1"\n{verbs}\n')
        m = self.write_manifest("PACKAGES = { " + ", ".join(
            f'{{ spec = "local.{t}@v1", source = "{t}.lua" }}' for t in tools) + " }\n")
        out = self.make_temp_dir("depot")
        exported = self.run_envy("export", "-o", out, "--manifest", m)
        self.assertEqual(0, exported.returncode, exported.stderr)
        index = out / "depot.txt"
        index.write_text(exported.stdout, encoding="utf-8")
        test_config.rmtree(self.cache_root / "packages")
        archives = {t: next(out.glob(f"local.{t}@*")) for t in tools}
        return index, archives

    @staticmethod
    def spoil(index: Path, archives: dict[str, Path], how: str) -> None:
        """Every way an archive an index names turns out to be unusable."""
        for archive in archives.values():
            whole = archive.read_bytes()
            old = hashlib.sha256(whole).hexdigest()
            if how == "gone":
                archive.unlink()
                continue
            if how == "cut short":
                archive.write_bytes(whole[: len(whole) // 2])
            elif how == "of something else":
                with tarfile.open(archive, "w:gz") as tar:
                    tar.addfile(tarfile.TarInfo("neither-pkg-nor-fetch"))
            if how == "wrong bytes":
                archive.write_bytes(whole[:-1] + bytes([whole[-1] ^ 1]))
            else:  # the index vouches for it, so only unpacking finds out
                new = hashlib.sha256(archive.read_bytes()).hexdigest()
                index.write_text(index.read_text("utf-8").replace(old, new), encoding="utf-8")

    SPOILED = ("wrong bytes", "cut short", "of something else", "gone")

    def paired(self, done: Path, until: str, edge: str = "") -> tuple[str, str]:
        """(verbs, rows) of aws and jf, each needing a package whose pair asks for the shell
        once `until`, by when both entries would be locked."""
        for tool in ("aws", "jf"):
            self.write_spec(
                f"{tool}_dep.lua",
                f'IDENTITY = "local.{tool}_dep@v1"\nUSER_MANAGED = true\n'
                "SETUP = { main = { CHECK = function()\n"
                f"  local t0 = os.clock()\n  while not ({until}) do end\n"
                f'  return envy.exists("{done}/{tool}")\n'
                f'end, INSTALL = "touch {done}/{tool}" }} }}\n',
            )
        verbs = (
            f'FETCH = {{ source = "{self.lua_path(self.archive)}" }}\n'
            'local dep = IDENTITY:match("%.(%a+)") .. "_dep"\n'
            f'DEPENDENCIES = {{ {{ spec = "local." .. dep .. "@v1",{edge}'
            f' source = "{self.lua_path(self.work)}/" .. dep .. ".lua" }} }}')
        rows = "".join(
            f', {{ spec = "local.{t}_dep@v1", source = "{self.work}/{t}_dep.lua",'
            ' setup = { "main" } }' for t in ("aws", "jf"))
        return verbs, rows

    def crossed_from(self, index: Path, verbs: str, rows: str) -> None:
        """crossed(), EXPORTABLE and with that depot; both end up with their payload."""
        self.crossed(
            lambda tool: self.shell_from(tool)
            + f'\nPACKAGE_DEPOTS = {{ "{index.as_posix()}" }}',
            f"EXPORTABLE = true\n{verbs}", rows=rows)
        for tool in ("aws", "jf"):
            entry, = self.pkg_entries(f"local.{tool}@v1")
            self.assertEqual("payload\n", (entry / "pkg/root/file.txt").read_text())

    def test_crossed_shell_tools_whose_depot_archive_is_no_good_do_not_deadlock(self):
        """The archive needed no shell; the source build it falls back to waits for one."""
        done = self.make_temp_dir("done")
        verbs, rows = self.paired(done, f'envy.exists("{done}/both")')
        for how in ("nothing", "a fetch/ from before EXPORTABLE", *self.SPOILED):
            with self.subTest(spoiled=how):
                test_config.rmtree(self.cache_root / "packages")
                exportable = "" if "fetch/" in how else "EXPORTABLE = true\n"
                index, archives = self.exportable(("aws", "jf"), exportable + verbs)
                if how in self.SPOILED:
                    self.spoil(index, archives, how)
                for f in done.iterdir():
                    f.unlink()
                url = self.serve_once_both_ask(index.parent, done / "both")
                index.write_text(
                    index.read_text("utf-8").replace(str(index.parent), url), "utf-8")
                self.crossed_from(index, verbs, rows)

    def test_crossed_shell_tools_an_import_waits_for_do_not_deadlock(self):
        """Nothing is asked of the depot while an edge, or an earlier `envy import`, is first."""
        done = self.make_temp_dir("done")
        for how, edge, exportable in (("an edge", ' needed_by = "import",', "EXPORTABLE = true\n"),
                                      ("envy import", "", "")):
            with self.subTest(first=how):
                test_config.rmtree(self.cache_root / "packages")
                verbs, rows = self.paired(done, "os.clock() - t0 > 1.5", edge)
                index, archives = self.exportable(("aws", "jf"), exportable + verbs)
                for archive in archives.values() if how == "envy import" else ():
                    run = self.run_envy("import", archive)
                    self.assertEqual(0, run.returncode, run.stderr)
                for f in done.iterdir():
                    f.unlink()
                self.crossed_from(index, verbs, rows)

    def test_a_fetch_import_is_used_once_the_shell_is_known(self):
        """Giving up the entry for the shell keeps what was imported: FETCH doesn't run."""
        ran = self.work / "fetched"
        fetch = (f'FETCH = function(tmp) io.open("{ran}", "a"):write("x")\n'
                 '  envy.write(tmp .. "/s", "s"); envy.commit_fetch("s") end\n'
                 'INSTALL = "cp ../../fetch/s got"')
        index = self.make_temp_dir("index") / "depot.txt"
        index.touch()
        self.write_spec("tool.lua", f'IDENTITY = "local.tool@v1"\n{fetch}\n')
        m = self.shell_held(index, self.work / "asked", self.work / "go")
        exported = self.run_envy("export", "-o", self.make_temp_dir("depot"), "--manifest", m)
        self.assertEqual(0, exported.returncode, exported.stderr)
        self.assertEqual("x", ran.read_text())
        index.write_text(exported.stdout, encoding="utf-8")
        test_config.rmtree(self.cache_root / "packages")
        self.write_spec("tool.lua",
                        f'IDENTITY = "local.tool@v1"\nEXPORTABLE = true\n{fetch}\n')
        run = self.install(m)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(2, len(run.events("lock_acquired", "local.tool@v1")))
        self.assertEqual("x", ran.read_text(), "the archive held what FETCH supplies")
        entry, = self.pkg_entries("local.tool@v1")
        self.assertEqual("s", (entry / "pkg/got").read_text())

    def serve_once_both_ask(self, directory: Path, both: Path) -> str:
        """Serves `directory`, but nothing until two files of it are asked for, and then
        makes `both`. An asker holds its entry's lock, so by then each holds its own."""
        asked = set()

        class Handler(QuietHTTPHandler):
            def do_GET(self):
                asked.add(self.path)
                if len(asked) == 2:
                    both.touch()
                for _ in range(500):
                    if both.exists():
                        break
                    time.sleep(0.02)
                super().do_GET()

        return self.serve_handler(partial(Handler, directory=str(directory)))

    BUILT = 'EXPORTABLE = true\nFETCH = function() end\nINSTALL = "echo built > f"'

    def late_shell(self, index: Path, before: str) -> Path:
        """local.tool@v1 behind `index`, its shell a function that runs `before` first. It
        has DEPENDS, so no hash waits for it: only what runs a script does."""
        sh = self.write_spec("sh.lua", 'IDENTITY = "local.sh@v1"\nUSER_MANAGED = true\n'
                                       "SETUP = { main = { CHECK = function() return true end,"
                                       " INSTALL = function() end } }\n")
        return self.write_manifest(
            f'PACKAGE_DEPOTS = {{ "{index.as_posix()}" }}\n'
            f'DEFAULT_SHELL = {{ DEPENDS = {{ "local.sh@v1" }}, SHELL = function()\n{before}\n'
            "  return ENVY_SHELL.SH\nend }\n"
            f'PACKAGES = {{ {{ spec = "local.sh@v1", source = "{self.lua_path(sh)}" }},\n'
            '  { spec = "local.tool@v1", source = "tool.lua" } }\n')

    def shell_held(self, index: Path, asked: Path, go: Path) -> Path:
        """late_shell whose function, under HOLD, says it was asked and waits for `go`."""
        return self.late_shell(
            index,
            '  if os.getenv("HOLD") then\n'
            f'    io.open("{asked}", "w"):close()\n'
            f'    while not io.open("{go}") do end\n'
            "  end")

    def held_run(self, how: str):
        """An envy whose archive was no good, now waiting for its shell: (proc, go, m, trace)."""
        asked, go = self.work / "asked", self.work / "shell-go"
        for f in (asked, go):
            f.unlink(missing_ok=True)
        index = self.make_temp_dir("index") / "depot.txt"
        index.touch()
        self.write_spec("tool.lua", f'IDENTITY = "local.tool@v1"\n{self.BUILT}\n')
        m = self.shell_held(index, asked, go)  # exported under its own shell: that is its key
        out = self.make_temp_dir("depot")
        exported = self.run_envy("export", "-o", out, "--manifest", m)
        self.assertEqual(0, exported.returncode, exported.stderr)
        index.write_text(exported.stdout, encoding="utf-8")
        test_config.rmtree(self.cache_root / "packages")
        self.spoil(index, {"tool": next(out.glob("local.tool@*"))}, how)
        trace = self.make_temp_dir("trace") / "t.jsonl"
        proc = test_config.popen(
            [str(self.envy), "--cache-root", str(self.cache_root), f"--trace=file:{trace}",
             "install", "--manifest", str(m)],
            env={**test_config.get_test_env(), "HOLD": "1"},
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.addCleanup(proc.stderr.close)
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        self.await_condition(asked.exists, "the shell being asked for", proc)
        return proc, go, m, trace

    def outcome(self, proc, trace: Path) -> str:
        _, err = proc.communicate(timeout=30)
        self.assertEqual(0, proc.returncode, err)
        return next(e.raw["outcome"] for e in TraceParser(trace).parse()
                    if e.event == "pkg_outcome" and e.spec == "local.tool@v1")

    def test_an_entry_is_free_while_its_builder_waits_for_the_shell(self):
        """Whoever else needs the package builds it, and the one that waited takes that."""
        proc, go, m, trace = self.held_run("wrong bytes")
        other = self.make_temp_dir("other") / "envy.lua"  # else it waits for m's install lock
        other.write_text(m.read_text("utf-8"), encoding="utf-8")
        (other.parent / "tool.lua").write_text((self.work / "tool.lua").read_text("utf-8"))
        run = self.run_envy("install", "--manifest", other, "--ignore-depot", timeout=15)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("installed", run.outcomes()["local.tool@v1"])
        entry, = self.pkg_entries("local.tool@v1")
        built = (entry / "pkg" / "f").stat()
        go.touch()
        self.assertEqual("cache_hit", self.outcome(proc, trace))
        self.assertEqual(built, (entry / "pkg" / "f").stat())

    def test_a_package_is_built_after_its_archive_was_no_good(self):
        for how in self.SPOILED:
            with self.subTest(spoiled=how):
                test_config.rmtree(self.cache_root / "packages")
                proc, go, _, trace = self.held_run(how)
                go.touch()
                self.assertEqual("installed", self.outcome(proc, trace))
                entry, = self.pkg_entries("local.tool@v1")
                self.assertEqual("built\n", (entry / "pkg" / "f").read_text())
                self.assertTrue((entry / "envy-complete").exists())
                self.assertEqual([], list((self.cache_root / "locks").iterdir()))

    def test_a_shell_that_fails_matters_only_if_the_archive_did_too(self):
        """Not even to an import that waits for another package first."""
        self.write_spec("dep.lua", 'IDENTITY = "local.dep@v1"\nFETCH = function() end\n'
                                   "INSTALL = function() end\n")
        edge = ('DEPENDENCIES = { { spec = "local.dep@v1", source = "dep.lua",'
                ' needed_by = "import" } }\n')
        for built in (self.BUILT, edge + self.BUILT):
            with self.subTest(edge=built != self.BUILT):
                test_config.rmtree(self.cache_root / "packages")
                self.shell_fails(built)

    def shell_fails(self, built: str) -> None:
        index = self.make_temp_dir("index") / "depot.txt"
        index.touch()
        self.write_spec("tool.lua", f'IDENTITY = "local.tool@v1"\n{built}\n')
        m = self.late_shell(index, '  if os.getenv("BAD") then error("no shell today") end')
        out = self.make_temp_dir("depot")
        exported = self.run_envy("export", "-o", out, "--manifest", m)
        self.assertEqual(0, exported.returncode, exported.stderr)
        index.write_text(exported.stdout, encoding="utf-8")
        env = {**test_config.get_test_env(), "BAD": "1"}
        test_config.rmtree(self.cache_root / "packages")
        whole = self.install(m, env=env, timeout=30)
        self.assertEqual("imported", whole.outcomes().get("local.tool@v1"), whole.stderr)

        test_config.rmtree(self.cache_root / "packages")
        self.spoil(index, {"tool": next(out.glob("local.tool@*"))}, "wrong bytes")
        run = self.install(m, env=env, timeout=30)
        self.assertEqual(1, run.returncode, run.stderr)
        self.assertIn("no shell today", run.stderr)
        self.assertFalse(self.pkg_complete("local.tool@v1"))
        self.assertEqual([], list((self.cache_root / "locks").iterdir()))


if __name__ == "__main__":
    unittest.main()

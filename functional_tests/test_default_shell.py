"""Functional coverage for a manifest DEFAULT_SHELL that names an envy-managed
interpreter.

The interpreter here is a shim the provider package installs at bin/myshell: it sets
ENVY_SHIM and re-execs /bin/sh. Any string verb that observes ENVY_SHIM therefore ran
through the manifest shell, and any that does not ran through the platform built-in --
which is what lets one fixture prove both the wiring and its carve-out.

The shim tests are POSIX-only: a Windows custom shell would have to name a system
interpreter (cmd.exe, powershell.exe) as argv[0], so the run could no longer
distinguish the envy-managed path from the built-in one. The declaration and error
paths below are exercised on every platform.
"""

import hashlib
import io
import os
import sys
import tarfile
import unittest
from pathlib import Path

from .env import EnvyTestCase

posix_only = unittest.skipIf(
    sys.platform == "win32", "shim interpreter requires a POSIX shell"
)

# Provider spec. Its own STAGE is a string verb, so it runs under whatever shell the
# manifest hands it -- and it is the package supplying that shell, so the carve-out
# must hand it the built-in. It also records what it saw, for the carve-out test.
SPEC_INTERPRETER = """IDENTITY = "local.ds_interp@v1"
PRODUCTS = {{ myshell = "bin/myshell" }}

FETCH = {{ source = "{ARCHIVE}", sha256 = "{HASH}" }}

STAGE = [[
mkdir -p bin
printf '#!/bin/sh\\nENVY_SHIM=1 exec /bin/sh "$@"\\n' > bin/myshell
chmod +x bin/myshell
echo "${{ENVY_SHIM:-none}}" > shim-seen.txt
]]
"""

# Consumer spec. Its STAGE fails outright unless the manifest shell ran it.
SPEC_CONSUMER = """IDENTITY = "local.ds_consumer@v1"

FETCH = {{ source = "{ARCHIVE}", sha256 = "{HASH}" }}

STAGE = [[
test -n "$ENVY_SHIM" || exit 1
echo ok > marker.txt
]]
"""


# A package the machinery bootstraps with -- a package-depot DEPENDS entry, or a
# fetch closure member. Both run before the manifest shell can exist, so its string
# verb must see the platform built-in; it records which one it got.
SPEC_TOOL = """IDENTITY = "local.ds_tool@v1"

FETCH = {{ source = "{ARCHIVE}", sha256 = "{HASH}" }}

STAGE = [[
echo "${{ENVY_SHIM:-none}}" > tool-ran.txt
]]
"""

# A bundle whose custom fetch writes one throwaway user-managed spec. Declared in the
# manifest, so it executes under the manifest Lua lock.
BUNDLE_BODY = r"""
        local b = io.open(tmp_dir .. "/envy-bundle.lua", "w")
        b:write('BUNDLE = "corp.specs@r1"\nSPECS = { ["corp.thing@r1"] = "thing.lua" }\n')
        b:close()
        local t = io.open(tmp_dir .. "/thing.lua", "w")
        t:write('IDENTITY = "corp.thing@r1"\nUSER_MANAGED = true\n' ..
                'SETUP = { m = { CHECK = function() return true end, ' ..
                'INSTALL = function() end } }\n')
        t:close()
"""

SHELL_FN = """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = function()
    return { file = { envy.product("myshell") }, ext = ".sh" }
  end,
}
"""


class TestDefaultShell(EnvyTestCase):
    envy_watchdog_timeout = 60

    def setUp(self):
        super().setUp()
        self.archive = self.work / "payload.tar.gz"
        self.archive_hash = self._make_archive(self.archive)

    @staticmethod
    def _make_archive(path: Path) -> str:
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            data = b"payload\n"
            info = tarfile.TarInfo("root/file1.txt")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        blob = buf.getvalue()
        path.write_bytes(blob)
        return hashlib.sha256(blob).hexdigest()

    def _spec(self, name: str, template: str) -> Path:
        return self.write_spec(
            f"{name}.lua",
            template.format(ARCHIVE=self.lua_path(self.archive), HASH=self.archive_hash),
        )

    def _manifest(self, default_shell: str) -> Path:
        interp = self._spec("interp", SPEC_INTERPRETER)
        consumer = self._spec("consumer", SPEC_CONSUMER)
        return self.write_manifest(
            f"""
PACKAGES = {{
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
  {{ spec = "local.ds_consumer@v1", source = "{self.lua_path(consumer)}" }},
}}

{default_shell}
"""
        )

    def _find_one(self, name: str) -> Path:
        hits = list(self.cache_root.rglob(name))
        self.assertEqual(1, len(hits), f"expected exactly one {name}, got {hits}")
        return hits[0]

    # -- the wiring ---------------------------------------------------------

    @posix_only
    def test_product_resolves_managed_interpreter(self):
        """envy.product() in DEFAULT_SHELL names a package installed by DEPENDS."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = function()
    return { file = { envy.product("myshell") }, ext = ".sh" }
  end,
}
"""
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)

        # The consumer's string verb only gets this far under the shim.
        self.assertEqual("ok\n", self._find_one("marker.txt").read_text())

        access = run.events("lua_ctx_product_access")
        self.assertEqual(1, len(access), access)
        self.assertEqual("envy.DEFAULT_SHELL@v1", access[0].spec)
        self.assertEqual("local.ds_interp@v1", access[0].raw["provider"])
        self.assertTrue(access[0].raw["allowed"])

    @posix_only
    def test_package_resolves_managed_interpreter(self):
        """envy.package() works from DEFAULT_SHELL for the same DEPENDS entry."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = function()
    return { file = { envy.package("local.ds_interp@v1") .. "/bin/myshell" }, ext = ".sh" }
  end,
}
"""
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("ok\n", self._find_one("marker.txt").read_text())

    @posix_only
    def test_interpreter_runs_under_builtin_shell(self):
        """The DEPENDS closure supplies the shell, so it cannot consume it."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = function()
    return { file = { envy.product("myshell") }, ext = ".sh" }
  end,
}
"""
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("none\n", self._find_one("shim-seen.txt").read_text())

    @posix_only
    def test_depends_completes_before_any_other_string_verb(self):
        """The interpreter is installed before a consumer's first string verb."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = function()
    return { file = { envy.product("myshell") }, ext = ".sh" }
  end,
}
"""
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)

        def seq(spec, event, phase):
            matching = [
                e for e in run.events(event, spec=spec) if e.raw["phase"] == phase
            ]
            self.assertEqual(1, len(matching), f"{spec} {event} {phase}: {matching}")
            return matching[0].seq

        # The shell is resolved once, and only after DEPENDS lands: the consumer's
        # stage script cannot start before that, and cannot finish after it.
        resolved = run.events("default_shell_resolved")
        self.assertEqual(1, len(resolved), resolved)
        self.assertEqual("file", resolved[0].raw["shell"])
        self.assertEqual([1], [e.raw["depends"] for e in run.events("default_shell_resolving")])

        interp_installed = seq("local.ds_interp@v1", "phase_complete", "install")
        consumer_staged = seq("local.ds_consumer@v1", "phase_complete", "stage")

        self.assertLess(
            interp_installed,
            resolved[0].seq,
            "the shell must resolve only after its interpreter is installed",
        )
        self.assertLess(
            resolved[0].seq,
            consumer_staged,
            "the consumer's stage script must run through the resolved shell",
        )

    @posix_only
    def test_carve_out_reaches_transitive_members(self):
        """A package the interpreter depends on is carved out too, and is here also
        a root in its own right — so it is reached by propagation, not by the
        DEPENDS entry that seeded the closure.

        Propagation can land after the dependency is already parked waiting for the
        shell; mark_closure's global notify is what releases it, so the bit is the
        only membership test the engine needs.
        """
        base = self.write_spec(
            "base.lua",
            f"""IDENTITY = "local.ds_base@v1"
PRODUCTS = {{ base_marker = "base-ran.txt" }}

FETCH = {{ source = "{self.lua_path(self.archive)}", sha256 = "{self.archive_hash}" }}

STAGE = [[
echo "${{ENVY_SHIM:-none}}" > base-ran.txt
]]
""",
        )
        interp = self.write_spec(
            "interp_dep.lua",
            f"""IDENTITY = "local.ds_interp@v1"
PRODUCTS = {{ myshell = "bin/myshell" }}

DEPENDENCIES = {{
  {{ spec = "local.ds_base@v1", source = "{self.lua_path(base)}" }},
}}

FETCH = {{ source = "{self.lua_path(self.archive)}", sha256 = "{self.archive_hash}" }}

STAGE = [[
mkdir -p bin
printf '#!/bin/sh\\nENVY_SHIM=1 exec /bin/sh "$@"\\n' > bin/myshell
chmod +x bin/myshell
]]
""",
        )
        consumer = self._spec("consumer", SPEC_CONSUMER)

        manifest = self.write_manifest(
            f"""
PACKAGES = {{
  {{ spec = "local.ds_base@v1", source = "{self.lua_path(base)}" }},
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
  {{ spec = "local.ds_consumer@v1", source = "{self.lua_path(consumer)}" }},
}}

DEFAULT_SHELL = {{
  DEPENDS = {{ "local.ds_interp@v1" }},
  SHELL = function()
    return {{ file = {{ envy.product("myshell") }}, ext = ".sh" }}
  end,
}}
"""
        )

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("ok\n", self._find_one("marker.txt").read_text())
        # The transitive member is carved out too, whichever way it was reached.
        self.assertEqual("none\n", self._find_one("base-ran.txt").read_text())

    # -- the bootstrap-shell rule -------------------------------------------

    @posix_only
    def test_depot_bootstrap_string_verb_gets_the_builtin(self):
        """A package-depot DEPENDS entry cannot wait on the manifest shell.

        The shell waits for its interpreter; the interpreter's import phase waits for
        the depot; the depot waits for this tool. Only the bootstrap rule breaks that
        cycle -- before it, the tool blocked here and the run deadlocked.
        """
        interp = self._spec("interp", SPEC_INTERPRETER)
        consumer = self._spec("consumer", SPEC_CONSUMER)
        tool = self._spec("tool", SPEC_TOOL)
        manifest = self.write_manifest(
            f"""
PACKAGES = {{
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
  {{ spec = "local.ds_consumer@v1", source = "{self.lua_path(consumer)}" }},
  {{ spec = "local.ds_tool@v1", source = "{self.lua_path(tool)}" }},
}}

PACKAGE_DEPOTS = {{
  {{ DEPENDS = {{ "local.ds_tool@v1" }}, FETCH = function(ctx) return "" end }},
}}
{SHELL_FN}
"""
        )
        run = self.install(manifest, timeout=90)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("none\n", self._find_one("tool-ran.txt").read_text())
        self.assertEqual("ok\n", self._find_one("marker.txt").read_text())

        # The tool is exempt either way: it never reaches the wait, or it leaves the
        # moment the depot's on_start flags it. It never consults the index.
        waits = {e.spec: e.raw["result"] for e in run.events("depot_wait")}
        self.assertEqual("ready", waits.get("local.ds_consumer@v1"), waits)
        self.assertEqual([], [s for s, r in waits.items() if r == "failed"], waits)
        if "local.ds_tool@v1" in waits:
            self.assertEqual("bootstrap", waits["local.ds_tool@v1"], waits)

    @posix_only
    def test_fetch_closure_member_gets_the_builtin(self):
        """A source.dependencies member runs during resolution, before the shell.

        Nothing wires it to the interpreter, so a reachability test can never find it;
        its closure bit is the whole answer. Before the rule it blocked until the
        interpreter installed and then ran under the manifest shell.
        """
        interp = self._spec("interp", SPEC_INTERPRETER)
        consumer = self._spec("consumer", SPEC_CONSUMER)
        tool = self._spec("tool", SPEC_TOOL)
        manifest = self.write_manifest(
            f"""
BUNDLES = {{
  corp = {{ identity = "corp.specs@r1",
    source = {{
      dependencies = {{
        {{ spec = "local.ds_tool@v1", source = "{self.lua_path(tool)}" }},
      }},
      fetch = function(tmp_dir)
{BUNDLE_BODY}
        envy.commit_fetch({{ "envy-bundle.lua", "thing.lua" }})
      end }} }},
}}

PACKAGES = {{
  {{ spec = "corp.thing@r1", bundle = "corp" }},
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
  {{ spec = "local.ds_consumer@v1", source = "{self.lua_path(consumer)}" }},
}}
{SHELL_FN}
"""
        )
        run = self.install(manifest, timeout=90)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("none\n", self._find_one("tool-ran.txt").read_text())
        self.assertEqual("ok\n", self._find_one("marker.txt").read_text())

    @posix_only
    def test_manifest_bundle_fetch_may_call_envy_run(self):
        """A manifest bundle's fetch runs inside the manifest Lua lock.

        Evaluating the shell needs that same non-recursive lock, so asking for one
        here would deadlock against this very call; the built-in is the only answer.
        """
        interp = self._spec("interp", SPEC_INTERPRETER)
        manifest = self.write_manifest(
            f"""
BUNDLES = {{
  corp = {{ identity = "corp.specs@r1",
    source = {{
      fetch = function(tmp_dir)
        envy.run('echo "${{ENVY_SHIM:-none}}" > shell-seen.txt')
{BUNDLE_BODY}
        envy.commit_fetch({{ "envy-bundle.lua", "thing.lua", "shell-seen.txt" }})
      end }} }},
}}

PACKAGES = {{
  {{ spec = "corp.thing@r1", bundle = "corp" }},
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
}}
{SHELL_FN}
"""
        )
        run = self.install(manifest, timeout=90)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("none\n", self._find_one("shell-seen.txt").read_text())

    def test_sync_only_does_not_install_the_interpreter(self):
        """Resolve-only commands never run a string verb, so no shell is ever needed."""
        manifest = self._manifest(SHELL_FN)
        run = self.run_envy("install", "--sync-only", "--manifest", manifest, timeout=90)
        self.assertEqual(0, run.returncode, run.stderr)
        # A PACKAGES entry, so --sync-only resolves its spec; no payload phase runs, so
        # nothing is fetched, built, or installed.
        started = {e.raw["phase"] for e in run.events("phase_start", spec="local.ds_interp@v1")}
        self.assertLessEqual(started, {"spec_fetch"})
        self.assertFalse(
            self.pkg_complete("local.ds_interp@v1"), "--sync-only installed the interpreter"
        )
        self.assertEqual([], run.events("default_shell_resolved"))

    def test_a_pair_for_another_platform_needs_no_interpreter(self):
        """A payload waits for the shell its dependencies' pairs may need: those that run."""
        interp = self._spec("interp", SPEC_INTERPRETER)
        dep = self.write_spec("dep.lua", """IDENTITY = "local.dep@v1"
USER_MANAGED = true
SETUP = {
  there = { PLATFORMS = { envy.PLATFORM == "windows" and "linux" or "windows" },
            CHECK = "exit 0", INSTALL = "exit 0" },
  here = { CHECK = "exit 0", INSTALL = "exit 0" },
}
""")
        top = self._spec("top", """IDENTITY = "local.top@v1"
DEPENDENCIES = {{ {{ spec = "local.dep@v1", source = "dep.lua" }} }}
FETCH = {{ source = "{ARCHIVE}", sha256 = "{HASH}" }}
""")
        manifest = self.write_manifest(f"""
PACKAGES = {{
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
  {{ spec = "local.dep@v1", source = "{self.lua_path(dep)}", setup = {{ "there" }} }},
  {{ spec = "local.top@v1", source = "{self.lua_path(top)}" }},
}}
{SHELL_FN}""")
        run = self.run_envy("install", "local.top@v1", "--manifest", manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(self.pkg_complete("local.top@v1"))
        self.assertFalse(self.pkg_complete("local.ds_interp@v1"), run.stderr)

    # -- declaration errors -------------------------------------------------

    def test_product_without_depends_is_refused(self):
        """No DEPENDS means no edge to authorize against; say so, do not guess."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  SHELL = function()
    return { file = { envy.product("myshell") }, ext = ".sh" }
  end,
}
"""
        )
        run = self.install(manifest)
        self.assertNotEqual(0, run.returncode)
        self.assertIn("DEFAULT_SHELL function failed", run.stderr)
        self.assertIn("envy.DEFAULT_SHELL@v1", run.stderr)

    def test_unknown_depends_is_refused(self):
        """DEPENDS names packages the manifest declares, as PACKAGE_DEPOTS does."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.nonexistent@v9" },
  SHELL = function() return ENVY_SHELL.BASH end,
}
"""
        )
        run = self.install(manifest)
        self.assertNotEqual(0, run.returncode)
        self.assertIn("local.nonexistent@v9", run.stderr)

    def test_weak_reference_in_depends_closure_is_refused(self):
        """DEPENDS is a strong-only closure, on the same grounds as the others.

        Its members are started at target=completion before any worker exists, so
        they reach their own string verbs long before resolve_weak_references() runs
        -- an unresolved reference there is a needed_by violation, or worse a silent
        one, not something the barrier could still satisfy.
        """
        interp = self.write_spec(
            "interp_weak.lua",
            f"""IDENTITY = "local.ds_interp@v1"
PRODUCTS = {{ myshell = "bin/myshell" }}

DEPENDENCIES = {{
  {{ product = "wk", needed_by = "stage" }},
}}

FETCH = {{ source = "{self.lua_path(self.archive)}", sha256 = "{self.archive_hash}" }}
""",
        )
        provider = self.write_spec(
            "wk_provider.lua",
            f"""IDENTITY = "local.ds_wk@v1"
PRODUCTS = {{ wk = "bin/wk" }}

FETCH = {{ source = "{self.lua_path(self.archive)}", sha256 = "{self.archive_hash}" }}
""",
        )
        manifest = self.write_manifest(
            f"""
PACKAGES = {{
  {{ spec = "local.ds_wk@v1", source = "{self.lua_path(provider)}" }},
  {{ spec = "local.ds_interp@v1", source = "{self.lua_path(interp)}" }},
}}

DEFAULT_SHELL = {{
  DEPENDS = {{ "local.ds_interp@v1" }},
  SHELL = function()
    return {{ file = {{ envy.product("myshell") }}, ext = ".sh" }}
  end,
}}
"""
        )

        run = self.install(manifest)
        self.assertNotEqual(0, run.returncode, run.stdout)
        self.assertIn("must use strong dependencies", run.stderr)
        self.assertIn("DEFAULT_SHELL dependency closure", run.stderr)
        self.assertIn("wk", run.stderr)

    @posix_only
    def test_envy_run_inside_the_shell_function(self):
        """The SHELL function may call envy.run(): it gets the platform built-in.

        It is deciding what the manifest shell is, so it cannot be handed the answer
        it has not produced yet -- and asking for one would re-enter the evaluation
        this very call is inside.
        """
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = function()
    local shell = envy.product("myshell")
    local r = envy.run("echo probing", { capture = true })
    assert(r.stdout:match("probing"), "expected captured output")
    return { file = { shell }, ext = ".sh" }
  end,
}
"""
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("ok\n", self._find_one("marker.txt").read_text())

    def test_depends_without_shell_is_refused(self):
        """A DEPENDS table with no SHELL used to parse as a custom-shell value.

        The DEPENDS list was dropped on the floor and the table's own keys became the
        shell, so a typo'd SHELL key silently changed what every verb ran under.
        """
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  file = { "no-such-interpreter" },
  ext = ".sh",
}
"""
        )
        run = self.install(manifest)
        self.assertNotEqual(0, run.returncode)
        self.assertIn("DEPENDS requires SHELL to be a function", run.stderr)

    def test_depends_with_value_shell_is_refused(self):
        """DEPENDS only matters to a function; a value form is read before any
        package exists, so pairing the two is an authoring mistake."""
        manifest = self._manifest(
            """
DEFAULT_SHELL = {
  DEPENDS = { "local.ds_interp@v1" },
  SHELL = ENVY_SHELL.BASH,
}
"""
        )
        run = self.install(manifest)
        self.assertNotEqual(0, run.returncode)
        self.assertIn("DEPENDS requires SHELL to be a function", run.stderr)


class TestTheShellIsInTheHash(EnvyTestCase):
    """A payload is keyed by the DEFAULT_SHELL that ran its scripts. This one is a script
    of the project's own, naming itself in what it builds."""

    TOOL = """
import sys
open("built-by", "w").write("{flavor}" + "".join(sys.argv[1:-1]))
"""
    PY = Path(sys.executable).as_posix()

    def setUp(self):
        super().setUp()
        self.specs = self.make_temp_dir("specs")
        self.write_spec("app.lua", 'IDENTITY = "local.app@v1"\nFETCH = function() end\n'
                                   'STAGE = "echo hi > out"\n', self.specs)

    def project(self, shell: str, flavor: str = "one", rows: str = "") -> Path:
        root = self.make_temp_dir("project")
        (root / "shell.py").write_text(self.TOOL.format(flavor=flavor))
        app = self.lua_path(self.specs / "app.lua")
        return self.write_manifest(
            f'local sh = envy.PROJECT_ROOT .. "/shell.py"\n{shell}\nPACKAGES = {{ {{ spec = "local.app@v1", source = "{app}" }}, {rows} }}\n',
            root)

    def file_shell(self, args: str = "sh") -> str:
        return f'{{ file = {{ "{self.PY}", {args} }}, ext = ".txt" }}'

    def built(self, name: str = "app") -> list[str]:
        return sorted(f.read_text() if (f := e / "pkg" / "built-by").exists() else "built-in"
                      for e in self.pkg_entries(f"local.{name}@v1"))

    def install_ok(self, manifest: Path, *args) -> None:
        run = self.install(manifest, *args)
        self.assertEqual(0, run.returncode, run.stderr)

    def test_each_shell_builds_its_own(self):
        value = f"DEFAULT_SHELL = {self.file_shell()}"
        def fn(kind: str) -> str:
            return (f'local k = {{ kind = "{kind}" }}\n'
                    f"DEFAULT_SHELL = function() return {self.file_shell('sh, k.kind')} end")
        for shell, flavor, want in (
            ("", "one", "built-in"),
            (value, "one", "one"),
            (value, "two", "two"),
            (fn("x"), "one", "onex"),
            (fn("y"), "one", "oney"),
            (fn("y"), "two", "twoy"),
            (f"DEFAULT_SHELL = setmetatable({{ ext = '.txt' }}, {{ __index = "
             f"{self.file_shell('sh')} }})", "three", "three"),
            (f"DEFAULT_SHELL = setmetatable({{ ext = '.txt' }}, {{ __index = "
             f"{self.file_shell('sh')} }})", "four", "four"),
        ):
            with self.subTest(want=want):
                before = self.built()
                for _ in range(2):  # another checkout of the same project shares it
                    self.install_ok(self.project(shell, flavor))
                self.assertEqual(sorted([*before, want]), self.built())

    def test_a_function_is_keyed_by_the_shell_it_returns(self):
        """However it finds its way in: each file it names counts by content, and checkouts
        share what it built."""
        for flavor in ("one", "two"):
            for _ in range(2):
                self.install_ok(self.project(
                    "DEFAULT_SHELL = function() return "
                    + self.file_shell('envy.PROJECT_ROOT .. "/shell.py"') + " end", flavor))
        self.assertEqual(["one", "two"], self.built())

    READER = """DEFAULT_SHELL = {{ {depends} SHELL = function()
  local f <close> = io.open({path})
  return {shell}
end }}"""

    def test_what_a_function_reads_reaches_the_hash(self):
        reader = self.READER.format(
            depends="", path='envy.PROJECT_ROOT .. "/word"',
            shell=self.file_shell('sh, f:read("l"), os.getenv("FLAVOR") or "-"'))
        m = self.project(reader)
        want = []
        for word, flavor in (("x", "a"), ("y", "a"), ("y", "b"), ("x", "a")):
            (m.parent / "word").write_text(word + "\n")
            run = self.install(m, env={**os.environ, "FLAVOR": flavor})
            self.assertEqual(0, run.returncode, run.stderr)
            self.assertNotIn("DEFAULT_SHELL reads", run.stderr)
            want = sorted({*want, f"one{word}{flavor}"})
            self.assertEqual(want, self.built())

    def test_a_function_that_runs_the_project_it_configures_is_told(self):
        """That envy asks the function for the shell, whose envy asks it, and so on."""
        log = self.work / "runs"
        ask = (f"{'& ' if sys.platform == 'win32' else ''}'{self.envy}' --cache-root "
               f"'{self.cache_root}' package local.app@v1 --manifest")
        m = self.project(f"""DEFAULT_SHELL = function()
  local log <close> = io.open("{self.lua_path(log)}", "a+")
  log:write("x")
  log:seek("set")
  assert(#log:read("a") < 9, "ran away")
  envy.run([[{ask} ']] .. envy.PROJECT_ROOT .. "/envy.lua'")
  return {self.file_shell()}
end""")
        run = self.install(m)
        self.assertEqual(1, run.returncode, run.stderr)
        self.assertIn("DEFAULT_SHELL's function runs an envy that needs DEFAULT_SHELL",
                      run.stderr)
        self.assertEqual("x", log.read_text())

    def test_a_function_with_depends_warns_of_what_no_hash_sees(self):
        """It can't run before its DEPENDS do, so its key is its text and what it captured."""
        self.write_spec("dep.lua", 'IDENTITY = "local.dep@v1"\nFETCH = function() end\n'
                                   'INSTALL = "echo hi > note"\n', self.specs)
        rows = f'{{ spec = "local.dep@v1", source = "{self.lua_path(self.specs / "dep.lua")}" }}'
        for path, args, seen in (
            ('envy.PROJECT_ROOT .. "/word"', 'sh, os.getenv("FLAVOR") or "-"',
             ("$FLAVOR", "word")),
            ("sh", "sh", ()),  # captured, so keyed by its content
            ('late()', "sh", ("word",)),  # captured too, but only since it runs
            ('envy.package("local.dep@v1") .. "/note"', "sh", ()),  # keyed as a dependency
        ):
            with self.subTest(path=path):
                m = self.project(
                    'local word\nlocal function late()\n'
                    '  word = envy.PROJECT_ROOT .. "/word"\n  return word\nend\n'
                    + self.READER.format(depends='DEPENDS = { "local.dep@v1" },', path=path,
                                         shell=self.file_shell(args)), rows=rows)
                (m.parent / "word").write_text("x\n")
                run = self.install(m)
                self.assertEqual(0, run.returncode, run.stderr)
                warned = [x for x in run.stderr.splitlines() if "DEFAULT_SHELL reads" in x]
                self.assertEqual(1 if seen else 0, len(warned), run.stderr)
                for name in seen:
                    self.assertIn(name, warned[0])

    def test_naming_the_builtin_changes_nothing(self):
        self.install_ok(self.project(""))
        name = "POWERSHELL" if sys.platform == "win32" else "BASH"
        self.install_ok(self.project(f"DEFAULT_SHELL = ENVY_SHELL.{name}"))
        self.assertEqual(["built-in"], self.built())

    def test_what_runs_no_script_is_not_keyed_by_it(self):
        self.write_spec("app.lua", 'IDENTITY = "local.app@v1"\n'
                                   f'FETCH = "{self.lua_path(self.specs / "data.txt")}"\n',
                        self.specs)
        (self.specs / "data.txt").write_text("data")
        self.install_ok(self.project(""))
        self.install_ok(self.project(f"DEFAULT_SHELL = {self.file_shell()}"))
        self.assertEqual(1, len(self.pkg_entries("local.app@v1")))

    def test_a_bootstrap_package_has_one_build(self):
        """A depot's tool, and what it depends on, always get the built-in: not only once a
        depot is consulted, nor only when what makes them bootstrap packages is asked for."""
        self.write_spec("lib.lua", 'IDENTITY = "local.lib@v1"\nFETCH = function() end\n'
                                   'STAGE = "echo hi > out"\n', self.specs)
        self.write_spec("tool.lua", 'IDENTITY = "local.tool@v1"\nFETCH = function() end\n'
                                    'DEPENDENCIES = { { spec = "local.lib@v1", source = "lib.lua"'
                                    ' } }\nSTAGE = "echo hi > out"\n', self.specs)
        rows = ", ".join(f'{{ spec = "local.{n}@v1", source = '
                         f'"{self.lua_path(self.specs / n)}.lua" }}' for n in ("tool", "lib"))
        shell = (f"DEFAULT_SHELL = function() return {self.file_shell()} end\n"
                 'PACKAGE_DEPOTS = { { DEPENDS = { "local.tool@v1" },'
                 " FETCH = function() return {} end } }")
        for args in (["local.lib"], ["local.lib", "--ignore-depot"], ["--ignore-depot"], []):
            with self.subTest(args=args):
                self.install_ok(self.project(shell, rows=rows), *args)
                self.assertEqual(["built-in"], self.built("lib"))
        self.assertEqual(["built-in"], self.built("tool"))
        self.assertEqual(["one"], self.built())

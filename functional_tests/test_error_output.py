"""Functional tests for error output visibility.

Verifies that when shell commands fail during BUILD, STAGE, INSTALL, or
envy.run(), the full stdout and stderr from the failed command are printed
to the process output (via tui::error) — not silently swallowed by the
3-line-limited progress tracker.
"""

import hashlib
import io
import os
import subprocess
import sys
import tarfile
from pathlib import Path
import unittest

from . import test_config
from .env import EnvyTestCase

# Minimal archive so FETCH/STAGE have something to work with
TEST_ARCHIVE_FILES = {
    "root/file1.txt": "content\n",
}


def create_test_archive(output_path: Path) -> str:
    """Create test.tar.gz archive and return its SHA256 hash."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        for name, content in TEST_ARCHIVE_FILES.items():
            data = content.encode("utf-8")
            info = tarfile.TarInfo(name=name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    archive_data = buf.getvalue()
    output_path.write_bytes(archive_data)
    return hashlib.sha256(archive_data).hexdigest()


def _posix_fail_script(stdout_markers, stderr_markers):
    """Build a bash script that emits markers then exits non-zero."""
    lines = []
    for m in stdout_markers:
        lines.append(f'echo "{m}"')
    for m in stderr_markers:
        lines.append(f'echo "{m}" >&2')
    lines.append("exit 1")
    return "\n".join(lines)


def _windows_fail_script(stdout_markers, stderr_markers):
    """Build a PowerShell script that emits markers then exits non-zero."""
    lines = []
    for m in stdout_markers:
        lines.append(f'Write-Output "{m}"')
    for m in stderr_markers:
        lines.append(f'[Console]::Error.WriteLine("{m}")')
    lines.append("exit 1")
    return "\n".join(lines)


def _lua_fail_script(stdout_markers, stderr_markers, shell_clause=""):
    """Build a Lua string literal containing a failing shell script.

    Returns a Lua expression suitable for use as a string verb value
    or as a return value from a function verb.
    """
    if sys.platform == "win32":
        script = _windows_fail_script(stdout_markers, stderr_markers)
        if not shell_clause:
            shell_clause = "shell = ENVY_SHELL.POWERSHELL, "
    else:
        script = _posix_fail_script(stdout_markers, stderr_markers)
    return script, shell_clause


class TestErrorOutput(EnvyTestCase):
    """Verify full stdout/stderr from failed commands appears in process output."""

    def setUp(self):
        super().setUp()
        self.specs_dir = self.make_temp_dir("specs_dir")
        self.trace_flag = ["--trace"] if os.environ.get("ENVY_TEST_TRACE") else []

        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

    def write_spec(self, name: str, content: str) -> str:
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
        )
        path = self.specs_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return str(path)

    def run_spec_fail(self, name: str, identity: str):
        """Install the named spec, assert it fails, return combined output."""
        manifest = test_config.write_spec_manifest(
            self.specs_dir, [(identity, self.specs_dir / f"{name}.lua")]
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
        )

        self.assertNotEqual(
            result.returncode,
            0,
            f"Spec {name} should have failed but succeeded.\n"
            f"stderr: {result.stderr}",
        )

        return result.stdout + result.stderr

    def assert_markers_visible(self, output, markers, phase):
        """Assert every marker string appears in the combined output."""
        for marker in markers:
            self.assertIn(
                marker,
                output,
                f"{phase}: marker '{marker}' not found in error output.\n"
                f"Full output:\n{output}",
            )

    # =========================================================================
    # BUILD string
    # =========================================================================

    def test_build_string_error_output(self):
        """BUILD string: stdout+stderr from failed script appear in output."""
        stdout_markers = [
            "ENVY_BUILD_STR_OUT_LINE1",
            "ENVY_BUILD_STR_OUT_LINE2",
            "ENVY_BUILD_STR_OUT_LINE3",
            "ENVY_BUILD_STR_OUT_LINE4",
            "ENVY_BUILD_STR_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_BUILD_STR_ERR_LINE1",
            "ENVY_BUILD_STR_ERR_LINE2",
        ]
        script, _ = _lua_fail_script(stdout_markers, stderr_markers)

        if sys.platform == "win32":
            build_expr = (
                f'if envy.PLATFORM == "windows" then\n  return [[{script}]]\nend'
            )
            spec = f"""IDENTITY = "local.build_str_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  {build_expr}
end
"""
        else:
            spec = f"""IDENTITY = "local.build_str_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

BUILD = [[
{script}
]]
"""
        self.write_spec("build_str_errout", spec)
        output = self.run_spec_fail("build_str_errout", "local.build_str_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "BUILD string")
        self.assert_markers_visible(output, stderr_markers, "BUILD string")

    # =========================================================================
    # BUILD function returning string
    # =========================================================================

    def test_build_func_return_error_output(self):
        """BUILD function returning string: stdout+stderr appear in output."""
        stdout_markers = [
            "ENVY_BUILD_FN_OUT_LINE1",
            "ENVY_BUILD_FN_OUT_LINE2",
            "ENVY_BUILD_FN_OUT_LINE3",
            "ENVY_BUILD_FN_OUT_LINE4",
            "ENVY_BUILD_FN_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_BUILD_FN_ERR_LINE1",
            "ENVY_BUILD_FN_ERR_LINE2",
        ]
        script, _ = _lua_fail_script(stdout_markers, stderr_markers)

        if sys.platform == "win32":
            return_line = (
                f'if envy.PLATFORM == "windows" then\n    return [[{script}]]\n  end'
            )
        else:
            return_line = f"return [[{script}]]"

        spec = f"""IDENTITY = "local.build_fn_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  {return_line}
end
"""
        self.write_spec("build_fn_errout", spec)
        output = self.run_spec_fail("build_fn_errout", "local.build_fn_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "BUILD function")
        self.assert_markers_visible(output, stderr_markers, "BUILD function")

    # =========================================================================
    # STAGE string
    # =========================================================================

    def test_stage_string_error_output(self):
        """STAGE string: stdout+stderr from failed script appear in output."""
        stdout_markers = [
            "ENVY_STAGE_STR_OUT_LINE1",
            "ENVY_STAGE_STR_OUT_LINE2",
            "ENVY_STAGE_STR_OUT_LINE3",
            "ENVY_STAGE_STR_OUT_LINE4",
            "ENVY_STAGE_STR_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_STAGE_STR_ERR_LINE1",
            "ENVY_STAGE_STR_ERR_LINE2",
        ]
        script, _ = _lua_fail_script(stdout_markers, stderr_markers)

        if sys.platform == "win32":
            stage_body = (
                f"function STAGE(fetch_dir, stage_dir, tmp_dir, options)\n"
                f"  envy.run([[{script}]], {{{{ shell = ENVY_SHELL.POWERSHELL, check = true }}}})\n"
                f"end"
            )
        else:
            spec = f"""IDENTITY = "local.stage_str_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = [[
{script}
]]
"""
            self.write_spec("stage_str_errout", spec)
            output = self.run_spec_fail("stage_str_errout", "local.stage_str_errout@v1")
            self.assert_markers_visible(output, stdout_markers, "STAGE string")
            self.assert_markers_visible(output, stderr_markers, "STAGE string")
            return

        # Windows: STAGE string uses default shell, use function + envy.run instead
        spec = f"""IDENTITY = "local.stage_str_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

{stage_body}
"""
        self.write_spec("stage_str_errout", spec)
        output = self.run_spec_fail("stage_str_errout", "local.stage_str_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "STAGE string")
        self.assert_markers_visible(output, stderr_markers, "STAGE string")

    # =========================================================================
    # INSTALL string
    # =========================================================================

    def test_install_string_error_output(self):
        """INSTALL string: stdout+stderr from failed script appear in output."""
        stdout_markers = [
            "ENVY_INSTALL_STR_OUT_LINE1",
            "ENVY_INSTALL_STR_OUT_LINE2",
            "ENVY_INSTALL_STR_OUT_LINE3",
            "ENVY_INSTALL_STR_OUT_LINE4",
            "ENVY_INSTALL_STR_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_INSTALL_STR_ERR_LINE1",
            "ENVY_INSTALL_STR_ERR_LINE2",
        ]
        script, _ = _lua_fail_script(stdout_markers, stderr_markers)

        if sys.platform == "win32":
            install_body = (
                f"function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)\n"
                f"  envy.run([[{script}]], {{{{ shell = ENVY_SHELL.POWERSHELL, check = true }}}})\n"
                f"end"
            )
        else:
            spec = f"""IDENTITY = "local.install_str_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

INSTALL = [[
{script}
]]
"""
            self.write_spec("install_str_errout", spec)
            output = self.run_spec_fail(
                "install_str_errout", "local.install_str_errout@v1"
            )
            self.assert_markers_visible(output, stdout_markers, "INSTALL string")
            self.assert_markers_visible(output, stderr_markers, "INSTALL string")
            return

        # Windows: INSTALL string uses default shell, use function + envy.run instead
        spec = f"""IDENTITY = "local.install_str_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

{install_body}
"""
        self.write_spec("install_str_errout", spec)
        output = self.run_spec_fail("install_str_errout", "local.install_str_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "INSTALL string")
        self.assert_markers_visible(output, stderr_markers, "INSTALL string")

    # =========================================================================
    # INSTALL function returning string
    # =========================================================================

    def test_install_func_return_error_output(self):
        """INSTALL function returning string: stdout+stderr appear in output."""
        stdout_markers = [
            "ENVY_INSTALL_FN_OUT_LINE1",
            "ENVY_INSTALL_FN_OUT_LINE2",
            "ENVY_INSTALL_FN_OUT_LINE3",
            "ENVY_INSTALL_FN_OUT_LINE4",
            "ENVY_INSTALL_FN_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_INSTALL_FN_ERR_LINE1",
            "ENVY_INSTALL_FN_ERR_LINE2",
        ]
        script, _ = _lua_fail_script(stdout_markers, stderr_markers)

        if sys.platform == "win32":
            return_line = (
                f'if envy.PLATFORM == "windows" then\n    return [[{script}]]\n  end'
            )
        else:
            return_line = f"return [[{script}]]"

        spec = f"""IDENTITY = "local.install_fn_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  {return_line}
end
"""
        self.write_spec("install_fn_errout", spec)
        output = self.run_spec_fail("install_fn_errout", "local.install_fn_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "INSTALL function")
        self.assert_markers_visible(output, stderr_markers, "INSTALL function")

    # =========================================================================
    # envy.run() with check=true
    # =========================================================================

    def test_envy_run_error_output(self):
        """envy.run() with check=true: stdout+stderr appear in output."""
        stdout_markers = [
            "ENVY_RUN_OUT_LINE1",
            "ENVY_RUN_OUT_LINE2",
            "ENVY_RUN_OUT_LINE3",
            "ENVY_RUN_OUT_LINE4",
            "ENVY_RUN_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_RUN_ERR_LINE1",
            "ENVY_RUN_ERR_LINE2",
        ]
        script, shell_clause = _lua_fail_script(stdout_markers, stderr_markers)

        spec = f"""IDENTITY = "local.run_errout@v1"

FETCH = {{{{
  source = "{{ARCHIVE_PATH}}",
  sha256 = "{{ARCHIVE_HASH}}"
}}}}

STAGE = {{{{strip = 1}}}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.run([[
{script}
]], {{{{ {shell_clause}check = true }}}})
end
"""
        self.write_spec("run_errout", spec)
        output = self.run_spec_fail("run_errout", "local.run_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "envy.run")
        self.assert_markers_visible(output, stderr_markers, "envy.run")

    # =========================================================================
    # FETCH function (envy.run inside programmatic fetch)
    # =========================================================================

    def test_fetch_func_envy_run_error_output(self):
        """FETCH function calling envy.run: stdout+stderr appear in output."""
        stdout_markers = [
            "ENVY_FETCH_FN_OUT_LINE1",
            "ENVY_FETCH_FN_OUT_LINE2",
            "ENVY_FETCH_FN_OUT_LINE3",
            "ENVY_FETCH_FN_OUT_LINE4",
            "ENVY_FETCH_FN_OUT_LINE5",
        ]
        stderr_markers = [
            "ENVY_FETCH_FN_ERR_LINE1",
            "ENVY_FETCH_FN_ERR_LINE2",
        ]
        script, shell_clause = _lua_fail_script(stdout_markers, stderr_markers)

        spec = f"""IDENTITY = "local.fetch_fn_errout@v1"

FETCH = function(tmp_dir, options)
  envy.run([[
{script}
]], {{{{ {shell_clause}check = true }}}})
end
"""
        self.write_spec("fetch_fn_errout", spec)
        output = self.run_spec_fail("fetch_fn_errout", "local.fetch_fn_errout@v1")
        self.assert_markers_visible(output, stdout_markers, "FETCH function")
        self.assert_markers_visible(output, stderr_markers, "FETCH function")


WINDOWS = sys.platform == "win32"


def _stderr_line(text: str) -> str:
    """A default-shell command writing one line to stderr."""
    return f"[Console]::Error.WriteLine('{text}')" if WINDOWS else f"echo '{text}' >&2"


class TestFailureReports(EnvyTestCase):
    """Every failure names its package, its phase and its cause, once."""

    def write_project(self, specs: dict[str, str], header: str = "", roots=None) -> Path:
        """`specs`: name -> body after IDENTITY. `roots`: the ones PACKAGES lists."""
        for name, body in specs.items():
            fetch = "" if "FETCH = " in body else "FETCH = function() end\n"
            self.write_spec(f"{name}.lua", f'IDENTITY = "local.{name}@v1"\n{fetch}{body}\n')
        entries = "".join(
            f'  {{ spec = "local.{name}@v1", source = "{name}.lua" }},\n'
            for name in (roots or specs)
        )
        return self.write_manifest(f"{header}\nPACKAGES = {{\n{entries}}}\n")

    def errors(self, run) -> list[str]:
        """stderr's `error:` blocks, each with the lines that follow it; a package's row,
        `[identity] ...`, may be drawn between any two of those."""
        lines = [line for line in run.stderr.splitlines() if not line.startswith("[")]
        return "\n".join(["", *lines]).split("\nerror: ")[1:]

    def fail_install(self, manifest: Path, *extra, **kwargs):
        run = self.install(manifest, *extra, **kwargs)
        self.assertNotEqual(0, run.returncode, run.stderr)
        return run

    def dependency(self, name: str, needed_by: str = "") -> str:
        return (
            f'DEPENDENCIES = {{ {{ spec = "local.{name}@v1", source = "{name}.lua"'
            + (f', needed_by = "{needed_by}"' if needed_by else "")
            + " } }"
        )

    def test_corrupt_archives_each_name_package_phase_and_file(self):
        """Two packages failing alike are two failures, not one anonymous line."""
        specs = {}
        for name in ("one", "two"):
            junk = self.work / f"{name}.tar.gz"
            junk.write_text("<html>not found</html>")
            specs[name] = f'FETCH = "{self.lua_path(junk)}"'
        run = self.fail_install(self.write_project(specs))

        for name in ("one", "two"):
            mine = [e for e in self.errors(run) if f"{name}.tar.gz" in e]
            self.assertEqual(1, len(mine), run.stderr)
            self.assertIn(f"local.{name}@v1", mine[0])
            self.assertIn("STAGE", mine[0])

    def test_wrong_spec_hashes_each_name_their_package(self):
        """Specs whose pins are wrong the same way are reported apart."""
        body = self.write_spec("served/x.lua", 'IDENTITY = "local.x@v1"\n')
        url = self.serve_directory(body.parent)
        entries = "".join(
            f'  {{ spec = "acme.{name}@v1", source = "{url}/x.lua", '
            f'sha256 = "{"0" * 64}" }},\n'
            for name in ("one", "two")
        )
        run = self.fail_install(self.write_manifest(f"PACKAGES = {{\n{entries}}}\n"))

        mismatches = [e for e in self.errors(run) if "SHA256 mismatch" in e]
        self.assertEqual(2, len(mismatches), run.stderr)
        for name in ("one", "two"):
            self.assertIn(f"acme.{name}@v1", "".join(mismatches))

    def test_fetch_function_names_the_source_and_the_cause(self):
        """envy.fetch puts each cause on its own line; the report keeps them."""
        present = self.write_spec("present.txt", "payload")
        missing = self.lua_path(self.work / "missing.txt")
        specs = {
            "gone": f'FETCH = function(tmp)\n  envy.fetch("{missing}", {{ dest = tmp }})\nend',
            "pin": "FETCH = function(tmp)\n"
            f'  envy.fetch({{ source = "{self.lua_path(present)}", sha256 = "{"0" * 64}" }},'
            " { dest = tmp })\nend",
        }
        run = self.fail_install(self.write_project(specs))

        self.assertIn("missing.txt", run.stderr)
        self.assertIn("SHA256 mismatch: expected " + "0" * 64, run.stderr)

    def test_every_line_of_a_lua_error_is_reported(self):
        specs = {"multi": 'BUILD = function() error("first line\\nTHE CAUSE") end'}
        run = self.fail_install(self.write_project(specs))
        self.assertIn("first line", run.stderr)
        self.assertIn("THE CAUSE", run.stderr)

    def test_failing_default_shell_dependency_is_named(self):
        """Commands that run one package's closure say why the project's shell failed."""
        specs = {
            "sh": 'INSTALL = function() error("THE REAL CAUSE") end',
            "tool": 'INSTALL = "exit 0"\nPRODUCTS = { ptool = "ptool" }',
        }
        manifest = self.write_project(
            specs,
            header='DEFAULT_SHELL = { DEPENDS = { "local.sh@v1" }, SHELL = function()\n'
            '  return { inline = { "sh", "-c" } }\nend }',
        )
        for command in (["package", "local.tool@v1"], ["product", "ptool"]):
            with self.subTest(command=command):
                run = self.run_envy(*command, "--manifest", manifest)
                self.assertNotEqual(0, run.returncode, run.stderr)
                self.assertEqual(1, run.stderr.count("THE REAL CAUSE"), run.stderr)
                self.assertIn("local.sh@v1", run.stderr)

    def test_failing_depot_dependency_is_named(self):
        specs = {
            "auth": 'INSTALL = function() error("THE REAL CAUSE") end',
            "tool": 'INSTALL = "exit 0"',
        }
        manifest = self.write_project(
            specs,
            header='PACKAGE_DEPOTS = { { DEPENDS = { "local.auth@v1" }, '
            'FETCH = function() return "" end } }',
        )
        run = self.run_envy("package", "local.tool@v1", "--manifest", manifest)
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertEqual(1, run.stderr.count("THE REAL CAUSE"), run.stderr)
        self.assertIn("local.auth@v1", run.stderr)

    def test_export_reports_every_failure_and_the_archives_it_finished(self):
        payload = self.write_spec("payload.txt", "payload")
        specs = {
            "good": f'FETCH = "{self.lua_path(payload)}"',
            "bad": 'INSTALL = function() error("bad broke") end',
            "worse": 'INSTALL = function() error("worse broke") end',
        }
        manifest = self.write_project(specs, roots=["bad", "good", "worse"])
        out = self.work / "out"
        run = self.run_envy("export", "-o", out, "--manifest", manifest)

        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("bad broke", run.stderr)
        self.assertIn("worse broke", run.stderr)
        self.assertIn("local.good@v1", run.stdout, run.stderr)

    def test_a_command_reports_every_broken_provider(self):
        specs = {
            name: f'INSTALL = function() error("{name} broke") end\n'
            f'PRODUCTS = {{ {name}tool = "{name}tool" }}'
            for name in ("a", "b")
        }
        manifest = self.write_project(
            specs, header='COMMANDS = { both = { run = { "{{atool}}", "{{btool}}" } } }'
        )
        run = self.run_envy("bin", f"--manifest={manifest}", "both")
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("a broke", run.stderr)
        self.assertIn("b broke", run.stderr)

    def test_a_transitive_failure_says_who_asked_for_the_package(self):
        """`c` is nowhere in the manifest, so its failure names what pulled it in."""
        broken = {
            "build": 'BUILD = "exit 4"',
            "syntax": "this is not lua",
        }
        for kind, body in broken.items():
            with self.subTest(kind=kind):
                manifest = self.write_project(
                    {"a": self.dependency("b"), "b": self.dependency("c"), "c": body},
                    roots=["a"],
                )
                run = self.fail_install(manifest)
                self.assertIn("local.c@v1", run.stderr)
                self.assertIn("declared in b.lua", run.stderr)
                self.assertIn("local.a@v1", run.stderr)

    def test_a_failure_is_reported_before_its_siblings_finish(self):
        """`a` fails at once, `d` needs `a`, and `b` builds until `a` is reported."""
        release = self.work / "release"
        specs = {
            "a": f'BUILD = "{_stderr_line("BOOM")}; exit 2"',
            "b": f"BUILD = [[{self.wait_for_file_cmd(release)}; echo x > x.txt]]",
            "d": self.dependency("a"),
        }
        err = self.work / "stderr.txt"
        said = lambda: err.read_text(encoding="utf-8", errors="replace")
        after = lambda: said().partition("failed for local.a@v1 (exit code 2)")[2]
        with open(err, "w", encoding="utf-8") as out:
            proc = test_config.popen(
                [str(self.envy), "--cache-root", str(self.cache_root), "install",
                 "--manifest", str(self.write_project(specs))],
                stdout=subprocess.DEVNULL, stderr=out,
                env={**os.environ, "ENVY_TEST_FALLBACK_THROTTLE_MS": "100"})
        try:
            self.await_condition(  # some more rounds of rows, none of them a's
                lambda: after().count("[local.b@v1]") > 3, "a's failure beside b's rows", proc)
        finally:
            release.touch()
            proc.wait(test_config.floored_timeout(30))

        self.assertNotEqual(0, proc.returncode, said())
        self.assertNotIn("\n[local.a@v1]", after(), said())
        self.assertEqual(1, said().count("failed for local.a@v1"), said())
        skipped = [l for l in said().splitlines() if l.startswith("[local.d@v1] skipped")]
        self.assertEqual(1, len(skipped), said())
        self.assertIn("local.a@v1", skipped[0])

    def test_only_what_failed_is_named_as_a_cause(self):
        """`slow` is stopped because `bad` failed; it is no reason `d` did not run."""
        specs = {
            "a": 'DEPENDENCIES = { { spec = "local.bad@v1", needed_by = "fetch" },'
            ' { spec = "local.d@v1" } }\nPRODUCTS = { x = "x" }',
            "bad": 'BUILD = "sleep 0.3; exit 3"',
            "slow": 'BUILD = "sleep 1.2"\nINSTALL = function() end',
            "d": 'DEPENDENCIES = { { spec = "local.slow@v1" } }',
        }
        run = self.run_envy("product", "x", "--manifest", self.write_project(specs))
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertNotIn("local.slow@v1 failed", run.stderr)
        self.assertIn("failed: local.bad@v1 (BUILD); skipped: local.a@v1", run.stderr)

    def test_a_failed_shell_is_reported_once_however_it_was_asked_for(self):
        """envy.run carries the shell's failure through Lua, which must not make it the
        caller's own; one the caller words itself is."""
        specs = {
            "sh": f'BUILD = "{_stderr_line("BOOM")}; exit 3"',
            "text": 'BUILD = "exit 0"\nINSTALL = function() end',
            "one": 'BUILD = function() envy.run("exit 0") end\nINSTALL = function() end',
            "two": 'INSTALL = function() envy.run("exit 0") end',
        }
        run = self.fail_install(
            self.write_project(
                specs,
                header='DEFAULT_SHELL = { DEPENDS = { "local.sh@v1" }, SHELL = function()\n'
                '  return { inline = { "sh", "-c" } }\nend }',
            )
        )
        self.assertEqual(1, run.stderr.count("(exit code 3)"), run.stderr)
        self.assertIn(
            "failed: local.sh@v1 (BUILD); "
            "skipped: local.one@v1, local.text@v1, local.two@v1",
            run.stderr,
        )

    def test_a_failed_shell_fails_only_what_runs_in_it(self):
        """A function might run a shell, so it waits for the project's; none does here."""
        done = self.work / "done"
        specs = {
            "sh": 'BUILD = "exit 3"',
            "code": 'INSTALL = function(dir) envy.write(dir .. "/x", "x") end\n'
            "SETUP = { main = {"
            f' CHECK = function() return envy.exists("{self.lua_path(done)}") end,'
            f' INSTALL = function() envy.write("{self.lua_path(done)}", "") end }} }}',
            "user": 'DEPENDENCIES = { { spec = "local.code@v1", setup = { "main" } } }\n'
            'INSTALL = function(dir) envy.write(dir .. "/x", "x") end',
        }
        m = self.write_project(
            specs,
            header='DEFAULT_SHELL = { DEPENDS = { "local.sh@v1" }, SHELL = function()\n'
            '  return { inline = { "sh", "-c" } }\nend }',
        )
        for ask in (("package", "local.user@v1"), ("install", "local.code", "local.user")):
            run = self.run_envy(*ask, "--manifest", m)
            self.assertEqual(0, run.returncode, run.stderr)
            self.assertTrue(done.exists())
            done.unlink()
            test_config.rmtree(self.cache_root / "packages")
        run = self.fail_install(m)
        self.assertIn("error: failed: local.sh@v1 (BUILD)\n", run.stderr)
        self.assertIn("[local.user@v1] installed", run.stderr)
        self.assertTrue(done.exists())

    def test_options_that_spell_a_setup_pair_garble_no_failure(self):
        """A pair's task is named "<package>#setup:<pair>", and options are part of the
        package's name: envy took such an option for a pair, and crashed."""
        key = 'local.dep@v1{["doc"]="https://h/x#setup:mac"}'
        use = ('DEPENDENCIES = { { spec = "local.dep@v1", source = "dep.lua",'
               ' setup = { "main" }, options = { doc = "https://h/x#setup:mac" } } }')
        for body, verb in (
            ('BUILD = "exit 7"\nSETUP = { main = { CHECK = "exit 1", INSTALL = "exit 0" } }',
             "BUILD"),
            ('INSTALL = function() end\n'
             'SETUP = { main = { CHECK = "exit 1", INSTALL = "exit 7" } }', "SETUP.main"),
        ):
            with self.subTest(verb=verb):
                run = self.fail_install(
                    self.write_project({"dep": body, "user": use}, roots=["user"]))
                self.assertEqual(1, run.returncode, run.stderr)
                self.assertIn("(exit code 7)", run.stderr)
                self.assertIn(f"failed: {key} ({verb}); skipped: local.user@v1", run.stderr)

    def test_a_string_verb_failure_shows_its_command(self):
        run = self.fail_install(self.write_project({"quiet": 'BUILD = "exit 7"'}))
        self.assertIn("Command: exit 7", run.stderr)
        self.assertIn("exit code 7", run.stderr)

    def test_long_output_keeps_its_first_and_last_lines(self):
        """The first compiler error is what matters; the last lines say how it ended."""
        script = (
            "1..2000 | % { [Console]::Error.WriteLine(\"note $_ \" + 'x' * 60) }"
            if WINDOWS
            else 'i=1; while [ $i -le 2000 ]; do echo "note $i '
            + "x" * 60
            + '" >&2; i=$((i+1)); done'
        )
        body = f"{_stderr_line('THE FIRST ERROR')}\n{script}\nexit 1"
        for kind, verb in {
            "string": f"BUILD = [==[\n{body}\n]==]",
            "envy.run": f"BUILD = function() envy.run([==[\n{body}\n]==]) end",
        }.items():
            with self.subTest(kind=kind):
                run = self.fail_install(self.write_project({"noisy": verb}))
                report = "".join(self.errors(run))
                self.assertIn("THE FIRST ERROR", report)
                self.assertIn("note 2000 ", report)
                self.assertIn("lines omitted", report)
                self.assertNotIn("note 1000 ", report)

    @unittest.skipIf(WINDOWS, "printf")
    def test_a_nul_in_the_output_hides_nothing_after_it(self):
        script = "printf 'before\\0after\\n'; echo OUT_TAIL; echo ERR_TAIL >&2; exit 3"
        for kind, verb in {
            "string": f"BUILD = [==[{script}]==]",
            "envy.run": f"BUILD = function() envy.run([==[{script}]==]) end",
        }.items():
            with self.subTest(kind=kind):
                run = self.fail_install(self.write_project({"nul": verb}))
                report = "".join(self.errors(run))
                for marker in ("before", "after", "OUT_TAIL", "--- stderr ---", "ERR_TAIL"):
                    self.assertIn(marker, report)

    @unittest.skipIf(WINDOWS, "printf")
    def test_captured_output_keeps_its_nul(self):
        run = self.run_lua(
            "local r = envy.run([[printf 'a\\0b']], { capture = true })\n"
            'assert(r.stdout == "a\\0b\\n", "captured " .. #r.stdout .. " bytes")\n'
        )
        self.assertEqual(0, run.returncode, run.stderr)

    def test_a_caught_envy_run_failure_prints_no_error(self):
        body = f"""BUILD = function()
  local ok, err = pcall(envy.run, "{_stderr_line("nope")}; exit 3")
  assert(not ok and tostring(err):find("exit code 3", 1, true) and err:find("nope", 1, true))
  envy.run("echo fallback > x.txt")
end
INSTALL = function(install_dir) envy.copy("x.txt", install_dir) end"""
        run = self.install(self.write_project({"tolerant": body}))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual([], self.errors(run), run.stderr)

    def test_an_uncaught_envy_run_failure_is_reported_once(self):
        body = f'BUILD = function() envy.run("{_stderr_line("ONLY ONCE")}; exit 3") end'
        run = self.fail_install(self.write_project({"broken": body}))
        report = "".join(self.errors(run))
        self.assertEqual(1, report.count("exit code 3"), run.stderr)
        self.assertEqual(1, report.count("\nONLY ONCE"), run.stderr)

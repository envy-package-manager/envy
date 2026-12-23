"""Functional tests for error output visibility.

Verifies that when shell commands fail during BUILD, STAGE, INSTALL, or
envy.run(), the full stdout and stderr from the failed command are printed
to the process output (via tui::error) — not silently swallowed by the
3-line-limited progress tracker.
"""

import hashlib
import io
import os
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
        """stderr's `error:` blocks, each with the lines that follow it."""
        return ("\n" + run.stderr).split("\nerror: ")[1:]

    def fail_install(self, manifest: Path, *extra, **kwargs):
        run = self.install(manifest, *extra, **kwargs)
        self.assertNotEqual(0, run.returncode, run.stderr)
        return run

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

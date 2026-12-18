"""PowerShell scripts, phases' and COMMANDS': each runs whole, its args never re-parsed.

One wrapper serves both. It hands PowerShell the script intact, so `else` on its own line,
here-strings and backtick continuations parse as written. Under `check`, PowerShell's own
parser places an exit-code check after each statement: a failing native command stops the
script with its code, a cmdlet error stops it with 1, an error the script silences or
catches does not. COMMANDS args arrive through the environment in chunks, so they may
exceed one variable's 32766-unit limit.
"""

from __future__ import annotations

import json
import sys
import unittest

from .test_ctx_run_base import CtxRunTestBase
from .test_product_run import WINDOWS, _ProductRunBase
from . import test_product_shim

# Multi-line constructs a line-at-a-time wrapper splits: an `else` after `}`, a here-string
# whose body looks like statements, a backtick continuation.
_CONSTRUCTS = """if ($true) {
  $r = 'then'
}
else {
  $r = 'else'
}
$h = @"
cmd /c exit 4
"@
$j = 'a' + `
  'b'
"""


@unittest.skipUnless(WINDOWS, "PowerShell, Windows' default shell")
class TestCommandScripts(_ProductRunBase):
    """A COMMANDS string under DEFAULT_SHELL = PowerShell."""

    NON_HOST = test_product_shim.TestCommands.NON_HOST
    with_bystander = test_product_shim.TestCommands.with_bystander
    commands = test_product_shim.TestCommands.commands

    def run_script(self, script: str, *args: str):
        proj, _ = self.with_bystander()
        self.commands(proj, f"tool = [==[\n{script}]==]")
        return self.call([self.wrapper(proj), *args])

    def test_multiline_constructs_parse_as_written(self):
        r = self.run_script(_CONSTRUCTS + "Write-Output \"$r|$($h.Trim())|$j\"\n")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("then|cmd /c exit 4|ab", r.stdout.strip())

    def test_exit_codes(self):
        cases = {
            "cmd /c exit 7\nWrite-Output after\n": (7, ""),
            "Write-Output hi\nexit 3\n": (3, "hi"),
            "Get-Item C:\\envy-no-such-path\nWrite-Output after\n": (1, ""),
            "Get-Item C:\\envy-no-such-path -ErrorAction SilentlyContinue\n"
            "Write-Output after\n": (0, "after"),
            "try { Get-Item C:\\envy-no-such-path } catch { Write-Output caught }\n": (
                0, "caught"),
            "function f { cmd /c exit 2; Write-Output inside }\nf\nWrite-Output after\n": (
                2, ""),
            "throw 'boom'\n": (1, ""),
        }
        for script, (code, out) in cases.items():
            with self.subTest(script=script):
                r = self.run_script(script)
                self.assertEqual(code, r.returncode, r.stderr)
                self.assertEqual(out, r.stdout.strip())

    def test_args_reach_a_native_program_as_windows_powershell_passes_them(self):
        """5.1 rebuilds a native command line lossily: an empty arg is dropped. The docs
        send wrappers to the list form for this; pinned so a change is seen."""
        r = self.run_script(f'& "{sys.executable}" "{self.dumper}" PS @args\n', "a", "", "b c")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(["a", "b c"], json.loads(r.stdout)["argv"])

    def test_args_past_one_variables_limit(self):
        # ~43,000 base64 units: more than one environment variable holds.
        proj, _ = self.with_bystander()
        self.commands(proj, "tool = [[\n[Console]::Out.Write((ConvertTo-Json -Compress "
                            "-InputObject @($args | ForEach-Object { $_.Length })))\n]]")
        args = ["x" * 16000, "y" * 16000]
        r = self.run_envy("bin", "--manifest", proj / "envy.lua", "tool", "--", *args,
                          env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual([16000, 16000], json.loads(r.stdout))
        self.assertNotIn("ENVY_COMMAND_ARGS", r.stdout)

    def test_the_args_never_reach_the_scripts_children(self):
        r = self.run_script("cmd /c set ENVY_COMMAND\n", "a")
        self.assertNotIn("ENVY_COMMAND_ARGS", r.stdout)


@unittest.skipUnless(WINDOWS, "Windows caps one environment value")
class TestOversizedEnv(_ProductRunBase):
    """A value Windows cannot hold is an error naming it, never a crash."""

    with_bystander = test_product_shim.TestCommands.with_bystander
    commands = test_product_shim.TestCommands.commands
    NON_HOST = test_product_shim.TestCommands.NON_HOST

    def test_a_command_env_value_past_the_limit_is_refused(self):
        proj, _ = self.with_bystander()
        self.commands(proj, 'tool = { run = { "{{tool}}" }, '
                            'env = { PROBE_BIG = string.rep("x", 40000) } }')
        r = self.call([self.wrapper(proj)])
        self.assertEqual(1, r.returncode, r.stderr)
        self.assertIn("PROBE_BIG is 40000 UTF-16 units long; Windows holds at most 32766",
                      r.stderr)


@unittest.skipUnless(WINDOWS, "PowerShell, Windows' default shell")
class TestPhaseScripts(CtxRunTestBase):
    """envy.run under PowerShell: the same wrapper as COMMANDS, without args."""

    def stage(self, name: str, script: str, check: bool = True) -> str:
        spec = (f'IDENTITY = "local.{name}@v1"\n'
                'FETCH = {{ source = "{ARCHIVE_PATH}", sha256 = "{ARCHIVE_HASH}" }}\n'
                "STAGE = function(fetch_dir, stage_dir, tmp_dir, options)\n"
                "  envy.extract_all(fetch_dir, stage_dir, {{ strip = 1 }})\n"
                f"  envy.run([==[\n{script.replace('{', '{{').replace('}', '}}')}]==], "
                f"{{{{ shell = ENVY_SHELL.POWERSHELL, check = {str(check).lower()} }}}})\n"
                "end\n")
        self.write_spec(f"{name}.lua", spec)
        return f"local.{name}@v1"

    def test_multiline_constructs_parse_as_written(self):
        identity = self.stage("ps_constructs", _CONSTRUCTS +
                              "Set-Content -Path out.txt -Value \"$r|$($h.Trim())|$j\"\n")
        self.run_spec(identity, "ps_constructs.lua")
        out = self.get_pkg_path(identity) / "out.txt"
        self.assertEqual("then|cmd /c exit 4|ab", out.read_text().strip())

    def test_a_silenced_error_does_not_fail_the_phase(self):
        identity = self.stage("ps_silenced", "Get-Item C:\\envy-no-such-path "
                                             "-ErrorAction SilentlyContinue\n"
                                             "Set-Content -Path out.txt -Value ok\n")
        self.run_spec(identity, "ps_silenced.lua")
        self.assertTrue((self.get_pkg_path(identity) / "out.txt").exists())

    def test_a_failing_native_inside_a_block_fails_the_phase(self):
        identity = self.stage("ps_block_fail", "if ($true) {\n  cmd /c exit 5\n"
                                               "  Set-Content -Path out.txt -Value no\n}\n")
        self.run_spec(identity, "ps_block_fail.lua", should_fail=True)


if __name__ == "__main__":
    unittest.main()

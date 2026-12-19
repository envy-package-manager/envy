"""PowerShell scripts, phases' and COMMANDS': each runs whole, its args never re-parsed.

One wrapper serves both. It hands PowerShell the script intact, so `else` on its own line,
here-strings and backtick continuations parse as written. Under `check`, PowerShell's own
parser places an exit-code check after each statement: a failing native command stops the
script with its code, a cmdlet error stops it with 1, an error the script silences or
catches does not. COMMANDS args arrive through the environment in chunks, so they may
exceed one variable's 32766-unit limit.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import sys
import unittest
from pathlib import Path

from . import test_config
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

# Statements the exit check must stay out of: a class or enum body, a data section (its
# restricted language has no `exit`), a hash literal's values, a loop's condition.
_UNCHECKED = """enum Color { Red; Green }
class Box {
  [int] $Size = 2
  [int] Double() {
    $x = $this.Size * 2
    return $x
  }
}
$d = data {
  'from data'
}
$h = @{
  a = 1
  b = 'two'
}
$n = 0
while ($n -lt 3) {
  $n++
}
Write-Output "$([Box]::new().Double())|$([Color]::Green)|$d|$($h.a)$($h.b)|$n"
"""
_UNCHECKED_OUT = "4|Green|from data|1two|3"

# A class method runs to its end; the statement calling it stops the script.
_CLASS_EXIT = """class T {
  static [void] Run() {
    cmd /c exit 3
    [Console]::Out.WriteLine('inside')
  }
}
[T]::Run()
Write-Output after
"""

# Non-ASCII the script itself carries, astral included; printed as UTF-16 code units.
_TEXT = "h\u00e9llo \u4e16\u754c \U0001F30D"
_UNITS = ",".join(str(u) for u in memoryview(_TEXT.encode("utf-16-le")).cast("H"))
_PRINT_UNITS = ("[Console]::Out.Write((($s.ToCharArray() | ForEach-Object { [int]$_ }) "
                "-join ','))\n")

# Doesn't parse: none of it may run.
_UNPARSEABLE = "Write-Output before\n}\n"


def _fake_shells(where: Path, *names: str) -> Path:
    """`where` holding `names` that are where.exe, which refuses a shell's flags: a shell
    searched for by bare name from this cwd fails."""
    where.mkdir(parents=True, exist_ok=True)
    for name in names:
        shutil.copyfile(Path(os.environ["SystemRoot"]) / "System32" / "where.exe",
                        where / name)
    return where


def _searching_cwd(env: dict[str, str]) -> dict[str, str]:
    """`env` as Windows' default: CreateProcess searches the cwd for a bare name, which
    NoDefaultCurrentDirectoryInExePath (some hosts set it) turns off."""
    return {k: v for k, v in env.items() if k.lower() != "nodefaultcurrentdirectoryinexepath"}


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
        r = self.run_script("cmd /c set ENVY_\n", "a")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertIn("ENVY_RUN_COMMANDS=", r.stdout)  # the child ran, and lists ENVY_
        self.assertNotIn("ENVY_COMMAND_ARGS", r.stdout)

    def test_args_variables_already_set_stop_the_command(self):
        """Only envy sets ENVY_COMMAND_ARGS<n>, and the wrapper drops them before the script
        runs: one already set is someone else's, which reading would corrupt the args with
        and dropping would hide from what it was for. The command fails, running nothing."""
        ran = self.tree / "ran"
        proj, _ = self.with_bystander()
        self.commands(proj, f"tool = [==[\nSet-Content '{ran}' x\n]==]")
        # 0 envy would overwrite; 1 the wrapper would read past envy's own; in any case.
        for name in ("ENVY_COMMAND_ARGS0", "ENVY_COMMAND_ARGS1", "envy_command_args12"):
            with self.subTest(name=name):
                r = self.call([self.wrapper(proj), "a"], env={**self.env, name: "x"})
                self.assertEqual(1, r.returncode, r.stderr)
                self.assertIn(f'COMMANDS["tool"]: the environment already sets {name}, '
                              "which envy reserves to pass a PowerShell command its args; "
                              "unset it", r.stderr)
                self.assertFalse(ran.exists())

    def test_only_a_powershell_command_reserves_the_args_variables(self):
        """A name without a number past the prefix is not one; a list command and a product
        take no args through them, and pass a stray one on."""
        proj, _ = self.with_bystander()
        py, dump = self.lua_path(Path(sys.executable)), self.lua_path(self.dumper)
        self.commands(proj, "ps = [==[\n[Console]::Out.Write(\"$args|$env:ENVY_COMMAND_ARGS|"
                            "$env:ENVY_COMMAND_ARGSX\")\n]==], "
                            f'lst = {{ "{py}", "{dump}", "L" }}')
        r = self.call([self.wrapper(proj, "ps"), "a"],
                      env={**self.env, "ENVY_COMMAND_ARGS": "p", "ENVY_COMMAND_ARGSX": "q"})
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("a|p|q", r.stdout)
        stray = {**self.env, "ENVY_COMMAND_ARGS1": "x"}
        for name in ("lst", "tool"):
            with self.subTest(name=name):
                out = self.tool(proj, "a", env=stray, name=name)
                self.assertEqual(["a"], out["argv"])
                self.assertEqual("x", out["env"].get("ENVY_COMMAND_ARGS1"))

    def test_the_check_leaves_types_data_and_expressions_alone(self):
        r = self.run_script(_UNCHECKED)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(_UNCHECKED_OUT, r.stdout.strip())

    def test_a_class_method_runs_to_its_end_then_the_call_stops_the_script(self):
        r = self.run_script(_CLASS_EXIT)
        self.assertEqual(3, r.returncode, r.stderr)
        self.assertEqual("inside", r.stdout.strip())

    def test_the_check_stops_inside_any_statement_block(self):
        cases = {
            "foreach ($i in 1..2) { cmd /c exit 4; Write-Output in }\n": 4,
            "switch (1) { 1 { cmd /c exit 5; Write-Output in } }\n": 5,
            "try { cmd /c exit 6; Write-Output in } finally { }\n": 6,
            "1 | ForEach-Object { cmd /c exit 8; Write-Output in }\n": 8,
        }
        for script, code in cases.items():
            with self.subTest(script=script):
                r = self.run_script(script + "Write-Output after\n")
                self.assertEqual(code, r.returncode, r.stderr)
                self.assertEqual("", r.stdout.strip())

    def test_a_script_that_does_not_parse_runs_none_of_it(self):
        r = self.run_script(_UNPARSEABLE)
        self.assertEqual(1, r.returncode, r.stderr)
        self.assertEqual("", r.stdout.strip())
        self.assertIn("Unexpected token '}'", r.stderr)

    def test_non_ascii_in_the_script_survives(self):
        r = self.run_script(f"$s = '{_TEXT}'\n{_PRINT_UNITS}")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(_UNITS, r.stdout)

    def test_no_args_and_empty_args(self):
        count = "[Console]::Out.Write(\"$($args.Count):$(($args | % { $_.Length }) -join ',')\")\n"
        for args, want in (((), "0:"), (("",), "1:0"), (("", ""), "2:0,0")):
            with self.subTest(args=args):
                r = self.run_script(count, *args)
                self.assertEqual(0, r.returncode, r.stderr)
                self.assertEqual(want, r.stdout)

    def test_a_non_ascii_arg_across_three_variables(self):
        # 20,000 units on the command line; 60,000 UTF-8 bytes, 80,000 base64 units.
        proj, _ = self.with_bystander()
        self.commands(proj, "tool = [[\n$a = $args[0]\n[Console]::Out.Write(\"$($args.Count) "
                            "$($a.Length) $(($a.ToCharArray() | ? { $_ -ne [char]0x65E5 })"
                            ".Count)\")\n]]")
        r = self.run_envy("bin", "--manifest", proj / "envy.lua", "tool", "--",
                          "\u65e5" * 20000, env=self.env)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("1 20000 0", r.stdout)

    def test_each_script_runs_from_its_own_file_written_once(self):
        proj, _ = self.with_bystander()
        scripts = {"a": "Write-Output \"A $args\"\n", "b": "Write-Output \"B $args\"\n"}
        self.commands(proj, ", ".join(f"{n} = [==[\n{s}]==]" for n, s in scripts.items()))
        commands = self.cache_root / "commands"

        def run(name: str, *args: str) -> str:
            r = self.call([self.wrapper(proj, name), *args])
            self.assertEqual(0, r.returncode, r.stderr)
            return r.stdout.strip()

        self.assertEqual("A x", run("a", "x"))
        [first] = list(commands.glob("*.ps1"))
        self.assertRegex(first.name, r"^[0-9a-f]{16}\.ps1$")
        self.assertIn(base64.b64encode(scripts["a"].encode()).decode(),
                      first.read_text(encoding="ascii"))
        written = first.stat()
        self.assertEqual("A y", run("a", "y"))  # args ride in the env, not the file
        self.assertEqual([first], list(commands.glob("*.ps1")))
        self.assertEqual((written.st_ino, written.st_mtime_ns),
                         (first.stat().st_ino, first.stat().st_mtime_ns), "rewritten")
        self.assertEqual("B z", run("b", "z"))
        self.assertEqual(2, len(list(commands.glob("*.ps1"))))

    def test_powershell_runs_by_full_path(self):
        # A bare name would search the cwd first, where a bin dir may hold a product's shim.
        r = self.run_script("Write-Output real\n")  # stamps the command, then runs it once
        self.assertEqual("real", r.stdout.strip(), r.stderr)
        cwd = _fake_shells(self.tree / "fakes", "powershell.exe")
        r = self.call([self.wrapper(self.tree / "cmds")], cwd=cwd,
                      env=_searching_cwd(self.env))
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("real", r.stdout.strip())

    def test_a_restricted_execution_policy_still_runs_it(self):
        proj, _ = self.with_bystander()
        self.commands(proj, "tool = [==[\nWrite-Output ran\n]==]")
        r = self.call([self.wrapper(proj)],
                      env={**self.env, "PSExecutionPolicyPreference": "Restricted"})
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("ran", r.stdout.strip())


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

    def install(self, identity: str, **kwargs):
        name = identity.split(".", 1)[1].split("@", 1)[0]
        manifest = test_config.write_spec_manifest(
            self.specs_dir, [(identity, self.specs_dir / f"{name}.lua")])
        return test_config.run([str(self.envy), f"--cache-root={self.cache_root}",
                                "install", "--manifest", str(manifest)],
                               capture_output=True, text=True, **kwargs)

    def out(self, identity: str, name: str = "out.txt") -> str:
        return (self.get_pkg_path(identity) / name).read_text(encoding="utf-8").strip()

    def test_unchecked_errors_do_not_stop_the_script(self):
        identity = self.stage("ps_unchecked", "Get-Item C:\\envy-no-such-path\n"
                                              "cmd /c exit 3\n"
                                              "Set-Content -Path out.txt -Value ok\n",
                              check=False)
        self.run_spec(identity, "ps_unchecked.lua")
        self.assertEqual("ok", self.out(identity))

    def test_an_unchecked_script_that_does_not_parse_still_fails(self):
        self.write_spec("ps_unparsed.lua",
                        'IDENTITY = "local.ps_unparsed@v1"\n'
                        'FETCH = {{ source = "{ARCHIVE_PATH}", sha256 = "{ARCHIVE_HASH}" }}\n'
                        "STAGE = function(fetch_dir, stage_dir, tmp_dir, options)\n"
                        "  envy.extract_all(fetch_dir, stage_dir, {{ strip = 1 }})\n"
                        f"  local r = envy.run([==[\n{_UNPARSEABLE.replace('}', '}}')}]==], "
                        "{{ shell = ENVY_SHELL.POWERSHELL, check = false, capture = true }})\n"
                        '  local f = io.open(stage_dir .. "/out.txt", "w")\n'
                        '  f:write(tostring(r.exit_code), "|", r.stdout) f:close()\n'
                        "end\n")
        r = self.install("local.ps_unparsed@v1")
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("1|", self.out("local.ps_unparsed@v1"))

    def test_non_ascii_in_the_script_survives(self):
        identity = self.stage("ps_text", f"$s = '{_TEXT}'\n"
                                         "[IO.File]::WriteAllText((Join-Path $PWD out.txt), "
                                         "(($s.ToCharArray() | % { [int]$_ }) -join ','))\n")
        self.run_spec(identity, "ps_text.lua")
        self.assertEqual(_UNITS, self.out(identity))

    def test_both_shells_run_by_full_path(self):
        # CreateProcess searches a bare name in envy's own cwd before System32.
        self.write_spec("full_path.lua",
                        'IDENTITY = "local.full_path@v1"\n'
                        'FETCH = {{ source = "{ARCHIVE_PATH}", sha256 = "{ARCHIVE_HASH}" }}\n'
                        "STAGE = function(fetch_dir, stage_dir, tmp_dir, options)\n"
                        "  envy.extract_all(fetch_dir, stage_dir, {{ strip = 1 }})\n"
                        "  envy.run([[Set-Content -Path ps.txt -Value ps]], "
                        "{{ shell = ENVY_SHELL.POWERSHELL }})\n"
                        "  envy.run([[echo cmd> cmd.txt]], {{ shell = ENVY_SHELL.CMD }})\n"
                        "end\n")
        cwd = _fake_shells(self.make_temp_dir("fakes"), "powershell.exe", "cmd.exe")
        r = self.install("local.full_path@v1", cwd=cwd, env=_searching_cwd(dict(os.environ)))
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(("ps", "cmd"), (self.out("local.full_path@v1", "ps.txt"),
                                         self.out("local.full_path@v1", "cmd.txt")))

    def test_a_restricted_execution_policy_still_runs_it(self):
        identity = self.stage("ps_policy", "Set-Content -Path out.txt -Value ran\n")
        r = self.install(identity, env={**os.environ, "PSExecutionPolicyPreference": "Restricted"})
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("ran", self.out(identity))


if __name__ == "__main__":
    unittest.main()

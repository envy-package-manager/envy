"""A COMMANDS string as its shell runs it.

POSIX's sh and bash take it as `-e -c script name args`: the command's name is $0, the
caller's args "$@", and the first failure stops it. A file shell runs a copy at
`<cache>/commands/<hash16><ext>`: one per script, written once, whatever the args.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

from .test_product_run import WINDOWS, _ProductRunBase
from . import test_product_shim


class _CommandsBase(_ProductRunBase):
    NON_HOST = test_product_shim.TestCommands.NON_HOST
    with_bystander = test_product_shim.TestCommands.with_bystander
    commands = test_product_shim.TestCommands.commands

    def project_with_shell(self, shell: str) -> Path:
        proj, _ = self.with_bystander()
        with open(proj / "envy.lua", "a", encoding="utf-8") as f:
            f.write(f"\nDEFAULT_SHELL = {shell}\n")
        return proj

    def run_command(self, proj: Path, name: str, *args: str) -> str:
        r = self.call([self.wrapper(proj, name), *args])
        self.assertEqual(0, r.returncode, r.stderr)
        return r.stdout.strip()


@unittest.skipIf(WINDOWS, "POSIX's shells")
class TestPosixShells(_CommandsBase):
    SHELLS = ("ENVY_SHELL.SH", "ENVY_SHELL.BASH")

    def test_the_commands_name_is_dollar_zero(self):
        for shell in self.SHELLS:
            with self.subTest(shell=shell):
                proj = self.project_with_shell(shell)
                self.commands(proj, "fmt = [[printf '%s|%s|%s' \"$0\" \"$#\" \"$1\"]]")
                self.assertEqual("fmt|2|a b", self.run_command(proj, "fmt", "a b", ""))

    def test_the_first_failure_stops_the_script(self):
        for shell in self.SHELLS:
            with self.subTest(shell=shell):
                proj = self.project_with_shell(shell)
                self.commands(proj, "tool = [[\nfalse\necho after\n]]")
                r = self.call([self.wrapper(proj)])
                self.assertEqual(1, r.returncode, r.stderr)
                self.assertEqual("", r.stdout)


class TestFileShellCopies(_CommandsBase):
    def test_each_script_runs_its_own_copy_written_once(self):
        py = self.lua_path(Path(sys.executable))
        proj = self.project_with_shell(f'{{ file = {{ "{py}" }}, ext = ".py" }}')
        scripts = {"a": "import sys; print('A', *sys.argv[1:])",
                   "b": "import sys; print('B', *sys.argv[1:])"}
        self.commands(proj, ", ".join(f"{n} = [[{s}]]" for n, s in scripts.items()))
        copies = self.cache_root / "commands"

        self.assertEqual("A x", self.run_command(proj, "a", "x"))
        [first] = list(copies.glob("*.py"))
        self.assertRegex(first.name, r"^[0-9a-f]{16}\.py$")
        self.assertEqual(scripts["a"], first.read_text(encoding="utf-8"))
        written = first.stat()
        self.assertEqual("A y", self.run_command(proj, "a", "y"))
        self.assertEqual([first], list(copies.glob("*.py")))
        self.assertEqual((written.st_ino, written.st_mtime_ns),
                         (first.stat().st_ino, first.stat().st_mtime_ns), "rewritten")
        self.assertEqual("B z", self.run_command(proj, "b", "z"))
        self.assertEqual(2, len(list(copies.glob("*.py"))))

        first.write_text("", encoding="utf-8")  # as a power loss may leave it
        self.assertEqual("A x", self.run_command(proj, "a", "x"))


if __name__ == "__main__":
    unittest.main()

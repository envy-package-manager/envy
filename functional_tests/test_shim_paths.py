"""Whatever path, name or command line starts the Windows product shim, its product runs.

The shim hands envy its own path, command line and directory through the environment and
starts `<bin>\\envy.bat` through cmd. A caller may start it by a path cmd would rewrite
(`%VAR%`), by one cmd can't run (`\\\\?\\UNC\\`), or by its 8.3 short name; none of that
may change what runs. POSIX has no shim, so there the variables mean nothing.
"""

from __future__ import annotations

import ctypes
import json
import sys
import unittest
from pathlib import Path

from .test_product_run import WINDOWS, _ProductRunBase


def _short_path(path: Path) -> Path:
    """`path` as GetShortPathNameW spells it: 8.3 names wherever the volume made them."""
    buf = ctypes.create_unicode_buffer(32768)
    n = ctypes.windll.kernel32.GetShortPathNameW(str(path), buf, len(buf))
    return Path(buf.value) if 0 < n < len(buf) else path


class TestShimPaths(_ProductRunBase):
    """The product runs with the caller's argv however the caller named the shim."""

    def dumping_project(self, dir_name: str, product: str = "tool") -> Path:
        """A project in `dir_name` whose `product` runs the dumper."""
        py, dump = self.lua_path(Path(sys.executable)), self.lua_path(self.dumper)
        products = f'{{ ["{product}"] = {{ command = {{ "{py}", "{dump}", "m" }} }} }}'
        return self.project(dir_name, {"p.lua": self.user_spec("local.p@r1", products)},
                            ['{ spec = "local.p@r1", source = "p.lua" }'])

    def runs(self, argv: list, *args: str, env: dict[str, str] | None = None) -> dict:
        """Run `argv` + `args`; return the dumper's JSON after checking it saw `args`."""
        r = self.call([*argv, *args], env=env)
        self.assertEqual(0, r.returncode, r.stderr)
        out = json.loads(r.stdout)
        self.assertEqual(list(args), out["argv"])
        return out

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_percent_signs_in_the_bin_dirs_path_stay_literal(self):
        # cmd expands %VAR% in its command text, quoted or not: the path is never in it.
        proj = self.dumping_project("p%ENVY_TEST_PCT%q")
        out = self.runs([self.wrapper(proj)], "x", "%ENVY_TEST_PCT%",
                        env={**self.env, "ENVY_TEST_PCT": "expanded"})
        self.assertEqual([], [k for k in out["env"] if k.startswith("ENVY_SHIM")])

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_cmds_operators_in_the_bin_dirs_path_stay_literal(self):
        # Quoted, as the shim's command quotes it, `&` runs nothing and `^` escapes nothing.
        proj = self.dumping_project("R&D ^x (y)")
        self.runs([self.wrapper(proj)], "x", "a&b")

    @unittest.skipUnless(WINDOWS, "cmd's delayed expansion")
    def test_an_exclamation_mark_in_the_bin_dirs_path_is_refused_by_name(self):
        """envy.bat reads its own path under delayed expansion, which drops the `!`: it
        must not report the envy.lua of a directory that isn't there as missing."""
        proj = self.dumping_project("hot!fix (y)")
        for argv in ([self.wrapper(proj)], [self.launcher(proj), "--version"]):
            with self.subTest(argv=argv):
                r = self.call(argv)
                self.assertEqual(1, r.returncode, r.stderr)
                self.assertIn("cannot run from a path containing '!'", r.stderr)
                self.assertIn("hot!fix (y)", r.stderr)
                self.assertNotIn("envy.lua not found", r.stderr)

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_a_non_ascii_bin_dir_runs_the_product(self):
        # The path crosses the environment as UTF-16 and reaches envy as UTF-8; no ANSI
        # code page holds all of it.
        proj = self.dumping_project("pr\u00f6jekt \u20ac \u65e5\u672c")
        self.runs([self.wrapper(proj)], "h\u00e9llo")

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_a_verbatim_unc_path_runs_the_product(self):
        # What a canonicalizing caller (Rust's fs::canonicalize) makes of a share's path.
        proj = self.dumping_project("unc")
        share = f"localhost\\{self.tree.drive[0]}${str(self.wrapper(proj))[2:]}"
        if not Path(f"\\\\{share}").is_file():
            self.skipTest("no administrative share to reach this tree by")
        for unc in ("UNC", "unc"):
            with self.subTest(unc=unc):
                self.runs([f"\\\\?\\{unc}\\{share}"], "x", "y z")

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_a_short_name_runs_the_product_it_stands_for(self):
        # CreateProcess keeps a caller's 8.3 spelling (LONGTO~1.EXE): the product is the
        # name the file system stores.
        proj = self.dumping_project("short", "longtoolname")
        short = _short_path(self.wrapper(proj, "longtoolname"))
        if short.name.lower() == "longtoolname.exe":
            self.skipTest("this volume makes no 8.3 names")
        self.runs([short], "x", "y z")

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_a_long_argument_arrives_whole(self):
        # The command line reaches envy in an environment variable; cmd has no 8191-char
        # limit on one it inherits.
        proj = self.dumping_project("long")
        arg = ('a&b %PATH% ^c !d! "e" f\\ ' * 1000)[:20000]
        self.runs([self.wrapper(proj)], arg, "after")

    @unittest.skipUnless(WINDOWS, "the shim is Windows' product script")
    def test_the_shims_variables_without_its_command_line_fail(self):
        # Never an empty argv in place of the caller's: the tool must not run at all.
        proj = self.dumping_project("nocmdline")
        r = self.call(["cmd", "/d", "/c", self.launcher(proj)],
                      env={**self.env, "ENVY_SHIM": str(self.wrapper(proj))})
        self.assertNotEqual(0, r.returncode)
        self.assertIn("error: product shim: ENVY_SHIM_CMDLINE is not set: 'tool' would run "
                      "without its arguments", r.stderr)
        self.assertEqual("", r.stdout)

    @unittest.skipIf(WINDOWS, "POSIX has no shim")
    def test_the_shims_variables_mean_nothing_on_posix(self):
        # `./tools/envy` alone execs `envy --project <bin>`, the argv the shim's envy.bat
        # passes: ENVY_SHIM there is anyone's, and changes nothing.
        proj = self.dumping_project("posix")
        shim = {"ENVY_SHIM": str(self.wrapper(proj)), "ENVY_SHIM_CMDLINE": "tool x"}
        plain, with_shim = (self.call([self.launcher(proj)], env={**self.env, **extra})
                            for extra in ({}, shim))
        self.assertEqual((plain.returncode, plain.stdout, plain.stderr),
                         (with_shim.returncode, with_shim.stdout, with_shim.stderr))


if __name__ == "__main__":
    unittest.main()

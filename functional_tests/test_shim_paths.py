"""Whatever path, name or command line starts the Windows product shim, its product runs.

The shim hands envy its own path, command line and directory through the environment and
starts `<bin>\\envy.bat` through cmd. POSIX has no shim, so there the variables mean
nothing.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

from .test_product_run import WINDOWS, _ProductRunBase


class TestShimPaths(_ProductRunBase):
    """The product runs with the caller's argv however the caller named the shim."""

    def dumping_project(self, dir_name: str, product: str = "tool") -> Path:
        """A project in `dir_name` whose `product` runs the dumper."""
        py, dump = self.lua_path(Path(sys.executable)), self.lua_path(self.dumper)
        products = f'{{ ["{product}"] = {{ command = {{ "{py}", "{dump}", "m" }} }} }}'
        return self.project(dir_name, {"p.lua": self.user_spec("local.p@r1", products)},
                            ['{ spec = "local.p@r1", source = "p.lua" }'])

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

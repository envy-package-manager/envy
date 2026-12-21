"""Install checks that a cache-managed package's products exist in its payload (#459).

A path product names a file under pkg/; a command function's argument starting with
pkg_dir does too. A missing one fails the install before the entry completes; products
the host's platforms exclude, and arguments outside the package, go unchecked.
"""

import unittest

from . import test_config
from .env import EnvyTestCase

OTHER_OS = "linux" if test_config.HOST_PLATFORMS == "windows" else "windows"
WRITES = """INSTALL = function(install_dir)
  for _, f in ipairs({ "bin/tool", "share/run.sh", "share/{{x}}.json", "include/x.h" }) do
    envy.write(install_dir .. f, "")
  end
end
"""


class TestProductPayload(EnvyTestCase):
    def install_spec(self, products: str, install: str = WRITES):
        spec = self.write_spec(
            "s.lua",
            f'IDENTITY = "local.s@r0"\nFETCH = function() end\n{install}'
            f"PRODUCTS = {products}\n",
        )
        return self.install(test_config.write_spec_manifest(self.work, [("local.s@r0", spec)]))

    def test_present_products_install(self):
        """Arguments outside pkg_dir, globs and path lists go unchecked; pkg_dir//x is x;
        an escape is checked as it renders."""
        run = self.install_spec(
            """{
  tool = "bin/tool",
  inc = { value = "include", script = false },
  cmd = { command = function(pkg_dir, pkg_state_dir)
    local sep = envy.PLATFORM == "windows" and ";" or ":"
    return { "{{tool}}", "--flag", pkg_dir .. "share/run.sh", pkg_dir .. "/bin/tool",
             pkg_dir, pkg_dir .. "lib/*", pkg_dir .. "a.jar" .. sep .. pkg_dir .. "b.jar",
             pkg_state_dir .. "nope", pkg_dir .. "share/{{{{x}}}}.json" }
  end },
}"""
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(self.pkg_complete("local.s@r0"))

    def test_missing_path_products_fail_install(self):
        run = self.install_spec('{ tool = "bin/typo", ok = "bin/tool", gone = "lib/x" }')
        self.assertNotEqual(0, run.returncode, run.stderr)
        for line in ("local.s@r0: product 'gone' names lib/x, which INSTALL did not produce",
                     "local.s@r0: product 'tool' names bin/typo, which INSTALL did not produce"):
            self.assertIn(line, run.stderr)
        self.assertNotIn("'ok'", run.stderr)
        self.assertFalse(self.pkg_complete("local.s@r0"))

    def test_missing_command_file_fails_install(self):
        run = self.install_spec(
            """{
  cmd = { command = function(pkg_dir)
    return { "{{tool}}", "--flag", pkg_dir .. "share/run.sh", pkg_dir .. "typo.sh" }
  end },
  tool = "bin/tool",
}"""
        )
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn(
            "local.s@r0: product 'cmd' runs <pkg>/typo.sh, which INSTALL did not produce",
            run.stderr,
        )
        self.assertNotIn("--flag", run.stderr)
        self.assertFalse(self.pkg_complete("local.s@r0"))

    def test_no_payload_fails_its_path_products(self):
        """Even pkg/ itself: the lock's empty dir is no payload."""
        run = self.install_spec('{ tool = "bin/tool", root = "." }', install="")
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("local.s@r0: product 'tool' names bin/tool", run.stderr)
        self.assertIn("local.s@r0: product 'root' names .", run.stderr)
        self.assertFalse(self.pkg_complete("local.s@r0"))

    def test_unreachable_product_fails_install(self):
        """A lookup that fails for any reason, not only absence, fails the product."""
        name = "x" * 300  # past every file system's component limit
        run = self.install_spec(f'{{ long = "bin/{name}" }}')
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn(f"local.s@r0: product 'long' names bin/{name}", run.stderr)
        self.assertFalse(self.pkg_complete("local.s@r0"))

    def test_products_other_platforms_admit_are_unchecked(self):
        run = self.install_spec(
            f"""{{
  exe = {{ value = "bin/tool.exe", platforms = {{ "{OTHER_OS}" }} }},
  cmd = {{ platforms = {{ "{OTHER_OS}" }}, command = function(pkg_dir)
    return {{ "{{{{exe}}}}", pkg_dir .. "typo.sh" }}
  end }},
  gone = "lib/x",
}}"""
        )
        self.assertIn("local.s@r0: product 'gone' names lib/x", run.stderr)
        self.assertNotIn("'exe'", run.stderr)
        self.assertNotIn("'cmd'", run.stderr)

    def test_cache_hit_does_not_recheck(self):
        self.assertEqual(0, self.install_spec('{ tool = "bin/tool" }').returncode)
        [entry] = self.pkg_entries("local.s@r0")
        (entry / "pkg" / "bin" / "tool").unlink()
        run = self.install_spec('{ tool = "bin/tool" }')
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("cache_hit", run.outcomes()["local.s@r0"])


if __name__ == "__main__":
    unittest.main()

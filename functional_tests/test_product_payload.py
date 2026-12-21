"""Install checks that a cache-managed package's products exist in its payload (#459).

A path product names a file under pkg/; a command function's argument starting with
pkg_dir does too. A missing one fails the install before the entry completes; products
the host's platforms exclude, and arguments outside the package, go unchecked.
"""

import hashlib
import io
import tarfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

PAYLOAD = {"bin/tool": "#!/bin/sh\n", "share/run.sh": "echo hi\n", "include/x.h": ""}
OTHER_OS = "linux" if test_config.HOST_PLATFORMS == "windows" else "windows"


def write_archive(path: Path) -> str:
    """PAYLOAD as a tar.gz at `path`; returns its sha256."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        for name, content in PAYLOAD.items():
            data = content.encode()
            info = tarfile.TarInfo(name=name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    path.write_bytes(buf.getvalue())
    return hashlib.sha256(buf.getvalue()).hexdigest()


class TestProductPayload(EnvyTestCase):
    def setUp(self):
        super().setUp()
        archive = self.work / "a.tar.gz"
        self.fetch = (
            f'FETCH = {{ source = "{self.lua_path(archive)}", '
            f'sha256 = "{write_archive(archive)}" }}\n'
        )

    def install_spec(self, products: str):
        spec = self.write_spec(
            "s.lua", f'IDENTITY = "local.s@r0"\n{self.fetch}PRODUCTS = {products}\n'
        )
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "local.s@r0", source = "{self.lua_path(spec)}" }} }}'
        )
        return self.install(manifest)

    def test_present_products_install(self):
        run = self.install_spec(
            """{
  tool = "bin/tool",
  inc = { value = "include", script = false },
  cmd = { command = function(pkg_dir)
    return { "{{tool}}", "--flag", pkg_dir .. "share/run.sh", pkg_dir }
  end },
}"""
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(self.pkg_complete("local.s@r0"))

    def test_missing_path_product_fails_install(self):
        run = self.install_spec('{ tool = "bin/typo", ok = "bin/tool", gone = "lib/x" }')
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("product 'gone' names lib/x, which INSTALL did not produce", run.stderr)
        self.assertIn(
            "product 'tool' names bin/typo, which INSTALL did not produce", run.stderr
        )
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
            "product 'cmd' runs <pkg>/typo.sh, which INSTALL did not produce", run.stderr
        )
        self.assertNotIn("run.sh", run.stderr)
        self.assertFalse(self.pkg_complete("local.s@r0"))

    def test_products_other_platforms_admit_are_unchecked(self):
        run = self.install_spec(
            f"""{{
  exe = {{ value = "bin/tool.exe", platforms = {{ "{OTHER_OS}" }} }},
  cmd = {{ platforms = {{ "{OTHER_OS}" }}, command = function(pkg_dir)
    return {{ "{{{{exe}}}}", pkg_dir .. "typo.sh" }}
  end }},
}}"""
        )
        self.assertEqual(0, run.returncode, run.stderr)

    def test_cache_hit_does_not_recheck(self):
        self.assertEqual(0, self.install_spec('{ tool = "bin/tool" }').returncode)
        [entry] = self.pkg_entries("local.s@r0")
        (entry / "pkg" / "bin" / "tool").unlink()
        run = self.install_spec('{ tool = "bin/tool" }')
        self.assertEqual(0, run.returncode, run.stderr)


if __name__ == "__main__":
    unittest.main()

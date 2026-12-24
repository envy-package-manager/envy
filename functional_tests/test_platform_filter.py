"""Functional tests for platform-based package filtering.

Verifies that packages with non-matching platform constraints are skipped
by install (run_full), that explicit queries for mismatched platforms
error, and that install --sync-only (resolve_graph only) still sees all packages.
"""

import hashlib
import io
import json
import platform as py_platform
import sys
import tarfile
import unittest
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from typing import List, Optional

from . import test_config
from .env import EnvyTestCase
from .test_config import make_manifest


TEST_ARCHIVE_FILES = {"root/file1.txt": "content\n"}


def create_test_archive(output_path: Path) -> str:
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


def _host_platform() -> str:
    if sys.platform == "darwin":
        return "darwin"
    elif sys.platform.startswith("linux"):
        return "linux"
    return "windows"


def _non_host_platform() -> str:
    return "windows" if sys.platform != "win32" else "linux"


def _other_non_host_platform() -> str:
    """A second non-host platform different from _non_host_platform."""
    host = _host_platform()
    candidates = {"darwin", "linux", "windows"} - {host}
    return sorted(candidates)[0]  # deterministic pick


def _host_arch() -> str:
    """Host arch normalized to match envy's platform::arch_name()."""
    raw = py_platform.machine()
    return {"aarch64": "arm64", "ARM64": "arm64", "AMD64": "x86_64"}.get(raw, raw)


# --- Spec templates (double braces for .format()) ---

SPEC_CACHE_MANAGED = """\
IDENTITY = "local.cached@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

STAGE = {{strip = 1}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""

SPEC_USER_MANAGED = """\
IDENTITY = "local.usermanaged@v1"

USER_MANAGED = true
SETUP = {{
  main = {{
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
    end,
  }},
}}

"""

SPEC_WITH_PRODUCT = """\
IDENTITY = "local.withtool@v1"
PRODUCTS = {{ tool = "bin/tool" }}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""

SPEC_MIXED_PLATFORM_PRODUCTS = """\
IDENTITY = "local.mixedplat@v1"
PRODUCTS = {{
  allplat = "bin/allplat",
  posix_only = {{ value = "bin/posix_only", platforms = {{"darwin", "linux"}} }},
  win_only = {{ value = "bin/win_only", platforms = {{"windows"}} }},
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""


class PlatformFilterBase(EnvyTestCase):
    """Shared setUp/tearDown and helpers for platform filter tests."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.specs_dir = self.make_temp_dir("specs_dir")

        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

    def write_spec(self, name: str, content: str) -> str:
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
        )
        path = self.specs_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def run_cmd(
        self,
        subcmd: str,
        manifest: Path,
        args: Optional[List[str]] = None,
    ) -> "test_config.subprocess.CompletedProcess[str]":
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), subcmd]
        if args:
            cmd.extend(args)
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )


# =========================================================================
# install: bulk platform filtering
# =========================================================================


class TestInstallPlatformFilter(PlatformFilterBase):
    """envy install silently skips non-host packages when no query given."""

    def test_non_host_package_skipped(self):
        """Single non-host package: install succeeds, nothing installed."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertFalse(pkg_dir.exists(), "Non-host package should not be installed")

    def test_host_package_installed(self):
        """Single host package: installs normally."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertTrue(pkg_dir.exists(), "Host package should be installed")

    def test_no_platforms_means_all(self):
        """Package with no platforms field installs on any host."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}" }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertTrue(pkg_dir.exists(), "Unconstrained package should be installed")

    def test_mixed_packages_only_host_installed(self):
        """Mix of host and non-host: only host package installed."""
        host_path = self.write_spec("cached", SPEC_CACHE_MANAGED)

        non_host_spec = SPEC_CACHE_MANAGED.replace(
            'IDENTITY = "local.cached@v1"',
            'IDENTITY = "local.other@v1"',
        )
        non_host_path = self.write_spec("other", non_host_spec)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{host_path}",
       platforms = {{ "{_host_platform()}" }} }},
    {{ spec = "local.other@v1", source = "{non_host_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertTrue(
            (self.cache_root / "packages" / "local.cached@v1").exists(),
            "Host package should be installed",
        )
        self.assertFalse(
            (self.cache_root / "packages" / "local.other@v1").exists(),
            "Non-host package should not be installed",
        )

    def test_all_non_host_is_noop(self):
        """All packages non-host: install succeeds, nothing happens."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_user_managed_non_host_skipped(self):
        """User-managed package with non-host platform is also skipped."""
        spec_path = self.write_spec("usermanaged", SPEC_USER_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.usermanaged@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_multiple_platforms_one_matches(self):
        """Package listing multiple platforms including host: installed."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "darwin", "linux", "windows" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertTrue(
            pkg_dir.exists(), "Package with multiple platforms should install"
        )

    def test_multiple_platforms_none_match(self):
        """Package listing multiple non-host platforms: skipped."""
        non_hosts = sorted({"darwin", "linux", "windows"} - {_host_platform()})
        platforms_lua = ", ".join(f'"{p}"' for p in non_hosts)
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ {platforms_lua} }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertFalse(pkg_dir.exists(), "No matching platform should skip install")


# =========================================================================
# install: explicit query errors on platform mismatch
# =========================================================================


class TestInstallExplicitQueryPlatformError(PlatformFilterBase):
    """envy install <query> errors when the queried package is non-host."""

    def test_explicit_query_non_host_errors(self):
        """Explicitly requesting a non-host package is an error."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest, args=["local.cached@v1"])
        self.assertNotEqual(result.returncode, 0, "Should fail for non-host query")
        self.assertIn("not available on this platform", result.stderr)

    def test_explicit_query_host_succeeds(self):
        """Explicitly requesting a host package works normally."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest, args=["local.cached@v1"])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_explicit_query_no_platforms_succeeds(self):
        """Explicitly requesting an unconstrained package works."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}" }},
}}
""")
        result = self.run_cmd("install", manifest, args=["local.cached@v1"])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")


# =========================================================================
# install: non-host packages resolve for their scripts
# =========================================================================


class TestInstallResolvesNonHostPackages(PlatformFilterBase):
    """Install resolves non-host packages for their scripts, never installs them."""

    def test_non_host_package_skipped(self):
        """Non-host package: install succeeds, nothing installed."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""",
        )
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertFalse(pkg_dir.exists(), "Non-host package should not be installed")

    def test_mixed_packages_only_host_installed(self):
        """Install with mixed platforms installs only host packages."""
        host_path = self.write_spec("cached", SPEC_CACHE_MANAGED)

        non_host_spec = SPEC_CACHE_MANAGED.replace(
            'IDENTITY = "local.cached@v1"',
            'IDENTITY = "local.other@v1"',
        )
        non_host_path = self.write_spec("other", non_host_spec)

        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{host_path}",
       platforms = {{ "{_host_platform()}" }} }},
    {{ spec = "local.other@v1", source = "{non_host_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""",
        )
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertTrue(
            (self.cache_root / "packages" / "local.cached@v1").exists(),
        )
        self.assertFalse(
            (self.cache_root / "packages" / "local.other@v1").exists(),
        )


# =========================================================================
# package: explicit identity errors on platform mismatch
# =========================================================================


class TestPackagePlatformFilter(PlatformFilterBase):
    """envy package errors when the queried package is non-host."""

    def test_package_non_host_errors(self):
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("package", manifest, args=["local.cached@v1"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not available on this platform", result.stderr)

    def test_package_host_succeeds(self):
        """Package query for host platform works."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("package", manifest, args=["local.cached@v1"])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        # stdout should contain the package path
        self.assertTrue(result.stdout.strip(), "Should print package path")

    def test_package_unconstrained_succeeds(self):
        """Package query with no platform constraint works."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}" }},
}}
""")
        result = self.run_cmd("package", manifest, args=["local.cached@v1"])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")


# =========================================================================
# deploy: sees all packages regardless of platform (resolve_graph only)
# =========================================================================


class TestSyncOnlySeesAllPlatforms(PlatformFilterBase):
    """--sync-only resolves non-host packages for cross-platform script gen."""

    def test_sync_only_resolves_non_host_package(self):
        """--sync-only with platforms "all" stamps scripts for non-host packages."""
        spec_path = self.write_spec("withtool", SPEC_WITH_PRODUCT)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.withtool@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""",
        )
        test_config.set_manifest_platforms(manifest, "all")
        result = self.run_cmd("install", manifest, args=["--sync-only"])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        script = "tool.exe" if _non_host_platform() == "windows" else "tool"
        self.assertTrue((bin_dir / script).exists(), "non-host product got no script")


# =========================================================================
# export: bulk platform filtering + explicit query errors
# =========================================================================


class TestExportPlatformFilter(PlatformFilterBase):
    """envy export filters non-host packages and errors on non-host queries."""

    def test_export_non_host_package_skipped(self):
        """Bulk export skips non-host packages."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        output_dir = self.test_dir / "export-out"
        output_dir.mkdir()
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("export", manifest, args=["-o", str(output_dir)])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        archives = list(output_dir.glob("*.tar.zst"))
        self.assertEqual(archives, [], "Non-host package should not be exported")

    def test_export_host_package_exported(self):
        """Bulk export includes host-platform packages."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        output_dir = self.test_dir / "export-out"
        output_dir.mkdir()
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("export", manifest, args=["-o", str(output_dir)])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        archives = list(output_dir.glob("*.tar.zst"))
        self.assertEqual(len(archives), 1, "Host package should be exported")

    def test_export_mixed_only_host_exported(self):
        """Mix of host and non-host: only host package exported."""
        host_path = self.write_spec("cached", SPEC_CACHE_MANAGED)

        non_host_spec = SPEC_CACHE_MANAGED.replace(
            'IDENTITY = "local.cached@v1"',
            'IDENTITY = "local.other@v1"',
        )
        non_host_path = self.write_spec("other", non_host_spec)

        output_dir = self.test_dir / "export-out"
        output_dir.mkdir()
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{host_path}",
       platforms = {{ "{_host_platform()}" }} }},
    {{ spec = "local.other@v1", source = "{non_host_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("export", manifest, args=["-o", str(output_dir)])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        archives = [a.name for a in output_dir.glob("*.tar.zst")]
        self.assertEqual(len(archives), 1, "Only host package should be exported")
        self.assertTrue(
            any("local.cached@v1" in a for a in archives),
            f"Host package missing from exports: {archives}",
        )

    def test_export_all_non_host_is_noop(self):
        """All packages non-host: export succeeds, nothing exported."""
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        output_dir = self.test_dir / "export-out"
        output_dir.mkdir()
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("export", manifest, args=["-o", str(output_dir)])
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_export_explicit_non_host_errors(self):
        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("export", manifest, args=["local.cached@v1"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not available on this platform", result.stderr)


# =========================================================================
# Edge cases
# =========================================================================


class TestPlatformFilterEdgeCases(PlatformFilterBase):
    """Edge cases for platform filtering."""

    def test_os_arch_constraint_wrong_arch_skipped(self):
        """os-arch like 'darwin-x86_64' on arm64 host is skipped."""
        host_os = _host_platform()
        host_arch = _host_arch()
        wrong_arch = "x86_64" if host_arch == "arm64" else "arm64"
        constraint = f"{host_os}-{wrong_arch}"

        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{constraint}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertFalse(
            pkg_dir.exists(), f"Package with {constraint} should be skipped"
        )

    def test_os_arch_constraint_correct_arch_installed(self):
        """os-arch matching host exactly is installed."""
        host_os = _host_platform()
        host_arch = _host_arch()
        constraint = f"{host_os}-{host_arch}"

        spec_path = self.write_spec("cached", SPEC_CACHE_MANAGED)
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cached@v1", source = "{spec_path}",
       platforms = {{ "{constraint}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_dir = self.cache_root / "packages" / "local.cached@v1"
        self.assertTrue(
            pkg_dir.exists(), f"Package with {constraint} should be installed"
        )

    def test_three_packages_two_non_host_one_host(self):
        """Three packages, two non-host, one host: only host installed."""
        host_path = self.write_spec("cached", SPEC_CACHE_MANAGED)

        spec_a = SPEC_CACHE_MANAGED.replace(
            'IDENTITY = "local.cached@v1"', 'IDENTITY = "local.a@v1"'
        )
        a_path = self.write_spec("a", spec_a)

        spec_b = SPEC_CACHE_MANAGED.replace(
            'IDENTITY = "local.cached@v1"', 'IDENTITY = "local.b@v1"'
        )
        b_path = self.write_spec("b", spec_b)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.a@v1", source = "{a_path}",
       platforms = {{ "{_non_host_platform()}" }} }},
    {{ spec = "local.cached@v1", source = "{host_path}",
       platforms = {{ "{_host_platform()}" }} }},
    {{ spec = "local.b@v1", source = "{b_path}",
       platforms = {{ "{_other_non_host_platform()}" }} }},
}}
""")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertFalse((self.cache_root / "packages" / "local.a@v1").exists())
        self.assertTrue((self.cache_root / "packages" / "local.cached@v1").exists())
        self.assertFalse((self.cache_root / "packages" / "local.b@v1").exists())

    def test_empty_manifest_succeeds(self):
        """Empty manifest with no packages succeeds."""
        manifest = self.create_manifest("PACKAGES = {}")
        result = self.run_cmd("install", manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")


# =========================================================================
# deploy: per-product platform filtering
# =========================================================================


class TestProductPlatformFilter(PlatformFilterBase):
    """Per-product platforms field controls which scripts are generated."""

    def _run_sync_only(self, manifest: Path, platforms: str = "all"):
        test_config.set_manifest_platforms(manifest, platforms)
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install", "--sync-only",
            "--manifest",
            str(manifest),
        ]
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def test_posix_only_product_no_bat_script(self):
        """Product with platforms={"darwin","linux"} gets posix script but not .exe."""
        spec_path = self.write_spec("mixedplat", SPEC_MIXED_PLATFORM_PRODUCTS)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.mixedplat@v1", source = "{spec_path}" }},
}}
""",
        )
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # posix_only: posix script YES, .exe NO
        self.assertTrue(
            (bin_dir / "posix_only").exists(), "posix_only posix script missing"
        )
        self.assertFalse(
            (bin_dir / "posix_only.exe").exists(),
            "posix_only should not have .exe shim",
        )

    def test_windows_only_product_no_posix_script(self):
        """Product with platforms={"windows"} gets .exe shim but not posix."""
        spec_path = self.write_spec("mixedplat", SPEC_MIXED_PLATFORM_PRODUCTS)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.mixedplat@v1", source = "{spec_path}" }},
}}
""",
        )
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # win_only: .exe YES, posix script NO
        self.assertTrue(
            (bin_dir / "win_only.exe").exists(), "win_only .exe shim missing"
        )
        self.assertFalse(
            (bin_dir / "win_only").exists(),
            "win_only should not have posix script",
        )

    def test_unconstrained_product_gets_both_scripts(self):
        """Product with no platforms field gets both posix and .exe scripts."""
        spec_path = self.write_spec("mixedplat", SPEC_MIXED_PLATFORM_PRODUCTS)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.mixedplat@v1", source = "{spec_path}" }},
}}
""",
        )
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # allplat: both scripts
        self.assertTrue(
            (bin_dir / "allplat").exists(), "allplat posix script missing"
        )
        self.assertTrue(
            (bin_dir / "allplat.exe").exists(), "allplat .exe shim missing"
        )

    def test_every_deployed_script_uses_its_targets_newlines(self):
        """`.bat` is CRLF, POSIX scripts LF -- bootstrap and product alike; the shim bytes.

        The shims used to be written LF while bin/envy.bat was written CRLF. A project
        cannot fix that from `.gitattributes`, because envy overwrites bin/ after checkout,
        and git never reports the downgrade: worktree LF against index LF is a no-op
        through the clean filter, so `git status` stays clean.
        """
        spec_path = self.write_spec("mixedplat", SPEC_MIXED_PLATFORM_PRODUCTS)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.mixedplat@v1", source = "{spec_path}" }},
}}
""",
        )
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        scripts = sorted(p for p in bin_dir.iterdir() if p.is_file())
        names = [p.name for p in scripts]
        for expected in ("envy", "envy.bat", "allplat", "allplat.exe", "win_only.exe"):
            self.assertIn(expected, names)

        for path in scripts:
            self.assertTargetNewlines(path)

        # Byte-stable across runs: a writer that compares LF content against the CRLF on
        # disk churns the file every deploy and never reports it unchanged.
        before = {p.name: p.read_bytes() for p in scripts}
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        after = {p.name: p.read_bytes() for p in bin_dir.iterdir() if p.is_file()}
        self.assertEqual(before, after)

    def test_cleanup_does_not_remove_other_platform_products(self):
        """Deploying twice doesn't delete platform-constrained products from prior deploy."""
        spec_path = self.write_spec("mixedplat", SPEC_MIXED_PLATFORM_PRODUCTS)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.mixedplat@v1", source = "{spec_path}" }},
}}
""",
        )
        # Deploy once
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue((bin_dir / "posix_only").exists())
        self.assertTrue((bin_dir / "win_only.exe").exists())

        # Deploy again — cleanup should NOT remove the other-platform scripts
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        self.assertTrue(
            (bin_dir / "posix_only").exists(),
            "posix_only removed by second deploy cleanup",
        )
        self.assertFalse(
            (bin_dir / "posix_only.exe").exists(),
            "posix_only.exe should never exist",
        )
        self.assertTrue(
            (bin_dir / "win_only.exe").exists(),
            "win_only.exe removed by second deploy cleanup",
        )
        self.assertFalse(
            (bin_dir / "win_only").exists(),
            "win_only posix script should never exist",
        )

    def test_product_platform_intersects_with_package_platform(self):
        """Per-product platforms intersect with package-level platforms constraint."""
        # Package constrained to windows, but product says darwin+linux → no scripts
        spec_path = self.write_spec("mixedplat", SPEC_MIXED_PLATFORM_PRODUCTS)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.mixedplat@v1", source = "{spec_path}",
       platforms = {{ "windows" }} }},
}}
""",
        )
        result = self._run_sync_only(manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # posix_only: package=windows ∩ product={darwin,linux} = nothing
        self.assertFalse(
            (bin_dir / "posix_only").exists(),
            "posix_only should not exist (disjoint platforms)",
        )
        self.assertFalse(
            (bin_dir / "posix_only.exe").exists(),
            "posix_only.exe should not exist (disjoint platforms)",
        )
        # win_only: package=windows ∩ product=windows = windows
        self.assertTrue(
            (bin_dir / "win_only.exe").exists(),
            "win_only.exe should exist (intersection = windows)",
        )
        # allplat: package=windows ∩ product=all = windows
        self.assertTrue(
            (bin_dir / "allplat.exe").exists(),
            "allplat.exe should exist (inherits package constraint)",
        )
        self.assertFalse(
            (bin_dir / "allplat").exists(),
            "allplat posix should not exist (package constrained to windows)",
        )


# =========================================================================
# Entries that differ by platform: each platform resolves its own graph
# =========================================================================

HOST = _host_platform()
FOREIGN = _non_host_platform()


class TestPerPlatformEntries(PlatformFilterBase):
    """One package, product or SETUP pair declared differently per platform."""

    def spec(self, name: str, body: str) -> None:
        (self.test_dir / f"{name}.lua").write_text(
            f'IDENTITY = "local.{name}@v1"\n{body}', encoding="utf-8"
        )

    def cached(self, name: str, extra: str = "", body: str = 'f:write("x")') -> None:
        """A cache-managed local.<name>@v1 whose INSTALL writes pkg/payload."""
        self.spec(
            name,
            f"{extra}\nFETCH = function() end\n"
            "INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)\n"
            '  local f = io.open(install_dir .. "payload", "w")\n'
            f"  {body}\n  f:close()\nend\n",
        )

    @staticmethod
    def pairs(*names: str) -> str:
        """SETUP pairs that each drop <name>.done in the project."""
        return (
            "SETUP = {\n"
            + "".join(
                f"  {n} = {{ CHECK = function() return false end,\n"
                "    INSTALL = function()\n"
                f'      io.open(envy.PROJECT_ROOT .. "/{n}.done", "w"):close() end }},\n'
                for n in names
            )
            + "}\n"
        )

    @staticmethod
    def entry(name: str, more: str = "", platforms: str = "") -> str:
        where = f', platforms = {{ "{platforms}" }}' if platforms else ""
        more = f", {more}" if more else ""
        return f'{{ spec = "local.{name}@v1", source = "{name}.lua"{more}{where} }}'

    def manifest(self, *entries: str, before: str = "", platforms: str = "all") -> Path:
        m = self.create_manifest(
            f"{before}\nPACKAGES = {{\n  " + ",\n  ".join(entries) + "\n}\n"
        )
        test_config.set_manifest_platforms(m, platforms)
        return m

    def ok(self, manifest: Path, *cmd: str):
        r = self.run_cmd(cmd[0], manifest, list(cmd[1:]))
        self.assertEqual(0, r.returncode, f"{cmd}: {r.stderr}")
        return r

    def done(self) -> list[str]:
        return sorted(p.stem for p in self.test_dir.glob("*.done"))

    def scripts(self) -> list[str]:
        names = {p.name for p in (self.test_dir / "envy-bin").iterdir()}
        return sorted(names - {"envy", "envy.bat"})

    def payload(self, r) -> str:
        return (Path(r.stdout.strip()) / "payload").read_text(encoding="utf-8")

    # -- envy package -------------------------------------------------------

    def test_package_prints_the_path_install_built(self):
        """Another OS's provider satisfies none of this host's weak references."""
        python = 'PRODUCTS = { python = { value = "payload", script = false } }'
        self.cached("fb", python, 'f:write("fb")')
        self.cached("other", python, 'f:write("other")')
        self.cached(
            "app",
            'DEPENDENCIES = { { product = "python", needed_by = "fetch",\n'
            '  weak = { spec = "local.fb@v1", source = "fb.lua" } } }',
            'local g = io.open(envy.product("python")); f:write(g:read("a")); g:close()',
        )
        m = self.manifest(self.entry("app"), self.entry("other", platforms=FOREIGN))
        self.ok(m, "install", "local.app")
        self.assertEqual("fb", self.payload(self.ok(m, "package", "local.app")))
        self.assertFalse((self.cache_root / "packages" / "local.other@v1").exists())

    def test_package_runs_no_setup_pair_another_platform_selects(self):
        self.cached("x", self.pairs("there"))
        self.spec(
            "w",
            'DEPENDENCIES = { { spec = "local.x@v1", source = "x.lua",'
            ' setup = { "there" } } }\nUSER_MANAGED = true\n' + self.pairs("m"),
        )
        m = self.manifest(self.entry("x"), self.entry("w", platforms=FOREIGN))
        self.ok(m, "package", "local.x")
        self.assertEqual([], self.done())

    # -- SETUP --------------------------------------------------------------

    def test_per_platform_setup_selection_installs(self):
        self.spec("x", "USER_MANAGED = true\n" + self.pairs("here", "there"))
        m = self.manifest(
            self.entry("x", 'setup = { "here" }', HOST),
            self.entry("x", 'setup = { "there" }', FOREIGN),
        )
        self.ok(m, "install")
        self.assertEqual(["here"], self.done())
        self.ok(m, "install", "--sync-only")

    def test_a_foreign_packages_dependency_may_select_a_pair(self):
        self.cached("x", self.pairs("there"))
        self.spec(
            "w",
            'DEPENDENCIES = { { spec = "local.x@v1", source = "x.lua",'
            ' setup = { "there" } } }\nUSER_MANAGED = true\n' + self.pairs("m"),
        )
        m = self.manifest(self.entry("x"), self.entry("w", platforms=FOREIGN))
        self.ok(m, "install")
        self.assertEqual([], self.done())

    # -- references across the platform line --------------------------------

    def test_a_foreign_package_may_reference_an_unconstrained_one(self):
        self.cached("x")
        self.cached("w", 'DEPENDENCIES = { { spec = "local.x" } }')
        m = self.manifest(self.entry("x"), self.entry("w", platforms=FOREIGN))
        self.ok(m, "install")

    def test_a_host_branch_may_reference_a_host_only_package(self):
        """Specs load as this host even for another platform's graph, whose roots lack
        what this host's branch names."""
        self.cached("brew")
        self.cached(
            "x",
            f'if envy.PLATFORM == "{HOST}" then\n'
            '  DEPENDENCIES = { { spec = "local.brew" } }\nend\n'
            'PRODUCTS = { xt = "payload" }',
        )
        self.cached("w", 'PRODUCTS = { wt = "payload" }')
        m = self.manifest(
            self.entry("brew", platforms=HOST),
            self.entry("x"),
            self.entry("w", platforms=FOREIGN),
        )
        self.ok(m, "install")
        self.assertLessEqual({"xt", "xt.exe"}, set(self.scripts()))

    def installs_here(self, m: Path, *scripts: str) -> None:
        """What goes wrong in another platform's graph, a guess, fails no command here."""
        for cmd in (["install"], ["install", "--sync-only"], ["product"]):
            self.ok(m, *cmd)
            self.assertLessEqual(set(scripts), set(self.scripts()), cmd)

    def branch(self, here: str, there: str) -> str:
        """A DEPENDENCIES entry picked by the platform the spec loads on."""
        return f'DEPENDENCIES = {{ envy.PLATFORM == "{HOST}" and {here} or {there} }}'

    def test_a_host_branch_may_be_ambiguous_elsewhere(self):
        for name in ("here", "there", "elsewhere"):
            (self.test_dir / f"{name}.lua").write_text(
                f'IDENTITY = "{name}.py@v1"\nFETCH = function() end\n'
                "INSTALL = function() end\n"
            )
        py = lambda ns, on: (
            f'{{ spec = "{ns}.py@v1", source = "{ns}.lua", platforms = {{ "{on}" }} }}'
        )
        self.cached("app", self.branch('{ spec = "py" }', '{ spec = "there.py" }')
                    + '\nPRODUCTS = { at = "payload" }')
        self.cached("w", 'PRODUCTS = { wt = "payload" }')
        m = self.manifest(
            self.entry("app"), py("here", HOST), py("there", FOREIGN),
            py("elsewhere", FOREIGN), self.entry("w", platforms=FOREIGN),
        )
        self.installs_here(m, "at", "wt.exe" if FOREIGN == "windows" else "wt")
        stale = self.test_dir / "envy-bin" / "at"
        (self.test_dir / "envy-bin" / "gone").write_bytes(stale.read_bytes())
        self.ok(m, "install")
        self.assertNotIn("gone", self.scripts())  # nothing was lost, so it still prunes

    def test_a_host_branch_may_select_what_only_this_hosts_package_has(self):
        self.cached("here", self.pairs("brew") + 'PRODUCTS = { python = "payload" }')
        self.cached("there", 'PRODUCTS = { python = "payload" }')
        entries = (
            self.entry("app"),
            self.entry("here", platforms=HOST),
            self.entry("there", platforms=FOREIGN),
        )
        for here in (
            '{ product = "python", setup = { "brew" } }',
            '{ spec = "local.here@v1", product = "python" }',
        ):
            with self.subTest(here=here):
                self.cached("app", self.branch(here, '{ product = "python" }'))
                self.installs_here(self.manifest(*entries), "python", "python.exe")

    def test_another_platforms_broken_spec_fails_no_command_here(self):
        """Its provider is this host's alone, so the other graph asks for the fallback; and
        a spec may refuse to load anywhere but home."""
        self.cached("lib")
        self.cached("app", 'DEPENDENCIES = { { spec = "local.lib@v1", weak ='
                           ' { spec = "local.lib@v1", source = "missing.lua" } } }')
        self.cached("w", 'PRODUCTS = { wt = "payload" }')
        w = self.entry("w", platforms=FOREIGN)
        self.ok(self.manifest(self.entry("app"), self.entry("lib"), w), "install")
        want = self.scripts()
        m = self.manifest(self.entry("app"), self.entry("lib", platforms=HOST), w)
        self.installs_here(m, *want)

        self.cached("w", f'assert(envy.PLATFORM == "{FOREIGN}", "not here")')
        r = self.ok(self.manifest(self.entry("lib"), w), "install")
        self.assertIn(FOREIGN, r.stderr)  # what could not be stamped is said
        self.assertLessEqual({n for n in want if n.startswith("wt")}, set(self.scripts()))

    def test_another_platforms_server_is_asked_once(self):
        """This host's zz is local. The other platforms' fallback comes from a server that,
        while it is down, may not keep commands here waiting."""
        self.cached("zz")
        spec = (self.test_dir / "zz.lua").read_bytes() + b'\nPRODUCTS = { zt = "payload" }\n'
        asked, status = [], 503

        class Server(BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802 -- http.server's name
                asked.append(self.path)
                self.send_response(status)
                self.send_header("Content-Length", str(len(spec)))
                self.end_headers()
                self.wfile.write(spec)

            def log_message(self, *_args):
                return

        url = self.serve_handler(Server) + "/zz.lua"
        self.cached("app", 'DEPENDENCIES = { { spec = "local.zz@v1", weak = {'
                           f' spec = "local.zz@v1", source = "{url}" }} }} }}')
        self.cached("w")
        m = self.manifest(self.entry("app"), self.entry("zz", platforms=HOST),
                          self.entry("w", platforms=FOREIGN))  # two graphs without a zz
        env = {**test_config.get_test_env(),
               "ENVY_FETCH_ATTEMPTS": "3", "ENVY_FETCH_RETRY_BASE_MS": "1"}
        for cmd in (["install"], ["install", "--sync-only"], ["product"]):
            asked.clear()
            run = self.run_envy(*cmd, "--manifest", m, env=env)
            self.assertEqual(0, run.returncode, run.stderr)
            self.assertIn("may be incomplete here", run.stderr)
            self.assertEqual(["/zz.lua"], asked, cmd)
        status = 200
        self.assertEqual(0, self.run_envy("install", "--manifest", m, env=env).returncode)
        self.assertIn("zt", self.scripts())

    def test_another_platforms_graph_leaves_out_this_hosts_bootstrap(self):
        """DEFAULT_SHELL and PACKAGE_DEPOTS are evaluated here, for this host's tools."""
        for ns, on in (("here", HOST), ("there", FOREIGN)):
            (self.test_dir / f"{ns}.lua").write_text(
                f'IDENTITY = "{ns}.sh@v1"\nFETCH = function() end\n'
                "INSTALL = function() end\n"
            )
        sh = lambda ns, on: (
            f'{{ spec = "{ns}.sh@v1", source = "{ns}.lua", platforms = {{ "{on}" }} }}'
        )
        self.cached("app", 'DEPENDENCIES = { { spec = "sh" } }\n'
                           'PRODUCTS = { at = "payload" }')
        pick = f'envy.PLATFORM == "{HOST}" and {{ "here.sh" }} or {{ "there.sh" }}'
        for before in (
            f"DEFAULT_SHELL = {{ DEPENDS = {pick}, SHELL = function()"
            " return envy.PLATFORM == 'windows' and ENVY_SHELL.POWERSHELL"
            " or ENVY_SHELL.BASH end }",
            f"PACKAGE_DEPOTS = {{ {{ DEPENDS = {pick}, FETCH = function() return '' end }} }}",
        ):
            with self.subTest(before=before.split()[0]):
                m = self.manifest(self.entry("app"), sh("here", HOST), sh("there", FOREIGN),
                                  before=before)
                self.installs_here(m, "at")

    # -- products -----------------------------------------------------------

    def test_a_command_is_checked_against_its_own_platforms_products(self):
        """`python` is a path here and a command there, where `lint` never runs."""
        self.cached("here", 'PRODUCTS = { python = "payload" }')
        self.cached("there", 'PRODUCTS = { python = { command = { "py", "-3" } } }')
        lint = '{ run = { "echo", "x={{python}}" }%s }'
        entries = (
            self.entry("here", platforms=HOST), self.entry("there", platforms=FOREIGN)
        )
        only_here = lint % f', platforms = {{ "{HOST}" }}'
        self.ok(self.manifest(*entries, before=f"COMMANDS = {{ lint = {only_here} }}"),
                "install")
        r = self.run_cmd(
            "install", self.manifest(*entries, before=f"COMMANDS = {{ lint = {lint % ''} }}"))
        self.assertNotEqual(0, r.returncode)
        self.assertIn("embeds command product 'python'", r.stderr)

    def test_disjoint_entries_may_provide_one_product(self):
        for name in ("here", "there"):
            self.cached(name, 'PRODUCTS = { python = "payload" }', f'f:write("{name}")')
        m = self.manifest(
            self.entry("here", platforms=HOST), self.entry("there", platforms=FOREIGN)
        )
        want = ["python", "python.exe"]
        for cmd in (["install"], ["install", "--sync-only"], ["install"]):
            self.ok(m, *cmd)
            self.assertEqual(want, self.scripts(), cmd)
        self.assertIn("local.here@v1", self.ok(m, "product").stderr)
        listed = json.loads(self.ok(m, "product", "--json").stdout)
        self.assertIn("local.here@v1", listed["python"])
        self.assertEqual("here", self.payload(self.ok(m, "package", "local.here")))

    def test_disjoint_product_platforms_may_share_a_name(self):
        """The platforms sit on the products, not the entries: both packages install."""
        for name, on in (("here", HOST), ("there", FOREIGN)):
            self.cached(
                name,
                f'PRODUCTS = {{ python = {{ value = "payload", platforms = {{ "{on}" }} }} }}',
            )
        m = self.manifest(self.entry("here"), self.entry("there"))
        self.ok(m, "install")
        self.assertEqual(["python", "python.exe"], self.scripts())
        listed = json.loads(self.ok(m, "product", "--json").stdout)
        self.assertIn("local.here@v1", listed["python"])
        self.assertIn("local.here@v1", self.ok(m, "product", "python").stdout)

    def test_two_providers_on_one_platform_still_collide(self):
        for name in ("a", "b"):
            self.cached(name, 'PRODUCTS = { python = "payload" }')
        m = self.manifest(self.entry("a"), self.entry("b", platforms=HOST))
        r = self.run_cmd("install", m)
        self.assertNotEqual(0, r.returncode)
        self.assertIn("Product 'python' provided by multiple specs", r.stderr)

    def test_a_split_entry_stamps_what_one_entry_does(self):
        self.cached("t", 'PRODUCTS = { tt = "payload" }')
        here = self.entry("t", platforms=HOST)
        there = self.entry("t", platforms=FOREIGN)
        self.ok(self.manifest(self.entry("t")), "install")
        want = self.scripts()
        self.assertEqual(["tt", "tt.exe"], want)
        for entries in ((here, there), (there, here)):
            m = self.manifest(*entries)
            for cmd in (["install"], ["install", "--sync-only"]):
                self.ok(m, *cmd)
                self.assertEqual(want, self.scripts(), (entries, cmd))

    # -- queries ------------------------------------------------------------

    def test_queries_name_the_host_entry(self):
        self.cached("x", "EXPORTABLE = true", "f:write(tostring(options.v))")
        out = self.test_dir / "out"
        for opts in (("", ""), ('options = { v = "h" }', 'options = { v = "f" }')):
            here = self.entry("x", ", ".join(filter(None, [opts[0], "vendor = true"])), HOST)
            there = self.entry(
                "x", ", ".join(filter(None, [opts[1], "vendor = true"])), FOREIGN
            )
            for entries in ((here, there), (there, here)):
                m = self.manifest(*entries, before='VENDOR_ROOT = "vend"')
                with self.subTest(entries=entries):
                    self.ok(m, "install", "local.x")
                    self.ok(m, "vendor", "local.x")
                    self.ok(m, "export", "local.x", "-o", str(out))
                    got = self.payload(self.ok(m, "package", "local.x"))
                    self.assertEqual("h" if opts[0] else "nil", got)

    def test_shell_depends_names_the_host_entry(self):
        self.cached("x")
        self.cached("y")
        m = self.manifest(
            self.entry("x", platforms=FOREIGN),
            self.entry("x", platforms=HOST),
            self.entry("y"),
            before='DEFAULT_SHELL = { DEPENDS = { "local.x@v1" },\n'
            "  SHELL = function() return envy.PLATFORM == 'windows' and"
            " ENVY_SHELL.POWERSHELL or ENVY_SHELL.BASH end }",
        )
        self.ok(m, "install")

    def test_a_command_installs_the_host_entry(self):
        """Listed after another platform's entry, the host's was skipped without a word."""
        self.spec("x", "USER_MANAGED = true\n" + self.pairs("here"))
        m = self.manifest(
            self.entry("x", platforms=FOREIGN),
            self.entry("x", 'setup = { "here" }', HOST),
            before='COMMANDS = { go = { run = { "git", "--version" },'
            ' install = { "local.x" } } }',
        )
        self.run_cmd("bin", m, ["go"])
        self.assertEqual(["here"], self.done())

    def test_a_command_may_install_per_platform_options(self):
        self.spec("x", "USER_MANAGED = true\n" + self.pairs("here"))
        m = self.manifest(
            self.entry("x", 'options = { v = "f" }', FOREIGN),
            self.entry("x", 'options = { v = "h" }, setup = { "here" }', HOST),
            before='COMMANDS = { go = { run = { "git", "--version" },'
            ' install = { "local.x" } } }',
        )
        r = self.run_cmd("bin", m, ["go"])
        self.assertEqual(["here"], self.done(), r.stderr)

    def test_export_refuses_an_ambiguous_query(self):
        self.cached("x", "EXPORTABLE = true")
        m = self.manifest(
            self.entry("x", 'options = { v = "1" }'), self.entry("x", 'options = { v = "2" }')
        )
        out = self.test_dir / "out"
        r = self.run_cmd("export", m, ["local.x", "-o", str(out)])
        self.assertNotEqual(0, r.returncode)
        self.assertIn("is ambiguous", r.stderr)
        self.assertEqual([], list(out.glob("*")) if out.exists() else [])

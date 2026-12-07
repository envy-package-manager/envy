"""Functional tests for 'envy install': packages, the bin dir it stamps, and --sync-only.

Covers whole-manifest and query runs, product and launcher scripts per '@envy platforms',
error handling, and transitive dependencies.
"""

import hashlib
import io
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from pathlib import Path
from typing import Optional, List

from . import test_config
from .env import EnvyRun, EnvyTestCase
from .test_config import make_manifest
from .trace_parser import TraceParser

# This host's '@envy platforms' flavor and the other one: a host may only stamp its own.
HOST = test_config.HOST_PLATFORMS
OTHER = "posix" if HOST == "windows" else "windows"


def scripts(flavor: str, *stems: str) -> list[str]:
    """`stems` as `flavor`'s file names: 'tool', or 'tool.bat' for windows."""
    return [s + ".bat" if flavor == "windows" else s for s in stems]


# Test archive contents
TEST_ARCHIVE_FILES = {
    "root/file1.txt": "Test file content\n",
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


# =============================================================================
# Shared specs (used by multiple test classes)
# =============================================================================

# Simple user-managed package: no dependencies, check always false
SPEC_SIMPLE = """IDENTITY = "local.simple@v1"
DEPENDENCIES = {{}}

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

# Cache-managed dependency with archive fetch and build phase
SPEC_BUILD_DEP = """IDENTITY = "local.build_dependency@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{strip = 1}}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.run([[echo 'dependency_data' > dependency.txt
      mkdir -p bin
      echo 'binary' > bin/app]])
end
"""

# Diamond D: base of diamond dependency graph
SPEC_DIAMOND_D = """IDENTITY = "local.diamond_d@v1"
DEPENDENCIES = {{}}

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

# Diamond C: depends on D, right side of diamond
SPEC_DIAMOND_C = """IDENTITY = "local.diamond_c@v1"
DEPENDENCIES = {{
  {{ spec = "local.diamond_d@v1", source = "diamond_d.lua" }}
}}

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

# Product provider: cached package exposing 'tool' product at bin/tool
SPEC_PRODUCT_PROVIDER = """IDENTITY = "local.product_provider@v1"
PRODUCTS = {{ tool = "bin/tool" }}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""

# Product provider with mixed script/noscript products
SPEC_MIXED_PRODUCTS = """IDENTITY = "local.mixed_products@v1"
PRODUCTS = {{
  tool = "bin/tool",
  library = {{ value = "lib/libfoo.so", script = false }},
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""

# Product provider with spec-level PLATFORMS constraint (linux only)
SPEC_PRODUCT_LINUX_ONLY = """IDENTITY = "local.linux_tool@v1"
PLATFORMS = {{ "linux" }}
PRODUCTS = {{ aptutil = "bin/aptutil" }}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""

# Product provider with spec-level PLATFORMS constraint (darwin only)
SPEC_PRODUCT_DARWIN_ONLY = """IDENTITY = "local.darwin_tool@v1"
PLATFORMS = {{ "darwin" }}
PRODUCTS = {{ brewtool = "bin/brewtool" }}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""

# Product provider with no PLATFORMS (all platforms)
SPEC_PRODUCT_ALL_PLATFORMS = """IDENTITY = "local.cross_tool@v1"
PRODUCTS = {{ cross = "bin/cross" }}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
"""


class TestInstallCommand(EnvyTestCase):
    """Tests for 'envy install' command."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.specs_dir = self.make_temp_dir("specs_dir")

        # Create test archive and get its hash
        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

    def write_spec(self, name: str, content: str) -> str:
        """Write spec to temp dir with placeholder substitution, return Lua path."""
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
        )
        path = self.specs_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        """Create manifest file with given content."""
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def run_install(
        self,
        queries: Optional[List[str]] = None,
        manifest: Optional[Path] = None,
    ):
        """Run 'envy install' command and return result."""
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install"]
        if queries:
            cmd.extend(queries)
        if manifest:
            cmd.extend(["--manifest", str(manifest)])

        result = test_config.run(
            cmd,
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        return result

    def test_install_installs_packages(self):
        """Install installs entire manifest."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)
        build_dep_path = self.write_spec("build_dep", SPEC_BUILD_DEP)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.build_dependency@v1", source = "{build_dep_path}" }},
    {{ spec = "local.simple@v1", source = "{simple_path}", setup = {{ "main" }} }},
}}
""")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        build_dep_cache = self.cache_root / "packages" / "local.build_dependency@v1"
        simple_cache = self.cache_root / "packages" / "local.simple@v1"
        self.assertTrue(build_dep_cache.exists())
        self.assertTrue(simple_cache.exists())

    def test_install_single_query(self):
        """Install with single query installs only that package."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)
        build_dep_path = self.write_spec("build_dep", SPEC_BUILD_DEP)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.build_dependency@v1", source = "{build_dep_path}" }},
    {{ spec = "local.simple@v1", source = "{simple_path}", setup = {{ "main" }} }},
}}
""")

        result = self.run_install(queries=["local.simple@v1"], manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        simple_cache = self.cache_root / "packages" / "local.simple@v1"
        build_dep_cache = self.cache_root / "packages" / "local.build_dependency@v1"
        self.assertTrue(simple_cache.exists())
        self.assertFalse(build_dep_cache.exists())

    def test_install_multiple_queries(self):
        """Install with multiple queries installs all specified."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)
        build_dep_path = self.write_spec("build_dep", SPEC_BUILD_DEP)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.build_dependency@v1", source = "{build_dep_path}" }},
    {{ spec = "local.simple@v1", source = "{simple_path}", setup = {{ "main" }} }},
}}
""")

        result = self.run_install(
            queries=["local.simple@v1", "local.build_dependency@v1"],
            manifest=manifest,
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        simple_cache = self.cache_root / "packages" / "local.simple@v1"
        build_dep_cache = self.cache_root / "packages" / "local.build_dependency@v1"
        self.assertTrue(simple_cache.exists())
        self.assertTrue(build_dep_cache.exists())

    def test_install_query_not_in_manifest_errors(self):
        """Install with a query not in the manifest returns error."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        result = self.run_install(queries=["local.missing@v1"], manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("not found in manifest", result.stderr.lower())
        self.assertIn("local.missing@v1", result.stderr)

    def test_install_partial_missing_queries_errors(self):
        """Install with some valid and some invalid queries returns error."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        result = self.run_install(
            queries=["local.simple@v1", "local.missing@v1"], manifest=manifest
        )

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("not found in manifest", result.stderr.lower())

        simple_cache = self.cache_root / "packages" / "local.simple@v1"
        self.assertFalse(simple_cache.exists(), "Nothing should be installed on error")

    def test_install_second_run_is_noop(self):
        """Second install run is a no-op (cache hits)."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}", setup = {{ "main" }} }},
}}
""")

        # First install - cache miss
        trace_file1 = self.cache_root / "trace1.jsonl"
        cmd1 = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            f"--trace=file:{trace_file1}",
            "install",
            "local.simple@v1",
            "--manifest",
            str(manifest),
        ]
        result1 = test_config.run(
            cmd1, cwd=self.project_root, capture_output=True, text=True
        )
        self.assertEqual(result1.returncode, 0, f"stderr: {result1.stderr}")

        parser1 = TraceParser(trace_file1)
        cache_misses1 = parser1.filter_by_event("cache_miss")
        self.assertGreater(len(cache_misses1), 0, "Expected cache misses on first run")

        # Second install - should be cache hits
        trace_file2 = self.cache_root / "trace2.jsonl"
        cmd2 = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            f"--trace=file:{trace_file2}",
            "install",
            "local.simple@v1",
            "--manifest",
            str(manifest),
        ]
        result2 = test_config.run(
            cmd2, cwd=self.project_root, capture_output=True, text=True
        )
        self.assertEqual(result2.returncode, 0, f"stderr: {result2.stderr}")

        parser2 = TraceParser(trace_file2)
        completes2 = parser2.filter_by_event("phase_complete")
        self.assertGreater(
            len(completes2), 0, "Expected phase completions on second run"
        )

    def test_install_no_stdout_output(self):
        """Install command produces no stdout output."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertEqual(result.stdout, "", "Expected no stdout output from install")

    def test_install_respects_cache_root(self):
        """Install respects --cache-root flag."""
        custom_cache = self.make_temp_dir("custom_cache")
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}", setup = {{ "main" }} }},
}}
""")

        cmd = [
            str(self.envy),
            "--cache-root",
            str(custom_cache),
            "install",
            "--manifest",
            str(manifest),
        ]
        result = test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        simple_cache = custom_cache / "packages" / "local.simple@v1"
        self.assertTrue(simple_cache.exists())

    def test_install_empty_manifest(self):
        """Install with empty manifest succeeds silently."""
        manifest = self.create_manifest("PACKAGES = {}")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_install_transitive_dependencies(self):
        """Install installs transitive dependencies."""
        self.write_spec("diamond_d", SPEC_DIAMOND_D)
        diamond_c_path = self.write_spec("diamond_c", SPEC_DIAMOND_C)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.diamond_c@v1", source = "{diamond_c_path}" }},
}}
""")

        result = self.run_install(queries=["local.diamond_c@v1"], manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")


class TestInstallProductScripts(EnvyTestCase):
    """Tests for product script deployment via 'envy install'."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.specs_dir = self.make_temp_dir("specs_dir")

        # Create test archive and get its hash
        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

    def write_spec(self, name: str, content: str) -> str:
        """Write spec to temp dir with placeholder substitution, return Lua path."""
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
        )
        path = self.specs_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return path.as_posix()

    def create_manifest(self, content: str, deploy: bool = True) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(
            make_manifest(content, deploy=deploy), encoding="utf-8"
        )
        return manifest_path

    def run_install(
        self,
        manifest: Path,
        strict: bool = False,
        platforms: Optional[str] = None,
    ):
        if platforms:
            test_config.set_manifest_platforms(manifest, platforms)
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install"]
        if strict:
            cmd.append("--strict")
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def run_sync_only(self, manifest: Path, platforms: Optional[str] = None):
        if platforms:
            test_config.set_manifest_platforms(manifest, platforms)
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install", "--sync-only"]
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def test_install_creates_product_scripts(self):
        """Default install creates product scripts in bin directory."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue(bin_dir.exists())

        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name
        self.assertTrue(script_path.exists())

        content = script_path.read_text()
        self.assertIn("envy-managed", content)
        self.assertIn("product", content)

    def test_install_product_scripts_use_their_target_newlines(self):
        """A deployed product script's newlines follow its target, not the host."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        self.assertTargetNewlines(bin_dir / script_name)

    def test_install_platform_all_scripts_use_their_target_newlines(self):
        """Every deployed script agrees: `.bat` is CRLF, POSIX shims are LF.

        The bootstrap writer and the product-shim writer used to disagree, so a project
        whose `.gitattributes` says `*.bat eol=crlf` got its shims rewritten LF on the
        next Windows run -- invisibly, because worktree LF against index LF is a no-op
        through git's clean filter.
        """
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        for name in ("tool", "tool.bat", "envy", "envy.bat"):
            path = bin_dir / name
            self.assertTrue(path.exists(), f"{name} missing")
            self.assertTargetNewlines(path)

    def test_install_renormalizes_an_envy_managed_script_both_directions(self):
        """Install restamps a mis-terminated envy-managed script, whichever way it is wrong.

        The LF-to-CRLF direction is the reported bug: a `.gitattributes eol=crlf` checkout
        landed CRLF shims and the next envy run wrote them back as LF.
        """
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        (bin_dir / "tool").write_bytes(b"# envy-managed OLD\r\nold content\r\n")
        (bin_dir / "tool.bat").write_bytes(b"rem envy-managed OLD\nold content\n")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        for name in ("tool", "tool.bat"):
            path = bin_dir / name
            self.assertTargetNewlines(path)
            self.assertIn(b"envy-managed", path.read_bytes())
            self.assertNotIn(b"old content", path.read_bytes())

    def test_install_updates_envy_managed_scripts(self):
        """Install updates existing envy-managed scripts."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name
        script_path.write_text("# envy-managed OLD_VERSION\nold content\n")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        content = script_path.read_text()
        self.assertNotIn("OLD_VERSION", content)
        self.assertIn("envy-managed", content)

    def test_install_skips_non_envy_file_conflict(self):
        """Install silently skips user-owned (non-envy-managed) product scripts."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name
        user_content = "#!/bin/bash\necho 'user script'\n"
        script_path.write_text(user_content)

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertEqual(script_path.read_text(), user_content)

    def test_install_strict_errors_on_non_envy_file_conflict(self):
        """Install --strict errors if non-envy-managed file conflicts with product name."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name
        script_path.write_text("#!/bin/bash\necho 'user script'\n")

        result = self.run_install(manifest=manifest, strict=True)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("not envy-managed", result.stderr.lower())

    def test_install_removes_obsolete_scripts(self):
        """Install removes obsolete envy-managed scripts."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        obsolete_name = "old_tool.bat" if sys.platform == "win32" else "old_tool"
        obsolete_path = bin_dir / obsolete_name
        obsolete_path.write_text("# envy-managed v1.0.0\nold content\n")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertFalse(obsolete_path.exists())

    def test_install_preserves_envy_executable_content_when_unchanged(self):
        """Install does not rewrite bootstrap script when content matches."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        # Run install once to create bootstrap
        result1 = self.run_install(manifest=manifest)
        self.assertEqual(result1.returncode, 0, f"stderr: {result1.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        envy_name = "envy.bat" if sys.platform == "win32" else "envy"
        envy_path = bin_dir / envy_name
        self.assertTrue(envy_path.exists())

        # Set mtime to a known past date to reliably detect rewrites
        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(envy_path, (jan_1_2000, jan_1_2000))

        # Run install again
        result2 = self.run_install(manifest=manifest)
        self.assertEqual(result2.returncode, 0, f"stderr: {result2.stderr}")

        # Bootstrap should not be rewritten (mtime unchanged)
        mtime_after = envy_path.stat().st_mtime
        self.assertEqual(
            mtime_after, jan_1_2000, "Bootstrap should not be rewritten when unchanged"
        )

    def test_sync_only_stamps_after_an_install_that_did_not(self):
        """--sync-only writes the scripts a deploy-off install left out, installing nothing."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""",
            deploy=False,
        )
        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        bin_dir = self.test_dir / "envy-bin"
        self.assertFalse(bin_dir.exists())

        manifest.write_text(
            manifest.read_text().replace("PACKAGES", '-- @envy deploy "true"\nPACKAGES', 1)
        )
        result = self.run_sync_only(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        self.assertTrue((bin_dir / script_name).exists())

    def test_install_timestamp_preserved_when_content_unchanged(self):
        """Install preserves file timestamps when content is unchanged."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result1 = self.run_install(manifest=manifest)
        self.assertEqual(result1.returncode, 0, f"stderr: {result1.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name

        # Set mtime to a known past date to reliably detect rewrites
        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(script_path, (jan_1_2000, jan_1_2000))

        result2 = self.run_install(manifest=manifest)
        self.assertEqual(result2.returncode, 0, f"stderr: {result2.stderr}")

        mtime_after = script_path.stat().st_mtime
        self.assertEqual(mtime_after, jan_1_2000, "File timestamp should be unchanged")

    def test_install_stamp_uses_schema_version_marker(self):
        """Stamped scripts carry `envy-managed schema "N"`, not a release version string."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        content = (bin_dir / script_name).read_text()
        self.assertIn("envy-managed schema \"", content)

    def _write_legacy_stamped_script(self, script_path):
        """Plant a script in the pre-change `# envy-managed <release-version>` format."""
        if sys.platform == "win32":
            legacy = "@echo off\r\nrem envy-managed 1.2.3\r\necho legacy\r\n"
        else:
            legacy = "#!/usr/bin/env bash\n# envy-managed 1.2.3\necho legacy\n"
        script_path.write_text(legacy)

    def test_install_rewrites_legacy_release_version_stamp(self):
        """Pre-existing scripts in the old release-version stamp format get migrated."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name

        self._write_legacy_stamped_script(script_path)

        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(script_path, (jan_1_2000, jan_1_2000))

        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        mtime_after = script_path.stat().st_mtime
        self.assertNotEqual(
            mtime_after, jan_1_2000,
            "Legacy-format script should have been rewritten, but timestamp is unchanged",
        )

        new_content = script_path.read_text()
        self.assertIn("envy-managed schema \"", new_content)
        self.assertNotIn("1.2.3", new_content)
        self.assertNotIn("legacy", new_content)

    def test_install_strict_accepts_legacy_envy_managed_stamp(self):
        """Strict mode must treat legacy `# envy-managed <release-version>` as envy-owned, not as a user-owned conflict, and migrate it."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name

        self._write_legacy_stamped_script(script_path)

        result = self.run_install(manifest=manifest, strict=True)

        self.assertEqual(
            result.returncode, 0,
            f"Strict install rejected a legacy envy-managed stamp as a conflict; stderr: {result.stderr}",
        )
        self.assertNotIn("not envy-managed", result.stderr.lower())

        migrated = script_path.read_text()
        self.assertIn("envy-managed schema \"", migrated)
        self.assertNotIn("1.2.3", migrated)
        self.assertNotIn("legacy", migrated)

    def test_install_legacy_migration_settles_into_idempotence(self):
        """After a legacy-stamp script is migrated, the next install is a no-op (mtime unchanged)."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name

        self._write_legacy_stamped_script(script_path)

        result1 = self.run_install(manifest=manifest)
        self.assertEqual(result1.returncode, 0, f"stderr: {result1.stderr}")
        migrated = script_path.read_text()
        self.assertIn("envy-managed schema \"", migrated)

        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(script_path, (jan_1_2000, jan_1_2000))

        result2 = self.run_install(manifest=manifest)
        self.assertEqual(result2.returncode, 0, f"stderr: {result2.stderr}")

        mtime_after = script_path.stat().st_mtime
        self.assertEqual(
            mtime_after, jan_1_2000,
            "Post-migration install should be a no-op, but the script was rewritten",
        )
        self.assertEqual(script_path.read_text(), migrated)

    def test_install_rewrites_script_with_mismatched_schema_version(self):
        """A stamped script whose schema version drifts gets re-stamped on next install."""
        import re

        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result1 = self.run_install(manifest=manifest)
        self.assertEqual(result1.returncode, 0, f"stderr: {result1.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        script_path = bin_dir / script_name

        canonical = script_path.read_text()
        self.assertIn("envy-managed schema \"", canonical)

        mutated = re.sub(
            r'schema "\d+"',
            'schema "999"',
            canonical,
        )
        self.assertNotEqual(canonical, mutated, "Failed to mutate version stamp")
        script_path.write_text(mutated)

        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(script_path, (jan_1_2000, jan_1_2000))

        result2 = self.run_install(manifest=manifest)
        self.assertEqual(result2.returncode, 0, f"stderr: {result2.stderr}")

        mtime_after = script_path.stat().st_mtime
        self.assertNotEqual(
            mtime_after, jan_1_2000,
            "Script with mismatched schema version should have been rewritten",
        )

        restored = script_path.read_text()
        self.assertEqual(restored, canonical)
        self.assertNotIn('schema "999"', restored)

    def test_product_script_execution_and_arg_forwarding(self):
        """Product scripts execute correctly and forward arguments."""
        # Create archive similar to other tests
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            if sys.platform == "win32":
                tool_content = b"@echo off\necho Args: %*\n"
                tool_name = "echotool.bat"
            else:
                tool_content = b'#!/bin/sh\necho "Args: $@"\n'
                tool_name = "echotool"

            # Add tool file to archive
            tool_info = tarfile.TarInfo(name=f"bin/{tool_name}")
            tool_info.size = len(tool_content)
            tool_info.mode = 0o755
            tar.addfile(tool_info, io.BytesIO(tool_content))

        archive_data = buf.getvalue()
        archive_path = self.specs_dir / "echotool.tar.gz"
        archive_path.write_bytes(archive_data)
        archive_hash = hashlib.sha256(archive_data).hexdigest()

        # Create spec for product provider (use normal Python substitution to avoid escaping issues)
        spec = 'IDENTITY = "local.echotool@v1"\n'
        spec += 'PRODUCTS = { echotool = "bin/' + tool_name + '" }\n\n'
        spec += "FETCH = {\n"
        spec += '  source = "' + archive_path.as_posix() + '",\n'
        spec += '  sha256 = "' + archive_hash + '",\n'
        spec += "}\n\n"
        spec += "STAGE = { strip = 0 }\n\n"
        spec += (
            "INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)\n"
        )
        spec += '  envy.run("cp -r " .. stage_dir .. "/* " .. install_dir .. "/")\n'
        spec += "end\n"
        spec_file = self.specs_dir / "echotool.lua"
        spec_file.write_text(spec, encoding="utf-8")
        spec_path = spec_file.as_posix()

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.echotool@v1", source = "{spec_path}" }},
}}
""")

        # Run install to create product script
        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"

        # Test 1: Execute product script without arguments
        script_name = "echotool.bat" if sys.platform == "win32" else "echotool"
        script_path = bin_dir / script_name
        self.assertTrue(
            script_path.exists(), f"Product script not created: {script_path}"
        )

        result = test_config.run(
            [str(script_path)],
            cwd=self.test_dir,
            capture_output=True,
            text=True,
            env={**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(self.cache_root)},
        )
        self.assertEqual(
            result.returncode, 0, f"Product script failed: {result.stderr}"
        )
        self.assertIn("Args:", result.stdout)

        # Test 2: Execute product script with arguments
        result = test_config.run(
            [str(script_path), "arg1", "arg2", "arg with spaces"],
            cwd=self.test_dir,
            capture_output=True,
            text=True,
            env={**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(self.cache_root)},
        )
        self.assertEqual(
            result.returncode, 0, f"Product script with args failed: {result.stderr}"
        )
        self.assertIn("arg1", result.stdout)
        self.assertIn("arg2", result.stdout)
        self.assertIn("arg with spaces", result.stdout)

    def test_product_script_propagates_exit_code(self):
        """Product scripts propagate the underlying tool's non-zero exit code."""
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            if sys.platform == "win32":
                tool_content = b"@echo off\nexit /b 42\n"
                tool_name = "failtool.bat"
            else:
                tool_content = b"#!/bin/sh\nexit 42\n"
                tool_name = "failtool"

            tool_info = tarfile.TarInfo(name=f"bin/{tool_name}")
            tool_info.size = len(tool_content)
            tool_info.mode = 0o755
            tar.addfile(tool_info, io.BytesIO(tool_content))

        archive_data = buf.getvalue()
        archive_path = self.specs_dir / "failtool.tar.gz"
        archive_path.write_bytes(archive_data)
        archive_hash = hashlib.sha256(archive_data).hexdigest()

        spec = 'IDENTITY = "local.failtool@v1"\n'
        spec += 'PRODUCTS = { failtool = "bin/' + tool_name + '" }\n\n'
        spec += "FETCH = {\n"
        spec += '  source = "' + archive_path.as_posix() + '",\n'
        spec += '  sha256 = "' + archive_hash + '",\n'
        spec += "}\n\n"
        spec += "STAGE = { strip = 0 }\n\n"
        spec += (
            "INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)\n"
        )
        spec += '  envy.run("cp -r " .. stage_dir .. "/* " .. install_dir .. "/")\n'
        spec += "end\n"
        spec_file = self.specs_dir / "failtool.lua"
        spec_file.write_text(spec, encoding="utf-8")
        spec_path = spec_file.as_posix()

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.failtool@v1", source = "{spec_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"

        script_name = "failtool.bat" if sys.platform == "win32" else "failtool"
        script_path = bin_dir / script_name
        self.assertTrue(
            script_path.exists(), f"Product script not created: {script_path}"
        )

        result = test_config.run(
            [str(script_path)],
            cwd=self.test_dir,
            capture_output=True,
            text=True,
            env={**test_config.get_test_env(), "ENVY_CACHE_ROOT": str(self.cache_root)},
        )
        self.assertEqual(
            result.returncode,
            42,
            f"Expected exit code 42, got {result.returncode}. "
            f"stdout: {result.stdout}, stderr: {result.stderr}",
        )

    def test_no_script_for_noscript_product(self):
        """Products with script=false do not get scripts created."""
        mixed_path = self.write_spec("mixed_products", SPEC_MIXED_PRODUCTS)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.mixed_products@v1", source = "{mixed_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue(bin_dir.exists())

        # Tool script should exist
        tool_script = "tool.bat" if sys.platform == "win32" else "tool"
        self.assertTrue(
            (bin_dir / tool_script).exists(), "tool script should be created"
        )

        # Library script should NOT exist
        library_script = "library.bat" if sys.platform == "win32" else "library"
        self.assertFalse(
            (bin_dir / library_script).exists(),
            "library script should NOT be created (script=false)",
        )

    def test_install_platform_host_creates_only_its_scripts(self):
        """Declaring this host's OS alone creates only its product scripts and launcher."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms=HOST)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        listing = sorted(p.name for p in bin_dir.iterdir())
        self.assertEqual(sorted(scripts(HOST, "envy", "tool")), listing)

    def test_install_platform_all_creates_both_platform_scripts(self):
        """platforms "all" creates both POSIX and Windows product scripts."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue((bin_dir / "tool").exists(), "POSIX product script missing")
        self.assertTrue(
            (bin_dir / "tool.bat").exists(), "Windows product script missing"
        )
        self.assertTrue((bin_dir / "envy").exists(), "POSIX bootstrap missing")
        self.assertTrue((bin_dir / "envy.bat").exists(), "Windows bootstrap missing")

        # Both should be envy-managed
        self.assertIn("envy-managed", (bin_dir / "tool").read_text())
        self.assertIn("envy-managed", (bin_dir / "tool.bat").read_text())
        self.assertIn("envy-managed", (bin_dir / "envy").read_text())
        self.assertIn("envy-managed", (bin_dir / "envy.bat").read_text())

    @unittest.skipIf(sys.platform == "win32", "Unix permissions test")
    def test_install_platform_all_posix_scripts_are_executable(self):
        """platforms "all" sets executable bit on POSIX scripts only."""
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue(os.access(bin_dir / "tool", os.X_OK))
        self.assertTrue(os.access(bin_dir / "envy", os.X_OK))
        self.assertFalse(os.access(bin_dir / "tool.bat", os.X_OK))
        self.assertFalse(os.access(bin_dir / "envy.bat", os.X_OK))

    def test_install_platform_all_cleanup_removes_obsolete_for_both(self):
        """platforms "all" removes obsolete envy-managed scripts for both platforms."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        # Plant obsolete scripts for both platforms
        (bin_dir / "old_tool").write_text("# envy-managed v1.0.0\nold posix\n")
        (bin_dir / "old_tool.bat").write_text("REM envy-managed v1.0.0\nold windows\n")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        self.assertFalse((bin_dir / "old_tool").exists())
        self.assertFalse((bin_dir / "old_tool.bat").exists())

    def test_product_command_returns_noscript_value(self):
        """envy product command returns full path for noscript products."""
        mixed_path = self.write_spec("mixed_products", SPEC_MIXED_PRODUCTS)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.mixed_products@v1", source = "{mixed_path}" }},
}}
""")

        # First install to install the package
        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Now run envy product to get the library path
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "product",
            "library",
            "--manifest",
            str(manifest),
        ]
        result = test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        # The output should contain the full resolved path
        self.assertPathContains(result.stdout, "lib/libfoo.so")

    def test_product_listing_includes_noscript(self):
        """envy product listing includes both script and noscript products."""
        mixed_path = self.write_spec("mixed_products", SPEC_MIXED_PRODUCTS)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.mixed_products@v1", source = "{mixed_path}" }},
}}
""")

        # First install to install the package
        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Now run envy product to list all products
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "product",
            "--manifest",
            str(manifest),
        ]
        result = test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        # Both products should be listed (output is to stderr for human-readable format)
        self.assertIn("tool", result.stderr)
        self.assertIn("library", result.stderr)


class TestInstallPlatformConstraints(EnvyTestCase):
    """Tests for declarative platforms constraints on packages."""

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
        manifest_path.write_text(make_manifest(content, deploy=True), encoding="utf-8")
        return manifest_path

    def run_install(self, manifest: Path, platforms: Optional[str] = None):
        if platforms:
            test_config.set_manifest_platforms(manifest, platforms)
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install"]
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def run_sync_only(self, manifest: Path, platforms: Optional[str] = None):
        if platforms:
            test_config.set_manifest_platforms(manifest, platforms)
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install", "--sync-only"]
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def test_manifest_platforms_constraint_filters_install_targets(self):
        """Package with platforms not matching host is skipped during install."""
        # Use a platform that doesn't match the current host
        non_host = "windows" if sys.platform != "win32" else "linux"
        spec_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{spec_path}",
       platforms = {{ "{non_host}" }} }},
}}
""")

        result = self.run_install(manifest=manifest)
        # Should succeed (package filtered out, nothing to do)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_manifest_platforms_matching_host_runs_install(self):
        """Package with platforms matching host is synced normally."""
        host_platform = (
            "darwin"
            if sys.platform == "darwin"
            else ("linux" if sys.platform == "linux" else "windows")
        )
        spec_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{spec_path}",
       platforms = {{ "{host_platform}" }} }},
}}
""")

        result = self.run_install(manifest=manifest)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

    def test_sync_only_platform_all_skips_scripts_for_nonmatching_spec_platforms(self):
        """--sync-only with platforms "all", PLATFORMS=linux: posix script, no .bat."""
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)
        cross_path = self.write_spec("cross_tool", SPEC_PRODUCT_ALL_PLATFORMS)

        # --sync-only resolves every package and filters at script generation time.
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "linux" }} }},
    {{ spec = "local.cross_tool@v1", source = "{cross_path}" }},
}}
""")

        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"

        # linux-only product: posix script yes, .bat no
        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script for linux-only product should exist",
        )
        self.assertFalse(
            (bin_dir / "aptutil.bat").exists(),
            "Windows script for linux-only product should NOT exist",
        )

        # cross-platform product: both scripts
        self.assertTrue(
            (bin_dir / "cross").exists(),
            "POSIX script for unconstrained product should exist",
        )
        self.assertTrue(
            (bin_dir / "cross.bat").exists(),
            "Windows script for unconstrained product should exist",
        )

    def test_install_platform_all_resolves_nonhost_for_scripts(self):
        """install with platforms "all" resolves non-host packages for script generation."""
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)
        cross_path = self.write_spec("cross_tool", SPEC_PRODUCT_ALL_PLATFORMS)

        # Manifest platforms = {"linux"}, spec PLATFORMS = {"linux"}.
        # Intersection = {"linux"} → POSIX script, no .bat.
        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "linux" }} }},
    {{ spec = "local.cross_tool@v1", source = "{cross_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"

        # linux-only product: posix yes (linux maps to posix), .bat no
        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script for linux-only product should exist after install with platforms all",
        )
        self.assertFalse(
            (bin_dir / "aptutil.bat").exists(),
            "Windows script for linux-only product should NOT exist",
        )

        # Cross-platform product should still get both
        self.assertTrue((bin_dir / "cross").exists())
        self.assertTrue((bin_dir / "cross.bat").exists())

    @unittest.skipUnless(sys.platform == "darwin", "macOS-specific test")
    def test_sync_only_platform_all_darwin_only_creates_posix_not_bat(self):
        """darwin-only spec with platforms "all" creates POSIX script, not .bat."""
        darwin_path = self.write_spec("darwin_tool", SPEC_PRODUCT_DARWIN_ONLY)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.darwin_tool@v1", source = "{darwin_path}",
       platforms = {{ "darwin" }} }},
}}
""")

        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue(
            (bin_dir / "brewtool").exists(),
            "POSIX script for darwin-only product should exist",
        )
        self.assertFalse(
            (bin_dir / "brewtool.bat").exists(),
            "Windows script for darwin-only product should NOT exist",
        )

    def test_platform_all_cleanup_respects_constraints(self):
        """platforms "all" cleanup does not remove scripts for constrained products."""
        cross_path = self.write_spec("cross_tool", SPEC_PRODUCT_ALL_PLATFORMS)
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cross_tool@v1", source = "{cross_path}" }},
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "linux" }} }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        # Plant an obsolete envy-managed script
        (bin_dir / "obsolete").write_text("# envy-managed v1.0.0\nold\n")
        (bin_dir / "obsolete.bat").write_text("REM envy-managed v1.0.0\nold\n")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Obsolete scripts should be removed
        self.assertFalse(
            (bin_dir / "obsolete").exists(),
            "Obsolete POSIX script should be removed",
        )
        self.assertFalse(
            (bin_dir / "obsolete.bat").exists(),
            "Obsolete Windows script should be removed",
        )

        # The linux-only product keeps its POSIX script and never gets a .bat.
        self.assertTrue((bin_dir / "aptutil").exists())
        self.assertFalse((bin_dir / "aptutil.bat").exists())

    def test_empty_platforms_matches_all(self):
        """Package without platforms field gets scripts on all requested platforms."""
        cross_path = self.write_spec("cross_tool", SPEC_PRODUCT_ALL_PLATFORMS)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.cross_tool@v1", source = "{cross_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue((bin_dir / "cross").exists())
        self.assertTrue((bin_dir / "cross.bat").exists())

    def test_spec_platforms_intersects_with_manifest_platforms(self):
        """Spec PLATFORMS intersected with manifest platforms narrows constraint."""
        # Spec declares PLATFORMS = {"linux"} (linux only)
        # Manifest also constrains to platforms = {"linux"}
        # Effective: linux only — no .bat should be generated
        # --sync-only resolves every package, not just this host's.
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "linux" }} }},
}}
""")

        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # Should create POSIX (linux maps to posix) but not Windows
        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script for linux-only product should exist",
        )
        self.assertFalse(
            (bin_dir / "aptutil.bat").exists(),
            "Windows script for linux-only product should NOT exist",
        )

    def test_spec_platforms_alone_without_manifest_platforms(self):
        """Spec PLATFORMS constrains scripts even without manifest-level platforms."""
        # Manifest has NO platforms field — constraint comes from spec only
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}" }},
}}
""")

        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # Spec PLATFORMS = {"linux"} → posix yes, windows no
        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script should exist (spec PLATFORMS includes linux)",
        )
        self.assertFalse(
            (bin_dir / "aptutil.bat").exists(),
            "Windows script should NOT exist (spec PLATFORMS is linux-only)",
        )

    def test_spec_platforms_intersection_narrows_to_empty(self):
        """Spec PLATFORMS={linux} ∩ manifest platforms={darwin} = empty → no scripts."""
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "darwin" }} }},
}}
""")

        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # Intersection of {"linux"} and {"darwin"} is empty — no scripts
        self.assertFalse(
            (bin_dir / "aptutil").exists(),
            "No POSIX script when intersection is empty",
        )
        self.assertFalse(
            (bin_dir / "aptutil.bat").exists(),
            "No Windows script when intersection is empty",
        )

    def test_constrained_package_with_unconstrained_dependency(self):
        """Platform-constrained package can depend on unconstrained package."""
        # cross_tool has no PLATFORMS (all platforms)
        # darwin_dep has PLATFORMS = {"darwin"} and depends on cross_tool
        cross_path = self.write_spec("cross_tool", SPEC_PRODUCT_ALL_PLATFORMS)

        # Spec that depends on cross_tool, with darwin-only constraint.
        # Can't use write_spec (double-brace escaping conflict), write directly.
        dep_spec = (
            'IDENTITY = "local.darwin_dep@v1"\n'
            'PLATFORMS = { "darwin" }\n'
            'PRODUCTS = { darwindep = "bin/darwindep" }\n'
            "\n"
            "DEPENDENCIES = {\n"
            '    { spec = "local.cross_tool@v1", source = "' + cross_path + '" },\n'
            "}\n"
            "\n"
            "FETCH = {\n"
            '  source = "' + self.archive_path.as_posix() + '",\n'
            '  sha256 = "' + self.archive_hash + '",\n'
            "}\n"
            "\n"
            "INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)\n"
            "end\n"
        )
        dep_spec_path = self.specs_dir / "darwin_dep.lua"
        dep_spec_path.write_text(dep_spec, encoding="utf-8")
        dep_path = dep_spec_path.as_posix()

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.darwin_dep@v1", source = "{dep_path}",
       platforms = {{ "darwin" }} }},
}}
""")

        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"

        # darwin-only package: posix yes, .bat no
        self.assertTrue(
            (bin_dir / "darwindep").exists(),
            "POSIX script for darwin-only package should exist",
        )
        self.assertFalse(
            (bin_dir / "darwindep.bat").exists(),
            "Windows script for darwin-only package should NOT exist",
        )

        # cross_tool (dependency): both scripts (unconstrained)
        self.assertTrue(
            (bin_dir / "cross").exists(),
            "POSIX script for unconstrained dependency should exist",
        )
        self.assertTrue(
            (bin_dir / "cross.bat").exists(),
            "Windows script for unconstrained dependency should exist",
        )

    def test_install_after_sync_only_keeps_nonhost_scripts(self):
        """install with platforms "all" keeps scripts --sync-only made for non-host packages."""
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)
        cross_path = self.write_spec("cross_tool", SPEC_PRODUCT_ALL_PLATFORMS)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "linux" }} }},
    {{ spec = "local.cross_tool@v1", source = "{cross_path}" }},
}}
""")

        # --sync-only first: scripts for every package, non-host included
        result = self.run_sync_only(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"--sync-only stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # linux-only product should have POSIX script after --sync-only
        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script for linux-only product should exist after --sync-only",
        )

        # Install should not remove the linux-only script
        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"install stderr: {result.stderr}")

        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script for linux-only product should survive install",
        )
        self.assertTrue(
            (bin_dir / "cross").exists(),
            "POSIX script for cross-platform product should exist after install",
        )
        self.assertTrue(
            (bin_dir / "cross.bat").exists(),
            "Windows script for cross-platform product should exist after install",
        )

    def test_install_platform_all_creates_nonhost_scripts(self):
        """install with platforms "all" should create scripts for non-host packages."""
        linux_path = self.write_spec("linux_tool", SPEC_PRODUCT_LINUX_ONLY)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.linux_tool@v1", source = "{linux_path}",
       platforms = {{ "linux" }} }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        # linux maps to posix — script should be created
        self.assertTrue(
            (bin_dir / "aptutil").exists(),
            "POSIX script for linux-only product should exist after install with platforms all",
        )
        # linux does not map to windows — no .bat
        self.assertFalse(
            (bin_dir / "aptutil.bat").exists(),
            "Windows script for linux-only product should NOT exist",
        )


class TestInstallDeployDirective(EnvyTestCase):
    """'@envy deploy' gates a plain install's stamp; --sync-only always stamps launchers."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.specs_dir = self.make_temp_dir("specs_dir")

        # Create test archive and get its hash
        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

    def write_spec(self, name: str, content: str) -> str:
        """Write spec to temp dir with placeholder substitution, return Lua path."""
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
        )
        path = self.specs_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return path.as_posix()

    def create_manifest(self, content: str, deploy: Optional[str] = None) -> Path:
        """Create manifest with optional deploy directive."""
        manifest_path = self.test_dir / "envy.lua"
        header = f'-- @envy bin "envy-bin"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n'
        if deploy is not None:
            header += f'-- @envy deploy "{deploy}"\n'
        manifest_path.write_text(header + content, encoding="utf-8")
        return manifest_path

    def run_install(self, manifest: Path, *args: str):
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install", *args]
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def product_manifest(self, deploy: Optional[str]) -> Path:
        product_path = self.write_spec("product_provider", SPEC_PRODUCT_PROVIDER)
        return self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.product_provider@v1", source = "{product_path}" }},
}}
""",
            deploy=deploy,
        )

    def test_install_deploy_true_creates_scripts(self):
        result = self.run_install(self.product_manifest("true"))
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        self.assertTrue((self.test_dir / "envy-bin" / script_name).exists())

    def test_install_without_deploy_leaves_the_bin_dir_alone(self):
        """Deployment off or absent: a plain install never touches the bin dir."""
        for deploy in ("false", None):
            with self.subTest(deploy=deploy):
                shutil.rmtree(self.test_dir / "envy-bin", ignore_errors=True)
                result = self.run_install(self.product_manifest(deploy))
                self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
                self.assertFalse((self.test_dir / "envy-bin").exists())
                self.assertNotIn("deployment is disabled", result.stderr)

    def test_sync_only_deploy_true_creates_scripts(self):
        result = self.run_install(self.product_manifest("true"), "--sync-only")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        script_name = "tool.bat" if sys.platform == "win32" else "tool"
        self.assertTrue((self.test_dir / "envy-bin" / script_name).exists())

    def test_sync_only_without_deploy_stamps_launchers_and_warns(self):
        for deploy in ("false", None):
            with self.subTest(deploy=deploy):
                shutil.rmtree(self.test_dir / "envy-bin", ignore_errors=True)
                result = self.run_install(self.product_manifest(deploy), "--sync-only")
                self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
                launcher = "envy.bat" if sys.platform == "win32" else "envy"
                self.assertEqual(
                    [launcher], [p.name for p in (self.test_dir / "envy-bin").iterdir()]
                )
                self.assertIn("deployment is disabled", result.stderr)
                self.assertIn("@envy deploy", result.stderr)


class TestInstallBootstrap(EnvyTestCase):
    """Tests for bootstrap script update via 'envy install'."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.specs_dir = self.make_temp_dir("specs_dir")

        # Create test archive and get its hash
        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

    def write_spec(self, name: str, content: str) -> str:
        """Write spec to temp dir with placeholder substitution, return Lua path."""
        # Always call format() to handle {{}} escapes in Lua tables
        # Extra kwargs are silently ignored by Python's str.format()
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
        )
        path = self.specs_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return path.as_posix()

    def create_manifest(self, content: str, deploy: bool = True) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(
            make_manifest(content, deploy=deploy), encoding="utf-8"
        )
        return manifest_path

    def run_install(self, manifest: Path, platforms: Optional[str] = None):
        if platforms:
            test_config.set_manifest_platforms(manifest, platforms)
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install"]
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def run_sync_only(self, manifest: Path, platforms: Optional[str] = None):
        if platforms:
            test_config.set_manifest_platforms(manifest, platforms)
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install", "--sync-only"]
        cmd.extend(["--manifest", str(manifest)])
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def get_bootstrap_path(self) -> Path:
        bin_dir = self.test_dir / "envy-bin"
        script_name = "envy.bat" if sys.platform == "win32" else "envy"
        return bin_dir / script_name

    def test_install_creates_bootstrap_if_missing(self):
        """Install creates bootstrap script if it doesn't exist."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        # Ensure bin dir exists but bootstrap doesn't
        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        bootstrap_path = self.get_bootstrap_path()
        self.assertFalse(bootstrap_path.exists())

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertTrue(bootstrap_path.exists())
        content = bootstrap_path.read_text()
        self.assertIn("envy-managed", content)

    def _make_old_bootstrap_content(self) -> str:
        """Create platform-appropriate old bootstrap content with marker."""
        if sys.platform == "win32":
            return """@echo off
REM envy-managed bootstrap script - do not edit
set FALLBACK_VERSION=0.0.1
echo old bootstrap
"""
        else:
            return """#!/usr/bin/env bash
# envy-managed bootstrap script - do not edit
FALLBACK_VERSION="0.0.1"
echo "old bootstrap"
"""

    def test_install_updates_bootstrap_on_version_change(self):
        """Install updates bootstrap when version differs."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        bootstrap_path = self.get_bootstrap_path()
        # Create an old bootstrap with different version
        bootstrap_path.write_text(self._make_old_bootstrap_content())

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertIn("Updated bootstrap script", result.stderr)

        new_content = bootstrap_path.read_text()
        # Check for the full FALLBACK_VERSION assignment to avoid substring
        # matches (e.g. "0.0.15" containing "0.0.1"). Use platform-specific
        # patterns matching quote positions in POSIX vs Windows templates.
        if sys.platform == "win32":
            old_version_token = 'FALLBACK_VERSION=0.0.1"'
        else:
            old_version_token = 'FALLBACK_VERSION="0.0.1"'
        self.assertNotIn(old_version_token, new_content)
        self.assertIn("envy-managed", new_content)

    def test_install_leaves_bootstrap_unchanged_when_current(self):
        """Install does not rewrite bootstrap when content matches."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        # First install to create bootstrap
        result1 = self.run_install(manifest=manifest)
        self.assertEqual(result1.returncode, 0, f"stderr: {result1.stderr}")

        bootstrap_path = self.get_bootstrap_path()

        # Set mtime to a known past date to reliably detect rewrites
        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(bootstrap_path, (jan_1_2000, jan_1_2000))

        # Second install should not update
        result2 = self.run_install(manifest=manifest)
        self.assertEqual(result2.returncode, 0, f"stderr: {result2.stderr}")
        self.assertNotIn("Updated bootstrap script", result2.stderr)

        mtime_after = bootstrap_path.stat().st_mtime
        self.assertEqual(mtime_after, jan_1_2000, "Bootstrap should not be rewritten")

    def test_install_errors_on_non_envy_managed_bootstrap(self):
        """Install errors if bootstrap exists but is not envy-managed."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        bootstrap_path = self.get_bootstrap_path()
        # Create a non-envy-managed file
        bootstrap_path.write_text("#!/bin/bash\necho 'user script'\n")

        result = self.run_install(manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("not envy-managed", result.stderr.lower())

    @unittest.skipIf(sys.platform == "win32", "Unix permissions test")
    def test_bootstrap_has_executable_permissions(self):
        """Bootstrap script has executable permissions on Unix."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bootstrap_path = self.get_bootstrap_path()
        self.assertTrue(bootstrap_path.exists())

        import stat

        mode = bootstrap_path.stat().st_mode
        self.assertTrue(mode & stat.S_IXUSR, "Owner execute bit should be set")
        self.assertTrue(mode & stat.S_IXGRP, "Group execute bit should be set")
        self.assertTrue(mode & stat.S_IXOTH, "Others execute bit should be set")

    def test_sync_only_updates_bootstrap_regardless_of_deploy_directive(self):
        """--sync-only refreshes the launcher even when deployment is disabled."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        # Create manifest with deploy=false
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(
            f'-- @envy bin "envy-bin"\n-- @envy platforms "{test_config.HOST_PLATFORMS}"\n-- @envy deploy "false"\nPACKAGES = {{\n'
            f'    {{ spec = "local.simple@v1", source = "{simple_path}" }},\n}}\n',
            encoding="utf-8",
        )

        bin_dir = self.test_dir / "envy-bin"
        bin_dir.mkdir(parents=True, exist_ok=True)

        bootstrap_path = self.get_bootstrap_path()
        # Create an old bootstrap
        bootstrap_path.write_text(self._make_old_bootstrap_content())

        cmd = [str(self.envy), "--cache-root", str(self.cache_root), "install", "--sync-only"]
        cmd.extend(["--manifest", str(manifest_path)])
        result = test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        # --sync-only updates the bootstrap even though deployment is off
        self.assertIn("Updated bootstrap script", result.stderr)

        new_content = bootstrap_path.read_text()
        # Check for the full FALLBACK_VERSION assignment to avoid substring
        # matches (e.g. "0.0.15" containing "0.0.1"). Use platform-specific
        # patterns matching quote positions in POSIX vs Windows templates.
        if sys.platform == "win32":
            old_version_token = 'FALLBACK_VERSION=0.0.1"'
        else:
            old_version_token = 'FALLBACK_VERSION="0.0.1"'
        self.assertNotIn(old_version_token, new_content)

    def test_install_platform_all_creates_both_bootstraps(self):
        """platforms "all" creates both POSIX and Windows bootstrap scripts."""
        simple_path = self.write_spec("simple", SPEC_SIMPLE)

        manifest = self.create_manifest(f"""
PACKAGES = {{
    {{ spec = "local.simple@v1", source = "{simple_path}" }},
}}
""")

        result = self.run_install(manifest=manifest, platforms="all")
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        bin_dir = self.test_dir / "envy-bin"
        self.assertTrue((bin_dir / "envy").exists(), "POSIX bootstrap missing")
        self.assertTrue((bin_dir / "envy.bat").exists(), "Windows bootstrap missing")

        posix_content = (bin_dir / "envy").read_text()
        windows_content = (bin_dir / "envy.bat").read_text()
        self.assertIn("envy-managed", posix_content)
        self.assertIn("envy-managed", windows_content)

    def test_init_then_install_preserves_bootstrap_mtime(self):
        """Init creates bootstrap, install preserves it when unchanged (mtime test)."""
        envy_main = test_config.get_envy_executable()
        env = test_config.get_test_env()
        env["ENVY_CACHE_ROOT"] = str(self.cache_root)

        project_dir = self.test_dir / "init-project"
        bin_dir = project_dir / "bin"

        # Run envy init to create bootstrap and manifest
        init_cmd = [str(envy_main), "init", str(project_dir), str(bin_dir), "--platform", test_config.HOST_PLATFORMS]
        init_result = test_config.run(
            init_cmd, capture_output=True, text=True, env=env, timeout=30
        )
        self.assertEqual(
            init_result.returncode, 0, f"init stderr: {init_result.stderr}"
        )

        # Get bootstrap path
        bootstrap_name = "envy.bat" if sys.platform == "win32" else "envy"
        bootstrap_path = bin_dir / bootstrap_name
        self.assertTrue(bootstrap_path.exists(), "Bootstrap not created by init")

        # Set file time to Jan 1, 2000 (a date clearly in the past)
        jan_1_2000 = time.mktime((2000, 1, 1, 0, 0, 0, 0, 0, 0))
        os.utime(bootstrap_path, (jan_1_2000, jan_1_2000))

        # Verify mtime was set
        mtime_before = bootstrap_path.stat().st_mtime
        self.assertEqual(mtime_before, jan_1_2000, "Failed to set mtime to Jan 1, 2000")

        # Run envy install
        manifest_path = project_dir / "envy.lua"
        sync_cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install",
            "--manifest",
            str(manifest_path),
        ]
        sync_result = test_config.run(
            sync_cmd, cwd=self.project_root, capture_output=True, text=True
        )
        self.assertEqual(
            sync_result.returncode, 0, f"install stderr: {sync_result.stderr}"
        )

        # Bootstrap should NOT be updated (content unchanged)
        self.assertNotIn("Updated bootstrap script", sync_result.stderr)

        # Verify mtime is still Jan 1, 2000
        mtime_after = bootstrap_path.stat().st_mtime
        self.assertEqual(
            mtime_after,
            jan_1_2000,
            f"Bootstrap mtime changed from {mtime_before} to {mtime_after}; "
            "install should not rewrite when content unchanged",
        )



class TestDeclaredPlatforms(EnvyTestCase):
    """Each declared OS gets its scripts; envy's own for other OSs are deleted; stamping
    without '@envy platforms' fails."""

    def setUp(self):
        super().setUp()
        archive = self.work / "test.tar.gz"
        spec = SPEC_PRODUCT_PROVIDER.format(
            ARCHIVE_PATH=archive.as_posix(), ARCHIVE_HASH=create_test_archive(archive)
        )
        self.spec = self.write_spec("product_provider.lua", spec)
        self.bin = self.work / "envy-bin"

    def manifest(self, platforms: Optional[str], deploy: str = "true") -> Path:
        header = f'-- @envy bin "envy-bin"\n-- @envy deploy "{deploy}"\n'
        if platforms:
            header += f'-- @envy platforms "{platforms}"\n'
        path = self.work / "envy.lua"
        path.write_text(
            header + "PACKAGES = {\n"
            f'  {{ spec = "local.product_provider@v1", source = "{self.lua_path(self.spec)}" }},\n'
            "}\n",
            encoding="utf-8",
        )
        return path

    def sync_only(self, manifest: Path) -> EnvyRun:
        return self.run_envy("install", "--sync-only", "--manifest", manifest)

    def plant(self, *names: str, managed: bool = True) -> None:
        self.bin.mkdir(exist_ok=True)
        for name in names:
            (self.bin / name).write_text("# envy-managed\n" if managed else "mine\n")

    def listing(self) -> list[str]:
        return sorted(p.name for p in self.bin.iterdir())

    def test_missing_directive_fails_install_before_installing(self):
        run = self.install(self.manifest(None))
        self.assertNotEqual(0, run.returncode)
        self.assertIn("@envy platforms", run.stderr)
        self.assertEqual({}, run.outcomes(), "no package may run first")
        self.assertFalse(self.bin.exists())

    def test_missing_directive_fails_sync_only(self):
        run = self.sync_only(self.manifest(None))
        self.assertNotEqual(0, run.returncode)
        self.assertIn("@envy platforms", run.stderr)
        self.assertFalse(self.bin.exists())

    def test_platforms_required_only_when_install_stamps(self):
        """Deployment off: a plain install writes nothing, so it needs no declaration."""
        run = self.install(self.manifest(None, deploy="false"))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertFalse(self.bin.exists())

        run = self.sync_only(self.manifest(None, deploy="false"))
        self.assertNotEqual(0, run.returncode)
        self.assertIn("@envy platforms", run.stderr)

    def test_a_query_only_adds_but_still_drops_undeclared_platforms(self):
        """A query never prunes product scripts but still deletes undeclared platforms'."""
        self.plant(*scripts(HOST, "other"), *scripts(OTHER, "other"))
        manifest = self.manifest(HOST)

        run = self.install(manifest, "local.product_provider@v1")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "other", "tool")), self.listing())

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "tool")), self.listing())

    def test_the_host_os_removes_the_other_oss_envy_managed_scripts(self):
        self.plant(*scripts(OTHER, "tool", "gone", "envy"))
        self.plant(*scripts(OTHER, "mine"), managed=False)
        run = self.sync_only(self.manifest(HOST))
        self.assertEqual(0, run.returncode, run.stderr)
        expected = scripts(HOST, "envy", "tool") + scripts(OTHER, "mine")
        self.assertEqual(sorted(expected), self.listing())

    def test_narrowing_all_to_the_host_removes_the_other_oss_scripts(self):
        """Narrowing all to one OS deletes envy's other-OS scripts on the next --sync-only."""
        self.assertEqual(0, self.sync_only(self.manifest("all")).returncode)
        self.assertEqual(["envy", "envy.bat", "tool", "tool.bat"], self.listing())

        run = self.sync_only(self.manifest(HOST))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "tool")), self.listing())
        removed = [
            (e.raw["product"], e.raw["platform"])
            for e in run.events("deploy_script")
            if e.raw["action"] == "removed"
        ]
        self.assertEqual([("tool", OTHER)], removed)

    def test_launchers_follow_every_platforms_change(self):
        """After each '@envy platforms' edit, the launchers are exactly the declared set."""
        host, both = scripts(HOST, "envy"), ["envy", "envy.bat"]
        steps = [(HOST, host), ("all", both), (HOST, host), ("all", both)]
        # A plain install stamps only under '@envy deploy'; --sync-only stamps regardless.
        for args, deploy in ((["install"], "true"), (["install", "--sync-only"], "false")):
            shutil.rmtree(self.bin, ignore_errors=True)
            for platforms, launchers in steps:
                with self.subTest(args=args, platforms=platforms):
                    manifest = self.manifest(platforms, deploy)
                    run = self.run_envy(*args, "--manifest", manifest)
                    self.assertEqual(0, run.returncode, run.stderr)
                    self.assertEqual(
                        launchers, [n for n in self.listing() if n in ("envy", "envy.bat")]
                    )
                    for name in launchers:  # re-added ones are full, fresh stamps
                        self.assertIn("envy-managed", (self.bin / name).read_text())
                        self.assertTargetNewlines(self.bin / name)
                    if "envy" in launchers and sys.platform != "win32":
                        self.assertTrue(os.access(self.bin / "envy", os.X_OK))

    def test_undeclared_launcher_the_user_owns_survives(self):
        """An undeclared launcher without the envy-managed marker survives."""
        [mine] = scripts(OTHER, "envy")
        self.plant(mine, managed=False)
        run = self.sync_only(self.manifest(HOST))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "tool") + [mine]), self.listing())
        self.assertEqual("mine\n", (self.bin / mine).read_text())

    def test_deployment_off_still_drops_undeclared_platforms(self):
        """Deployment off writes no product script but deletes undeclared OSs' scripts: each
        sources the launcher that goes with them."""
        self.plant(*scripts(HOST, "tool"), *scripts(OTHER, "tool", "envy"))
        run = self.sync_only(self.manifest(HOST, deploy="false"))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "tool")), self.listing())

    def test_a_variant_manifest_never_prunes_envy_luas_scripts(self):
        """'--manifest ci.lua' shares envy.lua's bin dir, so it never prunes."""
        self.assertEqual(0, self.install(self.manifest(HOST)).returncode)
        self.plant(*scripts(HOST, "other"))  # a product only envy.lua declares
        variant = self.work / "ci.lua"
        variant.write_text((self.work / "envy.lua").read_text(), encoding="utf-8")
        run = self.install(variant)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "other", "tool")), self.listing())

    def test_a_concurrent_runs_temp_file_survives_the_sweep(self):
        """A concurrent install renames its '.envy-tmp-*' file into place; deleting it fails.
        No product names it, and on Windows it is a POSIX name: either sweep would take it."""
        self.plant(".envy-tmp-1.0")
        run = self.sync_only(self.manifest(HOST))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn(".envy-tmp-1.0", self.listing())

    def test_a_refused_launcher_leaves_envys_own_in_place(self):
        """A user's launcher refuses the stamp before any undeclared script is deleted."""
        self.plant(*scripts(OTHER, "tool", "envy"))
        self.plant(*scripts(HOST, "envy"), managed=False)
        run = self.sync_only(self.manifest(HOST))
        self.assertNotEqual(0, run.returncode)
        self.assertIn("not envy-managed", run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy") + scripts(OTHER, "tool", "envy")),
                         self.listing())

    def test_an_empty_manifest_still_reconciles_its_bin_dir(self):
        self.plant(*scripts(HOST, "old"), *scripts(OTHER, "envy"))
        self.plant(*scripts(OTHER, "tool"), managed=False)
        manifest = self.manifest(HOST)
        manifest.write_text(manifest.read_text().split("PACKAGES")[0] + "PACKAGES = {}\n")
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy") + scripts(OTHER, "tool")),
                         self.listing())

    def test_other_commands_create_only_whats_missing(self):
        """`package` adds the launcher and scripts the manifest implies but leaves existing
        files, other OSs' included, and its stderr, alone: install reconciles."""
        self.plant(*scripts(HOST, "tool"), *scripts(OTHER, "old"))  # stale, foreign
        run = self.run_envy("package", "local.product_provider@v1",
                            "--manifest", self.manifest(HOST))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(sorted(scripts(HOST, "envy", "tool") + scripts(OTHER, "old")),
                         self.listing())
        self.assertEqual("# envy-managed\n", (self.bin / scripts(HOST, "tool")[0]).read_text())
        self.assertNotIn("deploy", run.stderr)

    def test_other_commands_stamp_each_before_their_phases(self):
        archives = self.make_temp_dir("archives")
        for args in (("package", "local.product_provider@v1"), ("product", "tool"),
                     ("export", "-o", str(archives)), ("import", "--dir", str(archives))):
            with self.subTest(args=args):
                shutil.rmtree(self.bin, ignore_errors=True)
                run = self.run_envy(*args, "--manifest", self.manifest(HOST))
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual(sorted(scripts(HOST, "envy", "tool")), self.listing())

    def test_other_commands_stamp_nothing_unless_install_would(self):
        pinned = self.manifest(HOST)
        pinned.write_text('-- @envy version "9.9.9"\n' + pinned.read_text())
        env = test_config.get_test_env()
        env["ENVY_NO_REEXEC"] = "1"
        for name, text in (("deploy off", self.manifest(HOST, deploy="false").read_text()),
                           ("no platforms", self.manifest(None).read_text()),
                           ("unreadable platforms", self.manifest("linux").read_text()),
                           ("another envy's pin", pinned.read_text())):
            with self.subTest(name=name):
                manifest = self.work / "envy.lua"
                manifest.write_text(text)
                run = self.run_envy("package", "local.product_provider@v1",
                                    "--manifest", manifest, env=env)
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertFalse(self.bin.exists())

    def test_a_second_run_changes_nothing(self):
        """Backs 'install --sync-only && git diff --exit-code bin/' as a freshness check."""
        manifest = self.manifest("all")
        self.assertEqual(0, self.sync_only(manifest).returncode)
        snapshot = lambda: {  # noqa: E731
            p.name: (p.read_bytes(), p.stat().st_mtime_ns, p.stat().st_mode)
            for p in self.bin.iterdir()
        }
        before = snapshot()
        run = self.sync_only(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"unchanged"}, {e.raw["action"] for e in run.events("deploy_script")})
        self.assertEqual(before, snapshot())

    def test_a_bad_platforms_value_fails_only_stamping(self):
        """Checked only when stamping, so other commands, and an older envy re-execing into
        a newer pin, read past an unknown value."""
        manifest = self.manifest("linux")
        run = self.run_envy("product", "--manifest", manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        run = self.sync_only(manifest)
        self.assertNotEqual(0, run.returncode)
        self.assertIn("'@envy platforms' must be", run.stderr)

    @unittest.skipUnless(sys.platform == "darwin", "macOS ACLs")
    def test_the_exec_check_reads_mode_bits(self):
        """A deny-execute ACL fails access(X_OK) on a 0755 script; no rewrite, or every run
        would rewrite it."""
        manifest = self.manifest("posix")
        self.assertEqual(0, self.sync_only(manifest).returncode)
        subprocess.run(["chmod", "+a", "everyone deny execute", str(self.bin / "tool")],
                       check=True)
        run = self.sync_only(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        actions = {e.raw["product"]: e.raw["action"] for e in run.events("deploy_script")}
        self.assertEqual({"tool": "unchanged"}, actions)

    @unittest.skipIf(sys.platform == "win32", "POSIX file modes")
    def test_restores_exec_bit_on_unchanged_posix_scripts(self):
        """A POSIX script committed from Windows checks out 0644; --sync-only restores +x.
        0641's other-execute bit does not let the owner run it either."""
        manifest = self.manifest("all")
        for mode in (0o644, 0o641):
            with self.subTest(mode=oct(mode)):
                self.assertEqual(0, self.sync_only(manifest).returncode)
                for name in ("envy", "tool"):
                    (self.bin / name).chmod(mode)

                run = self.sync_only(manifest)
                self.assertEqual(0, run.returncode, run.stderr)
                for name in ("envy", "tool"):
                    self.assertTrue(os.access(self.bin / name, os.X_OK), name)
                actions = {
                    (e.raw["product"], e.raw["platform"]): e.raw["action"]
                    for e in run.events("deploy_script")
                }
                self.assertEqual(
                    {("tool", "posix"): "updated", ("tool", "windows"): "unchanged"},
                    actions,
                )

    def test_a_mention_of_the_marker_is_not_ownership(self):
        """With '@envy bin "."' the sweep walks the project root; a file that only mentions
        envy-managed, envy.lua included, is not a script envy wrote."""
        manifest = self.work / "envy.lua"  # deploy on: the prune reads this OS's names too
        manifest.write_text(
            f'-- @envy bin "."\n-- @envy platforms "{HOST}"\n-- @envy deploy "true"\n'
            "-- not envy-managed\nPACKAGES = {}\n"
        )
        notes = self.work / "NOTES"
        notes.write_text("scripts here are envy-managed\n")
        run = self.sync_only(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(manifest.exists() and notes.exists())

    def test_a_differently_cased_bat_is_still_a_windows_script(self):
        """On a case-insensitive filesystem an unchanged 'envy.BAT' keeps its case; the
        sweep must not read it, or 'TOOL.BAT', as a POSIX file."""
        self.assertEqual(0, self.sync_only(self.manifest("all")).returncode)
        if not (self.bin / "ENVY.BAT").exists():
            self.skipTest("case-sensitive filesystem")
        (self.bin / "envy.bat").rename(self.bin / "envy.BAT")
        (self.bin / "tool.bat").rename(self.bin / "TOOL.BAT")
        run = self.sync_only(self.manifest("all"))  # read as POSIX, the prune takes them
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["TOOL.BAT", "envy", "envy.BAT", "tool"], self.listing())

    def test_deployment_off_sync_only_resolves_nothing(self):
        """Launchers and .luarc.json need no product, so an unresolvable spec can't block
        their restamp."""
        manifest = self.manifest(HOST, deploy="false")
        manifest.write_text(
            manifest.read_text().replace(
                self.lua_path(self.spec), self.lua_path(self.work / "missing.lua")
            )
        )
        run = self.sync_only(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(scripts(HOST, "envy"), self.listing())

    @unittest.skipIf(sys.platform == "win32", "POSIX symlinks")
    def test_a_users_symlink_to_a_script_survives(self):
        """Only regular files envy wrote are swept, not links to them."""
        self.assertEqual(0, self.install(self.manifest("posix")).returncode)
        (self.bin / "alias").symlink_to("tool")
        run = self.install(self.manifest("posix"))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["alias", "envy", "tool"], self.listing())


if __name__ == "__main__":
    unittest.main()

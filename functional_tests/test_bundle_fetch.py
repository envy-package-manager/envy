"""Functional tests for bundle fetching and spec resolution.

Tests bundle fetching from local directories, identity verification,
SPECS->IDENTITY validation, and spec-from-bundle resolution.
"""

import hashlib
import re
import shutil
import subprocess
import sys
import tarfile
import unittest
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import make_manifest
from .trace_parser import TraceParser


class _QuietHandler(SimpleHTTPRequestHandler):
    """SimpleHTTPRequestHandler without per-request logging."""

    def log_message(self, format, *args):  # noqa: A003
        return


def create_simple_bundle(bundle_dir: Path) -> Path:
    """Create a simple bundle with two specs for testing."""
    specs_dir = bundle_dir / "specs"
    specs_dir.mkdir(parents=True, exist_ok=True)

    bundle_lua = """-- Test bundle with two specs
BUNDLE = "test.simple-bundle@v1"

SPECS = {
  ["test.spec_a@v1"] = "specs/spec_a.lua",
  ["test.spec_b@v1"] = "specs/spec_b.lua",
}
"""
    (bundle_dir / "envy-bundle.lua").write_text(bundle_lua)

    spec_a_lua = """IDENTITY = "test.spec_a@v1"
DEPENDENCIES = {}

FETCH = function() end
INSTALL = function() end
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
    end,
  },
}

"""
    (specs_dir / "spec_a.lua").write_text(spec_a_lua)

    spec_b_lua = """IDENTITY = "test.spec_b@v1"
DEPENDENCIES = {}

FETCH = function() end
INSTALL = function() end
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
    end,
  },
}

"""
    (specs_dir / "spec_b.lua").write_text(spec_b_lua)

    return bundle_dir


class TestBundleFetchLocal(EnvyTestCase):
    """Tests for fetching bundles from local directories."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.bundle_dir = self.make_temp_dir("bundle_dir")

        # Create simple bundle for tests that need it
        self.simple_bundle = self.bundle_dir / "simple-bundle"
        self.simple_bundle.mkdir(parents=True)
        create_simple_bundle(self.simple_bundle)

    @staticmethod
    def lua_path(path: Path) -> str:
        """Convert path to Lua-safe string."""
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        """Create manifest file with given content."""
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def run_install(self, manifest: Path):
        """Run 'envy install' and return the result."""
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install",
            "--manifest",
            str(manifest),
        ]
        return test_config.run(
            cmd,
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )

    def test_fetch_spec_from_local_bundle(self):
        """Fetch a spec from a local bundle directory."""
        manifest = self.create_manifest(
            f"""
BUNDLES = {{
    toolchain = {{
        identity = "test.simple-bundle@v1",
        source = "{self.lua_path(self.simple_bundle)}",
    }},
}}

PACKAGES = {{
    {{ spec = "test.spec_a@v1", bundle = "toolchain", setup = {{ "main" }} }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Verify package was installed
        pkg_path = self.cache_root / "packages" / "test.spec_a@v1"
        self.assertTrue(pkg_path.exists(), f"Expected {pkg_path} to exist")

    def test_fetch_multiple_specs_from_same_bundle(self):
        """Multiple specs from same bundle share one fetch."""
        manifest = self.create_manifest(
            f"""
BUNDLES = {{
    toolchain = {{
        identity = "test.simple-bundle@v1",
        source = "{self.lua_path(self.simple_bundle)}",
    }},
}}

PACKAGES = {{
    {{ spec = "test.spec_a@v1", bundle = "toolchain", setup = {{ "main" }} }},
    {{ spec = "test.spec_b@v1", bundle = "toolchain", setup = {{ "main" }} }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Verify both packages installed
        pkg_a = self.cache_root / "packages" / "test.spec_a@v1"
        pkg_b = self.cache_root / "packages" / "test.spec_b@v1"
        self.assertTrue(pkg_a.exists(), f"Expected {pkg_a} to exist")
        self.assertTrue(pkg_b.exists(), f"Expected {pkg_b} to exist")

        # A bundle directory is read in place, never copied into the cache
        self.assertEqual([], self.spec_entries("test.simple-bundle@v1"))

    def test_inline_bundle_declaration(self):
        """Inline bundle declaration in package entry."""
        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{
        spec = "test.spec_a@v1",
        setup = {{ "main" }},
        bundle = {{
            identity = "test.simple-bundle@v1",
            source = "{self.lua_path(self.simple_bundle)}",
        }},
    }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        pkg_path = self.cache_root / "packages" / "test.spec_a@v1"
        self.assertTrue(pkg_path.exists(), f"Expected {pkg_path} to exist")


class TestBundleIdentityVerification(EnvyTestCase):
    """Tests for bundle identity verification."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.bundle_dir = self.make_temp_dir("bundle_dir")

    @staticmethod
    def lua_path(path: Path) -> str:
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def create_bundle(self, bundle_identity: str, specs: dict[str, str]) -> Path:
        """Create a bundle directory with given identity and specs."""
        specs_dir = self.bundle_dir / "specs"
        specs_dir.mkdir(parents=True, exist_ok=True)

        # Create envy-bundle.lua
        specs_lua = ",\n".join(
            f'  ["{spec_id}"] = "{path}"' for spec_id, path in specs.items()
        )
        bundle_lua = f"""BUNDLE = "{bundle_identity}"
SPECS = {{
{specs_lua}
}}
"""
        (self.bundle_dir / "envy-bundle.lua").write_text(bundle_lua)

        # Create spec files
        for spec_id, path in specs.items():
            spec_path = self.bundle_dir / path
            spec_path.parent.mkdir(parents=True, exist_ok=True)
            spec_lua = f"""IDENTITY = "{spec_id}"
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
            spec_path.write_text(spec_lua)

        return self.bundle_dir

    def run_install(self, manifest: Path):
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install",
            "--manifest",
            str(manifest),
        ]
        return test_config.run(
            cmd,
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )

    def test_bundle_identity_mismatch_errors(self):
        """Bundle identity mismatch produces error."""
        # Create bundle with identity "actual.bundle@v1"
        bundle_path = self.create_bundle(
            "actual.bundle@v1", {"test.spec@v1": "specs/spec.lua"}
        )

        # But manifest declares "expected.bundle@v1"
        manifest = self.create_manifest(
            f"""
BUNDLES = {{
    mybundle = {{
        identity = "expected.bundle@v1",
        source = "{self.lua_path(bundle_path)}",
    }},
}}

PACKAGES = {{
    {{ spec = "test.spec@v1", bundle = "mybundle" }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("identity mismatch", result.stderr.lower())
        self.assertIn("expected.bundle@v1", result.stderr)
        self.assertIn("actual.bundle@v1", result.stderr)

    def test_spec_identity_mismatch_errors(self):
        """Spec IDENTITY mismatch in bundle produces error."""
        # Create bundle where SPECS declares "test.expected@v1" but file has "test.actual@v1"
        specs_dir = self.bundle_dir / "specs"
        specs_dir.mkdir(parents=True, exist_ok=True)

        bundle_lua = """BUNDLE = "test.bundle@v1"
SPECS = {
  ["test.expected@v1"] = "specs/spec.lua"
}
"""
        (self.bundle_dir / "envy-bundle.lua").write_text(bundle_lua)

        # Spec file declares different identity
        spec_lua = """IDENTITY = "test.actual@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
    end,
  },
}

"""
        (specs_dir / "spec.lua").write_text(spec_lua)

        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{
        spec = "test.expected@v1",
        bundle = {{
            identity = "test.bundle@v1",
            source = "{self.lua_path(self.bundle_dir)}",
        }},
    }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("identity mismatch", result.stderr.lower())

    def test_spec_not_in_bundle_errors(self):
        """Requesting spec not in bundle SPECS produces error."""
        bundle_path = self.create_bundle(
            "test.bundle@v1", {"test.exists@v1": "specs/exists.lua"}
        )

        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{
        spec = "test.missing@v1",
        bundle = {{
            identity = "test.bundle@v1",
            source = "{self.lua_path(bundle_path)}",
        }},
    }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("not found in bundle", result.stderr.lower())
        self.assertIn("test.missing@v1", result.stderr)

    @unittest.skipIf(sys.platform == "win32", "symlinks need a privilege there")
    def test_a_spec_that_is_a_symlink_to_itself_is_an_error_not_an_abort(self):
        bundle = self.create_bundle("test.bundle@v1", {"test.loop@v1": "specs/loop.lua"})
        loop = bundle / "specs" / "loop.lua"
        loop.unlink()
        loop.symlink_to(loop.name)
        result = self.run_install(self.create_manifest(
            'PACKAGES = { { spec = "test.loop@v1", bundle = { identity = "test.bundle@v1", '
            f'source = "{self.lua_path(bundle)}" }} }} }}'))
        self.assertEqual(1, result.returncode, test_config.describe_exit(result))
        self.assertIn("test.bundle@v1", result.stderr)
        self.assertIn("test.loop@v1", result.stderr)


class TestBundleAliasResolution(EnvyTestCase):
    """Tests for BUNDLES alias resolution."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.bundle_dir = self.make_temp_dir("bundle_dir")

        # Create simple bundle for tests that need it
        self.simple_bundle = self.bundle_dir / "simple-bundle"
        self.simple_bundle.mkdir(parents=True)
        create_simple_bundle(self.simple_bundle)

    @staticmethod
    def lua_path(path: Path) -> str:
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def run_install(self, manifest: Path):
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install",
            "--manifest",
            str(manifest),
        ]
        return test_config.run(
            cmd,
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )

    def test_unknown_bundle_alias_errors(self):
        """Unknown bundle alias produces error."""
        manifest = self.create_manifest(
            """
PACKAGES = {
    { spec = "test.spec@v1", bundle = "nonexistent" },
}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("nonexistent", result.stderr.lower())
        self.assertIn("not found", result.stderr.lower())

    def test_cannot_have_both_source_and_bundle(self):
        """Package cannot specify both source and bundle."""
        manifest = self.create_manifest(
            f"""
BUNDLES = {{
    toolchain = {{
        identity = "test.simple-bundle@v1",
        source = "{self.lua_path(self.simple_bundle)}",
    }},
}}

PACKAGES = {{
    {{
        spec = "test.spec_a@v1",
        source = "./some/path.lua",
        bundle = "toolchain",
    }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertNotEqual(result.returncode, 0, "Expected non-zero exit code")
        self.assertIn("source", result.stderr.lower())
        self.assertIn("bundle", result.stderr.lower())


class TestLocalBundleInSitu(EnvyTestCase):
    """Tests for local bundle in-situ behavior (no cache copy)."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.bundle_dir = self.make_temp_dir("bundle_dir")

    @staticmethod
    def lua_path(path: Path) -> str:
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def create_local_bundle(self, bundle_identity: str, specs: dict[str, str]) -> Path:
        """Create a bundle with local. prefix for in-situ use."""
        specs_dir = self.bundle_dir / "specs"
        specs_dir.mkdir(parents=True, exist_ok=True)

        specs_lua = ",\n".join(
            f'  ["{spec_id}"] = "{path}"' for spec_id, path in specs.items()
        )
        bundle_lua = f"""BUNDLE = "{bundle_identity}"
SPECS = {{
{specs_lua}
}}
"""
        (self.bundle_dir / "envy-bundle.lua").write_text(bundle_lua)

        for spec_id, path in specs.items():
            spec_path = self.bundle_dir / path
            spec_path.parent.mkdir(parents=True, exist_ok=True)
            spec_lua = f"""IDENTITY = "{spec_id}"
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
            spec_path.write_text(spec_lua)

        return self.bundle_dir

    def run_install(self, manifest: Path):
        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install",
            "--manifest",
            str(manifest),
        ]
        return test_config.run(
            cmd,
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )

    def test_local_bundle_not_copied_to_cache(self):
        """Local bundles (local. prefix) are used in-situ, not copied to cache."""
        bundle_path = self.create_local_bundle(
            "local.helpers@v1", {"local.tool@v1": "specs/tool.lua"}
        )

        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{
        spec = "local.tool@v1",
        bundle = {{
            identity = "local.helpers@v1",
            source = "{self.lua_path(bundle_path)}",
        }},
    }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Verify bundle was NOT copied to cache
        bundle_cache = self.cache_root / "specs" / "local.helpers@v1"
        self.assertFalse(
            bundle_cache.exists(),
            f"Local bundle should not be cached at {bundle_cache}",
        )

    def test_local_bundle_spec_execution_works(self):
        """Specs from local bundles execute correctly from source directory."""
        # Create bundle with spec that logs to stderr (local specs are USER_MANAGED)
        specs_dir = self.bundle_dir / "specs"
        specs_dir.mkdir(parents=True, exist_ok=True)

        bundle_lua = """BUNDLE = "local.test@v1"
SPECS = {
  ["local.marker@v1"] = "specs/marker.lua"
}
"""
        (self.bundle_dir / "envy-bundle.lua").write_text(bundle_lua)

        # local. specs are USER_MANAGED, so SETUP pair verbs get (pkg_dir, options)
        spec_lua = """IDENTITY = "local.marker@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      envy.info("local bundle spec executed successfully")
    end,
  },
}

"""
        (specs_dir / "marker.lua").write_text(spec_lua)

        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{
        spec = "local.marker@v1",
        setup = {{ "main" }},
        bundle = {{
            identity = "local.test@v1",
            source = "{self.lua_path(self.bundle_dir)}",
        }},
    }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertIn("local bundle spec executed successfully", result.stderr)

    def test_local_bundle_only_dependency_in_situ(self):
        """Pure local bundle dependency (no spec) uses in-situ."""
        # Create bundle with helper file
        lib_dir = self.bundle_dir / "lib"
        lib_dir.mkdir(parents=True, exist_ok=True)
        specs_dir = self.bundle_dir / "specs"
        specs_dir.mkdir(parents=True, exist_ok=True)

        bundle_lua = """BUNDLE = "local.helpers@v1"
SPECS = {
  ["local.dummy@v1"] = "specs/dummy.lua"
}
"""
        (self.bundle_dir / "envy-bundle.lua").write_text(bundle_lua)

        dummy_lua = """IDENTITY = "local.dummy@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
    end,
  },
}

"""
        (specs_dir / "dummy.lua").write_text(dummy_lua)

        helper_lua = """HELPER_VERSION = "1.0.0"
"""
        (lib_dir / "helper.lua").write_text(helper_lua)

        # Create spec that depends on local bundle and uses loadenv_spec
        consumer_spec = f"""IDENTITY = "local.consumer@v1"
DEPENDENCIES = {{
  {{
    bundle = "local.helpers@v1",
    source = "{self.lua_path(self.bundle_dir)}",
    needed_by = "check",
  }},
}}

USER_MANAGED = true
SETUP = {{
  main = {{
    CHECK = function(pkg_dir, options)
      local helper = envy.loadenv_spec("local.helpers@v1", "lib.helper")
      return helper.HELPER_VERSION == "1.0.0"
    end,
    INSTALL = function(pkg_dir, options)
    end,
  }},
}}

"""
        consumer_path = self.test_dir / "consumer.lua"
        consumer_path.write_text(consumer_spec)

        manifest = self.create_manifest(
            f"""
PACKAGES = {{
    {{ spec = "local.consumer@v1", source = "{self.lua_path(consumer_path)}" }},
}}
"""
        )

        result = self.run_install(manifest=manifest)

        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        # Verify bundle was NOT cached
        bundle_cache = self.cache_root / "specs" / "local.helpers@v1"
        self.assertFalse(
            bundle_cache.exists(),
            f"Local bundle dependency should not be cached at {bundle_cache}",
        )


class TestLocalPathBundleEdits(EnvyTestCase):
    """A bundle at a local path is read in place, whatever its namespace (#410)."""

    IDENTITY = "test.edited@r0"

    def write_bundle(self, root: Path, marker: str) -> Path:
        (root / "specs").mkdir(parents=True, exist_ok=True)
        (root / "envy-bundle.lua").write_text(
            f'BUNDLE = "{self.IDENTITY}"\nSPECS = {{ ["test.t@r0"] = "specs/t.lua" }}\n',
            encoding="utf-8",
        )
        (root / "specs" / "t.lua").write_text(
            'IDENTITY = "test.t@r0"\nUSER_MANAGED = true\n'
            f'SETUP = {{ main = {{ CHECK = function() envy.info("{marker}") return true end,'
            " INSTALL = function() end } }\n",
            encoding="utf-8",
        )
        return root

    def manifest(self, source: Path) -> Path:
        return self.write_manifest(
            f'BUNDLES = {{ b = {{ identity = "{self.IDENTITY}", '
            f'source = "{self.lua_path(source)}" }} }}\n'
            'PACKAGES = { { spec = "test.t@r0", bundle = "b", setup = { "main" } } }\n'
        )

    def test_directory_edit_lands_on_the_next_run(self):
        root = self.write_bundle(self.make_temp_dir("bundle"), "marker-one")
        manifest = self.manifest(root)
        first = self.install(manifest)
        self.assertEqual(0, first.returncode, first.stderr)
        self.assertIn("marker-one", first.stderr)

        self.write_bundle(root, "marker-two")
        second = self.install(manifest)
        self.assertEqual(0, second.returncode, second.stderr)
        self.assertIn("marker-two", second.stderr)
        self.assertEqual([], self.spec_entries(self.IDENTITY), "copied into the cache")


class TestBundleFetchRemote(EnvyTestCase):
    """A remote bundle is a package: same section, progress bar, and outcome row."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")

        bundle_src = self.test_dir / "src"
        bundle_src.mkdir()
        create_simple_bundle(bundle_src)

        self.serve_dir = self.test_dir / "serve"
        self.serve_dir.mkdir()
        with tarfile.open(self.serve_dir / "bundle.tar.gz", "w:gz") as tf:
            for path in sorted(bundle_src.rglob("*")):
                tf.add(path, arcname=str(path.relative_to(bundle_src)))

        handler = partial(_QuietHandler, directory=str(self.serve_dir))
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        self.server_thread = test_config.serve_in_thread(self.server)
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}/bundle.tar.gz"

    def tearDown(self):
        self.server.shutdown()
        self.server_thread.join(timeout=5)
        self.server.server_close()

    def run_install(self, manifest: Path):
        return test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(self.cache_root),
                "install",
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )

    def write_manifest(self, packages: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(
            make_manifest(
                f"""
BUNDLES = {{
    toolchain = {{
        identity = "test.simple-bundle@v1",
        source = "{self.url}",
    }},
}}

PACKAGES = {{
{packages}
}}
"""
            ),
            encoding="utf-8",
        )
        return manifest_path

    def test_remote_bundle_reports_outcome(self):
        """Fetch reports 'installed'; the warm cache reports 'cache hit'."""
        manifest_path = self.write_manifest(
            '    { spec = "test.spec_a@v1", bundle = "toolchain", setup = { "main" } },'
        )

        first = self.run_install(manifest_path)
        self.assertEqual(first.returncode, 0, f"stderr: {first.stderr}")
        self.assertRegex(first.stderr, r"\[test\.simple-bundle@v1\] installed \(\d+\.\ds\)")

        second = self.run_install(manifest_path)
        self.assertEqual(second.returncode, 0, f"stderr: {second.stderr}")
        self.assertIn("[test.simple-bundle@v1] cache hit", second.stderr)

    def test_shared_remote_bundle_reports_one_row(self):
        """Two specs from one bundle share one bundle package, so one outcome row."""
        manifest_path = self.write_manifest(
            '    { spec = "test.spec_a@v1", bundle = "toolchain", setup = { "main" } },\n'
            '    { spec = "test.spec_b@v1", bundle = "toolchain", setup = { "main" } },'
        )

        result = self.run_install(manifest_path)
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")
        self.assertNotIn("cache hit", result.stderr)

        # Outcome rows only: a slow run also emits throttled progress lines, which the
        # non-TTY fallback renderer prints with a doubled "[[identity]]" label.
        outcome_rows = re.findall(
            r"^\[test\.simple-bundle@v1\] (?:installed|cache hit)",
            result.stderr,
            re.MULTILINE,
        )
        self.assertEqual(1, len(outcome_rows), result.stderr)

    def test_remote_bundle_outcome_is_traced(self):
        """The bundle emits the same pkg_outcome trace event packages emit."""
        manifest_path = self.write_manifest(
            '    { spec = "test.spec_a@v1", bundle = "toolchain", setup = { "main" } },'
        )
        trace_path = self.test_dir / "trace.jsonl"

        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(self.cache_root),
                f"--trace=file:{trace_path}",
                "install",
                "--manifest",
                str(manifest_path),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        outcomes = {
            e.spec: e.raw["outcome"]
            for e in TraceParser(trace_path).filter_by_event("pkg_outcome")
        }
        self.assertEqual("bundle_fetched", outcomes.get("test.simple-bundle@v1"), outcomes)


@unittest.skipIf(shutil.which("git") is None, "git binary not available")
class TestBundleFetchGit(EnvyTestCase):
    """A git bundle takes the same package path as a remote one."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")

        repo = self.test_dir / "work"
        repo.mkdir()
        create_simple_bundle(repo)
        for args in (
            ("init", "-b", "main"),
            ("add", "-A"),
            ("commit", "-m", "bundle"),
        ):
            subprocess.run(
                [
                    "git",
                    "-c",
                    "user.name=envy-test",
                    "-c",
                    "user.email=envy@test.invalid",
                    *args,
                ],
                cwd=repo,
                capture_output=True,
                check=True,
            )

        # A .git-suffixed path is classified as the git scheme (see uri_classify).
        self.repo = self.test_dir / "bundle.git"
        subprocess.run(
            ["git", "clone", "--bare", str(repo), str(self.repo)],
            capture_output=True,
            check=True,
        )

    def test_git_bundle_reports_outcome(self):
        """Clone reports 'installed'; the warm cache reports 'cache hit'."""
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(
            make_manifest(
                f"""
BUNDLES = {{
    toolchain = {{
        identity = "test.simple-bundle@v1",
        source = "{self.repo.as_posix()}",
        ref = "main",
    }},
}}

PACKAGES = {{
    {{ spec = "test.spec_a@v1", bundle = "toolchain", setup = {{ "main" }} }},
}}
"""
            ),
            encoding="utf-8",
        )

        cmd = [
            str(self.envy),
            "--cache-root",
            str(self.cache_root),
            "install",
            "--manifest",
            str(manifest_path),
        ]

        first = test_config.run(cmd, cwd=self.project_root, capture_output=True, text=True)
        self.assertEqual(first.returncode, 0, f"stderr: {first.stderr}")
        self.assertRegex(first.stderr, r"\[test\.simple-bundle@v1\] installed \(\d+\.\ds\)")

        second = test_config.run(cmd, cwd=self.project_root, capture_output=True, text=True)
        self.assertEqual(second.returncode, 0, f"stderr: {second.stderr}")
        self.assertIn("[test.simple-bundle@v1] cache hit", second.stderr)


class TestLocalBundleSha256(EnvyTestCase):
    """A digest beside a local archive is checked, never quietly ignored."""

    def setUp(self):
        super().setUp()
        source = self.make_temp_dir("bundle")
        create_simple_bundle(source)
        self.archive = self.work / "b.tar.gz"
        with tarfile.open(self.archive, "w:gz") as tar:
            for path in sorted(source.rglob("*")):
                tar.add(path, arcname=path.relative_to(source).as_posix(), recursive=False)
        self.directory = source
        self.good = hashlib.sha256(self.archive.read_bytes()).hexdigest()

    def manifests(self, source: str, sha256: str) -> list[str]:
        """The three places a bundle's source is written, as manifest bodies."""
        fields = f'source = "{source}", sha256 = "{sha256}"'
        dependent = self.write_spec(
            "top.lua",
            'IDENTITY = "local.top@v1"\nDEPENDENCIES = {\n'
            f'  {{ bundle = "test.simple-bundle@v1", {fields} }} }}\n'
            "FETCH = function() end\nINSTALL = function() end\n",
        )
        decl = f'{{ identity = "test.simple-bundle@v1", {fields} }}'
        return [
            f"BUNDLES = {{ b = {decl} }}\n"
            'PACKAGES = { { spec = "test.spec_a@v1", bundle = "b" } }\n',
            f'PACKAGES = {{ {{ spec = "test.spec_a@v1", bundle = {decl} }} }}\n',
            f'PACKAGES = {{ {{ spec = "local.top@v1", source = "{dependent.name}" }} }}\n',
        ]

    def test_a_wrong_digest_fails_and_the_right_one_installs(self):
        for spelling in ("b.tar.gz", self.archive.as_uri()):
            for sha256, code in (("0" * 64, 1), (self.good, 0)):
                for i, body in enumerate(self.manifests(spelling, sha256)):
                    with self.subTest(spelling=spelling, code=code, form=i):
                        run = self.install(self.write_manifest(body))
                        self.assertEqual(code, run.returncode, run.stderr)
                        if code:
                            self.assertIn("SHA256 mismatch", run.stderr)

    def test_a_percent_in_the_projects_path_is_only_a_percent(self):
        """Jenkins names the workspace of branch feat/foo `feat%2Ffoo`."""
        project = self.work / "feat%2Ffoo"
        project.mkdir()
        shutil.copy(self.archive, project)
        for spelling in ("b.tar.gz", self.lua_path(project / "b.tar.gz")):
            with self.subTest(spelling=spelling):
                body = self.manifests(spelling, self.good)[0]
                run = self.install(self.write_manifest(body, project))
                self.assertEqual(0, run.returncode, run.stderr)
                test_config.rmtree(self.cache_root / "specs")  # keyed on the digest alone

    def test_a_directory_cannot_be_pinned(self):
        for i, body in enumerate(self.manifests(self.lua_path(self.directory), self.good)):
            with self.subTest(form=i):
                run = self.install(self.write_manifest(body))
                self.assertNotEqual(0, run.returncode, run.stdout)
                self.assertIn("is a directory; sha256 pins an archive", run.stderr)


class TestTwoProjectsOneCache(EnvyTestCase):
    """Two projects may give one bundle identity different bytes, from the same place in
    each: neither may be served the other's. Checkouts of one project still share."""

    def project(self, spec: str, bundle: str) -> Path:
        """A project whose bundle, `bundle`, is to hold local.<spec>@v1 alone."""
        root = self.make_temp_dir("project")
        (root / "specs").mkdir()
        (root / "specs" / "envy-bundle.lua").write_text(self.index(spec))
        (root / "specs" / "s.lua").write_text(self.body(spec))
        with tarfile.open(root / "specs.tar", "w") as tar:
            for f in ("envy-bundle.lua", "s.lua"):
                info = tarfile.TarInfo(f)  # no times: checkouts agree on the bytes
                info.size = (root / "specs" / f).stat().st_size
                tar.addfile(info, (root / "specs" / f).open("rb"))
        return self.write_manifest(
            f'BUNDLES = {{ b = {{ identity = "local.b@v1", source = {bundle} }} }}\n'
            f'PACKAGES = {{ {{ spec = "local.{spec}@v1", bundle = "b", setup = {{ "main" }} }},\n'
            f'  {{ spec = "local.dep@v1", source = "{self.lua_path(self.dep)}" }} }}\n', root)

    def setUp(self):
        super().setUp()
        self.dep = self.write_spec("dep.lua", self.body("dep") + "OPTIONS = { v = {} }\n")

    @staticmethod
    def index(spec: str) -> str:
        return f'BUNDLE = "local.b@v1"\nSPECS = {{ ["local.{spec}@v1"] = "s.lua" }}\n'

    @staticmethod
    def body(spec: str) -> str:
        return (f'IDENTITY = "local.{spec}@v1"\nUSER_MANAGED = true\nSETUP = {{ main = {{'
                " CHECK = function() return false end, INSTALL = function() end } }\n")

    def check(self, bundle, entries: int) -> None:
        """Projects x, x again and y all get their own bundle, in `entries` of them."""
        for spec in ("x", "x", "y"):
            run = self.install(self.project(spec, bundle(spec)))
            self.assertEqual(0, run.returncode, f"{spec}: {run.stderr}")
        self.assertEqual(entries, len(self.spec_entries("local.b@v1")))

    def fetch(self, body: str, dependencies: str = "") -> str:
        return (f"{{ dependencies = {{ {dependencies} }}, fetch = function(tmp)\n{body}\n"
                'envy.commit_fetch({ "envy-bundle.lua", "s.lua" }) end }')

    def test_an_archive_at_one_place(self):
        self.check(lambda _: '"specs.tar"', 2)

    def test_a_fetch_function_in_one_place(self):
        self.check(lambda spec: self.fetch(
            f"envy.write(tmp .. '/envy-bundle.lua', [==[{self.index(spec)}]==])\n"
            f"envy.write(tmp .. '/s.lua', [==[{self.body(spec)}]==])"), 2)

    def test_a_fetch_function_reading_its_project(self):
        self.check(lambda _: self.fetch(
            "envy.copy(envy.PROJECT_ROOT .. '/specs/envy-bundle.lua', tmp .. '/envy-bundle.lua')\n"
            "envy.copy(envy.PROJECT_ROOT .. '/specs/s.lua', tmp .. '/s.lua')"), 3)

    def test_a_fetch_functions_dependencies(self):
        dep = f'{{ spec = "local.dep@v1", source = "{self.lua_path(self.dep)}", options = {{ v = "%s" }} }}'
        body = (f"envy.write(tmp .. '/envy-bundle.lua', [==[{self.index('x')}]==])\n"
                f"envy.write(tmp .. '/s.lua', [==[{self.body('x')}]==])")
        for v in "112":
            run = self.install(self.project("x", self.fetch(body, dep % v)))
            self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(2, len(self.spec_entries("local.b@v1")))


if __name__ == "__main__":
    unittest.main()

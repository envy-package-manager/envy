"""Functional tests for weak dependency hash inclusion in cache keys."""

import hashlib
import io
import shutil
import subprocess
import tarfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import make_manifest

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


class TestWeakDepHash(EnvyTestCase):
    """Tests verifying resolved weak deps contribute to cache hash."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.specs_dir = self.make_temp_dir("specs_dir")

        # Create test archive and get its hash
        self.archive_path = self.specs_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)

        # Provider A for hash testing
        self.write_spec(
            "hash_provider_a.lua",
            """-- Provider A for hash testing
IDENTITY = "local.hash_provider_a@v1"

PRODUCTS = {{
  tool = "bin/tool_a",
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.write(install_dir .. "bin/tool_a", "")
end
""",
        )

        # Provider B for hash testing (different identity, same product)
        self.write_spec(
            "hash_provider_b.lua",
            """-- Provider B for hash testing (different identity, same product)
IDENTITY = "local.hash_provider_b@v1"

PRODUCTS = {{
  tool = "bin/tool_b",
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.write(install_dir .. "bin/tool_b", "")
end
""",
        )

        # Consumer with weak product dependency for hash testing
        self.write_spec(
            "hash_consumer_weak.lua",
            """-- Consumer with weak product dependency for hash testing
IDENTITY = "local.hash_consumer_weak@v1"

-- Note: weak fallback source must be relative to THIS recipe's location
DEPENDENCIES = {{
  {{
    product = "tool",
    weak = {{
      spec = "local.hash_provider_a@v1",
      source = "hash_provider_a.lua",  -- Relative to this recipe's directory
    }},
  }},
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
""",
        )

        # Provider for aaa_tool
        self.write_spec(
            "hash_provider_aaa.lua",
            """-- Provider for aaa_tool
IDENTITY = "local.hash_provider_aaa@v1"

PRODUCTS = {{
  aaa_tool = "bin/aaa",
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.write(install_dir .. "bin/aaa", "")
end
""",
        )

        # Provider for zzz_tool
        self.write_spec(
            "hash_provider_zzz.lua",
            """-- Provider for zzz_tool
IDENTITY = "local.hash_provider_zzz@v1"

PRODUCTS = {{
  zzz_tool = "bin/zzz",
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.write(install_dir .. "bin/zzz", "")
end
""",
        )

        # Consumer with multiple weak dependencies for hash testing
        self.write_spec(
            "hash_consumer_multi_weak.lua",
            """-- Consumer with multiple weak dependencies for hash testing
IDENTITY = "local.hash_consumer_multi@v1"

DEPENDENCIES = {{
  {{
    product = "zzz_tool",  -- Sorts last alphabetically
    weak = {{
      spec = "local.hash_provider_zzz@v1",
      source = "hash_provider_zzz.lua",
    }},
  }},
  {{
    product = "aaa_tool",  -- Sorts first alphabetically
    weak = {{
      spec = "local.hash_provider_aaa@v1",
      source = "hash_provider_aaa.lua",
    }},
  }},
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
end
""",
        )

    def write_spec(self, name: str, content: str) -> Path:
        """Write spec to temp directory with placeholders substituted."""
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
            SPECS_DIR=self.specs_dir.as_posix(),
        )
        path = self.specs_dir / name
        path.write_text(spec_content, encoding="utf-8")
        return path

    def lua_path(self, name: str) -> str:
        return (self.specs_dir / name).as_posix()

    def manifest(self, content: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def run_envy(self, args):
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), *args]
        return test_config.run(
            cmd, cwd=self.project_root, capture_output=True, text=True
        )

    def get_cache_variant_dirs(self, identity: str):
        """Return all variant subdirectories for a given identity."""
        identity_dir = self.cache_root / "packages" / identity
        if not identity_dir.exists():
            return []
        # Return variant subdirectories (platform-arch-blake3-HASH)
        return list(identity_dir.iterdir())

    def extract_hash_from_variant_dir(self, variant_dir: Path) -> str:
        """Extract hash from variant directory name (format: platform-arch-blake3-HASH)."""
        name = variant_dir.name
        # Variant format: darwin-arm64-blake3-abc123
        if "-blake3-" in name:
            return name.split("-blake3-")[1]
        return name

    def test_different_weak_provider_produces_different_hash(self):
        """Different resolved providers for weak dep should produce different cache hashes."""
        # Scenario 1: provider_a satisfies weak dep
        manifest1 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_a@v1",
    source = "{self.lua_path("hash_provider_a.lua")}",
  }},
  {{
    spec = "local.hash_consumer_weak@v1",
    source = "{self.lua_path("hash_consumer_weak.lua")}",
  }},
}}
"""
        )

        result1 = self.run_envy(["install", "--manifest", str(manifest1)])
        self.assertEqual(result1.returncode, 0, result1.stderr)

        # Get hash for consumer with provider_a
        variant_dirs_1 = self.get_cache_variant_dirs("local.hash_consumer_weak@v1")
        self.assertEqual(len(variant_dirs_1), 1, "Expected exactly one variant dir")
        hash_1 = self.extract_hash_from_variant_dir(variant_dirs_1[0])

        # Clean cache
        shutil.rmtree(self.cache_root)
        self.cache_root.mkdir()

        # Scenario 2: provider_b satisfies weak dep (different provider)
        manifest2 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_b@v1",
    source = "{self.lua_path("hash_provider_b.lua")}",
  }},
  {{
    spec = "local.hash_consumer_weak@v1",
    source = "{self.lua_path("hash_consumer_weak.lua")}",
  }},
}}
"""
        )

        result2 = self.run_envy(["install", "--manifest", str(manifest2)])
        self.assertEqual(result2.returncode, 0, result2.stderr)

        # Get hash for consumer with provider_b
        variant_dirs_2 = self.get_cache_variant_dirs("local.hash_consumer_weak@v1")
        self.assertEqual(len(variant_dirs_2), 1, "Expected exactly one variant dir")
        hash_2 = self.extract_hash_from_variant_dir(variant_dirs_2[0])

        # Hashes must be different
        self.assertNotEqual(
            hash_1,
            hash_2,
            f"Different weak providers should produce different hashes: {hash_1} vs {hash_2}",
        )

    def test_weak_dep_fallback_contributes_to_hash(self):
        """When weak dep uses fallback, fallback identity contributes to hash."""
        # Scenario 1: fallback is used (no provider in manifest)
        manifest1 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_consumer_weak@v1",
    source = "{self.lua_path("hash_consumer_weak.lua")}",
  }},
}}
"""
        )

        result1 = self.run_envy(["install", "--manifest", str(manifest1)])
        self.assertEqual(result1.returncode, 0, result1.stderr)

        variant_dirs_1 = self.get_cache_variant_dirs("local.hash_consumer_weak@v1")
        self.assertEqual(len(variant_dirs_1), 1, "Expected exactly one variant dir")
        hash_with_fallback = self.extract_hash_from_variant_dir(variant_dirs_1[0])

        # Clean cache
        shutil.rmtree(self.cache_root)
        self.cache_root.mkdir()

        # Scenario 2: provider_b from registry (not fallback)
        manifest2 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_b@v1",
    source = "{self.lua_path("hash_provider_b.lua")}",
  }},
  {{
    spec = "local.hash_consumer_weak@v1",
    source = "{self.lua_path("hash_consumer_weak.lua")}",
  }},
}}
"""
        )

        result2 = self.run_envy(["install", "--manifest", str(manifest2)])
        self.assertEqual(result2.returncode, 0, result2.stderr)

        variant_dirs_2 = self.get_cache_variant_dirs("local.hash_consumer_weak@v1")
        self.assertEqual(len(variant_dirs_2), 1, "Expected exactly one variant dir")
        hash_with_registry = self.extract_hash_from_variant_dir(variant_dirs_2[0])

        # Hashes must be different (fallback vs registry provider)
        self.assertNotEqual(
            hash_with_fallback,
            hash_with_registry,
            "Fallback vs registry provider should produce different hashes",
        )

    def test_multiple_weak_deps_sorted_in_hash(self):
        """Multiple weak deps should be sorted deterministically in hash."""
        manifest = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_zzz@v1",
    source = "{self.lua_path("hash_provider_zzz.lua")}",
  }},
  {{
    spec = "local.hash_provider_aaa@v1",
    source = "{self.lua_path("hash_provider_aaa.lua")}",
  }},
  {{
    spec = "local.hash_consumer_multi@v1",
    source = "{self.lua_path("hash_consumer_multi_weak.lua")}",
  }},
}}
"""
        )

        result = self.run_envy(["install", "--manifest", str(manifest)])
        self.assertEqual(result.returncode, 0, result.stderr)

        # Run twice with providers in different manifest order
        variant_dirs_1 = self.get_cache_variant_dirs("local.hash_consumer_multi@v1")
        self.assertEqual(len(variant_dirs_1), 1)
        hash_1 = self.extract_hash_from_variant_dir(variant_dirs_1[0])

        # Clean and re-run with reversed manifest order
        shutil.rmtree(self.cache_root)
        self.cache_root.mkdir()

        manifest2 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_aaa@v1",
    source = "{self.lua_path("hash_provider_aaa.lua")}",
  }},
  {{
    spec = "local.hash_provider_zzz@v1",
    source = "{self.lua_path("hash_provider_zzz.lua")}",
  }},
  {{
    spec = "local.hash_consumer_multi@v1",
    source = "{self.lua_path("hash_consumer_multi_weak.lua")}",
  }},
}}
"""
        )

        result2 = self.run_envy(["install", "--manifest", str(manifest2)])
        self.assertEqual(result2.returncode, 0, result2.stderr)

        variant_dirs_2 = self.get_cache_variant_dirs("local.hash_consumer_multi@v1")
        self.assertEqual(len(variant_dirs_2), 1)
        hash_2 = self.extract_hash_from_variant_dir(variant_dirs_2[0])

        # Hashes must be identical (deterministic sorting)
        self.assertEqual(
            hash_1,
            hash_2,
            f"Hash should be deterministic regardless of manifest order: {hash_1} vs {hash_2}",
        )

    def test_ref_only_dep_contributes_to_hash(self):
        """Ref-only product dependency should contribute resolved identity to hash."""
        # Consumer with ref-only dep
        consumer_path = self.write_spec(
            "hash_consumer_refonly.lua",
            """-- Consumer with ref-only dep (no recipe, no source)
IDENTITY = "local.hash_consumer_refonly@v1"

DEPENDENCIES = {{
  {{
    product = "tool",
    -- No recipe, no source - ref-only
  }},
}}

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}",
}}

INSTALL = function(ctx)
end
""",
        )

        # Scenario 1: provider_a satisfies ref-only dep
        manifest1 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_a@v1",
    source = "{self.lua_path("hash_provider_a.lua")}",
  }},
  {{
    spec = "local.hash_consumer_refonly@v1",
    source = "{consumer_path.as_posix()}",
  }},
}}
"""
        )

        result1 = self.run_envy(["install", "--manifest", str(manifest1)])
        self.assertEqual(result1.returncode, 0, result1.stderr)

        variant_dirs_1 = self.get_cache_variant_dirs("local.hash_consumer_refonly@v1")
        self.assertEqual(len(variant_dirs_1), 1)
        hash_1 = self.extract_hash_from_variant_dir(variant_dirs_1[0])

        # Clean cache
        shutil.rmtree(self.cache_root)
        self.cache_root.mkdir()

        # Scenario 2: provider_b satisfies ref-only dep
        manifest2 = self.manifest(
            f"""
PACKAGES = {{
  {{
    spec = "local.hash_provider_b@v1",
    source = "{self.lua_path("hash_provider_b.lua")}",
  }},
  {{
    spec = "local.hash_consumer_refonly@v1",
    source = "{consumer_path.as_posix()}",
  }},
}}
"""
        )

        result2 = self.run_envy(["install", "--manifest", str(manifest2)])
        self.assertEqual(result2.returncode, 0, result2.stderr)

        variant_dirs_2 = self.get_cache_variant_dirs("local.hash_consumer_refonly@v1")
        self.assertEqual(len(variant_dirs_2), 1)
        hash_2 = self.extract_hash_from_variant_dir(variant_dirs_2[0])

        # Different providers should produce different hashes
        self.assertNotEqual(
            hash_1,
            hash_2,
            f"Different ref-only providers should produce different hashes: {hash_1} vs {hash_2}",
        )

    def transitive_variants(self, edge: str) -> list:
        """local.hash_consumer_chain@v1 -> (edge) local.hash_mid@v1 -> `tool`, installed
        once with each `tool` provider into one shared cache; returns the consumer's
        variant dirs."""
        self.write_spec(
            "hash_mid.lua",
            """IDENTITY = "local.hash_mid@v1"
DEPENDENCIES = {{ {{ product = "tool" }} }}
PRODUCTS = {{ mid_tool = "bin/mid" }}
FETCH = {{ source = "{ARCHIVE_PATH}", sha256 = "{ARCHIVE_HASH}" }}
INSTALL = function(install_dir) envy.write(install_dir .. "bin/mid", "") end
""",
        )
        self.write_spec(
            "hash_consumer_chain.lua",
            'IDENTITY = "local.hash_consumer_chain@v1"\n'
            "DEPENDENCIES = {{ " + edge + " }}\n"
            'FETCH = {{ source = "{ARCHIVE_PATH}", sha256 = "{ARCHIVE_HASH}" }}\n'
            "INSTALL = function() end\n",
        )
        for provider in ("a", "b"):
            manifest = self.manifest(
                f"""
PACKAGES = {{
  {{ spec = "local.hash_provider_{provider}@v1",
     source = "{self.lua_path(f"hash_provider_{provider}.lua")}" }},
  {{ spec = "local.hash_mid@v1", source = "{self.lua_path("hash_mid.lua")}" }},
  {{ spec = "local.hash_consumer_chain@v1",
     source = "{self.lua_path("hash_consumer_chain.lua")}" }},
}}
"""
            )
            result = self.run_envy(["install", "--manifest", str(manifest)])
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(2, len(self.get_cache_variant_dirs("local.hash_mid@v1")))
        return self.get_cache_variant_dirs("local.hash_consumer_chain@v1")

    def test_transitive_provider_contributes_to_hash(self):
        """A provider two hops away splits the consumer's cache entry: the hello/bye case."""
        variants = self.transitive_variants('{{ product = "mid_tool" }}')
        self.assertEqual(2, len(variants), variants)

    def test_bundle_identity_is_not_in_the_hash(self):
        """A bundle carries specs; its own identity is not a dependency of theirs."""
        bundle = self.test_dir / "bundle"
        (bundle / "specs").mkdir(parents=True)
        (bundle / "specs" / "thing.lua").write_text(
            'IDENTITY = "acme.thing@v1"\n'
            f'FETCH = {{ source = "{self.archive_path.as_posix()}", '
            f'sha256 = "{self.archive_hash}" }}\n'
            "INSTALL = function() end\n",
            encoding="utf-8",
        )
        for version in ("v1", "v2"):
            (bundle / "envy-bundle.lua").write_text(
                f'BUNDLE = "acme.bundle@{version}"\n'
                'SPECS = { ["acme.thing@v1"] = "specs/thing.lua" }\n',
                encoding="utf-8",
            )
            manifest = self.manifest(
                f"""BUNDLES = {{ b = {{ identity = "acme.bundle@{version}",
                                     source = "{bundle.as_posix()}" }} }}
PACKAGES = {{ {{ spec = "acme.thing@v1", bundle = "b" }} }}
"""
            )
            result = self.run_envy(["install", "--manifest", str(manifest)])
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(1, len(self.get_cache_variant_dirs("acme.thing@v1")))

    def test_strong_dep_contributes_its_hash(self):
        """A strong edge names its spec, not what that spec's own references resolved to."""
        variants = self.transitive_variants(
            '{{ spec = "local.hash_mid@v1", source = "hash_mid.lua" }}'
        )
        self.assertEqual(2, len(variants), variants)


if __name__ == "__main__":
    unittest.main()

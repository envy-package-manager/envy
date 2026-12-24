"""Functional tests for 'envy export' and 'envy import' commands."""

import hashlib
import io
import os
import random
import shutil
import sys
import tarfile
import tempfile
import time
import unittest
import zipfile
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import make_manifest, parse_export_line

TEST_ARCHIVE_FILES = {
    "root/file1.txt": "Root file content\n",
    "root/file2.txt": "Another root file\n",
    "root/subdir1/file3.txt": "Subdirectory file\n",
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


def snapshot_tree(root: Path) -> dict[str, bytes]:
    """Snapshot a directory tree: {relative_path: file_contents} for all regular files."""
    tree = {}
    for dirpath, _, filenames in os.walk(root):
        for f in filenames:
            full = Path(dirpath) / f
            rel = full.relative_to(root)
            tree[rel.as_posix()] = full.read_bytes()
    return tree


class TestExportImport(EnvyTestCase):
    """Tests for 'envy export' and 'envy import' commands."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.output_dir = self.make_temp_dir("output_dir")

        # Create test archive
        self.archive_path = self.test_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)
        self._write_specs()

    def _write_specs(self):
        archive_lua_path = self.archive_path.as_posix()

        specs = {
            "exportable_pkg.lua": f'''IDENTITY = "local.exportable_pkg@v1"
EXPORTABLE = true

FETCH = {{
  source = "{archive_lua_path}",
  sha256 = "{self.archive_hash}"
}}

STAGE = {{strip = 1}}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  if envy.PLATFORM == "windows" then
    envy.run([[Set-Content -Path built.txt -Value "built"]], {{ shell = ENVY_SHELL.POWERSHELL }})
  else
    envy.run([[echo 'built' > built.txt]])
  end
end
''',
            "default_pkg.lua": f'''IDENTITY = "local.default_pkg@v1"

FETCH = {{
  source = "{archive_lua_path}",
  sha256 = "{self.archive_hash}"
}}

STAGE = {{strip = 1}}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  if envy.PLATFORM == "windows" then
    envy.run([[Set-Content -Path built.txt -Value "built"]], {{ shell = ENVY_SHELL.POWERSHELL }})
  else
    envy.run([[echo 'built' > built.txt]])
  end
end
''',
        }

        for name, content in specs.items():
            (self.test_dir / name).write_text(content, encoding="utf-8")

    @staticmethod
    def lua_path(path: Path) -> str:
        return path.as_posix()

    def create_manifest(self, content: str) -> Path:
        manifest_path = self.test_dir / "envy.lua"
        manifest_path.write_text(make_manifest(content), encoding="utf-8")
        return manifest_path

    def run_envy(self, *args, cwd=None):
        cmd = [str(self.envy), "--cache-root", str(self.cache_root), *args]
        return test_config.run(
            cmd,
            cwd=cwd or self.project_root,
            capture_output=True,
            text=True,
        )

    def _install_and_export(self, spec_name, identity, manifest):
        """Install a package and export it. Returns (install_result, export_result)."""
        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        export = self.run_envy(
            "export",
            identity,
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        return install, export

    def test_export_single_package(self):
        """Export a single EXPORTABLE=true package, verify archive created."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "exportable_pkg.lua", "local.exportable_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # Verify archive was created
        sha_hex, archive_path = parse_export_line(export.stdout)
        self.assertEqual(len(sha_hex), 64, f"Expected 64-char SHA256, got: {sha_hex}")
        self.assertTrue(archive_path.exists(), f"Archive not found: {archive_path}")
        self.assertTrue(
            archive_path.name.startswith("local.exportable_pkg@v1-"),
            f"Unexpected filename: {archive_path.name}",
        )
        self.assertTrue(
            archive_path.name.endswith(".tar.zst"),
            f"Expected .tar.zst extension: {archive_path.name}",
        )

    def test_exported_archive_states_its_totals(self):
        """Export counts against the totals it walked its source for, then ends the archive
        in a trailer stating them, so extracting it counts against them too; any zstd
        decoder steps over the trailer."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )
        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        env = os.environ.copy()
        env["TERM"] = "dumb"
        env["ENVY_TEST_FALLBACK_THROTTLE_MS"] = "0"
        export = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(self.cache_root),
                "export",
                "local.exportable_pkg@v1",
                "-o",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
            env=env,
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")
        _, archive_path = parse_export_line(export.stdout)
        export_rows = [
            ln.strip()
            for ln in export.stderr.splitlines()
            if "[local.exportable_pkg@v1]" in ln and " files" in ln
        ]
        self.assertTrue(export_rows, f"export drew no archive row: {export.stderr}")
        for row in export_rows:
            self.assertRegex(row, r" \d/4 files \S+/\S+")
        self.assertRegex(export_rows[-1], r" 4/4 files (\S+)/\1: 100\.0%$")

        dest = self.make_temp_dir("extracted")
        result = test_config.run(
            [str(self.envy), "extract", str(archive_path), str(dest)],
            capture_output=True,
            text=True,
            env=env,
        )
        self.assertEqual(result.returncode, 0, f"extract failed: {result.stderr}")
        rows = [ln.strip() for ln in result.stderr.splitlines() if "[extract]" in ln]
        self.assertTrue(rows, f"extract drew no progress row: {result.stderr}")
        files = [p for p in dest.rglob("*") if p.is_file()]
        self.assertEqual(4, len(files), files)  # three staged files and built.txt
        self.assertIn("4/4 files", rows[-1])

        if zstd := shutil.which("zstd"):
            check = test_config.run([zstd, "-tq", str(archive_path)], capture_output=True)
            self.assertEqual(check.returncode, 0, check.stderr)

    def test_export_default_package(self):
        """Export a default (non-EXPORTABLE) package produces fetch archive."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "default_pkg.lua", "local.default_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        _, archive_path = parse_export_line(export.stdout)
        self.assertTrue(archive_path.exists())
        self.assertTrue(archive_path.name.startswith("local.default_pkg@v1-"))

    def test_export_all_packages(self):
        """Export all packages when no query specified."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }},
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        export = self.run_envy(
            "export",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # Should have two archive paths in stdout
        lines = [l for l in export.stdout.strip().split("\n") if l.strip()]
        self.assertEqual(len(lines), 2, f"Expected 2 archives, got: {lines}")

    def test_export_output_dir(self):
        """Verify -o flag places archives in specified directory."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "exportable_pkg.lua", "local.exportable_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0)

        _, archive_path = parse_export_line(export.stdout)
        self.assertEqual(
            archive_path.parent,
            self.output_dir,
            f"Archive should be in output dir: {archive_path}",
        )

    def test_export_no_match_error(self):
        """Export with non-matching query produces error."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0)

        export = self.run_envy(
            "export",
            "nonexistent",
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 1)
        self.assertIn("not found in manifest", export.stderr.lower())

    def test_import_exported_package(self):
        """Export then import: verify package path is printed and usable."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "exportable_pkg.lua", "local.exportable_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")
        _, archive_path = parse_export_line(export.stdout)

        # Delete cache and reimport
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                str(archive_path),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, f"import failed: {result.stderr}")

        pkg_path = Path(result.stdout.strip())
        self.assertTrue(
            pkg_path.exists(),
            f"Imported package path should exist: {pkg_path}",
        )
    def test_import_roundtrip_exportable(self):
        """Export EXPORTABLE package, wipe, import: every file restored byte-identical."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        # Find the installed package path via `envy package`
        pkg_result = self.run_envy(
            "package",
            "local.exportable_pkg@v1",
            "--manifest",
            str(manifest),
        )
        self.assertEqual(
            pkg_result.returncode, 0, f"package failed: {pkg_result.stderr}"
        )
        original_pkg_path = Path(pkg_result.stdout.strip())

        # Snapshot the pkg/ tree before export
        before = snapshot_tree(original_pkg_path)
        self.assertTrue(len(before) > 0, "Package dir should have files")

        # Export
        export = self.run_envy(
            "export",
            "local.exportable_pkg@v1",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")
        _, archive_path = parse_export_line(export.stdout)

        # Import into fresh cache
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                str(archive_path),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, f"import failed: {result.stderr}")

        imported_pkg_path = Path(result.stdout.strip())
        after = snapshot_tree(imported_pkg_path)

        self.assertEqual(
            sorted(before.keys()),
            sorted(after.keys()),
            f"File set mismatch.\n  before: {sorted(before.keys())}\n  after:  {sorted(after.keys())}",
        )
        for rel_path in before:
            self.assertEqual(
                before[rel_path],
                after[rel_path],
                f"Content mismatch for {rel_path}",
            )
    def test_import_roundtrip_fetch_only(self):
        """Export fetch-only package, wipe, import: fetch/ tree restored byte-identical."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        # Find the installed entry path — for fetch-only, the export archive contains fetch/
        # Use `envy package` to get the pkg_path, then go up to entry_path/fetch/
        pkg_result = self.run_envy(
            "package",
            "local.default_pkg@v1",
            "--manifest",
            str(manifest),
        )
        self.assertEqual(
            pkg_result.returncode, 0, f"package failed: {pkg_result.stderr}"
        )
        original_pkg_path = Path(pkg_result.stdout.strip())
        entry_path = original_pkg_path.parent
        fetch_path = entry_path / "fetch"

        # Snapshot the fetch/ tree before export
        before = snapshot_tree(fetch_path)
        self.assertTrue(len(before) > 0, "Fetch dir should have files")

        # Export (non-EXPORTABLE → fetch-only archive)
        export = self.run_envy(
            "export",
            "local.default_pkg@v1",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")
        _, archive_path = parse_export_line(export.stdout)

        # Import into fresh cache
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                str(archive_path),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, f"import failed: {result.stderr}")
        self.assertIn("fetch-only import", result.stdout)

        # The printed path is the entry dir; snapshot its fetch/ subdir
        imported_entry_path = Path(
            result.stdout.strip().split("fetch-only import: ")[1]
        )
        imported_fetch_path = imported_entry_path / "fetch"
        after = snapshot_tree(imported_fetch_path)

        self.assertEqual(
            sorted(before.keys()),
            sorted(after.keys()),
            f"File set mismatch.\n  before: {sorted(before.keys())}\n  after:  {sorted(after.keys())}",
        )
        for rel_path in before:
            self.assertEqual(
                before[rel_path],
                after[rel_path],
                f"Content mismatch for {rel_path}",
            )
    @unittest.skipIf(os.name == "nt", "Windows narrows archive names; see test_extract")
    def test_non_ascii_names_roundtrip_without_a_locale(self):
        """CI and cron run with LC_ALL=C or no LANG; a depot archive must not care."""
        spec = self.test_dir / "utf8.lua"
        spec.write_text(
            'IDENTITY = "local.utf8@v1"\nEXPORTABLE = true\nFETCH = function() end\n'
            'INSTALL = function(dir) envy.write(dir .. "na\\u{ef}ve.txt", "x") end\n',
            encoding="utf-8",
        )
        manifest = test_config.write_spec_manifest(self.test_dir, [("local.utf8@v1", spec)])
        env = {k: v for k, v in os.environ.items() if k != "LANG" and k[:3] != "LC_"}
        env["LC_ALL"] = "C"

        def envy(cache_root: Path, *args) -> str:
            result = test_config.run(
                [str(self.envy), f"--cache-root={cache_root}", *map(str, args)],
                capture_output=True,
                text=True,
                env=env,
            )
            self.assertEqual(0, result.returncode, result.stderr)
            return result.stdout

        envy(self.cache_root, "install", "--manifest", manifest)
        envy(self.cache_root, "export", "local.utf8@v1", "--manifest", manifest,
             "-o", self.output_dir)
        (archive,) = self.output_dir.glob("*.tar.zst")
        other = self.make_temp_dir("other_cache")
        envy(other, "import", archive)
        names = [p.name for p in other.rglob("*.txt")]
        self.assertEqual(["na\u00efve.txt"], names)

    def test_import_already_cached(self):
        """Importing a package that's already cached returns immediately."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "exportable_pkg.lua", "local.exportable_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0)
        _, archive_path = parse_export_line(export.stdout)

        # Import into the SAME cache (already has the package)
        result = self.run_envy("import", str(archive_path))
        self.assertEqual(result.returncode, 0, f"import failed: {result.stderr}")

        pkg_path = Path(result.stdout.strip())
        self.assertTrue(pkg_path.exists())

    def test_import_bad_extension_error(self):
        """Importing a file without .tar.zst extension fails."""
        bad_file = self.output_dir / "bad.tar.gz"
        bad_file.write_text("not a real archive")

        result = self.run_envy("import", str(bad_file))
        self.assertEqual(result.returncode, 1)
        self.assertIn(".tar.zst", result.stderr)

    def test_export_partial_match(self):
        """Export supports partial identity matching."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        # Use partial match (name only)
        export = self.run_envy(
            "export",
            "exportable_pkg",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        _, archive_path = parse_export_line(export.stdout)
        self.assertTrue(archive_path.exists())

    def test_import_fetch_only_package(self):
        """Import a fetch-only archive (EXPORTABLE=false), verify fetch-only message."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "default_pkg.lua", "local.default_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")
        _, archive_path = parse_export_line(export.stdout)

        # Import into fresh cache
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                str(archive_path),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, f"import failed: {result.stderr}")
        self.assertIn("fetch-only import", result.stdout)
    def test_import_dir(self):
        """Export 2 packages to dir, wipe cache, import --dir, verify both imported."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }},
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        export = self.run_envy(
            "export",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # Verify we got 2 archives
        archives = list(self.output_dir.glob("*.tar.zst"))
        self.assertEqual(len(archives), 2, f"Expected 2 archives, got: {archives}")

        # Wipe cache and import from directory
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                "--dir",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode, 0, f"import --dir failed: {result.stderr}"
        )

        # Verify both packages exist in the new cache via `envy package`
        for identity in ["local.exportable_pkg@v1", "local.default_pkg@v1"]:
            pkg_result = test_config.run(
                [
                    str(self.envy),
                    "--cache-root",
                    str(import_cache),
                    "package",
                    identity,
                    "--manifest",
                    str(manifest),
                ],
                cwd=self.project_root,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                pkg_result.returncode,
                0,
                f"package {identity} failed after import: {pkg_result.stderr}",
            )
            pkg_path = Path(pkg_result.stdout.strip())
            self.assertTrue(
                pkg_path.exists(),
                f"Imported package path should exist: {pkg_path}",
            )
    def test_import_dir_with_dependency(self):
        """Export package A (exportable), import --dir; engine builds from source."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }},
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        # Export only the exportable package
        export = self.run_envy(
            "export",
            "local.exportable_pkg@v1",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        archives = list(self.output_dir.glob("*.tar.zst"))
        self.assertEqual(len(archives), 1, f"Expected 1 archive, got: {archives}")

        # Import from directory into fresh cache
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                "--dir",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode, 0, f"import --dir failed: {result.stderr}"
        )

        # The imported package should be usable
        pkg_result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "package",
                "local.exportable_pkg@v1",
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            pkg_result.returncode,
            0,
            f"package lookup failed after import: {pkg_result.stderr}",
        )
    def test_import_dir_same_identity_different_options(self):
        """Same spec with different options produces distinct archives; both import correctly."""
        archive_lua_path = self.archive_path.as_posix()

        # Spec that writes option value into install dir
        variant_spec = f'''IDENTITY = "local.variant_pkg@v1"
EXPORTABLE = true

FETCH = {{
  source = "{archive_lua_path}",
  sha256 = "{self.archive_hash}"
}}

STAGE = {{strip = 1}}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  if envy.PLATFORM == "windows" then
    envy.run(string.format([[Set-Content -Path variant.txt -Value "%s"]], options.variant or "none"), {{ shell = ENVY_SHELL.POWERSHELL }})
  else
    envy.run(string.format([[echo '%s' > variant.txt]], options.variant or "none"))
  end
end
'''
        spec_path = self.test_dir / "variant_pkg.lua"
        spec_path.write_text(variant_spec, encoding="utf-8")

        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.variant_pkg@v1", source = "{self.lua_path(spec_path)}", options = {{ variant = "alpha" }} }},
    {{ spec = "local.variant_pkg@v1", source = "{self.lua_path(spec_path)}", options = {{ variant = "beta" }} }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        export = self.run_envy(
            "export",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # Both variants exported — same identity, different hashes
        archives = list(self.output_dir.glob("local.variant_pkg@v1-*.tar.zst"))
        self.assertEqual(
            len(archives),
            2,
            f"Expected 2 variant archives, got: {[a.name for a in archives]}",
        )

        # Verify archives have different hash prefixes in their filenames
        names = sorted(a.name for a in archives)
        self.assertNotEqual(
            names[0],
            names[1],
            "Different options must produce different archive filenames",
        )

        # Import both into fresh cache
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                "--dir",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode, 0, f"import --dir failed: {result.stderr}"
        )

        # Verify both variants installed by running install against the same manifest.
        # If both are cached from import, this succeeds immediately.
        install_result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "install",
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            install_result.returncode,
            0,
            f"install after import failed: {install_result.stderr}",
        )

    def test_display_labels_archives_and_both_imports_land_where_install_looks(self):
        """A DISPLAY label rides the archive name beside a bare one; `import <archive>` and
        `import --dir` both restore each, so install finds every entry without the source."""
        spec_path = self.test_dir / "labelled_pkg.lua"
        spec_path.write_text(
            (self.test_dir / "exportable_pkg.lua")
            .read_text(encoding="utf-8")
            .replace("local.exportable_pkg@v1", "local.labelled_pkg@v1")
            + 'OPTIONS = { variant = { type = "string", required = true } }\n'
            + 'DISPLAY = function(options) return "v/" .. options.variant end\n',
            encoding="utf-8",
        )
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }},
    {{ spec = "local.labelled_pkg@v1", source = "{self.lua_path(spec_path)}", options = {{ variant = "alpha" }} }},
    {{ spec = "local.labelled_pkg@v1", source = "{self.lua_path(spec_path)}", options = {{ variant = "beta" }} }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")
        export = self.run_envy(
            "export", "-o", str(self.output_dir), "--manifest", str(manifest)
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        archives = sorted(self.output_dir.glob("*.tar.zst"))
        entries = [
            "local.exportable_pkg@v1",
            "local.labelled_pkg~v-alpha@v1",
            "local.labelled_pkg~v-beta@v1",
        ]
        self.assertEqual(entries, [a.name[: a.name.index("@v1") + 3] for a in archives])

        self.archive_path.unlink()  # a miss would now fail to fetch

        def envy_in(cache_root, *args):
            return test_config.run(
                [str(self.envy), "--cache-root", str(cache_root), *(str(a) for a in args)],
                cwd=self.project_root,
                capture_output=True,
                text=True,
            )

        one_by_one = self.make_temp_dir("import_one")
        for archive in archives:
            result = envy_in(one_by_one, "import", archive)
            self.assertEqual(result.returncode, 0, f"import failed: {result.stderr}")

        from_dir = self.make_temp_dir("import_dir")
        result = envy_in(from_dir, "import", "--dir", self.output_dir, "--manifest", manifest)
        self.assertEqual(result.returncode, 0, f"import --dir failed: {result.stderr}")

        for cache_root in (one_by_one, from_dir):
            landed = sorted(p.name for p in (cache_root / "packages").iterdir())
            self.assertEqual(entries, landed)
            result = envy_in(cache_root, "install", "--manifest", manifest)
            self.assertEqual(result.returncode, 0, f"install after import: {result.stderr}")

    def test_import_dir_stale_hash_skipped(self):
        """Archive with valid identity but wrong hash is not imported."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        export = self.run_envy(
            "export",
            "local.exportable_pkg@v1",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # Rename the exported archive to have a wrong hash prefix
        archives = list(self.output_dir.glob("*.tar.zst"))
        self.assertEqual(len(archives), 1)
        original = archives[0]
        # Replace the blake3 hash with a fake one
        wrong_hash = (
            self.output_dir
            / "local.exportable_pkg@v1-darwin-arm64-blake3-0000000000000000.tar.zst"
        )
        original.rename(wrong_hash)

        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                "--dir",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        # Import succeeds — stale archive simply doesn't match any package's
        # depot query, so the package builds normally from source.
        self.assertEqual(
            result.returncode, 0, f"import --dir failed: {result.stderr}"
        )
    def test_import_dir_skips_unmatched(self):
        """Unrecognized .tar.zst in dir skipped with warning."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        export = self.run_envy(
            "export",
            "local.exportable_pkg@v1",
            "-o",
            str(self.output_dir),
            "--manifest",
            str(manifest),
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # Add an unrecognized .tar.zst file
        bogus = self.output_dir / "bogus-file.tar.zst"
        bogus.write_bytes(b"not a real archive")

        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                "--dir",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode, 0, f"import --dir failed: {result.stderr}"
        )

        # The bogus file should have been skipped (warning in stderr)
        self.assertIn("skipping", result.stderr.lower())
    def test_export_sha256_correctness(self):
        """Exported SHA256 in stdout matches actual archive file hash."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "exportable_pkg.lua", "local.exportable_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        sha_hex, archive_path = parse_export_line(export.stdout)
        actual_hash = hashlib.sha256(archive_path.read_bytes()).hexdigest()
        self.assertEqual(
            sha_hex,
            actual_hash,
            f"SHA256 mismatch: stdout={sha_hex}, file={actual_hash}",
        )

    def test_export_deterministic_order(self):
        """Multi-package export outputs lines in manifest order."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }},
    {{ spec = "local.default_pkg@v1", source = "{self.lua_path(self.test_dir)}/default_pkg.lua" }}
}}
'''
        )

        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, f"install failed: {install.stderr}")

        # Run export multiple times — order must be stable
        for _ in range(3):
            export = self.run_envy(
                "export",
                "-o",
                str(self.output_dir),
                "--manifest",
                str(manifest),
            )
            self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

            lines = [l for l in export.stdout.strip().split("\n") if l.strip()]
            self.assertEqual(len(lines), 2, f"Expected 2 lines, got: {lines}")

            _, first_path = parse_export_line(lines[0])
            _, second_path = parse_export_line(lines[1])
            self.assertIn(
                "local.exportable_pkg@v1",
                first_path.name,
                f"First line should be exportable_pkg, got: {first_path.name}",
            )
            self.assertIn(
                "local.default_pkg@v1",
                second_path.name,
                f"Second line should be default_pkg, got: {second_path.name}",
            )

    def test_export_stdout_as_import_checksums(self):
        """Export stdout (without --depot-prefix) works as import --checksums file."""
        manifest = self.create_manifest(
            f'''
PACKAGES = {{
    {{ spec = "local.exportable_pkg@v1", source = "{self.lua_path(self.test_dir)}/exportable_pkg.lua" }}
}}
'''
        )

        _, export = self._install_and_export(
            "exportable_pkg.lua", "local.exportable_pkg@v1", manifest
        )
        self.assertEqual(export.returncode, 0, f"export failed: {export.stderr}")

        # The export line is a checksums line as printed, path and all.
        sha_hex, _ = parse_export_line(export.stdout)
        checksums_path = self.test_dir / "checksums.txt"
        checksums_path.write_text(export.stdout, encoding="utf-8")

        # Import into fresh cache using --dir + --checksums
        import_cache = self.make_temp_dir("import_cache")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "import",
                "--dir",
                str(self.output_dir),
                "--checksums",
                str(checksums_path),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode,
            0,
            f"import --dir --checksums failed: {result.stderr}",
        )

        pkg_result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(import_cache),
                "package",
                "local.exportable_pkg@v1",
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            pkg_result.returncode,
            0,
            f"package lookup failed after import: {pkg_result.stderr}",
        )
        pkg_path = Path(pkg_result.stdout.strip())
        self.assertTrue(
            pkg_path.exists(),
            f"Imported package path should exist: {pkg_path}",
        )

        # That the names matched, not that nothing was looked up: a wrong hash is caught.
        checksums_path.write_text(export.stdout.replace(sha_hex, "0" * 64), encoding="utf-8")
        result = test_config.run(
            [
                str(self.envy),
                "--cache-root",
                str(self.make_temp_dir("import_cache2")),
                "import",
                "--dir",
                str(self.output_dir),
                "--checksums",
                str(checksums_path),
                "--manifest",
                str(manifest),
            ],
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertIn("SHA256 mismatch", result.stderr)

    def _write_build_spec(self, identity: str, build: str, name: str = "built") -> Path:
        """Manifest for one exportable package whose payload the shell string `build` makes."""
        spec = self.test_dir / f"{name}.lua"
        spec.write_text(
            f'IDENTITY = "{identity}"\nEXPORTABLE = true\n'
            f"FETCH = function() end\nINSTALL = [[{build}]]\n",
            encoding="utf-8",
        )
        return test_config.write_spec_manifest(self.test_dir, [(identity, spec)])

    @unittest.skipIf(sys.platform == "win32", "the payload is made with ln")
    def test_hard_links_are_archived_once(self):
        """One archive copy per file, not per name, and the names share it once imported."""
        identity = "local.hardlinks@v1"
        blob = self.test_dir / "blob"
        blob.write_bytes(random.Random(1).randbytes(4 << 20))  # beyond zstd's window
        names = [f"link{i}" for i in range(10)]
        manifest = self._write_build_spec(
            identity,
            f'cp "{blob}" blob && cp "{blob}" twin && ln "{blob}" stranger && mkdir sub\n'
            f"for n in {' '.join(names)}; do ln blob sub/$n; done",
        )
        _, export = self._install_and_export("built.lua", identity, manifest)
        self.assertEqual(export.returncode, 0, export.stderr)
        _, archive = parse_export_line(export.stdout)
        self.assertLess(archive.stat().st_size, 13 << 20)

        shutil.rmtree(self.cache_root / "packages")
        run = self.run_envy("import", str(archive))
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn(" 3/3 files ", run.stderr)  # stated and extracted totals agree
        pkg = Path(run.stdout.strip())
        linked = [pkg / "blob", *(pkg / "sub" / n for n in names)]
        self.assertEqual({blob.read_bytes()}, {p.read_bytes() for p in linked})
        self.assertEqual(1, len({p.stat().st_ino for p in linked}))
        # Equal bytes are not one file: only what was linked in pkg/ comes back linked.
        for name in ("twin", "stranger"):
            self.assertEqual(blob.read_bytes(), (pkg / name).read_bytes())
            self.assertEqual(1, (pkg / name).stat().st_nlink)

    @unittest.skipIf(sys.platform == "win32", "the payload is made with ln")
    def test_files_linked_from_a_store_export_as_fast_as_any(self):
        """Files a package manager hard-links in from its store have no peer in the
        payload; finding that out must not compare each with every other."""
        store = self.make_temp_dir("store")
        for i in range(600):  # of one size and mtime, as a store normalises them
            (store / f"f{i}").write_bytes(b"%08d" % i)
            os.utime(store / f"f{i}", (1, 1))
        for verb in ("cp", "ln"):
            self._write_build_spec(f"local.store_{verb}@v1", f"{verb} {store}/* .", verb)
        manifest = test_config.write_spec_manifest(
            self.test_dir,
            [(f"local.store_{verb}@v1", self.test_dir / f"{verb}.lua") for verb in ("cp", "ln")],
        )
        install = self.run_envy("install", "--manifest", str(manifest))
        self.assertEqual(install.returncode, 0, install.stderr)

        def export_time(verb: str) -> float:
            start = time.monotonic()
            export = self.run_envy(
                "export", f"local.store_{verb}@v1", "-o", str(self.output_dir),
                "--manifest", str(manifest),
            )
            self.assertEqual(export.returncode, 0, export.stderr)
            return time.monotonic() - start

        # A busy host slows a run now and then; comparing every pair slowed them all,
        # some twentyfold.
        limit = 5 * max(export_time("cp"), 0.08)
        self.assertLess(min(export_time("ln") for _ in range(3)), limit)

    @unittest.skipIf(sys.platform == "win32", "no file size limit to hit")
    def test_a_failed_export_keeps_the_archive_it_would_replace(self):
        """Exporting over a served archive replaces it whole or leaves it as it was."""
        identity = "local.reexported@v1"
        blob = self.test_dir / "blob"
        blob.write_bytes(random.Random(2).randbytes(4 << 20))
        manifest = self._write_build_spec(identity, f'cp "{blob}" blob')
        _, export = self._install_and_export("built.lua", identity, manifest)
        self.assertEqual(export.returncode, 0, export.stderr)
        sha_hex, archive = parse_export_line(export.stdout)

        # Writes past the limit fail with EFBIG, as on a full disk.
        run = test_config.run(
            test_config.after_sh("trap '' XFSZ; ulimit -f 2048", [
                self.envy, "--cache-root", self.cache_root,
                "export", identity, "-o", self.output_dir, "--manifest", manifest,
            ]),
            cwd=self.project_root,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertEqual([archive.name], [p.name for p in self.output_dir.iterdir()])
        self.assertEqual(sha_hex, hashlib.sha256(archive.read_bytes()).hexdigest())

    def test_a_package_without_a_payload_is_named_not_exported(self):
        """It has no directory to archive, so the caller's own fetch/ must not stand in."""
        identity = "local.nopayload@v1"
        for exportable in ("true", "false"):
            with self.subTest(EXPORTABLE=exportable):
                spec = self.test_dir / "nopayload.lua"
                spec.write_text(
                    f'IDENTITY = "{identity}"\nEXPORTABLE = {exportable}\n'
                    "FETCH = function() end\n",
                    encoding="utf-8",
                )
                manifest = test_config.write_spec_manifest(self.test_dir, [(identity, spec)])
                cwd = self.make_temp_dir("cwd")
                for name in ("fetch", "pkg"):
                    (cwd / name).mkdir()
                    (cwd / name / "private.key").write_text("secret", encoding="utf-8")
                run = self.run_envy(
                    "export", "-o", str(self.output_dir), "--manifest", str(manifest), cwd=cwd
                )
                self.assertNotEqual(0, run.returncode, run.stdout)
                self.assertIn(identity, run.stderr)
                self.assertEqual([], list(self.output_dir.iterdir()))

                run = self.run_envy("package", identity, "--manifest", str(manifest))
                self.assertNotEqual(0, run.returncode, run.stdout)
                self.assertIn(identity, run.stderr)

    def test_a_package_without_inputs_round_trips(self):
        """FETCH = function() end leaves fetch/ empty; what INSTALL made still travels."""
        identity = "local.inputless@1.0-rc1"  # and a revision may hold a '-'
        manifest = self._write_build_spec(identity, "echo made > made.txt")
        _, export = self._install_and_export("built.lua", identity, manifest)
        self.assertEqual(export.returncode, 0, export.stderr)
        _, archive = parse_export_line(export.stdout)
        made = next((self.cache_root / "packages").rglob("made.txt")).read_bytes()

        shutil.rmtree(self.cache_root / "packages")
        run = self.run_envy("import", str(archive))
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(made, (Path(run.stdout.strip()) / "made.txt").read_bytes())
        self.assertEqual([identity], [p.name for p in (self.cache_root / "packages").iterdir()])


class TestExportedDates(EnvyTestCase):
    """An import dates files as upstream did, since shipped bytecode records its source's
    date, yet when or where a package was built never shows in its archive."""

    IDENTITY = "local.dated@v1"
    SHIPPED = {"lib/mod.py": 1_577_923_200, "lib/older.py": 1_500_000_000}

    def setUp(self):
        super().setUp()
        archive = self.work / "dated.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            for name, date in self.SHIPPED.items():
                info = tarfile.TarInfo(f"root/{name}")
                info.size, info.mtime = 6, date
                tar.addfile(info, io.BytesIO(b"X = 1\n"))
        self.archive = archive

    def spec(self, stage: str) -> Path:
        spec = self.write_spec(
            "dated.lua",
            f'IDENTITY = "{self.IDENTITY}"\nEXPORTABLE = true\n'
            f'FETCH = {{ source = "{self.lua_path(self.archive)}" }}\n{stage}\n'
            "BUILD = function(install_dir, stage_dir)\n"
            '  envy.write(stage_dir .. "/lib/built.txt", "B")\nend\n',
        )
        return test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])

    def export(self, manifest: Path, **kwargs) -> tuple[Path, bytes]:
        out = self.make_temp_dir("out")
        run = self.run_envy("export", "-o", out, "--manifest", manifest, **kwargs)
        self.assertEqual(0, run.returncode, run.stderr)
        _, archive = parse_export_line(run.stdout.strip())
        return archive, archive.read_bytes()

    def test_a_zips_dates_do_not_depend_on_the_builders_time_zone(self):
        """A zip's dates name no zone, so they are read as UTC wherever it is built."""
        self.archive = self.work / "dated.zip"
        with zipfile.ZipFile(self.archive, "w") as z:
            z.writestr(zipfile.ZipInfo("root/lib/mod.py", (2020, 1, 2, 0, 0, 0)), "X = 1\n")
        manifest, built = self.spec("STAGE = { strip = 1 }"), {}
        for zone in ("UTC0", "EST5", "JST-9"):
            self.cache_root = self.make_temp_dir("built")
            archive, built[zone] = self.export(
                manifest, env={**test_config.get_test_env(), "TZ": zone})
        self.assertEqual(1, len(set(built.values())), "one key, one archive")
        self.cache_root = self.make_temp_dir("imported")
        run = self.run_envy("import", archive)
        self.assertEqual(0, run.returncode, run.stderr)
        mod = Path(run.stdout.strip()) / "lib" / "mod.py"
        self.assertEqual(1_577_923_200, int(mod.stat().st_mtime))

    @unittest.skipIf(sys.platform == "win32", "POSIX modes")
    def test_modes_do_not_depend_on_the_builders_umask(self):
        """Debian's users have 002 and its root 022: one key is still one archive."""
        manifest = self.spec("STAGE = { strip = 1 }")
        built = set()
        for umask in (0o022, 0o002):
            self.cache_root = self.make_temp_dir("built")
            built.add(self.export(manifest, umask=umask)[1])
        self.assertEqual(1, len(built))

    def test_upstream_dates_survive_and_build_dates_do_not(self):
        verbs = {
            "default": "STAGE = { strip = 1 }",
            "extract": "STAGE = function(fetch_dir, stage_dir)\n"
            '  envy.extract(fetch_dir .. "/dated.tar.gz", stage_dir, { strip = 1 })\nend',
            "extract_all": "STAGE = function(fetch_dir, stage_dir)\n"
            "  envy.extract_all(fetch_dir, stage_dir, { strip = 1 })\nend",
        }
        built = {}
        for verb, stage in verbs.items():
            self.cache_root = self.make_temp_dir("built")
            built[verb] = self.export(self.spec(stage))
        time.sleep(1.1)  # dates are whole seconds
        for verb, stage in verbs.items():
            with self.subTest(verb):
                archive, first = built[verb]
                manifest = self.spec(stage)
                self.cache_root = self.make_temp_dir("rebuilt")
                self.assertEqual(first, self.export(manifest)[1])

                self.cache_root = self.make_temp_dir("imported")
                run = self.run_envy("import", archive)
                self.assertEqual(0, run.returncode, run.stderr)
                pkg = Path(run.stdout.strip())
                dates = {
                    f.relative_to(pkg).as_posix(): int(f.stat().st_mtime)
                    for f in pkg.rglob("*")
                    if f.is_file()
                }
                newest = max(self.SHIPPED.values())  # never older than what it came from
                self.assertEqual({**self.SHIPPED, "lib/built.txt": newest}, dates)

                self.assertEqual(first, self.export(manifest)[1])


class TestFetchOnlyExport(EnvyTestCase):
    """What a package without EXPORTABLE exports: its fetch/, for another machine to build
    from. The import must be able to finish the build with that and nothing else."""

    IDENTITY = "local.fetch_only@v1"

    def setUp(self):
        super().setUp()
        self.out = self.make_temp_dir("export")

    def install_spec(self, body: str) -> Path:
        spec = self.write_spec("fetch_only.lua", f'IDENTITY = "{self.IDENTITY}"\n{body}')
        manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        return manifest

    def export(self, manifest: Path):
        return self.run_envy("export", "-o", self.out, "--manifest", manifest)

    def test_a_package_that_fetches_nothing_round_trips(self):
        """`FETCH = function() end` is how a spec says it has no inputs."""
        manifest = self.install_spec(
            "FETCH = function() end\n"
            'INSTALL = function(install_dir) envy.write(install_dir .. "made.txt", "M") end\n'
        )
        run = self.export(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        _, archive = parse_export_line(run.stdout.strip())
        test_config.rmtree(self.cache_root / "packages")

        run = self.run_envy("import", archive)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("fetch-only import", run.stdout)
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        pkg = self.pkg_entries(self.IDENTITY)[0] / "pkg"
        self.assertEqual({"made.txt": b"M"}, snapshot_tree(pkg))

    @unittest.skipIf(shutil.which("git") is None, "git binary not available")
    def test_a_fetch_that_mixes_git_and_files_is_refused(self):
        """The clone lives in work/stage/, so fetch/ alone could never build the package."""
        repo = self.make_git_repo({"g.txt": "from git\n"})
        extra = self.write_spec("extra.txt", "a file\n")
        manifest = self.install_spec(
            f'FETCH = {{ {{ source = "{self.lua_path(repo)}", ref = "main" }},\n'
            f'  {{ source = "{self.lua_path(extra)}" }} }}\n'
            "INSTALL = function(install_dir, stage_dir)\n"
            '  envy.copy(stage_dir .. "repo.git/g.txt", install_dir .. "g.txt")\nend\n'
        )
        run = self.export(manifest)
        self.assertNotEqual(0, run.returncode, run.stdout)
        self.assertIn(self.IDENTITY, run.stderr)
        self.assertIn("git", run.stderr)
        self.assertIn("EXPORTABLE", run.stderr)
        self.assertEqual([], list(self.out.iterdir()))

    def exported(self, manifest: Path) -> Path:
        """The archive `manifest` exports; the cache then forgets the package."""
        run = self.export(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        _, archive = parse_export_line(run.stdout.strip())
        test_config.rmtree(self.cache_root / "packages")
        return archive

    def payload(self) -> dict[str, bytes]:
        entry, = self.pkg_entries(self.IDENTITY)
        return snapshot_tree(entry / "pkg")

    def pinned(self, name: str, content: str) -> str:
        path = self.write_spec(f"src/{name}", content)
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        return f'{{ source = "{self.lua_path(path)}", sha256 = "{digest}", dest = "f" }}'

    def assertRefused(self, manifest: Path):
        run = self.export(manifest)
        self.assertNotEqual(0, run.returncode, run.stdout)
        self.assertIn(self.IDENTITY, run.stderr)
        self.assertIn("EXPORTABLE", run.stderr)
        self.assertNotIn("git", run.stderr)
        self.assertEqual([], list(self.out.iterdir()))

    def test_a_package_that_used_up_its_fetch_is_refused(self):
        """Its importers would run the same verbs on what the first install left."""
        fetch = f"FETCH = {self.pinned('f.txt', 'F')}\n"
        used_up = {
            "STAGE moved it": "STAGE = function(fetch_dir, stage_dir)\n"
            '  envy.move(fetch_dir .. "f", stage_dir .. "f") end\n',
            "STAGE rewrote it": "STAGE = function(fetch_dir, stage_dir)\n"
            '  envy.write(fetch_dir .. "f", "patched")\n'
            '  envy.copy(fetch_dir .. "f", stage_dir .. "f") end\n',
            "INSTALL moved all of it": "INSTALL = function(install_dir, _, fetch_dir)\n"
            '  envy.move(fetch_dir:sub(1, -2), install_dir .. "src") end\n',
            "INSTALL deleted it": "INSTALL = function(install_dir, _, fetch_dir)\n"
            '  envy.copy(fetch_dir .. "f", install_dir .. "f")\n'
            "  envy.remove(fetch_dir:sub(1, -2)) end\n",
        }
        for what, verb in used_up.items():
            with self.subTest(what):
                self.assertRefused(self.install_spec(fetch + verb))
                test_config.rmtree(self.cache_root / "packages")

    def test_a_fetch_left_in_tmp_dir_is_refused(self):
        """Only commit_fetch puts a file in fetch/; an archive of nothing builds nothing."""
        manifest = self.install_spec(
            'FETCH = function(tmp_dir) envy.write(tmp_dir .. "f", "F") end\n'
            "INSTALL = function(install_dir, _, _, tmp_dir)\n"
            '  envy.copy(tmp_dir .. "f", install_dir .. "f")\nend\n'
        )
        self.assertRefused(manifest)

    def test_a_package_installed_as_exportable_kept_no_fetch(self):
        """The spec's text is not in the key, so dropping EXPORTABLE finds the same entry."""
        body = f"FETCH = {self.pinned('f.txt', 'F')}\n"
        self.install_spec(body + "EXPORTABLE = true\n")
        self.assertRefused(self.install_spec(body))

    @unittest.skipIf(os.name == "nt" or os.geteuid() == 0, "needs modes that bind")
    def test_a_read_only_fetch_still_installs_and_exports(self):
        """Marking it failed after the entry was complete: an error, then a cache hit."""
        manifest = self.install_spec(
            f"FETCH = {self.pinned('f.txt', 'F')}\n"
            "INSTALL = function(install_dir, _, fetch_dir)\n"
            '  envy.copy(fetch_dir .. "f", install_dir .. "f")\n'
            '  envy.run("chmod 555 \\"$F\\"", { env = { F = fetch_dir } })\nend\n'
        )
        self.exported(manifest)

    def test_a_verb_sees_the_same_fetch_built_or_imported(self):
        """The same hash is the same bytes, though the verb copies all it is handed, and
        leaves a file of its own there."""
        manifest = self.install_spec(
            f"FETCH = {self.pinned('f.txt', 'F')}\n"
            "INSTALL = function(install_dir, _, fetch_dir)\n"
            '  envy.copy(fetch_dir, install_dir .. "all")\n'
            '  envy.write(fetch_dir .. "sub/log", "installed")\nend\n'
        )
        built = self.payload()
        self.assertEqual({"all/f": b"F"}, built)
        archive = self.exported(manifest)
        with tarfile.open(archive.with_suffix(".old"), "w") as tar:  # as an older envy's
            for name, data in (("fetch/f", b"F"), ("fetch/envy-complete", b"")):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        for older in (False, True):
            with self.subTest(older=older):
                if older:
                    archive.with_suffix(".old").replace(archive)
                run = self.run_envy("import", archive)
                self.assertEqual(0, run.returncode, run.stderr)
                run = self.install(manifest)
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual(built, self.payload())
                test_config.rmtree(self.cache_root / "packages")

    def test_a_failed_build_uses_the_import_up(self):
        """What the failed attempt did to fetch/, and a FETCH edited since, both count."""
        one, two = self.pinned("one.txt", "ONE"), self.pinned("two.txt", "TWO")
        copy = 'envy.copy(fetch_dir .. "f", install_dir .. "f")'
        move = 'envy.move(fetch_dir .. "f", install_dir .. "f")'

        def spec(fetch: str, install: str) -> str:
            verb = "function(install_dir, _, fetch_dir)"
            return f"FETCH = {fetch}\nINSTALL = {verb} {install} end\n"

        archive = self.exported(self.install_spec(spec(one, copy)))
        for what, broken, fixed, expected in (
            ("moved it away", move + ' error("hiccup")', spec(one, move), b"ONE"),
            ("another pin", 'error("hiccup")', spec(two, copy), b"TWO"),
        ):
            with self.subTest(what):
                if (self.cache_root / "packages").exists():
                    test_config.rmtree(self.cache_root / "packages")
                run = self.run_envy("import", archive)
                self.assertEqual(0, run.returncode, run.stderr)
                path = self.write_spec(
                    "fetch_only.lua", f'IDENTITY = "{self.IDENTITY}"\n{spec(one, broken)}'
                )
                run = self.install(
                    test_config.write_spec_manifest(self.work, [(self.IDENTITY, path)])
                )
                self.assertIn("hiccup", run.stderr)
                self.install_spec(fixed)
                self.assertEqual({"f": expected}, self.payload())

    def test_an_imported_fetch_is_not_downloaded_from_the_depot_too(self):
        body = f"FETCH = {self.pinned('f.txt', 'F')}\n"
        archive = self.exported(self.install_spec(body))
        requests: list[str] = []
        url = self.serve_directory(self.out, requests)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        (self.out / "depot.txt").write_text(
            f"{digest}  {url}/{archive.name}\n", encoding="utf-8"
        )
        run = self.run_envy("import", archive)
        self.assertEqual(0, run.returncode, run.stderr)

        manifest = self.work / "envy.lua"
        manifest.write_text(
            manifest.read_text(encoding="utf-8")
            + f'PACKAGE_DEPOTS = {{ "{url}/depot.txt" }}\n',
            encoding="utf-8",
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"f": b"F"}, self.payload())
        self.assertNotIn(f"/{archive.name}", requests)


if __name__ == "__main__":
    unittest.main()

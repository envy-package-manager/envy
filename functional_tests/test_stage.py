"""Functional tests for engine stage phase.

Tests default extraction, declarative stage options (strip), and imperative
stage functions (ctx.extract, ctx.extract_all).
"""

import hashlib
import io
import os
import shutil
import subprocess
import tarfile
import zipfile
from pathlib import Path
import unittest

from . import test_config
from .env import EnvyTestCase

# Test archive contents - standard nested directory structure
TEST_ARCHIVE_FILES = {
    "root/file1.txt": "Root file content\n",
    "root/file2.txt": "Another root file\n",
    "root/subdir1/file3.txt": "Subdir file content\n",
    "root/subdir1/subdir2/file4.txt": "Deep nested file\n",
    "root/subdir1/subdir2/file5.txt": "Another deep file\n",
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


def create_test_pack(output_path: Path) -> str:
    """Zip the test files under a name no archive extension covers, like a CMSIS-Pack."""
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for name, content in TEST_ARCHIVE_FILES.items():
            zf.writestr(name, content)
    output_path.write_bytes(buf.getvalue())
    return hashlib.sha256(buf.getvalue()).hexdigest()


class TestStagePhase(EnvyTestCase):
    """Tests for stage phase (archive extraction and preparation)."""

    def setUp(self):
        super().setUp()
        self.test_dir = self.make_temp_dir("test_dir")
        self.trace_flag = ["--trace"] if os.environ.get("ENVY_TEST_TRACE") else []

        # Create test archive and get its hash
        self.archive_path = self.test_dir / "test.tar.gz"
        self.archive_hash = create_test_archive(self.archive_path)
        self.pack_path = self.test_dir / "sdk.pack"
        self.pack_hash = create_test_pack(self.pack_path)

    def write_spec(self, name: str, content: str) -> str:
        """Write spec to temp dir with placeholder substitution, return path."""
        spec_content = content.format(
            ARCHIVE_PATH=self.archive_path.as_posix(),
            ARCHIVE_HASH=self.archive_hash,
            PACK_PATH=self.pack_path.as_posix(),
            PACK_HASH=self.pack_hash,
        )
        path = self.test_dir / f"{name}.lua"
        path.write_text(spec_content, encoding="utf-8")
        return str(path)

    def get_pkg_path(self, identity):
        """Find package directory for given identity in cache."""
        pkgs_dir = self.cache_root / "packages" / identity
        if not pkgs_dir.exists():
            return None
        for subdir in pkgs_dir.iterdir():
            if subdir.is_dir():
                pkg_dir = subdir / "pkg"
                if pkg_dir.exists():
                    return pkg_dir
                return subdir
        return None

    def run_spec(self, name: str, identity: str, should_succeed: bool = True):
        """Install the named spec via a generated manifest; return result."""
        manifest = test_config.write_spec_manifest(
            self.test_dir, [(identity, self.test_dir / f"{name}.lua")]
        )
        result = test_config.run(
            [
                str(self.envy),
                f"--cache-root={self.cache_root}",
                *self.trace_flag,
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
        )

        if should_succeed:
            self.assertEqual(
                result.returncode,
                0,
                f"Spec {name} failed: {result.stderr}",
            )
        else:
            self.assertNotEqual(
                result.returncode,
                0,
                f"Spec {name} should have failed but succeeded",
            )

        return result

    def test_default_stage_extracts_to_install_dir(self):
        """Spec with no stage field auto-extracts archives."""
        # Default stage: no STAGE field, auto-extract archives to install_dir
        spec = """IDENTITY = "local.stage_default@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}
"""
        self.write_spec("default_extract", spec)
        self.run_spec("default_extract", "local.stage_default@v1")

        pkg_path = self.get_pkg_path("local.stage_default@v1")
        assert pkg_path

        # Default extraction keeps root/ directory
        self.assertTrue((pkg_path / "root").exists())
        self.assertTrue((pkg_path / "root" / "file1.txt").exists())
        self.assertTrue((pkg_path / "root" / "file2.txt").exists())
        self.assertTrue((pkg_path / "root" / "subdir1" / "file3.txt").exists())

    def _write_tar_spec(self, name: str, tars: dict[str, list[tuple]], verbs: str) -> str:
        """A spec fetching `tars`, {file name: [(TarInfo, bytes)]}, in the order given."""
        fetch = []
        for file_name, members in tars.items():
            path = self.test_dir / file_name
            with tarfile.open(path, "w") as tar:
                for info, data in members:
                    info.size = len(data)
                    tar.addfile(info, io.BytesIO(data))
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            fetch.append(f'{{ source = "{path.as_posix()}", sha256 = "{digest}" }}')
        (self.test_dir / f"{name}.lua").write_text(
            f'IDENTITY = "local.{name}@v1"\nFETCH = {{ {", ".join(fetch)} }}\n{verbs}\n',
            encoding="utf-8",
        )
        return f"local.{name}@v1"

    def test_a_later_file_name_overwrites_an_earlier_one(self):
        """Archives that share a path unpack in file name order: neither the order a disk
        lists them in nor the order FETCH names them may decide the payload."""
        names = ["m", "zz", "b", "alpha", "y", "base", "overlay", "c"]
        for i, order in enumerate((names, names[::-1])):
            with self.subTest(order=order):
                identity = self._write_tar_spec(
                    f"stage_overlap{i}",
                    {f"{n}.tar": [(tarfile.TarInfo("common"), n.encode())] for n in order},
                    "",
                )
                self.run_spec(f"stage_overlap{i}", identity)
                self.assertEqual("zz", (self.get_pkg_path(identity) / "common").read_text())

    def test_a_loose_file_replaces_one_name_of_a_hard_linked_file(self):
        """The later file name wins at its own path, not at every name linked to it."""
        data, link = tarfile.TarInfo("data.txt"), tarfile.TarInfo("notes.txt")
        link.type, link.linkname = tarfile.LNKTYPE, "data.txt"
        (self.test_dir / "notes.txt").write_text("loose")
        identity = self._write_tar_spec("stage_loose", {"a.tar": [(data, b"data"), (link, b"")]}, "")
        spec = self.test_dir / "stage_loose.lua"
        loose = (self.test_dir / "notes.txt").as_posix()
        spec.write_text(spec.read_text().replace(" }\n", f', {{ source = "{loose}" }} }}\n', 1))
        self.run_spec("stage_loose", identity)
        pkg = self.get_pkg_path(identity)
        self.assertEqual("data", (pkg / "data.txt").read_text())
        self.assertEqual("loose", (pkg / "notes.txt").read_text())

    @unittest.skipIf(os.name == "nt", "POSIX modes")
    def test_a_read_only_archive_root_leaves_the_stage_writable(self):
        """stage/ is envy's directory; an archive's "./" entry, always 0555 in an .iso,
        must not lock BUILD out of it."""
        root, inner = tarfile.TarInfo("./"), tarfile.TarInfo("./f.txt")
        root.type, root.mode = tarfile.DIRTYPE, 0o555
        identity = self._write_tar_spec(
            "stage_ro_root",
            {"ro.tar": [(root, b""), (inner, b"f")]},
            'BUILD = "echo built > built.txt"',
        )
        self.run_spec("stage_ro_root", identity)
        self.assertTrue((self.get_pkg_path(identity) / "built.txt").exists())

    def test_declarative_strip_removes_top_level(self):
        """Spec with stage = {strip=1} removes top-level directory."""
        # Declarative stage with strip=1 to remove root/ prefix
        spec = """IDENTITY = "local.stage_declarative_strip@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{
  strip = 1
}}
"""
        self.write_spec("declarative_strip", spec)
        self.run_spec("declarative_strip", "local.stage_declarative_strip@v1")

        pkg_path = self.get_pkg_path("local.stage_declarative_strip@v1")
        assert pkg_path

        # With strip=1, root/ should be removed
        self.assertFalse((pkg_path / "root").exists())
        self.assertTrue((pkg_path / "file1.txt").exists())
        self.assertTrue((pkg_path / "file2.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "file3.txt").exists())

    def test_declarative_only_selects_file_and_subtree(self):
        """STAGE = {only = {...}} extracts only the named file and directory."""
        spec = """IDENTITY = "local.stage_only@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{
  strip = 1,
  only = {{ "file2.txt", "subdir1/subdir2" }}
}}
"""
        self.write_spec("declarative_only", spec)
        self.run_spec("declarative_only", "local.stage_only@v1")

        pkg_path = self.get_pkg_path("local.stage_only@v1")
        assert pkg_path

        # only is matched after strip, so these are post-strip paths.
        self.assertTrue((pkg_path / "file2.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "subdir2" / "file4.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "subdir2" / "file5.txt").exists())
        self.assertFalse((pkg_path / "file1.txt").exists())
        self.assertFalse((pkg_path / "subdir1" / "file3.txt").exists())

    def test_declarative_only_unmatched_fails(self):
        """An 'only' entry no archive provides fails the stage phase."""
        spec = """IDENTITY = "local.stage_only_bad@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{
  strip = 1,
  only = {{ "file2.txt", "nope/missing.txt" }}
}}
"""
        self.write_spec("declarative_only_bad", spec)
        result = self.run_spec(
            "declarative_only_bad", "local.stage_only_bad@v1", should_succeed=False
        )

        self.assertIn("nope/missing.txt", result.stdout + result.stderr)

    def test_declarative_only_glob(self):
        """STAGE only accepts glob patterns, matched post-strip."""
        spec = """IDENTITY = "local.stage_only_glob@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{
  strip = 1,
  only = {{ "file[12].txt", "subdir1/**/file4.txt" }}
}}
"""
        self.write_spec("declarative_only_glob", spec)
        self.run_spec("declarative_only_glob", "local.stage_only_glob@v1")

        pkg_path = self.get_pkg_path("local.stage_only_glob@v1")
        assert pkg_path

        self.assertTrue((pkg_path / "file1.txt").exists())
        self.assertTrue((pkg_path / "file2.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "subdir2" / "file4.txt").exists())
        self.assertFalse((pkg_path / "subdir1" / "file3.txt").exists())
        self.assertFalse((pkg_path / "subdir1" / "subdir2" / "file5.txt").exists())

    def test_declarative_only_glob_unmatched_fails(self):
        """A glob pattern matching nothing fails the stage phase."""
        spec = """IDENTITY = "local.stage_glob_unmatched@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{ strip = 1, only = {{ "*.md" }} }}
"""
        self.write_spec("declarative_glob_unmatched", spec)
        result = self.run_spec(
            "declarative_glob_unmatched",
            "local.stage_glob_unmatched@v1",
            should_succeed=False,
        )

        self.assertIn("*.md", result.stdout + result.stderr)

    def test_declarative_only_glob_malformed_fails(self):
        """A malformed glob pattern fails the stage phase with a clear message."""
        spec = """IDENTITY = "local.stage_glob_malformed@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{ strip = 1, only = {{ "file[12.txt" }} }}
"""
        self.write_spec("declarative_glob_malformed", spec)
        result = self.run_spec(
            "declarative_glob_malformed",
            "local.stage_glob_malformed@v1",
            should_succeed=False,
        )

        self.assertIn("unterminated '['", result.stdout + result.stderr)

    def test_declarative_only_empty_fails(self):
        """An empty 'only' list is an authoring mistake, not "extract everything"."""
        spec = """IDENTITY = "local.stage_only_empty@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = {{ only = {{}} }}
"""
        self.write_spec("declarative_only_empty", spec)
        result = self.run_spec(
            "declarative_only_empty",
            "local.stage_only_empty@v1",
            should_succeed=False,
        )

        self.assertIn("'only' must list at least one entry", result.stdout + result.stderr)

    def _write_union_spec(self, name: str, only: list[str]) -> str:
        """A spec fetching a tarball, a bare .gz and a loose file, staging `only`."""
        fixtures = Path(__file__).resolve().parent.parent / "test_data" / "archives"
        sources = {
            "hello.txt.gz": (fixtures / "hello.txt.gz").read_bytes(),
            "readme.md": b"readme\n",
        }
        fetch = [f'{{ source = "{self.archive_path.as_posix()}", sha256 = "{self.archive_hash}" }}']
        for file_name, data in sources.items():
            path = self.test_dir / file_name
            path.write_bytes(data)
            digest = hashlib.sha256(data).hexdigest()
            fetch.append(f'{{ source = "{path.as_posix()}", sha256 = "{digest}" }}')
        only_lua = ", ".join(f'"{o}"' for o in only)
        (self.test_dir / f"{name}.lua").write_text(
            f'IDENTITY = "local.{name}@v1"\n'
            f"FETCH = {{ {', '.join(fetch)} }}\n"
            f"STAGE = {{ only = {{ {only_lua} }} }}\n",
            encoding="utf-8",
        )
        return f"local.{name}@v1"

    def test_declarative_only_holds_for_the_fetched_set(self):
        """'only' spans every fetched item: each entry need match in just one of them."""
        identity = self._write_union_spec(
            "stage_only_union", ["root/file1.txt", "hello.txt", "readme.md"]
        )
        self.run_spec("stage_only_union", identity)

        pkg_path = self.get_pkg_path(identity)
        assert pkg_path
        self.assertEqual(
            {"root/file1.txt", "hello.txt", "readme.md"},
            {p.relative_to(pkg_path).as_posix() for p in pkg_path.rglob("*") if p.is_file()},
        )

    def test_declarative_only_union_names_just_the_unmatched(self):
        """An entry no fetched item provides fails the stage, named alone."""
        identity = self._write_union_spec(
            "stage_only_union_bad", ["root/file1.txt", "hello.txt", "nope"]
        )
        result = self.run_spec("stage_only_union_bad", identity, should_succeed=False)

        output = result.stdout + result.stderr
        self.assertIn('"nope"', output)
        self.assertNotIn('"hello.txt"', output)
        self.assertNotIn('"root/file1.txt"', output)

    def test_declarative_archives_unpacks_misnamed_archive(self):
        """STAGE archives unpacks a zip whose name carries no archive extension."""
        spec = """IDENTITY = "local.stage_archives@v1"

FETCH = {{ source = "{PACK_PATH}", sha256 = "{PACK_HASH}" }}

STAGE = {{ strip = 1, archives = {{ "*.pack" }}, only = {{ "file1.txt", "subdir1/subdir2" }} }}
"""
        self.write_spec("declarative_archives", spec)
        self.run_spec("declarative_archives", "local.stage_archives@v1")

        pkg_path = self.get_pkg_path("local.stage_archives@v1")
        assert pkg_path

        self.assertFalse((pkg_path / "sdk.pack").exists())
        self.assertTrue((pkg_path / "file1.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "subdir2" / "file4.txt").exists())
        self.assertFalse((pkg_path / "file2.txt").exists())

    def test_declarative_only_miss_names_misnamed_archive(self):
        """An 'only' miss names the archive copied whole and points at 'archives'."""
        spec = """IDENTITY = "local.stage_archives_hint@v1"

FETCH = {{ source = "{PACK_PATH}", sha256 = "{PACK_HASH}" }}

STAGE = {{ only = {{ "root/file1.txt" }} }}
"""
        self.write_spec("declarative_archives_hint", spec)
        result = self.run_spec(
            "declarative_archives_hint",
            "local.stage_archives_hint@v1",
            should_succeed=False,
        )

        self.assertIn('"sdk.pack"', result.stdout + result.stderr)
        self.assertIn("'archives'", result.stdout + result.stderr)

    def test_imperative_extract_all_archives(self):
        """envy.extract_all honors archives, so a helper can forward it from opts."""
        spec = """IDENTITY = "local.stage_archives_fn@v1"

FETCH = {{ source = "{PACK_PATH}", sha256 = "{PACK_HASH}" }}

STAGE = function(fetch_dir, stage_dir, tmp_dir, options)
  envy.extract_all(fetch_dir, stage_dir, {{ strip = 1, archives = {{ "sdk.pack" }} }})
end
"""
        self.write_spec("imperative_archives", spec)
        self.run_spec("imperative_archives", "local.stage_archives_fn@v1")

        pkg_path = self.get_pkg_path("local.stage_archives_fn@v1")
        assert pkg_path

        self.assertFalse((pkg_path / "sdk.pack").exists())
        self.assertTrue((pkg_path / "subdir1" / "file3.txt").exists())

    def test_imperative_extract_all_only(self):
        """envy.extract_all honors only, so opts can drive the selection."""
        spec = """IDENTITY = "local.stage_only_fn@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

OPTIONS = {{ files = {{ required = true, type = "list" }} }}

STAGE = function(fetch_dir, stage_dir, tmp_dir, options)
  envy.extract_all(fetch_dir, stage_dir, {{ strip = 1, only = options.files }})
end

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  for _, f in ipairs(options.files) do
    envy.copy(envy.path.join(stage_dir, f), envy.path.join(install_dir, f))
  end
end
"""
        self.write_spec("imperative_only", spec)
        manifest = test_config.write_spec_manifest(
            self.test_dir,
            [
                test_config.spec_entry(
                    "local.stage_only_fn@v1",
                    self.test_dir / "imperative_only.lua",
                    options='{ files = { "file1.txt" } }',
                )
            ],
        )
        result = test_config.run(
            [
                str(self.envy),
                f"--cache-root={self.cache_root}",
                *self.trace_flag,
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, f"install failed: {result.stderr}")

        pkg_path = self.get_pkg_path("local.stage_only_fn@v1")
        assert pkg_path

        self.assertTrue((pkg_path / "file1.txt").exists())
        self.assertFalse((pkg_path / "file2.txt").exists())

    def test_imperative_extract_glob_only(self):
        """envy.extract honors glob only on a single archive."""
        spec = """IDENTITY = "local.stage_extract_glob@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = function(fetch_dir, stage_dir, tmp_dir, options)
  local n = envy.extract(fetch_dir .. "/test.tar.gz", stage_dir,
    {{ strip = 1, only = {{ "**/file[45].txt" }} }})
  if n ~= 2 then error("expected 2 files, got " .. tostring(n)) end
end
"""
        self.write_spec("imperative_extract_glob", spec)
        self.run_spec("imperative_extract_glob", "local.stage_extract_glob@v1")

        pkg_path = self.get_pkg_path("local.stage_extract_glob@v1")
        assert pkg_path

        self.assertTrue((pkg_path / "subdir1" / "subdir2" / "file4.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "subdir2" / "file5.txt").exists())
        self.assertFalse((pkg_path / "file1.txt").exists())
        self.assertFalse((pkg_path / "subdir1" / "file3.txt").exists())

    def test_imperative_extract_all(self):
        """Spec with stage function using envy.extract_all works."""
        # Imperative stage using envy.extract_all with strip option
        spec = """IDENTITY = "local.stage_imperative@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = function(fetch_dir, stage_dir, tmp_dir, options)
  envy.extract_all(fetch_dir, stage_dir, {{strip = 1}})
end
"""
        self.write_spec("imperative_extract_all", spec)
        self.run_spec("imperative_extract_all", "local.stage_imperative@v1")

        pkg_path = self.get_pkg_path("local.stage_imperative@v1")
        assert pkg_path

        self.assertFalse((pkg_path / "root").exists())
        self.assertTrue((pkg_path / "file1.txt").exists())
        self.assertTrue((pkg_path / "subdir1" / "file3.txt").exists())

    def test_imperative_extract_single(self):
        """Spec with stage function using envy.extract for single file."""
        # Imperative stage extracting single archive with options
        spec = """IDENTITY = "local.stage_extract_single@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = function(fetch_dir, stage_dir, tmp_dir, options)
  local files = envy.extract(fetch_dir .. "/test.tar.gz", stage_dir, {{strip = 1}})
end
"""
        self.write_spec("imperative_extract_single", spec)
        self.run_spec("imperative_extract_single", "local.stage_extract_single@v1")

        pkg_path = self.get_pkg_path("local.stage_extract_single@v1")
        assert pkg_path

        self.assertFalse((pkg_path / "root").exists())
        self.assertTrue((pkg_path / "file1.txt").exists())

    def test_shell_script_basic(self):
        """Spec with shell script stage extracts and creates marker file."""
        # Shell script stage that extracts archive and creates marker
        spec = """IDENTITY = "local.stage_shell_basic@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

if envy.PLATFORM == "windows" then
  STAGE = [[
    tar -xzf ../../fetch/test.tar.gz --strip-components=1
    "stage script executed" | Out-File -Encoding UTF8 STAGE_MARKER.txt
    Get-ChildItem -Force | Format-List > DIR_LIST.txt
    if (-not (Test-Path STAGE_MARKER.txt)) {{ exit 1 }}
    exit 0
  ]]
else
  STAGE = [[
    tar -xzf ../../fetch/test.tar.gz --strip-components=1
    echo "stage script executed" > STAGE_MARKER.txt
    ls -la
  ]]
end
"""
        self.write_spec("shell_basic", spec)
        self.run_spec("shell_basic", "local.stage_shell_basic@v1")

        pkg_path = self.get_pkg_path("local.stage_shell_basic@v1")
        assert pkg_path

        self.assertTrue((pkg_path / "STAGE_MARKER.txt").exists())

        marker_content = (pkg_path / "STAGE_MARKER.txt").read_text()
        self.assertIn("stage script executed", marker_content)

        self.assertFalse((pkg_path / "root").exists())
        self.assertTrue((pkg_path / "file1.txt").exists())
        self.assertTrue((pkg_path / "file2.txt").exists())

    def test_shell_script_failure(self):
        """Spec with failing shell script should fail stage phase."""
        # Shell script that intentionally fails with non-zero exit
        spec = """IDENTITY = "local.stage_shell_failure@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

STAGE = function(fetch_dir, stage_dir, tmp_dir, options)
  if envy.PLATFORM == "windows" then
    envy.run([[
      Write-Output "About to fail"
      exit 9
    ]], {{ shell = ENVY_SHELL.POWERSHELL, check = true }})
  else
    envy.run([[
      set -euo pipefail
      echo "About to fail"
      false
    ]], {{ check = true }})
  end
end
"""
        self.write_spec("shell_failure", spec)
        result = self.run_spec(
            "shell_failure", "local.stage_shell_failure@v1", should_succeed=False
        )

        error_output = result.stdout + result.stderr
        self.assertTrue(
            "Stage shell script failed" in error_output
            or "exit code 1" in error_output
            or "failed" in error_output.lower(),
            f"Expected stage failure message in output:\n{error_output}",
        )

    def test_shell_script_complex_operations(self):
        """Spec with complex shell operations creates custom directory structure."""
        # Complex shell script that reorganizes files into custom structure
        spec = """IDENTITY = "local.stage_shell_complex@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

if envy.PLATFORM == "windows" then
  STAGE = [[
    tar -xzf ../../fetch/test.tar.gz --strip-components=1
    New-Item -ItemType Directory -Force -Path custom/bin | Out-Null
    New-Item -ItemType Directory -Force -Path custom/lib | Out-Null
    New-Item -ItemType Directory -Force -Path custom/share | Out-Null
    Move-Item file1.txt custom/bin/;
    Move-Item file2.txt custom/lib/;
    $fileCount = (Get-ChildItem -Recurse -File | Measure-Object).Count
    @(
      'Stage phase executed successfully'
      'Files reorganized into custom structure'
      ("Working directory: $(Get-Location)")
      ("File count: $fileCount")
    ) | Out-File -Encoding UTF8 custom/share/metadata.txt
    if (-not (Test-Path custom/bin/file1.txt)) {{ exit 1 }}
    if (-not (Test-Path custom/lib/file2.txt)) {{ exit 1 }}
    if (-not (Test-Path custom/share/metadata.txt)) {{ exit 1 }}
    Write-Output "Stage complete: custom structure created"
    exit 0
  ]]
else
  STAGE = [[
    tar -xzf ../../fetch/test.tar.gz --strip-components=1
    mkdir -p custom/bin custom/lib custom/share
    mv file1.txt custom/bin/
    mv file2.txt custom/lib/
    cat > custom/share/metadata.txt << EOF
Stage phase executed successfully
Files reorganized into custom structure
Working directory: $(pwd)
File count: $(find . -type f | wc -l)
EOF
    test -f custom/bin/file1.txt || exit 1
    test -f custom/lib/file2.txt || exit 1
    test -f custom/share/metadata.txt || exit 1
    echo "Stage complete: custom structure created"
  ]]
end
"""
        self.write_spec("shell_complex", spec)
        self.run_spec("shell_complex", "local.stage_shell_complex@v1")

        pkg_path = self.get_pkg_path("local.stage_shell_complex@v1")
        assert pkg_path

        self.assertTrue((pkg_path / "custom").exists())
        self.assertTrue((pkg_path / "custom" / "bin").exists())
        self.assertTrue((pkg_path / "custom" / "lib").exists())
        self.assertTrue((pkg_path / "custom" / "share").exists())

        self.assertTrue((pkg_path / "custom" / "bin" / "file1.txt").exists())
        self.assertTrue((pkg_path / "custom" / "lib" / "file2.txt").exists())

        metadata_path = pkg_path / "custom" / "share" / "metadata.txt"
        self.assertTrue(metadata_path.exists())

        metadata_content = metadata_path.read_text()
        self.assertIn("Stage phase executed successfully", metadata_content)
        self.assertIn("Files reorganized", metadata_content)

    def test_shell_script_environment_access(self):
        """Spec with shell script can access environment variables."""
        # Shell script that writes environment variable info to file
        spec = """IDENTITY = "local.stage_shell_env@v1"

FETCH = {{
  source = "{ARCHIVE_PATH}",
  sha256 = "{ARCHIVE_HASH}"
}}

if envy.PLATFORM == "windows" then
  STAGE = [[
    tar -xzf ../../fetch/test.tar.gz --strip-components=1
    $pathStatus = if ($env:Path) {{ 'yes' }} else {{ '' }}
    $homeStatus = if ($env:UserProfile) {{ 'yes' }} else {{ '' }}
    $userStatus = if ($env:USERNAME) {{ 'yes' }} else {{ '' }}
    @(
      "PATH is available: $pathStatus"
      "HOME is available: $homeStatus"
      "USER is available: $userStatus"
      ("Shell: powershell")
    ) | Out-File -Encoding UTF8 env_info.txt
    if (-not (Test-Path env_info.txt)) {{ exit 1 }}
    if (-not (Select-String -Path env_info.txt -Pattern "PATH is available: yes" -Quiet)) {{ exit 1 }}
    Write-Output "Environment check complete"
    exit 0
  ]]
else
  STAGE = [[
    tar -xzf ../../fetch/test.tar.gz --strip-components=1
    cat > env_info.txt << EOF
PATH is available: ${{PATH:+yes}}
HOME is available: ${{HOME:+yes}}
USER is available: ${{USER:+yes}}
Shell: $(basename $SHELL)
EOF
    test -f env_info.txt || exit 1
    grep -q "PATH is available: yes" env_info.txt || exit 1
    echo "Environment check complete"
  ]]
end
"""
        self.write_spec("shell_env", spec)
        self.run_spec("shell_env", "local.stage_shell_env@v1")

        pkg_path = self.get_pkg_path("local.stage_shell_env@v1")
        assert pkg_path

        env_info_path = pkg_path / "env_info.txt"
        self.assertTrue(env_info_path.exists())

        env_content = env_info_path.read_text()
        self.assertIn("PATH is available: yes", env_content)


class TestStageOfAnyFetch(EnvyTestCase):
    """STAGE runs whatever FETCH produced, in work/stage/, beside any git checkout."""

    def fetch_archive(self) -> str:
        archive = self.work / "arc.tar.gz"
        return f'{{ source = "{self.lua_path(archive)}", sha256 = "{create_test_archive(archive)}" }}'

    def fetch_git(self) -> str:
        if shutil.which("git") is None:
            self.skipTest("git binary not available")
        repo = self.make_git_repo({"hello.txt": "hello\n"}, label="src")
        sha = self.git("rev-parse", "HEAD", cwd=repo).stdout.strip()
        return f'{{ source = "{self.lua_path(repo)}", ref = "{sha}" }}'

    def install_spec(self, body: str):
        test_config.rmtree(self.cache_root / "packages")  # verbs aren't part of the key
        spec = self.write_spec("s.lua", f'IDENTITY = "local.s@v1"\n{body}\n')
        return self.install(test_config.write_spec_manifest(self.work, [("local.s@v1", spec)]))

    def payload(self, body: str) -> set[str]:
        """The files `body` installs, bar git's own."""
        run = self.install_spec(body)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(self.pkg_complete("local.s@v1"), run.stderr)
        pkg = self.pkg_entries("local.s@v1")[0] / "pkg"
        return {
            rel.as_posix()
            for rel in (p.relative_to(pkg) for p in pkg.rglob("*") if p.is_file())
            if ".git" not in rel.parts
        }

    def failure(self, body: str) -> str:
        run = self.install_spec(body)
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertFalse(self.pkg_complete("local.s@v1"))
        self.assertNotIn("installed", run.stderr)
        return run.stderr

    def test_string_stage_runs_beside_a_git_checkout(self):
        self.assertEqual(
            {"src.git/hello.txt", "mark.txt"},
            self.payload(f'FETCH = {self.fetch_git()}\nSTAGE = "echo staged > mark.txt"'),
        )

    def test_function_stage_runs_beside_a_git_checkout(self):
        self.assertEqual(
            {"src.git/hello.txt", "mark.txt"},
            self.payload(
                f"FETCH = {self.fetch_git()}\n"
                'STAGE = function(_, stage_dir) envy.write(stage_dir .. "mark.txt", "x") end'
            ),
        )

    def test_failing_stage_of_a_git_checkout_fails_the_package(self):
        self.assertIn(
            "exit code 7", self.failure(f'FETCH = {self.fetch_git()}\nSTAGE = "exit 7"')
        )

    def test_failing_stage_of_a_fetched_directory_fails_the_package(self):
        tree = self.make_temp_dir("tree")
        (tree / "f.txt").write_text("f\n", encoding="utf-8")
        self.assertIn(
            "exit code 7",
            self.failure(f'FETCH = {{ source = "{self.lua_path(tree)}" }}\nSTAGE = "exit 7"'),
        )

    def test_fetched_directories_are_staged_whole(self):
        """They were dropped in silence, whether FETCH named one or committed it."""
        tree = self.make_temp_dir("tree")
        (tree / "sub" / "empty").mkdir(parents=True)
        (tree / "sub" / "f.txt").write_text("f\n", encoding="utf-8")
        copied = f"{tree.name}/sub/f.txt"
        named = f'FETCH = {{ source = "{self.lua_path(tree)}" }}'
        self.assertEqual({copied}, self.payload(named))
        pkg = self.pkg_entries("local.s@v1")[0] / "pkg"
        self.assertTrue((pkg / tree.name / "sub" / "empty").is_dir())

        committed = (
            "FETCH = function(tmp_dir)\n"
            '  envy.write(tmp_dir .. "/made/a.txt", "a")\n'
            '  envy.write(tmp_dir .. "/loose.txt", "l")\n'
            f'  envy.fetch({self.fetch_archive()}, {{ dest = tmp_dir }})\n'
            '  envy.commit_fetch({ "made", "loose.txt", "arc.tar.gz" })\nend\n'
        )
        rest = {n.removeprefix("root/") for n in TEST_ARCHIVE_FILES} | {"loose.txt"}
        self.assertEqual({"made/a.txt", *rest}, self.payload(committed + "STAGE = { strip = 1 }"))
        for only, expected in (
            ('"made"', {"made/a.txt"}),
            ('"**", "!made"', rest),
            ('"m*", "loose.txt"', {"made/a.txt", "loose.txt"}),
        ):
            with self.subTest(only):
                stage = f"STAGE = {{ strip = 1, only = {{ {only} }} }}"
                self.assertEqual(expected, self.payload(committed + stage))
        self.assertIn('"mad"', self.failure(committed + 'STAGE = { only = { "mad" } }'))

    def test_stage_function_generates_a_payload_nothing_was_fetched_for(self):
        self.assertEqual(
            {"gen.txt"},
            self.payload(
                "FETCH = function() end\n"
                'STAGE = function(_, stage_dir) envy.write(stage_dir .. "gen.txt", "x") end'
            ),
        )

    def test_an_archive_and_a_git_checkout_both_reach_the_payload(self):
        """`strip` is the archive's; the checkout keeps its own directory."""
        fetch = f"FETCH = {{ {self.fetch_archive()}, {self.fetch_git()} }}\n"
        stripped = {n.removeprefix("root/") for n in TEST_ARCHIVE_FILES}
        self.assertEqual({*TEST_ARCHIVE_FILES, "src.git/hello.txt"}, self.payload(fetch))
        self.assertEqual(
            {*stripped, "src.git/hello.txt"}, self.payload(fetch + "STAGE = { strip = 1 }")
        )

    def test_selectors_that_miss_a_git_checkout_fail(self):
        """A checkout is staged whole, so a table STAGE meant to prune one is an error."""
        for fetch, stage, names in (
            (self.fetch_git(), 'only = { "nope/**" }', "'only'"),
            (f"{{ {self.fetch_archive()}, {self.fetch_git()} }}", 'only = { "root" }', "'only'"),
            (self.fetch_git(), "strip = 1", "'strip'"),
        ):
            with self.subTest(stage=stage):
                err = self.failure(f"FETCH = {fetch}\nSTAGE = {{ {stage} }}")
                self.assertIn("local.s@v1", err)
                self.assertIn(names, err)
                self.assertIn("src.git", err)

    def test_only_with_nothing_fetched_is_unmatched(self):
        self.assertIn(
            '"nope"',
            self.failure('FETCH = function() end\nSTAGE = { only = { "nope" } }'),
        )

    def test_script_a_stage_function_returns_runs(self):
        fetch = f"FETCH = {self.fetch_archive()}\n"
        self.assertEqual(
            {"mark.txt"},
            self.payload(f'{fetch}STAGE = function() return "echo staged > mark.txt" end'),
        )
        self.assertIn(
            "Stage shell script failed",
            self.failure(f'{fetch}STAGE = function() return "exit 3" end'),
        )

    def test_stage_function_returning_no_script_fails(self):
        self.assertIn(
            "STAGE function for local.s@v1 must return nil or string, got number",
            self.failure(f"FETCH = {self.fetch_archive()}\nSTAGE = function() return 7 end"),
        )

    def test_a_package_that_produced_nothing_is_not_installed(self):
        for body in (
            f"FETCH = {self.fetch_archive()}\nSTAGE = function() end",
            "FETCH = function() end",
        ):
            with self.subTest(body=body):
                self.assertIn("local.s@v1: no payload", self.failure(body))


if __name__ == "__main__":
    unittest.main()

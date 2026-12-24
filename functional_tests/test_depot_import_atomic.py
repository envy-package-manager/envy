"""A depot import lands whole or not at all; install completes only what this run wrote.

An archive that failed partway once left a truncated pkg/ behind, the fallback build ran,
and the install phase marked the leftover complete: the cache kept 155 of a package's 623
files. Imports now extract to work/import/ and rename into place only once whole, and
install trusts a populated pkg/ only when a phase of this run could have written it.
"""

from __future__ import annotations

import hashlib
import io
import os
import shutil
import tarfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import parse_export_line

IDENTITY = "local.depot_atomic@v1"


def _tar_add(tar: tarfile.TarFile, name: str, data: bytes) -> None:
    info = tarfile.TarInfo(name=name)
    info.size = len(data)
    tar.addfile(info, io.BytesIO(data))


def _source_archive(path: Path) -> str:
    """root/file1.txt as a .tar.gz; returns its sha256."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        _tar_add(tar, "root/file1.txt", b"from source\n")
    path.write_bytes(buf.getvalue())
    return hashlib.sha256(buf.getvalue()).hexdigest()


def _truncated_depot_archive(path: Path) -> str:
    """A pkg/ archive whose second entry stops 1 MiB short; returns its sha256.

    Plain tar under a .tar.zst name: extraction sniffs the format, and the sha256 still
    matches, so the import gets as far as writing the first file before it fails.
    """
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
        _tar_add(tar, "pkg/partial-marker.txt", b"from the depot\n")
        _tar_add(tar, "pkg/zz-truncated.bin", b"x" * (1 << 20))
    data = buf.getvalue()[: 64 * 1024]
    path.write_bytes(data)
    return hashlib.sha256(data).hexdigest()


class TestDepotImportAtomic(EnvyTestCase):
    def setUp(self):
        super().setUp()
        source = self.work / "source.tar.gz"
        sha = _source_archive(source)
        spec = self.write_spec(
            "atomic.lua",
            f'IDENTITY = "{IDENTITY}"\n'
            "EXPORTABLE = true\n"
            f'FETCH = {{ source = "{self.lua_path(source)}", sha256 = "{sha}" }}\n'
            "STAGE = { strip = 1 }\n"
            "BUILD = function(install_dir, stage_dir)\n"
            '  envy.write(stage_dir .. "built.txt", "built\\n")\n'
            "end\n",
        )
        self.manifest = test_config.write_spec_manifest(self.work, [(IDENTITY, spec)])

    def depot_archive_name(self) -> str:
        """The archive name a depot would serve this package under: built, exported, and
        then dropped from the cache, so the next install starts from nothing."""
        run = self.install(self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        out = self.make_temp_dir("export")
        run = self.run_envy("export", "-o", out, "--manifest", self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        _, archive = parse_export_line(run.stdout.strip().splitlines()[0])
        test_config.rmtree(self.cache_root / "packages")
        return archive.name

    def pkg_listing(self) -> list[str]:
        entries = self.pkg_entries(IDENTITY)
        self.assertEqual(1, len(entries), entries)
        pkg = entries[0] / "pkg"
        return sorted(p.relative_to(pkg).as_posix() for p in pkg.rglob("*"))

    def test_truncated_archive_leaves_nothing_and_the_build_lands_whole(self):
        archive = self.make_temp_dir("depot") / self.depot_archive_name()
        sha = _truncated_depot_archive(archive)
        depot = self.work / "depot.txt"
        depot.write_text(f"{sha}  {archive.as_posix()}\n", encoding="utf-8")

        run = self.run_envy("import", depot, "--manifest", self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)

        results = [e.raw["result"] for e in run.events("depot_check", IDENTITY)]
        self.assertEqual(["hit", "import_failed"], results, run.stderr)  # the sha matched
        self.assertIn("depot: failed to import archive", run.stderr)
        self.assertTrue(self.pkg_complete(IDENTITY))
        # The source build's tree, and none of the archive's partial one.
        self.assertEqual(["built.txt", "file1.txt"], self.pkg_listing())
        self.assertFalse((self.pkg_entries(IDENTITY)[0] / "work").exists())

    def test_truncated_archive_import_command_leaves_no_entry(self):
        """`envy import <archive>` has no fallback: it fails, and leaves nothing behind
        that a later install could take for a package."""
        archive = self.make_temp_dir("depot") / self.depot_archive_name()
        _truncated_depot_archive(archive)

        run = self.run_envy("import", archive)
        self.assertNotEqual(0, run.returncode, run.stderr)
        for entry in self.pkg_entries(IDENTITY):
            self.assertFalse((entry / "envy-complete").exists())
            self.assertEqual([], list((entry / "pkg").glob("*")))
            self.assertFalse((entry / "work").exists())

        run = self.install(self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["built.txt", "file1.txt"], self.pkg_listing())


class _FetchOnlyImport(EnvyTestCase):
    IDENTITY = "local.depot_fetch_only@v1"

    def write_fetch_spec(self, build_fails: bool) -> Path:
        """FETCHes a.txt and b.txt; the spec text is not in the key, so both forms share
        one entry."""
        sources = []
        for name in ("a.txt", "b.txt"):
            path = self.work / name
            path.write_bytes(f"{name}\n".encode())
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            sources.append(f'{{ source = "{self.lua_path(path)}", sha256 = "{digest}" }}')
        spec = self.write_spec(
            "fetchonly.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            "EXPORTABLE = true\n"
            f"FETCH = {{ {', '.join(sources)} }}\n"
            + ('BUILD = function() error("forced build failure") end\n' if build_fails else ""),
        )
        return test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])

    def fetch_kept_and_archive(self) -> tuple[Path, Path]:
        """A fetch-only archive of a.txt and b.txt under the exported name, and fetch/ once it
        is imported over what a failed build kept: both files, and beside it the marker."""
        manifest = self.write_fetch_spec(build_fails=False)
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        out = self.make_temp_dir("export")
        run = self.run_envy("export", "-o", out, "--manifest", manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        _, exported = parse_export_line(run.stdout.strip().splitlines()[0])
        test_config.rmtree(self.cache_root / "packages")

        run = self.install(self.write_fetch_spec(build_fails=True))
        self.assertNotEqual(0, run.returncode, run.stderr)
        fetch = self.pkg_entries(self.IDENTITY)[0] / "fetch"
        self.assertEqual(["a.txt", "b.txt"], self.listing(fetch))

        archive = self.make_temp_dir("depot") / exported.name
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
            for name in ("a.txt", "b.txt"):
                _tar_add(tar, f"fetch/{name}", f"{name}\n".encode())
        archive.write_bytes(buf.getvalue())  # plain tar: extraction sniffs the format
        run = self.run_envy("import", archive)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["a.txt", "b.txt"], self.listing(fetch))
        self.assertTrue(self.marker(fetch).exists())
        return fetch, archive

    @staticmethod
    def marker(fetch: Path) -> Path:
        return fetch.parent / "envy-fetch-imported"

    @staticmethod
    def listing(directory: Path) -> list[str]:
        return sorted(p.name for p in directory.iterdir())

    def assert_builds_from(self, names: list[str]) -> None:
        run = self.install(self.write_fetch_spec(build_fails=False))
        self.assertEqual(0, run.returncode, run.stderr)
        pkg = self.pkg_entries(self.IDENTITY)[0] / "pkg"
        self.assertEqual(names, self.listing(pkg))


class TestFetchOnlyImport(_FetchOnlyImport):
    def test_a_fetch_only_import_replaces_fetch_whole_never_merging(self):
        """fetch/ becomes the archive's tree: what an earlier attempt left there goes."""
        fetch, archive = self.fetch_kept_and_archive()
        (fetch / "stale.txt").write_text("an earlier attempt's\n", encoding="utf-8")

        run = self.run_envy("import", archive)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("fetch-only import", run.stdout)
        self.assertEqual(["a.txt", "b.txt"], self.listing(fetch))
        self.assertFalse((fetch.parent / "work").exists())
        self.assert_builds_from(["a.txt", "b.txt"])


@unittest.skipUnless(os.name == "nt", "a file held against deletion needs Windows share modes")
class TestFetchOnlyImportOverAHeldFetch(_FetchOnlyImport):
    def test_a_clear_that_fails_partway_never_leaves_fetch_marked_imported(self):
        """A delete stops at the first held file, so fetch/ loses what sorts before it; its
        marker must go first, or the next install builds from what is left."""
        fetch, archive = self.fetch_kept_and_archive()

        with open(fetch / "b.txt", "rb"):  # Python's open shares read and write, not delete
            run = self.run_envy("import", archive)
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("cannot clear", run.stderr)
        self.assertFalse(self.marker(fetch).exists(), list(fetch.iterdir()))
        self.assert_builds_from(["a.txt", "b.txt"])

    def test_a_held_marker_stops_the_import_before_fetch_is_touched(self):
        """A marker that will not go leaves fetch/ as it was, marker and all: still whole, so
        still an import."""
        fetch, archive = self.fetch_kept_and_archive()

        with open(self.marker(fetch), "rb"):
            run = self.run_envy("import", archive)
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("cannot invalidate", run.stderr)
        self.assertEqual(["a.txt", "b.txt"], self.listing(fetch))
        self.assertTrue(self.marker(fetch).exists())
        self.assert_builds_from(["a.txt", "b.txt"])


@unittest.skipIf(shutil.which("git") is None, "git binary not available")
class TestInstallTrustsOnlyItsOwnPkg(EnvyTestCase):
    def test_a_pkg_no_phase_of_this_run_wrote_is_replaced_not_completed(self):
        """nanopb's shape: a git FETCH and no STAGE, BUILD or INSTALL, so the clone in
        work/stage/ is promoted. A pkg/ something else filled must not stand in for it."""
        repo = self.make_git_repo({"payload.txt": "from git\n"}, label="payload")
        sha = self.git("rev-parse", "HEAD", cwd=repo).stdout.strip()
        spec = self.write_spec(
            "gitpkg.lua",
            'IDENTITY = "local.gitpkg@v1"\n'
            "FETCH = function(tmp_dir)\n"
            '  envy.write(tmp_dir .. "../../pkg/stray.txt", "not this run\'s\\n")\n'
            f'  return {{ source = "{self.lua_path(repo)}", ref = "{sha}" }}\n'
            "end\n",
        )
        manifest = test_config.write_spec_manifest(self.work, [("local.gitpkg@v1", spec)])

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(self.pkg_complete("local.gitpkg@v1"))
        pkg = self.pkg_entries("local.gitpkg@v1")[0] / "pkg"
        self.assertFalse((pkg / "stray.txt").exists())
        self.assertEqual(
            "from git\n",
            (pkg / "payload.git" / "payload.txt").read_text(encoding="utf-8").replace(
                "\r\n", "\n"
            ),
        )

    def test_a_stage_function_writes_work_stage_so_a_filled_pkg_is_not_its_own(self):
        """STAGE stages into work/stage/, never pkg/. With no BUILD or INSTALL, a pkg/ FETCH
        filled must give way to that tree."""
        payload = self.work / "payload.txt"
        payload.write_text("fetched\n", encoding="utf-8")
        digest = hashlib.sha256(payload.read_bytes()).hexdigest()
        spec = self.write_spec(
            "stagefn.lua",
            'IDENTITY = "local.stagefn@v1"\n'
            "FETCH = function(tmp_dir)\n"
            '  envy.write(tmp_dir .. "../../pkg/stray.txt", "not this run\'s\\n")\n'
            f'  return {{ source = "{self.lua_path(payload)}", sha256 = "{digest}" }}\n'
            "end\n"
            "STAGE = function(fetch_dir, stage_dir)\n"
            '  assert(envy.exists(fetch_dir .. "payload.txt"))\n'
            '  envy.write(stage_dir .. "staged.txt", "staged\\n")\n'
            "end\n",
        )
        manifest = test_config.write_spec_manifest(self.work, [("local.stagefn@v1", spec)])

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(self.pkg_complete("local.stagefn@v1"))
        pkg = self.pkg_entries("local.stagefn@v1")[0] / "pkg"
        self.assertEqual(["staged.txt"], sorted(p.name for p in pkg.iterdir()))


if __name__ == "__main__":
    unittest.main()

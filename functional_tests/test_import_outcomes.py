"""What a depot import that does not land leaves, and what it says.

A depot hit ends one of five ways: imported; an archive that will not download; one that
fails its sha256 (traced `sha_mismatch`); one that fails to import (`import_failed`); or
one holding neither pkg/ nor fetch/. All but the first fall back to a source build, which
finds none of the import's download or staging; `envy import <archive>` has no fallback
and fails.
"""

from __future__ import annotations

import hashlib
import io
import os
import sys
import tarfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import parse_export_line


def _tar(path: Path, files: dict[str, bytes], dirs: dict[str, int] | None = None) -> str:
    """`files` as a plain tar at `path` (extraction sniffs the format, whatever the
    .tar.zst name says), after directory entries `dirs` with their modes; returns its
    sha256."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for name, mode in (dirs or {}).items():
            info = tarfile.TarInfo(name)
            info.type = tarfile.DIRTYPE
            info.mode = mode
            tar.addfile(info)
        for name, data in files.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    path.write_bytes(buf.getvalue())
    return hashlib.sha256(buf.getvalue()).hexdigest()


class _DepotCase(EnvyTestCase):
    IDENTITY = ""

    def exported_name(self, manifest: Path) -> str:
        """The name a depot serves the package under: built, exported, then dropped from
        the cache, so the next run starts from nothing."""
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        out = self.make_temp_dir("export")
        run = self.run_envy("export", "-o", out, "--manifest", manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        _, archive = parse_export_line(run.stdout.strip().splitlines()[0])
        test_config.rmtree(self.cache_root / "packages")
        return archive.name

    def import_depot(self, manifest: Path, lines: list[str]):
        depot = self.work / "depot.txt"
        depot.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
        return self.run_envy("import", depot, "--manifest", manifest)

    def depot_results(self, run) -> list[str]:
        return [e.raw["result"] for e in run.events("depot_check", self.IDENTITY)]

    def pkg_listing(self) -> list[str]:
        entries = self.pkg_entries(self.IDENTITY)
        self.assertEqual(1, len(entries), entries)
        pkg = entries[0] / "pkg"
        return sorted(p.relative_to(pkg).as_posix() for p in pkg.rglob("*"))


class TestDepotFallbacks(_DepotCase):
    IDENTITY = "local.depot_outcome@v1"

    def setUp(self):
        super().setUp()
        source = self.work / "source.tar.gz"
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            info = tarfile.TarInfo("root/file1.txt")
            info.size = 12
            tar.addfile(info, io.BytesIO(b"from source\n"))
        source.write_bytes(buf.getvalue())
        spec = self.write_spec(
            "outcome.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            "EXPORTABLE = true\n"
            f'FETCH = {{ source = "{self.lua_path(source)}", '
            f'sha256 = "{hashlib.sha256(buf.getvalue()).hexdigest()}" }}\n'
            "STAGE = { strip = 1 }\n"
            "BUILD = function(install_dir, stage_dir)\n"
            '  assert(envy.is_dir(install_dir), "BUILD found no pkg/")\n'
            '  envy.write(stage_dir .. "built.txt", "built\\n")\n'
            "end\n",
        )
        self.manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])
        self.archive = self.make_temp_dir("depot") / self.exported_name(self.manifest)

    def test_a_sha_mismatch_is_traced_apart_from_an_import_failure(self):
        sha = _tar(self.archive, {"pkg/from-depot.txt": b"depot\n"})
        wrong = "0" * 64
        self.assertNotEqual(sha, wrong)

        run = self.import_depot(self.manifest, [f"{wrong}  {self.archive.as_posix()}"])
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("SHA256 mismatch", run.stderr)
        self.assertEqual(["hit", "sha_mismatch"], self.depot_results(run))
        self.assertEqual(["built.txt", "file1.txt"], self.pkg_listing())

    def test_an_archive_holding_neither_pkg_nor_fetch_falls_back_to_a_source_build(self):
        sha = _tar(self.archive, {"other/x.txt": b"neither\n"})

        run = self.import_depot(self.manifest, [f"{sha}  {self.archive.as_posix()}"])
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("did not populate pkg/ or fetch/", run.stderr)
        self.assertEqual(["hit"], self.depot_results(run))  # imported nothing; no failure
        self.assertTrue(self.pkg_complete(self.IDENTITY))
        self.assertEqual(["built.txt", "file1.txt"], self.pkg_listing())

    @unittest.skipUnless(sys.platform.startswith("linux") and os.geteuid() != 0,
                         "Linux refuses to move a directory its owner may not write")
    def test_a_rename_that_fails_after_its_clear_leaves_pkg_for_the_source_build(self):
        """pkg/ is cleared, then the archive's read-only pkg/ will not move over it (its
        `..` cannot be rewritten): the import puts pkg/ back for the build that follows."""
        sha = _tar(self.archive, {"pkg/from-depot.txt": b"depot\n"}, dirs={"pkg": 0o555})

        run = self.import_depot(self.manifest, [f"{sha}  {self.archive.as_posix()}"])
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["hit", "import_failed"], self.depot_results(run))
        self.assertEqual(["built.txt", "file1.txt"], self.pkg_listing())

    def test_the_import_command_refuses_an_archive_holding_neither(self):
        _tar(self.archive, {"other/x.txt": b"neither\n"})

        run = self.run_envy("import", self.archive)
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn("import: archive did not populate pkg/ or fetch/ directories", run.stderr)
        for entry in self.pkg_entries(self.IDENTITY):
            self.assertFalse((entry / "envy-complete").exists(), entry)
            self.assertFalse((entry / "work").exists(), entry)

        run = self.install(self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["built.txt", "file1.txt"], self.pkg_listing())


class TestRemoteFetchOnlyImport(_DepotCase):
    """A remote archive is downloaded beside the entry and extracted into work/import/;
    the build phases that follow a fetch-only import, or a failed one, find neither."""

    IDENTITY = "local.depot_remote_fetch@v1"

    def setUp(self):
        super().setUp()
        sources = []
        for name in ("a.txt", "b.txt"):
            path = self.work / name
            path.write_bytes(f"{name}\n".encode())
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            sources.append(f'{{ source = "{self.lua_path(path)}", sha256 = "{digest}" }}')
        spec = self.write_spec(
            "remote.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            f"FETCH = {{ {', '.join(sources)} }}\n"
            "BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir)\n"
            '  local function seen(p) return envy.exists(p) and "left" or "gone" end\n'
            '  envy.write(install_dir .. "seen.txt", seen(tmp_dir .. "depot-fetch") .. " "\n'
            '    .. seen(stage_dir .. "../import") .. " "\n'
            '    .. (envy.exists(fetch_dir .. "a.txt") and "fetched" or "unfetched"))\n'
            "end\n",
        )
        self.manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])
        self.serve = self.make_temp_dir("serve")
        self.archive = self.serve / self.exported_name(self.manifest)
        self.url = f"{self.serve_directory(self.serve)}/{self.archive.name}"

    def seen(self) -> str:
        return (self.pkg_entries(self.IDENTITY)[0] / "pkg" / "seen.txt").read_text(
            encoding="utf-8"
        )

    def test_a_fetch_only_import_leaves_the_build_neither_download_nor_staging(self):
        sha = _tar(self.archive, {"fetch/a.txt": b"a.txt\n", "fetch/b.txt": b"b.txt\n"})
        for name in ("a.txt", "b.txt"):  # only the import can supply fetch/ now
            (self.work / name).unlink()

        run = self.import_depot(self.manifest, [f"{sha}  {self.url}"])
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["hit"], self.depot_results(run))
        self.assertEqual("gone gone fetched", self.seen())

    def test_an_archive_that_fails_its_sha_is_gone_before_the_source_build(self):
        _tar(self.archive, {"fetch/a.txt": b"a.txt\n", "fetch/b.txt": b"b.txt\n"})

        run = self.import_depot(self.manifest, [f"{'0' * 64}  {self.url}"])
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["hit", "sha_mismatch"], self.depot_results(run))
        self.assertEqual("gone gone fetched", self.seen())

    def test_an_archive_that_will_not_download_is_gone_before_the_source_build(self):
        missing = self.url.replace(self.archive.name, f"missing/{self.archive.name}")
        run = self.import_depot(self.manifest, [f"{'0' * 64}  {missing}"])
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("depot: failed to download archive", run.stderr)
        self.assertEqual("gone gone fetched", self.seen())


if __name__ == "__main__":
    unittest.main()

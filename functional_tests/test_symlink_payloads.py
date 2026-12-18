"""A payload's symlinks stay symlinks, or envy stops and says why.

Windows lets an account create symbolic links only under Developer Mode or elevated.
Without that, libarchive failed partway through an archive and libgit2 quietly wrote the
link's target as a text file, so one cache key held a different tree on every machine.
Now archives and checkouts alike make real links; a host that cannot is a hard error
naming the package, the entry and the fix, with no depot fallback and no stub.

ENVY_TEST_NO_SYMLINKS makes envy answer as such a host on any platform, so the refusal
runs everywhere; tests needing real links probe the host and skip where it cannot.
"""

from __future__ import annotations

import hashlib
import io
import os
import shutil
import tarfile
import tempfile
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .test_config import parse_export_line

_GIT = shutil.which("git")


def _host_can_symlink() -> bool:
    with tempfile.TemporaryDirectory() as d:
        try:
            os.symlink("target", Path(d) / "link")
        except OSError:
            return False
    return True


_CAN_SYMLINK = _host_can_symlink()


def _links_tar(prefix: str) -> bytes:
    """`prefix`/real.txt and `prefix`/sub/link.txt -> ../real.txt, as a plain tar."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
        data = b"real\n"
        info = tarfile.TarInfo(f"{prefix}/real.txt")
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))
        link = tarfile.TarInfo(f"{prefix}/sub/link.txt")
        link.type = tarfile.SYMTYPE
        link.linkname = "../real.txt"
        tar.addfile(link)
    return buf.getvalue()


def _no_symlinks_env() -> dict[str, str]:
    env = test_config.get_test_env()
    env["ENVY_TEST_NO_SYMLINKS"] = "1"
    return env


class _SymlinkCase(EnvyTestCase):
    def assert_refused(self, run, identity: str, entry: str) -> None:
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn(f"{identity}: cannot create symbolic link {entry}", run.stderr)
        self.assertIn("Developer Mode", run.stderr)
        self.assertIn("elevated", run.stderr)

    def assert_nothing_cached(self, identity: str) -> None:
        for entry in self.pkg_entries(identity):
            self.assertFalse((entry / "envy-complete").exists(), entry)
            self.assertEqual([], list((entry / "pkg").glob("*")), entry)

    def link_text(self, path: Path) -> str:
        self.assertTrue(path.is_symlink(), f"{path} is not a symlink")
        return os.readlink(path).replace("\\", "/")


class TestDepotArchiveSymlinks(_SymlinkCase):
    IDENTITY = "local.depot_links@v1"

    def setUp(self):
        super().setUp()
        source = self.work / "source.tar.gz"
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            info = tarfile.TarInfo("root/file1.txt")
            info.size = 3
            tar.addfile(info, io.BytesIO(b"src"))
        source.write_bytes(buf.getvalue())
        spec = self.write_spec(
            "links.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            "EXPORTABLE = true\n"
            f'FETCH = {{ source = "{self.lua_path(source)}", '
            f'sha256 = "{hashlib.sha256(buf.getvalue()).hexdigest()}" }}\n'
            "STAGE = { strip = 1 }\n",
        )
        self.manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])

        # The name a depot serves this package under; then the cache forgets it.
        run = self.install(self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        out = self.make_temp_dir("export")
        run = self.run_envy("export", "-o", out, "--manifest", self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        _, exported = parse_export_line(run.stdout.strip().splitlines()[0])
        test_config.rmtree(self.cache_root / "packages")

        archive = self.make_temp_dir("depot") / exported.name
        archive.write_bytes(_links_tar("pkg"))
        self.depot = self.work / "depot.txt"
        self.depot.write_text(
            f"{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.as_posix()}\n",
            encoding="utf-8",
        )

    def test_refused_import_fails_hard_without_falling_back(self):
        """A source build makes the same links, so a refused import is the end of it."""
        run = self.run_envy(
            "import", self.depot, "--manifest", self.manifest, env=_no_symlinks_env()
        )
        self.assert_refused(run, self.IDENTITY, "pkg/sub/link.txt -> ../real.txt")
        phases = [e.raw["phase"] for e in run.events("phase_start", self.IDENTITY)]
        self.assertIn("import", phases)
        self.assertNotIn("fetch", phases, "the import fell back to a source build")
        self.assert_nothing_cached(self.IDENTITY)
        for entry in self.pkg_entries(self.IDENTITY):
            self.assertFalse((entry / "work").exists(), entry)

    @unittest.skipUnless(_CAN_SYMLINK, "this host cannot create symlinks")
    def test_imported_link_is_a_link(self):
        run = self.run_envy("import", self.depot, "--manifest", self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        pkg = self.pkg_entries(self.IDENTITY)[0] / "pkg"
        self.assertEqual("../real.txt", self.link_text(pkg / "sub" / "link.txt"))
        self.assertEqual("real\n", (pkg / "sub" / "link.txt").read_text(encoding="utf-8"))


class TestStagedArchiveSymlinks(_SymlinkCase):
    IDENTITY = "local.staged_links@v1"

    def setUp(self):
        super().setUp()
        archive = self.work / "links.tar"
        archive.write_bytes(_links_tar("root"))
        spec = self.write_spec(
            "staged.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            f'FETCH = {{ source = "{self.lua_path(archive)}", '
            f'sha256 = "{hashlib.sha256(archive.read_bytes()).hexdigest()}" }}\n'
            "STAGE = { strip = 1 }\n",
        )
        self.manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])

    def test_refused_extraction_fails_hard(self):
        run = self.install(self.manifest, env=_no_symlinks_env())
        self.assert_refused(run, self.IDENTITY, "sub/link.txt -> ../real.txt")
        self.assert_nothing_cached(self.IDENTITY)

    @unittest.skipIf(_CAN_SYMLINK, "this host can create symlinks")
    def test_an_incapable_host_is_refused_without_the_test_hook(self):
        """envy's own probe, not ENVY_TEST_NO_SYMLINKS, finds the missing right."""
        run = self.install(self.manifest)
        self.assert_refused(run, self.IDENTITY, "sub/link.txt -> ../real.txt")
        self.assert_nothing_cached(self.IDENTITY)

    @unittest.skipUnless(_CAN_SYMLINK, "this host cannot create symlinks")
    def test_extracted_link_is_a_link(self):
        run = self.install(self.manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        pkg = self.pkg_entries(self.IDENTITY)[0] / "pkg"
        self.assertEqual("../real.txt", self.link_text(pkg / "sub" / "link.txt"))


@unittest.skipUnless(_CAN_SYMLINK, "this host cannot create symlinks")
class TestExtractThroughALink(_SymlinkCase):
    def test_no_directory_is_made_through_the_archives_own_link(self):
        """create_directories follows a link: `d -> <outside>` then `d/sub/f.txt` once
        made <outside>/sub before libarchive refused the entry."""
        outside = self.make_temp_dir("outside")
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
            link = tarfile.TarInfo("d")
            link.type = tarfile.SYMTYPE
            link.linkname = outside.as_posix()
            tar.addfile(link)
            info = tarfile.TarInfo("d/sub/f.txt")
            info.size = 8
            tar.addfile(info, io.BytesIO(b"escaped\n"))
        archive = self.work / "evil.tar"
        archive.write_bytes(buf.getvalue())

        run = self.run_envy("extract", archive, self.work / "dest")
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertEqual([], list(outside.iterdir()))
        self.assertIn("d/sub/f.txt passes through the symlink d", run.stderr)


@unittest.skipIf(_GIT is None, "git binary not available")
class TestGitCheckoutSymlinks(_SymlinkCase):
    IDENTITY = "local.git_links@v1"

    def setUp(self):
        super().setUp()
        repo = self.make_git_repo({"real.txt": "real\n"}, label="links")
        # The link goes in through the index alone, so making it needs no symlink here.
        blob = test_config.run(
            [_GIT, "hash-object", "-w", "--stdin"],
            input="../real.txt",
            cwd=str(repo),
            capture_output=True,
            text=True,
        )
        self.assertEqual(0, blob.returncode, blob.stderr)
        self.git(
            "update-index",
            "--add",
            "--cacheinfo",
            f"120000,{blob.stdout.strip()},sub/link.txt",
            cwd=repo,
        )
        self.git("commit", "-m", "link", cwd=repo)
        sha = self.git("rev-parse", "HEAD", cwd=repo).stdout.strip()
        spec = self.write_spec(
            "gitlinks.lua",
            f'IDENTITY = "{self.IDENTITY}"\n'
            f'FETCH = {{ source = "{self.lua_path(repo)}", ref = "{sha}" }}\n',
        )
        self.manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])

    def test_refused_checkout_fails_hard_before_writing(self):
        run = self.install(self.manifest, env=_no_symlinks_env())
        self.assert_refused(run, self.IDENTITY, "sub/link.txt")
        self.assert_nothing_cached(self.IDENTITY)

    @unittest.skipUnless(_CAN_SYMLINK, "this host cannot create symlinks")
    def test_checked_out_link_is_a_link_whatever_git_config_says(self):
        """core.symlinks is pinned per checkout, so a host config of false (Git for
        Windows' default) never turns a link into a file holding its target."""
        env = test_config.get_test_env()
        env["GIT_CONFIG_GLOBAL"] = str(self.work / "gitconfig")
        (self.work / "gitconfig").write_text("[core]\n\tsymlinks = false\n", encoding="utf-8")
        run = self.install(self.manifest, env=env)
        self.assertEqual(0, run.returncode, run.stderr)
        pkg = self.pkg_entries(self.IDENTITY)[0] / "pkg"
        self.assertEqual("../real.txt", self.link_text(pkg / "links.git" / "sub" / "link.txt"))


if __name__ == "__main__":
    unittest.main()

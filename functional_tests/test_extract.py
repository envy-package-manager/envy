from __future__ import annotations

import bz2
import errno
import gzip
import io
import lzma
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path

from . import test_config

FIXTURES = Path(__file__).resolve().parent.parent / "test_data" / "archives"

# "[extract] 3/12 files 1.00KB/4.00KB name: 25.0%" with stated totals, else "3 files name".
ROW = re.compile(r"\[extract\] (\d+)(?:/(\d+))? files(?: (\S+)/(\S+))? \S+: ([\d.]+)%$")

# Test file structure: root/{file1.txt, file2.txt, subdir1/{file3.txt, nested/file4.txt}, subdir2/file5.txt}
TEST_FILES = {
    "root/file1.txt": "Root file content\n",
    "root/file2.txt": "Another root file\n",
    "root/subdir1/file3.txt": "Subdirectory file\n",
    "root/subdir1/nested/file4.txt": "Nested file content\n",
    "root/subdir2/file5.txt": "Second subdir file\n",
}


def create_tar_archive(output_path: Path, compression: str | None = None) -> None:
    """Create a tar archive with test files."""
    mode = "w"
    if compression == "gz":
        mode = "w:gz"
    elif compression == "bz2":
        mode = "w:bz2"
    elif compression == "xz":
        mode = "w:xz"

    with tarfile.open(output_path, mode) as tar:
        for name, content in TEST_FILES.items():
            data = content.encode("utf-8")
            info = tarfile.TarInfo(name=name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))


def create_tar_zst_archive(output_path: Path) -> None:
    """Create a zstd-compressed tar archive."""
    try:
        import zstandard as zstd
    except ImportError:
        # Fall back to creating via subprocess if zstandard not available
        tar_path = output_path.with_suffix("")
        create_tar_archive(tar_path)
        test_config.run(
            ["zstd", "-f", str(tar_path), "-o", str(output_path)], check=True
        )
        tar_path.unlink()
        return

    # Create tar in memory
    tar_buffer = io.BytesIO()
    with tarfile.open(fileobj=tar_buffer, mode="w") as tar:
        for name, content in TEST_FILES.items():
            data = content.encode("utf-8")
            info = tarfile.TarInfo(name=name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))

    # Compress with zstd
    cctx = zstd.ZstdCompressor()
    compressed = cctx.compress(tar_buffer.getvalue())
    output_path.write_bytes(compressed)


def create_zip_archive(output_path: Path) -> None:
    """Create a zip archive with test files (no root/ prefix)."""
    with zipfile.ZipFile(output_path, "w", zipfile.ZIP_DEFLATED) as zf:
        for name, content in TEST_FILES.items():
            # Strip 'root/' prefix for zip format
            zip_name = name.replace("root/", "", 1)
            zf.writestr(zip_name, content)


BARE_CONTENT = b"Bare compression test\n"


def create_bare_gz(output_path: Path) -> None:
    with gzip.open(output_path, "wb") as f:
        f.write(BARE_CONTENT)


def create_bare_bz2(output_path: Path) -> None:
    with bz2.open(output_path, "wb") as f:
        f.write(BARE_CONTENT)


def create_bare_xz(output_path: Path) -> None:
    with lzma.open(output_path, "wb") as f:
        f.write(BARE_CONTENT)


class _Unseekable(io.RawIOBase):
    """A pipe-like sink: zipfile then leaves each entry's size to a trailing descriptor."""

    def __init__(self, sink: io.BytesIO) -> None:
        self._sink = sink

    def writable(self) -> bool:
        return True

    def write(self, data) -> int:
        return self._sink.write(data)


def streamed_zip(files: dict[str, bytes], comment: bytes = b"") -> bytes:
    sink = io.BytesIO()
    with zipfile.ZipFile(_Unseekable(sink), "w", zipfile.ZIP_DEFLATED) as zf:
        for name, data in files.items():
            zf.writestr(name, data)
        zf.comment = comment
    return sink.getvalue()


def stored_rar5(files: dict[str, bytes]) -> bytes:
    """An uncompressed RAR5, which no Python module writes; "name/" is a directory."""

    def vint(n: int) -> bytes:
        return bytes([n & 0x7F | 0x80]) + vint(n >> 7) if n > 0x7F else bytes([n])

    def block(*fields: int, name: bytes = b"", data: bytes = b"") -> bytes:
        body = b"".join(map(vint, fields)) + name
        sized = vint(len(body)) + body
        return struct.pack("<I", zlib.crc32(sized)) + sized + data

    out = b"Rar!\x1a\x07\x01\x00" + block(1, 0, 0)
    for path, data in files.items():
        is_dir, name, size = path.endswith("/"), path.rstrip("/").encode(), len(data)
        mode = 0o40755 if is_dir else 0o100644
        # file header, has data: its size, directory flag, size, mode, stored, Unix, name
        fields = (2, 2, size, int(is_dir), size, mode, 0, 1, len(name))
        out += block(*fields, name=name, data=data)
    return out + block(5, 0, 0)


class EnvyExtractTests(unittest.TestCase):
    def setUp(self) -> None:
        self._envy_binary = test_config.get_envy_executable()
        self._tmpdir = tempfile.mkdtemp(prefix="envy-extract-test-")
        self._archives_dir = Path(self._tmpdir) / "archives"
        self._archives_dir.mkdir()

        # Create test archives
        create_tar_archive(self._archives_dir / "test.tar")
        create_tar_archive(self._archives_dir / "test.tar.gz", compression="gz")
        create_tar_archive(self._archives_dir / "test.tar.bz2", compression="bz2")
        create_tar_archive(self._archives_dir / "test.tar.xz", compression="xz")
        create_zip_archive(self._archives_dir / "test.zip")

        # Bare single-stream compressed fixtures
        create_bare_gz(self._archives_dir / "hello.txt.gz")
        create_bare_bz2(self._archives_dir / "hello.txt.bz2")
        create_bare_xz(self._archives_dir / "hello.txt.xz")

    def tearDown(self) -> None:
        import shutil

        shutil.rmtree(self._tmpdir, ignore_errors=True)

    def _run_envy(
        self,
        *args: str,
        cwd: str | None = None,
        env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        self.assertTrue(
            self._envy_binary.exists(), f"Expected envy binary at {self._envy_binary}"
        )
        return test_config.run(
            [str(self._envy_binary), *args],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env if env is not None else os.environ.copy(),
            cwd=cwd,
        )

    def _extract_rows(
        self, archive: str | Path, tmpdir: str, *args: str
    ) -> tuple[list[str], str]:
        """The [extract] progress rows of one extraction, off a TTY, and its stderr."""
        env = os.environ.copy()
        env["TERM"] = "dumb"
        env["ENVY_TEST_FALLBACK_THROTTLE_MS"] = "0"
        path = archive if isinstance(archive, Path) else self._archives_dir / archive
        result = self._run_envy("extract", str(path), tmpdir, *args, env=env)
        self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
        rows = [ln.strip() for ln in result.stderr.splitlines() if "[extract]" in ln]
        self.assertTrue(rows, f"extract drew no progress row: {result.stderr}")
        return rows, result.stderr

    def test_extract_reports_progress_and_finishes_on_a_full_bar(self) -> None:
        """Unpacking is a wait, so it draws, and lands on a full bar when the archive is
        out."""
        with tempfile.TemporaryDirectory() as tmpdir:
            rows, stderr = self._extract_rows("test.tar", tmpdir)
            self.assertTrue(
                rows[-1].endswith(": 100.0%"),
                f"extract did not finish on a full bar: {rows}",
            )
            self.assertIn(
                "files", rows[-1], f"progress row carries no file count: {rows[-1]}"
            )

            # The bar reports work the count below has already summarized: it lands above.
            lines = stderr.splitlines()
            row_idx = max(i for i, ln in enumerate(lines) if "[extract]" in ln)
            count_idx = min(i for i, ln in enumerate(lines) if "Extracted" in ln)
            self.assertLess(
                row_idx,
                count_idx,
                f"finished bar landed below the extraction count: {lines}",
            )

    def test_extract_counts_against_totals_an_archive_states(self) -> None:
        """A plain tar or a zip states its contents in headers a seek apart, so the row
        counts against them; nothing was decompressed to learn them."""
        for archive in ("test.tar", "test.zip"):
            with self.subTest(archive=archive), tempfile.TemporaryDirectory() as tmpdir:
                rows, _ = self._extract_rows(archive, tmpdir)
                self.assertIn("5/5 files 93B/93B", rows[-1])

    def test_extract_counts_files_over_bytes_read_when_totals_are_unstated(self) -> None:
        """A compressed tar states nothing short of decompressing it: the row counts files
        with no total, its bar riding the archive bytes read."""
        for archive in ("test.tar.gz", "test.tar.xz", "test.tar.bz2"):
            with self.subTest(archive=archive), tempfile.TemporaryDirectory() as tmpdir:
                rows, _ = self._extract_rows(archive, tmpdir)
                self.assertIn(f"5 files {archive}", rows[-1])
                self.assertNotIn("/5", rows[-1])
                self.assertTrue(rows[-1].endswith(": 100.0%"), rows)

    def test_extract_stated_totals_match_what_extraction_writes(self) -> None:
        """The totals a plain tar or zip states for a selection are exactly the files and
        bytes extraction then writes."""
        for archive in ("test.tar", "test.zip"):
            for only in ([], ["root/*.txt"], ["root/subdir?"], ["root/**", "!root/subdir1/**"]):
                with self.subTest(archive=archive, only=only):
                    with tempfile.TemporaryDirectory() as tmpdir:
                        args = [arg for o in only for arg in ("--only", o)]
                        rows, stderr = self._extract_rows(FIXTURES / archive, tmpdir, *args)
                        written = [p for p in Path(tmpdir).rglob("*") if p.is_file()]
                        size = f"{sum(p.stat().st_size for p in written)}B"
                        self.assertIn(f"Extracted {len(written)} files", stderr)
                        self.assertIn(
                            f"{len(written)}/{len(written)} files {size}/{size}", rows[-1]
                        )

    def test_extract_progress_only_climbs(self) -> None:
        """Counts and percentages never step back, and land on the extracted count: by
        archive bytes read when totals are unstated, by content bytes when stated."""
        with tempfile.TemporaryDirectory() as tmpdir:
            for name, mode in (("many.tar.gz", "w:gz"), ("many.tar", "w")):
                archive = Path(tmpdir) / name
                with tarfile.open(archive, mode) as tar:
                    for i in range(150):
                        data = os.urandom(1024)
                        info = tarfile.TarInfo(name=f"root/f{i:03}.bin")
                        info.size = len(data)
                        tar.addfile(info, io.BytesIO(data))
                with self.subTest(archive=name):
                    rows, _ = self._extract_rows(archive, str(Path(tmpdir) / f"out-{name}"))
                    parsed = [ROW.search(r) for r in rows]
                    self.assertTrue(all(parsed), rows)
                    files = [int(m.group(1)) for m in parsed]
                    percents = [float(m.group(5)) for m in parsed]
                    self.assertEqual(sorted(files), files, rows)
                    self.assertEqual(sorted(percents), percents, rows)
                    self.assertEqual((150, 100.0), (files[-1], percents[-1]), rows)
                    stated = {m.group(2) for m in parsed}
                    self.assertEqual({"150"} if name == "many.tar" else {None}, stated, rows)

    def test_extract_reads_envys_trailer(self) -> None:
        """A .tar.zst carrying envy's trailer counts against it, and still decodes
        everywhere: zstd steps over the skippable frame."""
        stated = FIXTURES / "stated.tar.zst"
        with tempfile.TemporaryDirectory() as tmpdir:
            rows, stderr = self._extract_rows(stated, tmpdir)
            self.assertIn("5/5 files 93B/93B", rows[-1])
            self.assertIn("Extracted 5 files", stderr)
        if zstd := shutil.which("zstd"):
            check = test_config.run([zstd, "-tq", str(stated)], capture_output=True)
            self.assertEqual(check.returncode, 0, check.stderr)

    def _verify_extracted_structure(self, extract_dir: Path) -> None:
        """Verify the expected directory structure and file contents after extraction."""
        # For tar archives, the structure includes 'root/' prefix
        # For zip archive created with relative paths, files are at the top level

        # Check if we have the root directory (tar format)
        root_dir = extract_dir / "root"
        if root_dir.exists():
            base = root_dir
        else:
            # Zip format - files at top level
            base = extract_dir

        # Verify all expected files exist
        file1 = base / "file1.txt"
        file2 = base / "file2.txt"
        file3 = base / "subdir1" / "file3.txt"
        file4 = base / "subdir1" / "nested" / "file4.txt"
        file5 = base / "subdir2" / "file5.txt"

        self.assertTrue(file1.exists(), f"Expected {file1} to exist")
        self.assertTrue(file2.exists(), f"Expected {file2} to exist")
        self.assertTrue(file3.exists(), f"Expected {file3} to exist")
        self.assertTrue(file4.exists(), f"Expected {file4} to exist")
        self.assertTrue(file5.exists(), f"Expected {file5} to exist")

        # Verify file contents
        self.assertEqual("Root file content\n", file1.read_text())
        self.assertEqual("Another root file\n", file2.read_text())
        self.assertEqual("Subdirectory file\n", file3.read_text())
        self.assertEqual("Nested file content\n", file4.read_text())
        self.assertEqual("Second subdir file\n", file5.read_text())

        # Verify directories exist
        self.assertTrue((base / "subdir1").is_dir())
        self.assertTrue((base / "subdir2").is_dir())
        self.assertTrue((base / "subdir1" / "nested").is_dir())

    def test_extract_missing_archive_fails(self) -> None:
        """Test that extracting a non-existent archive fails with appropriate error."""
        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", "nonexistent.tar.gz", tmpdir)

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not exist", result.stderr)

    def test_extract_tar(self) -> None:
        """Test extracting a plain .tar archive."""
        archive = self._archives_dir / "test.tar"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)
            self.assertIn("files", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    def test_extract_tar_gz(self) -> None:
        """Test extracting a .tar.gz (gzip compressed tar) archive."""
        archive = self._archives_dir / "test.tar.gz"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    def test_extract_tar_bz2(self) -> None:
        """Test extracting a .tar.bz2 (bzip2 compressed tar) archive."""
        archive = self._archives_dir / "test.tar.bz2"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    def test_extract_tar_xz(self) -> None:
        """Test extracting a .tar.xz (xz/lzma compressed tar) archive."""
        archive = self._archives_dir / "test.tar.xz"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    @unittest.skip("zstd archive creation requires zstandard module or zstd binary")
    def test_extract_tar_zst(self) -> None:
        """Test extracting a .tar.zst (zstd compressed tar) archive."""
        archive = self._archives_dir / "test.tar.zst"
        create_tar_zst_archive(archive)
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    def test_extract_zip(self) -> None:
        """Test extracting a .zip archive."""
        archive = self._archives_dir / "test.zip"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    def test_extract_streamed_zip_keeps_its_contents(self) -> None:
        """A zip whose directory libarchive cannot find is read front to back, where a
        streamed entry states no size. That is unknown, not empty."""
        files = {f"dir/file{i}.txt": f"payload {i}\n".encode() * 40 for i in range(3)}
        cases = {
            "long comment": streamed_zip(files, comment=b"x" * 20000),
            "damaged tail": streamed_zip(files)[:-10],
        }
        for name, data in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmpdir:
                archive = Path(tmpdir) / "streamed.zip"
                archive.write_bytes(data)
                dest = Path(tmpdir) / "dest"
                result = self._run_envy("extract", str(archive), str(dest))
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertEqual(files, {n: (dest / n).read_bytes() for n in files})

    def test_extract_a_rar_holding_a_directory(self) -> None:
        """A directory has no data, and libarchive fails a read of it in this format."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "dirs.rar"
            archive.write_bytes(stored_rar5({"d/": b"", "d/f.txt": b"inner\n"}))
            dest = Path(tmpdir) / "dest"
            result = self._run_envy("extract", str(archive), str(dest))
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertEqual(b"inner\n", (dest / "d" / "f.txt").read_bytes())

    def test_extract_a_hard_link_that_repeats_its_targets_size(self) -> None:
        """Some tar writers give a hard link its target's size, though no data follows."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "sized.tar"
            with tarfile.open(archive, "w", format=tarfile.GNU_FORMAT) as tar:
                target, link = tarfile.TarInfo("target"), tarfile.TarInfo("link")
                target.size = link.size = 6
                link.type, link.linkname = tarfile.LNKTYPE, "target"
                tar.addfile(target, io.BytesIO(b"inner\n"))
                tar.addfile(link)
            dest = Path(tmpdir) / "dest"
            result = self._run_envy("extract", str(archive), str(dest))
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertEqual(b"inner\n", (dest / "link").read_bytes())

    @unittest.skipIf(sys.platform == "win32", "Windows words the refusal its own way")
    def test_extract_says_why_a_file_could_not_be_written(self) -> None:
        """libarchive's text names the file alone; the system's reason must follow."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "long.tar"
            with tarfile.open(archive, "w") as tar:
                tar.addfile(tarfile.TarInfo("n" * 300))
            result = self._run_envy("extract", str(archive), str(Path(tmpdir) / "dest"))
            self.assertEqual(1, result.returncode, result.stderr)
            self.assertIn(os.strerror(errno.ENAMETOOLONG), result.stderr)

            # A damaged archive has no system error, only the stand-in libarchive files.
            archive.write_bytes(archive.read_bytes()[:700])
            result = self._run_envy("extract", str(archive), str(Path(tmpdir) / "dest"))
            self.assertEqual(1, result.returncode, result.stderr)
            self.assertRegex(result.stderr, r"(?m)^error: .*Truncated tar archive.*$")
            for stand_in in {errno.EINVAL, errno.EILSEQ, getattr(errno, "EFTYPE", 0)} - {0}:
                self.assertNotIn(os.strerror(stand_in), result.stderr)

    def test_extract_names_a_zip_cut_between_entries(self) -> None:
        """libarchive fails here without saying why; envy must still say which archive."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "cut.zip"
            with zipfile.ZipFile(archive, "w") as zf:
                for name in ("a", "b", "c"):
                    zf.writestr(name, name * 100)
            data = archive.read_bytes()
            archive.write_bytes(data[: data.rindex(b"PK\x03\x04")])

            result = self._run_envy("extract", str(archive), str(Path(tmpdir) / "dest"))
            self.assertEqual(1, result.returncode, result.stderr)
            self.assertIn("cut.zip", result.stderr)

    @unittest.skipIf(sys.platform == "win32", "POSIX modes")
    def test_extract_leaves_the_destinations_mode_alone(self) -> None:
        """An archive's "./" entry describes its own root, not the directory it lands in."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "rootro.tar"
            with tarfile.open(archive, "w") as tar:
                root = tarfile.TarInfo("./")
                root.type, root.mode = tarfile.DIRTYPE, 0o555
                tar.addfile(root)
                info = tarfile.TarInfo("./f.txt")
                info.size = 2
                tar.addfile(info, io.BytesIO(b"f\n"))

            dest = Path(tmpdir) / "dest"
            dest.mkdir(mode=0o755)
            before = dest.stat().st_mode
            result = self._run_envy("extract", str(archive), cwd=str(dest))
            after = dest.stat().st_mode
            dest.chmod(0o755)  # so the temp dir can be removed either way
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertEqual(oct(before), oct(after))
            self.assertEqual(b"f\n", (dest / "f.txt").read_bytes())

    @unittest.skipIf(sys.platform == "win32", "creating a symlink may need a privilege")
    def test_extract_an_archive_of_links_and_directories(self) -> None:
        """No regular file is not nothing: what the archive holds was still extracted."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "links.tar"
            with tarfile.open(archive, "w") as tar:
                bin_dir = tarfile.TarInfo("bin")
                bin_dir.type, bin_dir.mode = tarfile.DIRTYPE, 0o755
                tar.addfile(bin_dir)
                link = tarfile.TarInfo("bin/tool")
                link.type, link.linkname = tarfile.SYMTYPE, "/usr/bin/env"
                tar.addfile(link)

            dest = Path(tmpdir) / "dest"
            result = self._run_envy("extract", str(archive), str(dest))
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertEqual("/usr/bin/env", os.readlink(dest / "bin" / "tool"))

    def test_extract_an_empty_archive_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = Path(tmpdir) / "empty.tar"
            with tarfile.open(archive, "w"):
                pass
            result = self._run_envy("extract", str(archive), str(Path(tmpdir) / "dest"))
            self.assertEqual(1, result.returncode, result.stderr)
            self.assertIn("0 files extracted from empty.tar", result.stderr)

    def test_extract_to_current_directory(self) -> None:
        """Test extracting to current directory when destination is not specified."""
        archive = self._archives_dir / "test.tar.gz"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), cwd=tmpdir)

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted", result.stderr)

            self._verify_extracted_structure(Path(tmpdir))

    def test_extract_creates_destination_if_missing(self) -> None:
        """Test that extract creates the destination directory if it doesn't exist."""
        archive = self._archives_dir / "test.tar.gz"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "nested" / "destination"
            self.assertFalse(dest.exists())

            result = self._run_envy("extract", str(archive), str(dest))

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertTrue(dest.exists())
            self.assertTrue(dest.is_dir())

            self._verify_extracted_structure(dest)

    def test_extract_reports_file_count(self) -> None:
        """Test that extract reports the number of files extracted."""
        archive = self._archives_dir / "test.tar.gz"
        self.assertTrue(archive.exists(), f"Test archive {archive} not found")

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)

            self.assertEqual(0, result.returncode)
            self.assertIn("Extracted 5 files", result.stderr)

    def _verify_bare_extraction(self, archive: Path) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir)
            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 1 files", result.stderr)

            out = Path(tmpdir) / "hello.txt"
            self.assertTrue(out.exists(), f"Expected {out} to exist")
            self.assertEqual(BARE_CONTENT, out.read_bytes())

    def test_extract_bare_gz(self) -> None:
        """Bare .gz extracts to stem-named file."""
        self._verify_bare_extraction(self._archives_dir / "hello.txt.gz")

    def test_extract_bare_bz2(self) -> None:
        """Bare .bz2 extracts to stem-named file."""
        self._verify_bare_extraction(self._archives_dir / "hello.txt.bz2")

    def test_extract_bare_xz(self) -> None:
        """Bare .xz extracts to stem-named file."""
        self._verify_bare_extraction(self._archives_dir / "hello.txt.xz")

    def test_extract_bare_payload_is_never_read_as_an_archive(self) -> None:
        """The suffix says bare stream, so the payload comes out whole whatever it holds:
        libarchive's mtree heuristic would claim any file of one-word lines."""
        # Detection runs after decompression, so every payload under one compressor, and
        # one payload under the rest; a run per case, kept few for loaded CI runners.
        payloads = {
            "word": b"hello\n",
            "names": b"alpha\nbeta\ngamma\n",
            "keyword": b"bin size=3\n",
            "mtree": b"#mtree\n./x type=file\n",
        }
        compressors = {
            ".gz": gzip.compress,
            ".bz2": bz2.compress,
            ".xz": lzma.compress,
            ".lzma": lambda d: lzma.compress(d, format=lzma.FORMAT_ALONE),
        }
        cases = [(n, ".gz") for n in payloads] + [("word", s) for s in compressors if s != ".gz"]
        with tempfile.TemporaryDirectory() as tmpdir:
            for name, suffix in cases:
                with self.subTest(payload=name, suffix=suffix):
                    archive = Path(tmpdir) / f"{name}.txt{suffix}"
                    archive.write_bytes(compressors[suffix](payloads[name]))
                    dest = Path(tmpdir) / f"out-{name}{suffix}"
                    result = self._run_envy("extract", str(archive), str(dest))
                    self.assertEqual(0, result.returncode, result.stderr)
                    self.assertEqual([f"{name}.txt"], [p.name for p in dest.iterdir()])
                    self.assertEqual(payloads[name], (dest / f"{name}.txt").read_bytes())

    def test_extract_bare_empty_payload(self) -> None:
        """An empty file compresses to a valid stream and comes back as an empty file; a
        stream that is itself empty, or cut short, is still an error."""
        good = {
            "e.txt.gz": gzip.compress(b""),
            "e.txt.bz2": bz2.compress(b""),
            "e.txt.xz": lzma.compress(b""),
        }
        bad = {"zero.txt.gz": b"", "cut.txt.gz": gzip.compress(b"")[:12]}
        with tempfile.TemporaryDirectory() as tmpdir:
            for name, data in (good | bad).items():
                with self.subTest(name):
                    archive = Path(tmpdir) / name
                    archive.write_bytes(data)
                    dest = Path(tmpdir) / f"out-{name}"
                    result = self._run_envy("extract", str(archive), str(dest))
                    if name in bad:
                        self.assertEqual(1, result.returncode, result.stderr)
                        self.assertFalse((dest / name).with_suffix("").exists())
                        continue
                    self.assertEqual(0, result.returncode, result.stderr)
                    self.assertIn("Extracted 1 files", result.stderr)
                    self.assertEqual(b"", (dest / "e.txt").read_bytes())

    def test_extract_bare_to_default_dest(self) -> None:
        """Bare-compressed extracts to cwd when destination is omitted."""
        archive = self._archives_dir / "hello.txt.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), cwd=tmpdir)
            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertEqual(BARE_CONTENT, (Path(tmpdir) / "hello.txt").read_bytes())

    def test_extract_bare_unrecognized_suffix_errors(self) -> None:
        """A non-archive file with no recognized suffix must error, not silently copy."""
        with tempfile.TemporaryDirectory() as tmpdir:
            fake = Path(tmpdir) / "garbage.bin"
            fake.write_bytes(b"not an archive of any kind")

            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy("extract", str(fake), str(dest))

            self.assertNotEqual(0, result.returncode)
            # No files should have leaked into dest
            self.assertEqual([], list(dest.iterdir()))

    def test_extract_corrupt_gz_errors(self) -> None:
        """A file with .gz suffix but invalid stream must error cleanly."""
        with tempfile.TemporaryDirectory() as tmpdir:
            bad = Path(tmpdir) / "bad.gz"
            bad.write_bytes(b"this is not gzip data")

            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy("extract", str(bad), str(dest))

            self.assertNotEqual(0, result.returncode)

    def test_a_gzip_whose_checksum_disagrees_is_refused(self) -> None:
        """One changed byte, which inflates: only the trailer can tell. The second tar ends
        in the first 64 KB libarchive reads, and its trailer comes after."""
        def tar_of(size: int) -> bytes:
            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w") as tar:
                info = tarfile.TarInfo("root/data.bin")
                info.size = size
                tar.addfile(info, io.BytesIO(b"A" * size))
            return buf.getvalue()

        for name, plain in (("data.bin.gz", b"A" * 5000), ("small.tar.gz", tar_of(5000)),
                            ("edge.tar.gz", tar_of(63 * 1024))):
            with self.subTest(name), tempfile.TemporaryDirectory() as tmpdir:
                archive = Path(tmpdir) / name
                whole = gzip.compress(plain, compresslevel=0)  # stored: a flip stays legal
                at = whole.rindex(b"AAAA")
                for data, ok in ((whole, True), (whole[:at] + b"B" + whole[at + 1:], False)):
                    archive.write_bytes(data)
                    result = self._run_envy("extract", str(archive), str(Path(tmpdir) / "out"))
                    self.assertEqual(ok, result.returncode == 0, result.stderr)
                self.assertIn("gzip", result.stderr)

    @unittest.skipIf(sys.platform == "win32", "Windows narrows archive names")
    def test_names_keep_their_spelling(self) -> None:
        """Composed and decomposed accents are different bytes; both name what they name."""
        names = ["caf\u00e9.txt", "cafe\u0301-2.txt"]
        tar, zipped = self._archives_dir / "names.tar", self._archives_dir / "names.zip"
        with tarfile.open(tar, "w") as t, zipfile.ZipFile(zipped, "w") as z:
            for name in names:
                info = tarfile.TarInfo(name)
                info.size = 1
                t.addfile(info, io.BytesIO(b"x"))
                z.writestr(name, "x")
        for archive in (tar, zipped):
            for only in ([], names[:1], names[1:]):
                with self.subTest(archive=archive.name, only=only), \
                        tempfile.TemporaryDirectory() as tmpdir:
                    args = [arg for n in only for arg in ("--only", n)]
                    result = self._run_envy("extract", str(archive), tmpdir, *args)
                    self.assertEqual(0, result.returncode, result.stderr)
                    self.assertEqual(sorted(only or names), sorted(os.listdir(tmpdir)))

    def test_extract_rejects_parent_traversal_entry(self) -> None:
        """A tar entry with a ../ path must be refused and write nothing outside dest."""
        with tempfile.TemporaryDirectory() as tmpdir:
            archive = self._archives_dir / "evil_traversal.tar"
            with tarfile.open(archive, "w") as tar:
                data = b"pwned\n"
                info = tarfile.TarInfo(name="../escaped.txt")
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))

            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy("extract", str(archive), str(dest))

            self.assertNotEqual(0, result.returncode)
            # Nothing must escape into the parent of dest.
            self.assertFalse((dest.parent / "escaped.txt").exists())
            self.assertEqual([], list(dest.iterdir()))

    @unittest.skipIf(
        sys.platform == "win32",
        "Windows extract of UTF-8 archive entry names needs wide-path handling "
        "(libarchive narrow pathname mangles UTF-8 to '?'); tracked separately",
    )
    def test_extract_non_ascii_filenames_roundtrip(self) -> None:
        """Archive entries with non-ASCII (UTF-8) names must extract intact; the
        path-safety guard rejects traversal, not legitimate Unicode names."""
        with tempfile.TemporaryDirectory() as tmpdir:
            entries = {
                "root/café.txt": "accented\n",
                "root/日本語/ファイル.txt": "japanese\n",
                "root/naïve-Ω.bin": "mixed\n",
            }
            archive = self._archives_dir / "unicode.tar"
            with tarfile.open(archive, "w", encoding="utf-8") as tar:
                for name, content in entries.items():
                    data = content.encode("utf-8")
                    info = tarfile.TarInfo(name=name)
                    info.size = len(data)
                    tar.addfile(info, io.BytesIO(data))

            bare = {k: v for k, v in os.environ.items() if k != "LANG" and k[:3] != "LC_"}
            for label, env in (
                ("inherited", os.environ.copy()),
                ("LC_ALL=C", {**bare, "LC_ALL": "C"}),
                ("no locale", bare),
            ):
                with self.subTest(env=label):
                    dest = Path(tmpdir) / label
                    dest.mkdir()
                    result = self._run_envy("extract", str(archive), str(dest), env=env)

                    self.assertEqual(0, result.returncode, f"stderr: {result.stderr}")
                    for name, content in entries.items():
                        extracted = dest / name
                        self.assertTrue(extracted.exists(), f"missing {name}")
                        self.assertEqual(content, extracted.read_text(encoding="utf-8"))

    def test_extract_only_single_file(self) -> None:
        """--only takes exactly one named entry and leaves the rest compressed."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract", str(archive), tmpdir, "--only", "root/subdir1/file3.txt"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 1 files", result.stderr)

            dest = Path(tmpdir)
            self.assertEqual(
                "Subdirectory file\n", (dest / "root/subdir1/file3.txt").read_text()
            )
            self.assertFalse((dest / "root/file1.txt").exists())
            self.assertFalse((dest / "root/subdir2").exists())

    def test_extract_only_directory_subtree(self) -> None:
        """A directory in --only takes everything beneath it."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract", str(archive), tmpdir, "--only", "root/subdir1"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 2 files", result.stderr)

            dest = Path(tmpdir)
            self.assertTrue((dest / "root/subdir1/file3.txt").exists())
            self.assertTrue((dest / "root/subdir1/nested/file4.txt").exists())
            self.assertFalse((dest / "root/file1.txt").exists())
            self.assertFalse((dest / "root/subdir2").exists())

    def test_extract_only_repeated(self) -> None:
        """Repeated --only accumulates entries."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract",
                str(archive),
                tmpdir,
                "--only",
                "root/file1.txt",
                "--only",
                "root/subdir2",
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 2 files", result.stderr)

            dest = Path(tmpdir)
            self.assertTrue((dest / "root/file1.txt").exists())
            self.assertTrue((dest / "root/subdir2/file5.txt").exists())
            self.assertFalse((dest / "root/file2.txt").exists())

    def test_extract_only_excludes_with_bang(self) -> None:
        """A leading '!' subtracts -- the same selector language a spec's VENDOR uses."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract",
                str(archive),
                tmpdir,
                "--only",
                "root/**",
                "--only",
                "!root/subdir1/**",
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 3 files", result.stderr)

            dest = Path(tmpdir)
            self.assertTrue((dest / "root/file1.txt").exists())
            self.assertTrue((dest / "root/subdir2/file5.txt").exists())
            self.assertFalse((dest / "root/subdir1/file3.txt").exists())
            self.assertFalse((dest / "root/subdir1/nested/file4.txt").exists())

    def test_extract_only_exclude_beats_include(self) -> None:
        """An exclusion wins over an inclusion naming the same entry."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract",
                str(archive),
                tmpdir,
                "--only",
                "root/subdir1/nested/file4.txt",
                "--only",
                "!root/subdir1",
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertFalse((Path(tmpdir) / "root/subdir1").exists())

    def test_extract_only_unmatched_exclusion_is_not_an_error(self) -> None:
        """An exclusion naming nothing is a set that lacked it, not a typo to reject."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract",
                str(archive),
                tmpdir,
                "--only",
                "root/file1.txt",
                "--only",
                "!root/nothing-like-this",
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertTrue((Path(tmpdir) / "root/file1.txt").exists())

    def test_extract_only_bare_bang_rejected(self) -> None:
        """'!' on its own excludes nothing and is refused rather than ignored."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy("extract", str(archive), tmpdir, "--only", "!")
            self.assertNotEqual(0, result.returncode)

    def test_extract_only_unmatched_errors(self) -> None:
        """An --only entry that matches nothing must fail loudly, not silently."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract",
                str(archive),
                tmpdir,
                "--only",
                "root/file1.txt",
                "--only",
                "root/typo.txt",
            )

            self.assertNotEqual(0, result.returncode)
            self.assertIn("root/typo.txt", result.stderr)

    def test_extract_only_rejects_traversal(self) -> None:
        """An --only entry with '..' must be refused before anything is written."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy(
                "extract", str(archive), str(dest), "--only", "../escape"
            )

            self.assertNotEqual(0, result.returncode)
            self.assertIn("'only' entry", result.stderr)
            self.assertEqual([], list(dest.iterdir()))

    def test_extract_only_glob_star(self) -> None:
        """A '*' in --only matches within one path component."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract", str(archive), tmpdir, "--only", "root/*.txt"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 2 files", result.stderr)

            dest = Path(tmpdir)
            self.assertTrue((dest / "root/file1.txt").exists())
            self.assertTrue((dest / "root/file2.txt").exists())
            self.assertFalse((dest / "root/subdir1").exists())

    def test_extract_only_glob_globstar(self) -> None:
        """'**' in --only spans path components."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract", str(archive), tmpdir, "--only", "root/**/file4.txt"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 1 files", result.stderr)

            dest = Path(tmpdir)
            self.assertTrue((dest / "root/subdir1/nested/file4.txt").exists())
            self.assertFalse((dest / "root/file1.txt").exists())

    def test_extract_only_glob_class_and_question(self) -> None:
        """Character classes and '?' work, and '?' spans exactly one character."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract",
                str(archive),
                tmpdir,
                "--only",
                "root/file[12].txt",
                "--only",
                "root/subdir?/file?.txt",
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertIn("Extracted 4 files", result.stderr)

            dest = Path(tmpdir)
            self.assertTrue((dest / "root/file1.txt").exists())
            self.assertTrue((dest / "root/file2.txt").exists())
            self.assertTrue((dest / "root/subdir1/file3.txt").exists())
            self.assertTrue((dest / "root/subdir2/file5.txt").exists())
            # '?' does not cross '/', so the nested file is not selected.
            self.assertFalse((dest / "root/subdir1/nested").exists())

    def test_extract_only_glob_unmatched_errors(self) -> None:
        """A pattern matching nothing fails and names the pattern."""
        archive = self._archives_dir / "test.tar.gz"

        with tempfile.TemporaryDirectory() as tmpdir:
            result = self._run_envy(
                "extract", str(archive), tmpdir, "--only", "root/**/*.md"
            )

            self.assertNotEqual(0, result.returncode)
            self.assertIn("root/**/*.md", result.stderr)

    def test_extract_only_glob_malformed_errors(self) -> None:
        """A malformed pattern is rejected before anything is written."""
        archive = self._archives_dir / "test.tar.gz"

        for bad in ("root/[abc", "root/a**b"):
            with tempfile.TemporaryDirectory() as tmpdir:
                dest = Path(tmpdir) / "dest"
                dest.mkdir()
                result = self._run_envy(
                    "extract", str(archive), str(dest), "--only", bad
                )

                self.assertNotEqual(0, result.returncode, f"{bad} should be rejected")
                self.assertIn("'only' entry", result.stderr)
                self.assertEqual([], list(dest.iterdir()))

    def _write_hardlink_archive(self, name: str, link_first: bool = False) -> Path:
        """Write a tar holding root/target.txt plus a hard link root/link.txt to it."""
        archive = self._archives_dir / name
        data = b"payload\n"

        def add_target(tar: tarfile.TarFile) -> None:
            info = tarfile.TarInfo(name="root/target.txt")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))

        def add_link(tar: tarfile.TarFile) -> None:
            info = tarfile.TarInfo(name="root/link.txt")
            info.type = tarfile.LNKTYPE
            info.linkname = "root/target.txt"
            tar.addfile(info)

        with tarfile.open(archive, "w") as tar:
            for add in (add_link, add_target) if link_first else (add_target, add_link):
                add(tar)
        return archive

    def test_extract_only_hardlink_without_target_errors(self) -> None:
        """Selecting a hard link but not its target blames 'only' and names the target."""
        archive = self._write_hardlink_archive("hardlink.tar")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy(
                "extract", str(archive), str(dest), "--only", "root/link.txt"
            )

            self.assertNotEqual(0, result.returncode)
            self.assertIn("hard link", result.stderr)
            self.assertIn("root/target.txt", result.stderr)
            self.assertIn("'only' does not select", result.stderr)

    def test_extract_only_hardlink_target_later_in_archive_errors(self) -> None:
        """A selected target that trails its link is an ordering fault, not an 'only'
        fault; the two diagnostics must not be conflated."""
        archive = self._write_hardlink_archive("hardlink_reordered.tar", link_first=True)

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy("extract", str(archive), str(dest), "--only", "root")

            self.assertNotEqual(0, result.returncode)
            self.assertIn("appears later in the archive", result.stderr)
            self.assertNotIn("'only' does not select", result.stderr)

    def test_extract_only_hardlink_target_selected_by_glob(self) -> None:
        """Selection of the target is decided by matching, not by what is on disk."""
        archive = self._write_hardlink_archive("hardlink_glob.tar")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy(
                "extract", str(archive), str(dest), "--only", "root/*.txt"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertEqual(b"payload\n", (dest / "root/link.txt").read_bytes())

    def test_extract_only_hardlink_with_exclude_only_selection(self) -> None:
        """An exclude-only list selects everything else, hard-link targets included."""
        archive = self._write_hardlink_archive("hardlink_exclude_only.tar")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy(
                "extract", str(archive), str(dest), "--only", "!root/nothing"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertEqual(b"payload\n", (dest / "root/link.txt").read_bytes())

    def test_extract_only_hardlink_target_excluded_blames_only(self) -> None:
        """An include that reaches the target plus an exclude that removes it is an
        'only' fault, not an archive-ordering one."""
        archive = self._write_hardlink_archive("hardlink_excluded_target.tar")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy(
                "extract", str(archive), str(dest),
                "--only", "root/**", "--only", "!root/target.txt",
            )

            self.assertNotEqual(0, result.returncode)
            self.assertIn("'only' does not select", result.stderr)
            self.assertNotIn("appears later in the archive", result.stderr)

    def test_extract_only_hardlink_preexisting_target_file_still_errors(self) -> None:
        """An unselected target that happens to exist in the destination must still
        fail: existence is not selection."""
        archive = self._write_hardlink_archive("hardlink_preexisting.tar")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            (dest / "root").mkdir(parents=True)
            (dest / "root/target.txt").write_bytes(b"unrelated\n")

            result = self._run_envy(
                "extract", str(archive), str(dest), "--only", "root/link.txt"
            )

            self.assertNotEqual(0, result.returncode)
            self.assertIn("'only' does not select", result.stderr)
            # The stale file must not have been hard-linked to.
            self.assertEqual(b"unrelated\n", (dest / "root/target.txt").read_bytes())
            self.assertFalse((dest / "root/link.txt").exists())

    def test_extract_only_hardlink_with_target(self) -> None:
        """A hard link extracts when its target is included too."""
        archive = self._write_hardlink_archive("hardlink_ok.tar")

        with tempfile.TemporaryDirectory() as tmpdir:
            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy(
                "extract", str(archive), str(dest), "--only", "root"
            )

            self.assertEqual(0, result.returncode, f"Extract failed: {result.stderr}")
            self.assertEqual(b"payload\n", (dest / "root/target.txt").read_bytes())
            self.assertEqual(b"payload\n", (dest / "root/link.txt").read_bytes())

    def test_extract_rejects_symlink_escape(self) -> None:
        """A symlink entry pointing outside dest plus a write through it must be
        refused (ARCHIVE_EXTRACT_SECURE_SYMLINKS) and must not write outside dest."""
        with tempfile.TemporaryDirectory() as tmpdir:
            outside = Path(tmpdir) / "outside"
            outside.mkdir()
            archive = self._archives_dir / "evil_symlink.tar"
            with tarfile.open(archive, "w") as tar:
                link = tarfile.TarInfo(name="escape")
                link.type = tarfile.SYMTYPE
                link.linkname = str(outside)
                tar.addfile(link)
                data = b"pwned\n"
                payload = tarfile.TarInfo(name="escape/payload.txt")
                payload.size = len(data)
                tar.addfile(payload, io.BytesIO(data))

            dest = Path(tmpdir) / "dest"
            dest.mkdir()
            result = self._run_envy("extract", str(archive), str(dest))

            self.assertNotEqual(0, result.returncode)
            # The write must not have escaped through the symlink.
            self.assertFalse((outside / "payload.txt").exists())


if __name__ == "__main__":
    unittest.main()

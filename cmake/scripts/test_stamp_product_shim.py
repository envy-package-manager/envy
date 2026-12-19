#!/usr/bin/env python3
"""Tests for stamp_product_shim.py: the stamp line, and when a build may embed which shim."""

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True  # the build runs this from the source tree
sys.path.insert(0, str(Path(__file__).parent))
import stamp_product_shim as sps  # noqa: E402

SCRIPT = Path(__file__).parent / "stamp_product_shim.py"
SOURCE = b"int shim_main(void) { return 0; }\n"
RECIPE = "cl /O1 /GS- link /ENTRY:shim_main /SUBSYSTEM:CONSOLE kernel32.lib"
LFANEW = 0x80  # past a DOS stub, where a Rich header would sit
OPT = LFANEW + 4 + 20
CODE = 0x200  # one section, from here to the end


def linked(size: int = 512 + CODE, code: bytes = b"\xc3") -> bytes:
    """A PE32+ image as link.exe leaves it: a timestamp, its own linker version."""
    img = bytearray(size)
    img[:2] = b"MZ"
    struct.pack_into("<I", img, 0x3C, LFANEW)
    img[LFANEW:LFANEW + 4] = b"PE\0\0"
    struct.pack_into("<HHIIIH", img, LFANEW + 4, 0x8664, 1, 0x5EED5EED, 0, 0, 240)
    struct.pack_into("<HBB", img, OPT, 0x20B, 14, 44)
    struct.pack_into("<8sIIII", img, OPT + 240, b".text", 0, 0x1000, size - CODE, CODE)
    img[CODE:CODE + len(code)] = code
    return bytes(img)


def slot(schema: str = "8", source: bytes = SOURCE, recipe: str = RECIPE) -> bytes:
    return sps.stamp_slot(schema, source, recipe)


class StampLineTest(unittest.TestCase):
    def test_the_line_names_schema_and_source_and_fills_the_dos_slot(self):
        self.assertEqual(0x3C - 2, len(slot()))
        line = slot().rstrip(b"\0")
        self.assertRegex(line, rb'^\n# envy-managed schema "8" source "[0-9a-f]{12}"\n$')

    def test_the_digest_is_of_the_text_not_its_newlines(self):
        self.assertEqual(slot(), slot(source=SOURCE.replace(b"\n", b"\r\n")))
        self.assertEqual(slot(), slot(source=SOURCE.replace(b"\n", b"\r")))
        self.assertNotEqual(slot(), slot(schema="9"))
        self.assertNotEqual(slot(), slot(source=SOURCE + b"//\n"))

    def test_a_schema_too_long_for_the_dos_slot_is_refused(self):
        self.assertEqual(0x3C - 2, len(slot(schema="9" * 10)))  # the line's last fit
        with self.assertRaisesRegex(ValueError, "does not fit the DOS header"):
            slot(schema="9" * 11)

    def test_the_digest_covers_the_compile_and_link_flags(self):
        # A flag change rebuilds different bytes from the same text: a new shim.
        self.assertNotEqual(slot(), slot(recipe=RECIPE.replace("CONSOLE", "WINDOWS")))
        self.assertNotEqual(slot(), slot(recipe=RECIPE + " /GS-"))

    def test_stamping_pins_what_a_rebuild_would_change(self):
        out = sps.stamp(linked(), slot())
        self.assertEqual(slot(), out[2:0x3C])
        self.assertEqual(0, struct.unpack_from("<I", out, LFANEW + 8)[0])
        self.assertEqual(bytes((14, 0)), out[OPT + 2:OPT + 4])
        self.assertEqual(linked()[0x3C:LFANEW + 8], out[0x3C:LFANEW + 8])

    def test_a_link_that_leaves_build_metadata_is_refused(self):
        rich = bytearray(linked())
        rich[0x60:0x64] = b"Rich"
        debug = bytearray(linked())
        struct.pack_into("<II", debug, OPT + 112 + 6 * 8, 0x1000, 28)
        pe32 = bytearray(linked())
        struct.pack_into("<H", pe32, OPT, 0x10B)
        cut = linked()[:-1]
        for image, why in ((rich, "Rich"), (debug, "debug"), (pe32, "PE32+"),
                           (cut, "cut short")):
            with self.subTest(why=why), self.assertRaisesRegex(ValueError, why):
                sps.stamp(bytes(image), slot())

    def test_only_a_whole_pe32_plus_image_is_one(self):
        self.assertIsNone(sps.pe_problem(linked()))
        zm = b"ZM" + linked()[2:]
        far = bytearray(linked())
        struct.pack_into("<I", far, 0x3C, len(far))  # e_lfanew past the end
        headless = linked()[:LFANEW + 24]  # the signature, then the file ends
        sections = bytearray(linked())
        struct.pack_into("<H", sections, LFANEW + 6, 64)  # a table the file can't hold
        for image, why in ((b"", "not an MZ image"), (linked()[:0x3F], "not an MZ image"),
                           (zm, "not an MZ image"), (far, "no PE header"),
                           (headless, "no PE header"), (sections, "section table cut short"),
                           (linked()[:-1], "section data cut short")):
            with self.subTest(why=why, size=len(image)):
                self.assertEqual(why, sps.pe_problem(bytes(image)))


class ModesTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.source = self.tmp / "product_shim.c"
        self.source.write_bytes(SOURCE)
        self.committed = self.tmp / "committed.exe"
        self.built = self.tmp / "built.exe"
        self.out = self.tmp / "out.exe"

    def run_mode(self, mode: str, *paths: Path, schema: str = "8", recipe: str = RECIPE):
        return subprocess.run(
            [sys.executable, str(SCRIPT), mode, *map(str, paths), "--schema", schema,
             "--source", str(self.source), "--recipe", recipe,
             "--committed", str(self.committed)],
            capture_output=True, text=True)

    def stamp(self, image: bytes, **kw):
        link = self.tmp / "linked.exe"
        link.write_bytes(image)
        return self.run_mode("stamp", link, self.built, self.out, **kw)

    def commit(self, image: bytes, **kw):
        self.committed.write_bytes(sps.stamp(image, slot(**kw)))

    def test_another_msvcs_bytes_pass_and_the_committed_copy_is_embedded(self):
        self.commit(linked(code=b"\x90\xc3"))
        r = self.stamp(linked(code=b"\xc3"))
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(self.committed.read_bytes(), self.out.read_bytes())
        self.assertNotEqual(self.committed.read_bytes(), self.built.read_bytes())
        self.assertEqual(self.committed.read_bytes()[:0x3C], self.built.read_bytes()[:0x3C])

    def test_a_smaller_build_passes(self):
        self.commit(linked(1024 + CODE))
        self.assertEqual(0, self.stamp(linked(512 + CODE)).returncode)

    def test_growth_fails_but_leaves_the_build_to_copy(self):
        self.commit(linked(512 + CODE))
        r = self.stamp(linked(1024 + CODE))
        self.assertEqual(1, r.returncode)
        self.assertIn(f"{1024 + CODE} bytes, more than the committed copy's {512 + CODE}",
                      r.stderr)
        self.assertIn(f"Shrink it, or accept the growth: copy {self.built} over "
                      f"{self.committed}", r.stderr)
        self.assertNotIn("is not the shim of", r.stderr)
        self.assertEqual(1024 + CODE, self.built.stat().st_size)
        self.assertFalse(self.out.exists())

    def test_a_committed_copy_of_another_source_schema_or_recipe_fails(self):
        for other in ({"source": SOURCE + b"//\n"}, {"schema": "7"},
                      {"recipe": RECIPE + " /GS-"}):
            with self.subTest(other=other):
                self.commit(linked(), **other)
                r = self.stamp(linked())
                self.assertEqual(1, r.returncode)
                self.assertIn("is not the shim of product_shim.c", r.stderr)
                self.assertIn(f"Update it: copy {self.built} over {self.committed}", r.stderr)
                self.assertNotIn("more than the committed copy's", r.stderr)
                self.assertEqual(sps.stamp(linked(), slot()), self.built.read_bytes())
                self.assertFalse(self.out.exists())
                r = self.run_mode("check", self.out)
                self.assertEqual(1, r.returncode)
                self.assertIn("Build envy with x64 MSVC", r.stderr)

    def test_a_stale_committed_copy_the_build_outgrows_names_both(self):
        self.commit(linked(512 + CODE), schema="7")
        r = self.stamp(linked(1024 + CODE))
        self.assertEqual(1, r.returncode)
        self.assertIn("is not the shim of product_shim.c", r.stderr)
        self.assertIn("more than the committed copy's", r.stderr)
        self.assertIn("Shrink it, or accept the growth", r.stderr)
        self.assertFalse(self.out.exists())

    def test_a_link_that_is_no_pe_fails_before_anything_is_written(self):
        self.commit(linked())
        r = self.stamp(b"MZ but nothing more")
        self.assertEqual(1, r.returncode)
        self.assertIn(f"stamp_product_shim: {self.tmp / 'linked.exe'}: not an MZ image",
                      r.stderr)
        self.assertFalse(self.built.exists())
        self.assertFalse(self.out.exists())

    def test_each_mode_takes_its_own_paths(self):
        self.commit(linked())
        for mode, paths in (("check", (self.built, self.out)), ("stamp", (self.out,))):
            with self.subTest(mode=mode):
                r = self.run_mode(mode, *paths)
                self.assertEqual(2, r.returncode)
                self.assertIn("stamp takes <linked.exe> <built.exe> <out.exe>; check takes "
                              "<out.exe>", r.stderr)
                self.assertFalse(self.out.exists())

    def test_check_passes_only_the_current_committed_copy_through(self):
        self.commit(linked())
        r = self.run_mode("check", self.out)
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual(self.committed.read_bytes(), self.out.read_bytes())

        self.out.unlink()
        r = self.run_mode("check", self.out, schema="9")
        self.assertEqual(1, r.returncode)
        self.assertIn("Build envy with x64 MSVC", r.stderr)
        self.assertFalse(self.out.exists())

        self.commit(linked())
        self.committed.write_bytes(self.committed.read_bytes()[:-0x100])  # cut short
        r = self.run_mode("check", self.out)
        self.assertEqual(1, r.returncode)
        self.assertIn("product_shim.built.exe", r.stderr)

        self.committed.unlink()
        self.assertEqual(1, self.run_mode("check", self.out).returncode)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Stamp the Windows product shim x64 MSVC built, or check the committed one, for envy to embed.

  stamp_product_shim.py stamp <linked.exe> <out.exe> --schema N --source C --committed EXE
  stamp_product_shim.py check <out.exe> --schema N --source C --committed EXE

The loader reads only e_magic and e_lfanew from the DOS header, so bytes 2..0x3B carry the
line bootstrap_is_envy_managed looks for: `# envy-managed schema "N" source "<digest>"`, a
digest of product_shim.c's text. That line is the shim's identity: install keeps a bin dir's
shim whose line matches, whichever MSVC built it, so hosts never trade bytes. Only x64 MSVC
builds the shim; every other toolchain embeds the committed copy, so `check` fails unless it
carries the current line. `stamp` fails when the committed copy carries another line (the
source or schema moved) or is smaller: every product in every bin dir carries one. Either
way it writes <out.exe> first, the file to copy over the committed one.
"""

import argparse
import hashlib
import struct
import sys
from pathlib import Path

STAMP_END = 0x3C  # e_lfanew


def stamp_slot(schema: str, source: bytes) -> bytes:
    """Bytes 2..0x3B of a shim built from `source` under `schema`: one line, NUL-padded."""
    text = source.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
    digest = hashlib.sha256(text).hexdigest()[:12]
    line = f'\n# envy-managed schema "{schema}" source "{digest}"\n'.encode()
    if 2 + len(line) > STAMP_END:
        raise ValueError("marker line does not fit the DOS header")
    return line.ljust(STAMP_END - 2, b"\0")


def stamp(image: bytes, slot: bytes) -> bytes:
    img = bytearray(image)
    if img[:2] != b"MZ":
        raise ValueError("not an MZ image")
    (lfanew,) = struct.unpack_from("<I", img, STAMP_END)
    if img[lfanew:lfanew + 4] != b"PE\0\0":
        raise ValueError("no PE header")
    # Every flag below keeps a rebuild's bytes reproducible; a link that ignores one fails
    # here rather than embedding a shim that differs every build.
    if b"Rich" in img[0x40:lfanew]:
        raise ValueError("Rich header present: link without /EMITTOOLVERSIONINFO:NO?")
    coff = lfanew + 4
    opt = coff + 20
    if struct.unpack_from("<H", img, opt)[0] != 0x20B:
        raise ValueError("not PE32+")
    debug_dir = opt + 112 + 6 * 8  # PE32+: data directories at 112, Debug is entry 6
    if struct.unpack_from("<II", img, debug_dir) != (0, 0):
        raise ValueError("debug directory present: link with /DEBUG:NONE /EMITPOGOPHASEINFO")

    img[2:STAMP_END] = slot
    struct.pack_into("<I", img, coff + 4, 0)  # TimeDateStamp
    img[opt + 2:opt + 4] = bytes((14, 0))  # MajorLinkerVersion, MinorLinkerVersion
    return bytes(img)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("mode", choices=("stamp", "check"))
    parser.add_argument("paths", type=Path, nargs="+")
    parser.add_argument("--schema", required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--committed", type=Path, required=True)
    args = parser.parse_args()
    if len(args.paths) != (2 if args.mode == "stamp" else 1):
        parser.error("stamp takes <linked.exe> <out.exe>; check takes <out.exe>")
    out = args.paths[-1]

    slot = stamp_slot(args.schema, args.source.read_bytes())
    committed = args.committed.read_bytes() if args.committed.exists() else b""
    current = committed[:2] == b"MZ" and committed[2:STAMP_END] == slot

    if args.mode == "check":
        if not current:
            print(
                f"stamp_product_shim: {args.committed} is not the shim of {args.source.name} "
                f"under schema {args.schema}.\n"
                "  Build envy with x64 MSVC (build.bat) and copy out/build/product_shim.exe "
                "over it.",
                file=sys.stderr,
            )
            return 1
        out.write_bytes(committed)
        return 0

    try:
        built = stamp(args.paths[0].read_bytes(), slot)
    except ValueError as e:
        print(f"stamp_product_shim: {args.paths[0]}: {e}", file=sys.stderr)
        return 1
    out.write_bytes(built)

    grew = len(built) > len(committed)
    problems = []
    if not current:
        problems.append(f"{args.committed} is not the shim of this {args.source.name} "
                        f"under schema {args.schema}: other hosts embed it")
    if grew:
        problems.append(f"{out} is {len(built)} bytes, more than the committed copy's "
                        f"{len(committed)}: every product in every bin dir carries one")
    if problems:
        remedy = "Shrink it, or accept the growth" if grew else "Update it"
        print("stamp_product_shim: " + "\n  ".join(problems) +
              f"\n  {remedy}: copy {out} over {args.committed}.",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

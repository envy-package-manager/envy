#!/usr/bin/env python3
"""Check the committed Windows product shim, for envy to embed; x64 MSVC also rebuilds it.

  stamp_product_shim.py check <out.exe> --schema N --source C --recipe R --committed EXE
  stamp_product_shim.py stamp <linked.exe> <built.exe> <out.exe> --schema N --source C
                              --recipe R --committed EXE

The loader reads only e_magic and e_lfanew from the DOS header, so bytes 2..0x3B carry the
line bootstrap_is_envy_managed looks for: `# envy-managed schema "N" source "<digest>"`, a
digest of product_shim.c's text and R, the flags that compile and link it. That line is the
shim's identity: install keeps a bin dir's shim whose line matches, whichever MSVC built it,
so hosts never trade bytes, and a new text or flag replaces every one. Every build
embeds the committed copy, so one release ships one shim: `check` fails unless that copy
carries the current line and is a whole PE. `stamp` also writes x64 MSVC's rebuild to
<built.exe>, and fails as well when the rebuild is larger: every product in every bin dir
carries one. Copying <built.exe> over the committed copy is the fix either way.
"""

import argparse
import hashlib
import struct
import sys
from pathlib import Path

STAMP_END = 0x3C  # e_lfanew


def stamp_slot(schema: str, source: bytes, recipe: str) -> bytes:
    """Bytes 2..0x3B of a shim built from `source` by `recipe` under `schema`: one line,
    NUL-padded."""
    text = source.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
    digest = hashlib.sha256(text + b"\0" + recipe.encode()).hexdigest()[:12]
    line = f'\n# envy-managed schema "{schema}" source "{digest}"\n'.encode()
    if 2 + len(line) > STAMP_END:
        raise ValueError("marker line does not fit the DOS header")
    return line.ljust(STAMP_END - 2, b"\0")


def pe_problem(img: bytes) -> str | None:
    """Why `img` is no whole PE32+ image, as deploy_shim_current requires; None if it is."""
    if len(img) < 0x40 or img[:2] != b"MZ":
        return "not an MZ image"
    (lfanew,) = struct.unpack_from("<I", img, STAMP_END)
    if img[lfanew:lfanew + 4] != b"PE\0\0" or len(img) < lfanew + 24 + 2:
        return "no PE header"
    if struct.unpack_from("<H", img, lfanew + 24)[0] != 0x20B:
        return "not PE32+"
    count, = struct.unpack_from("<H", img, lfanew + 6)
    table = lfanew + 24 + struct.unpack_from("<H", img, lfanew + 20)[0]
    if table + 40 * count > len(img):
        return "section table cut short"
    for s in range(table, table + 40 * count, 40):
        size, at = struct.unpack_from("<II", img, s + 16)
        if at + size > len(img):
            return "section data cut short"
    return None


def stamp(image: bytes, slot: bytes) -> bytes:
    if problem := pe_problem(image):
        raise ValueError(problem)
    img = bytearray(image)
    (lfanew,) = struct.unpack_from("<I", img, STAMP_END)
    # Every flag below keeps a rebuild's bytes reproducible; a link that ignores one fails
    # here rather than embedding a shim that differs every build.
    if b"Rich" in img[0x40:lfanew]:
        raise ValueError("Rich header present: link without /EMITTOOLVERSIONINFO:NO?")
    coff = lfanew + 4
    opt = coff + 20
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
    parser.add_argument("--recipe", required=True)
    parser.add_argument("--committed", type=Path, required=True)
    args = parser.parse_args()
    if len(args.paths) != (3 if args.mode == "stamp" else 1):
        parser.error("stamp takes <linked.exe> <built.exe> <out.exe>; check takes <out.exe>")
    out = args.paths[-1]

    slot = stamp_slot(args.schema, args.source.read_bytes(), args.recipe)
    committed = args.committed.read_bytes() if args.committed.exists() else b""
    problems = []
    if committed[2:STAMP_END] != slot or pe_problem(committed):
        problems.append(f"{args.committed} is not the shim of {args.source.name} "
                        f"and its flags under schema {args.schema}")

    if args.mode == "check":
        if problems:
            print(f"stamp_product_shim: {problems[0]}.\n"
                  "  Build envy with x64 MSVC (build.bat) and copy "
                  "out/build/product_shim.built.exe over it.",
                  file=sys.stderr)
            return 1
        out.write_bytes(committed)
        return 0

    linked, built_path = args.paths[0], args.paths[1]
    try:
        built = stamp(linked.read_bytes(), slot)
    except ValueError as e:
        print(f"stamp_product_shim: {linked}: {e}", file=sys.stderr)
        return 1
    built_path.write_bytes(built)

    grew = len(built) > len(committed)
    if grew:
        problems.append(f"{built_path} is {len(built)} bytes, more than the committed "
                        f"copy's {len(committed)}: every product in every bin dir carries one")
    if problems:
        remedy = "Shrink it, or accept the growth" if grew else "Update it"
        print("stamp_product_shim: " + "\n  ".join(problems) +
              f"\n  {remedy}: copy {built_path} over {args.committed}.",
              file=sys.stderr)
        return 1
    out.write_bytes(committed)
    return 0


if __name__ == "__main__":
    sys.exit(main())

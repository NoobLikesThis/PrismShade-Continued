#!/usr/bin/env python3
"""Scrub a PE image of the things that make reverse engineering cheaper.

    python tools/pe_scrub.py <file> [file ...]

What it removes, per file:

  * the debug directory entry, which is what points a debugger at the PDB and
    with it every function name in the build;
  * the Rich header, MSVC's per-object build fingerprint (compiler build, which
    translation units went in, in what order);
  * the linker timestamp, so the image does not say when it was built;
  * the CodeView path string behind the debug entry, when it can be found.

Nothing here makes an image un-analysable. It removes the free map: a stack of
names, a build date, and a compiler signature.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

DEBUG_DIRECTORY = 6


def u16(blob: bytes, at: int) -> int:
    return struct.unpack_from("<H", blob, at)[0]


def u32(blob: bytes, at: int) -> int:
    return struct.unpack_from("<I", blob, at)[0]


def put_u32(blob: bytearray, at: int, value: int) -> None:
    struct.pack_into("<I", blob, at, value)


def scrub_timestamp(blob: bytearray, coff: int) -> bool:
    if u32(blob, coff + 8) == 0:
        return False
    put_u32(blob, coff + 8, 0)
    return True


def scrub_debug_directory(blob: bytearray, optional: int) -> Path | None:
    magic = u16(blob, optional)
    if magic == 0x20B:
        directories = optional + 112
    elif magic == 0x10B:
        directories = optional + 96
    else:
        return None

    count = u32(blob, directories - 4)
    if count <= DEBUG_DIRECTORY:
        return None

    entry = directories + DEBUG_DIRECTORY * 8
    address = u32(blob, entry)
    size = u32(blob, entry + 4)
    if address == 0 and size == 0:
        return None

    put_u32(blob, entry, 0)
    put_u32(blob, entry + 4, 0)
    return Path("debug") if address else None


def scrub_rich_header(blob: bytearray, pe_offset: int) -> bool:
    """The Rich header sits between the DOS stub and the PE header."""
    marker = blob.find(b"Rich", 0x40, pe_offset)
    if marker < 0:
        return False

    start = blob.rfind(b"DanS", 0x40, marker)
    if start < 0:
        return False

    for at in range(start, marker + 8):
        blob[at] = 0
    return True


def scrub_codeview(blob: bytearray) -> bool:
    """Without the debug directory this is unreachable, but zero the path anyway."""
    at = blob.find(b"RSDS")
    if at < 0:
        return False
    path = at + 24
    end = path
    while end < len(blob) and end - path < 260 and blob[end] != 0:
        end += 1
    if end == path:
        return False
    for index in range(path, end):
        blob[index] = 0
    return True


def scrub(path: Path) -> str:
    blob = bytearray(path.read_bytes())
    if len(blob) < 0x40 or blob[:2] != b"MZ":
        return f"{path.name}: not a PE image, left alone"

    pe_offset = u32(blob, 0x3C)
    if pe_offset + 24 >= len(blob) or blob[pe_offset : pe_offset + 4] != b"PE\0\0":
        return f"{path.name}: no PE header, left alone"

    coff = pe_offset + 4
    optional = coff + 20

    changed = []
    if scrub_timestamp(blob, coff):
        changed.append("timestamp")
    if scrub_debug_directory(blob, optional):
        changed.append("debug directory")
    if scrub_rich_header(blob, pe_offset):
        changed.append("rich header")
    if scrub_codeview(blob):
        changed.append("pdb path")

    if not changed:
        return f"{path.name}: already clean"

    path.write_bytes(blob)
    return f"{path.name}: cleared {', '.join(changed)}"


def main(argv: list[str]) -> int:
    targets = [Path(arg) for arg in argv[1:]]
    if not targets:
        print(__doc__)
        return 1

    missing = [target for target in targets if not target.is_file()]
    if missing:
        for target in missing:
            print(f"missing: {target}")
        return 2

    for target in targets:
        print(scrub(target))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

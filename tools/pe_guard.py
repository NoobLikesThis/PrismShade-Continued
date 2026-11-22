#!/usr/bin/env python3
"""Write the guard trailer a spoofed image checks itself against.

    python tools/pe_guard.py <file> [file ...]

The trailer is appended after the link:

    [crc32 of .text][size of .text as u64 LE][b"PSGUARD001" + six zero bytes]

At startup the image reads its own file, recomputes that checksum over the file's
.text and compares it with this, then compares the bytes in memory with the ones it
read. A patched file fails the first; a patch applied while the program runs fails
the second. A reader who wants to NOP a check has to fix the checksum too, and then
keep memory and file agreeing while their patch runs.

Running it twice replaces the trailer rather than stacking another one.
"""

from __future__ import annotations

import struct
import sys
import zlib
from pathlib import Path

MAGIC = b"PSGUARD001" + b"\0" * 6
TRAILER = 4 + 8 + len(MAGIC)


def u16(blob: bytes, at: int) -> int:
    return struct.unpack_from("<H", blob, at)[0]


def u32(blob: bytes, at: int) -> int:
    return struct.unpack_from("<I", blob, at)[0]


def text_range(blob: bytes, pe: int, sections: int) -> tuple[int, int] | None:
    optional_size = u16(blob, pe + 20)
    optional = pe + 24
    first = optional + optional_size

    for index in range(sections):
        at = first + index * 40
        name = blob[at : at + 8].rstrip(b"\0")
        if name != b".text":
            continue
        raw_size = u32(blob, at + 16)
        raw_pointer = u32(blob, at + 20)
        if raw_size == 0 or raw_pointer == 0:
            return None
        return raw_pointer, raw_size

    return None


def guard(path: Path) -> str:
    blob = bytearray(path.read_bytes())
    if len(blob) < 0x40 or blob[:2] != b"MZ":
        return f"{path.name}: not a PE image, left alone"

    pe = u32(blob, 0x3C)
    if pe + 24 >= len(blob) or blob[pe : pe + 4] != b"PE\0\0":
        return f"{path.name}: no PE header, left alone"

    # Replace an earlier trailer if this image already has one.
    if len(blob) > TRAILER and bytes(blob[-len(MAGIC) :]) == MAGIC:
        del blob[-TRAILER:]

    sections = u16(blob, pe + 6)
    span = text_range(blob, pe, sections)
    if span is None:
        return f"{path.name}: no .text section, left alone"

    offset, size = span
    if offset + size > len(blob):
        return f"{path.name}: .text runs past the file, left alone"

    checksum = zlib.crc32(blob[offset : offset + size]) & 0xFFFFFFFF
    blob += struct.pack("<IQ", checksum, size)
    blob += MAGIC
    path.write_bytes(blob)

    return f"{path.name}: guarded .text {size:,} bytes, crc32 {checksum:08x}"


def main(argv: list[str]) -> int:
    targets = [Path(arg) for arg in argv[1:]]
    if not targets:
        print(__doc__)
        return 1

    for target in targets:
        if not target.is_file():
            print(f"missing: {target}")
            return 2
        print(guard(target))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

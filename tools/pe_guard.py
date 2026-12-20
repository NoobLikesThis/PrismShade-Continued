#!/usr/bin/env python3
"""Write or check the guard trailer a spoofed image checks itself against.

    python tools/pe_guard.py <file> [file ...]
    python tools/pe_guard.py --check <file> [file ...]

The trailer is appended after every other transform, signing included, so it is the
last thing in the file:

    [crc32 of the code section][size of the code section as u64 LE][b"PSGUARD001" + six zero bytes]

The code section is located by IMAGE_SCN_CNT_CODE, not by its name: pe_obfuscate
renames every section before this runs, and a name-based locator silently found
nothing.  --check re-reads an image and asserts the trailer is at EOF and describes
the current code section - the same decision the runtime's arm() makes before it
reports armed=yes.

Exit status: 0 every image guarded (or checked) clean, 1 at least one was not, 2 a
target is missing.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path
import zlib

MAGIC = b"PSGUARD001" + b"\0" * 6
TRAILER = 4 + 8 + len(MAGIC)
IMAGE_SCN_CNT_CODE = 0x00000020


def u16(blob: bytes, at: int) -> int:
    return struct.unpack_from("<H", blob, at)[0]


def u32(blob: bytes, at: int) -> int:
    return struct.unpack_from("<I", blob, at)[0]


def headers(blob: bytes) -> tuple[int, int] | None:
    """(PE header offset, section count), or None when this is not a PE image."""
    if len(blob) < 0x40 or blob[:2] != b"MZ":
        return None
    pe = u32(blob, 0x3C)
    if pe + 24 >= len(blob) or blob[pe : pe + 4] != b"PE\0\0":
        return None
    return pe, u16(blob, pe + 6)


def code_range(blob: bytes, pe: int, sections: int) -> tuple[int, int] | None:
    """The raw range of the image's code section.

    The section table is not required to be sorted, so every candidate is examined
    and the lowest raw pointer wins - deterministic across images and stable when
    the linker reorders the table.
    """
    first = pe + 24 + u16(blob, pe + 20)
    best: tuple[int, int] | None = None

    for index in range(sections):
        at = first + index * 40
        if at + 40 > len(blob):
            return None
        if not u32(blob, at + 36) & IMAGE_SCN_CNT_CODE:
            continue
        raw_size = u32(blob, at + 16)
        raw_pointer = u32(blob, at + 20)
        if raw_size == 0 or raw_pointer == 0:
            continue
        if best is None or raw_pointer < best[0]:
            best = (raw_pointer, raw_size)

    return best


def guard(path: Path) -> tuple[bool, str]:
    blob = bytearray(path.read_bytes())
    parsed = headers(blob)
    if parsed is None:
        return False, f"{path.name}: not a PE image, refusing to call it guarded"

    pe, sections = parsed
    # Replace an earlier trailer if this image already has one at EOF.
    if len(blob) > TRAILER and bytes(blob[-len(MAGIC) :]) == MAGIC:
        del blob[-TRAILER:]

    span = code_range(blob, pe, sections)
    if span is None:
        return False, f"{path.name}: no code section, refusing to call it guarded"

    offset, size = span
    if offset + size > len(blob):
        return False, f"{path.name}: code section runs past the file"

    checksum = zlib.crc32(blob[offset : offset + size]) & 0xFFFFFFFF
    blob += struct.pack("<IQ", checksum, size)
    blob += MAGIC
    path.write_bytes(blob)

    return True, f"{path.name}: guarded code section {size:,} bytes, crc32 {checksum:08x}"


def check(path: Path) -> tuple[bool, str]:
    blob = path.read_bytes()
    parsed = headers(blob)
    if parsed is None:
        return False, f"{path.name}: armed=no (not a PE image)"

    pe, sections = parsed
    if len(blob) <= TRAILER or bytes(blob[-len(MAGIC) :]) != MAGIC:
        return False, f"{path.name}: armed=no (no guard trailer at EOF)"

    trailer = len(blob) - TRAILER
    checksum, size = struct.unpack_from("<IQ", blob, trailer)

    span = code_range(blob, pe, sections)
    if span is None:
        return False, f"{path.name}: armed=no (no code section)"

    offset, section_size = span
    if size != section_size:
        return False, f"{path.name}: armed=no (trailer covers {size} bytes, code section is {section_size})"
    if offset + size > trailer:
        return False, f"{path.name}: armed=no (code section overlaps the trailer)"

    if zlib.crc32(blob[offset : offset + size]) & 0xFFFFFFFF != checksum:
        return False, f"{path.name}: armed=no (checksum does not match the code section)"

    return True, f"{path.name}: armed=yes crc32 {checksum:08x}"


def main(argv: list[str]) -> int:
    checking = "--check" in argv[1:]
    targets = [Path(arg) for arg in argv[1:] if arg != "--check"]
    if not targets:
        print(__doc__)
        return 1

    missing = [target for target in targets if not target.is_file()]
    if missing:
        for target in missing:
            print(f"missing: {target}")
        return 2

    run = check if checking else guard
    passed = 0
    for target in targets:
        ok, message = run(target)
        print(message)
        passed += 1 if ok else 0

    failed = len(targets) - passed
    print(f"{'checked' if checking else 'guarded'} {passed} image(s), {failed} not")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

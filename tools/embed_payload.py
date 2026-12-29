#!/usr/bin/env python3
"""Put a payload inside an executable as a section, not as bytes after the image.

    python tools/embed_payload.py <stub.exe> <payload.zip> <out.exe>

Appending data past the end of a PE is what droppers do, and the scanners know it:
a self-extracting stub with a blob glued to its tail reads as packed malware to
several engines, unsigned. A section named `.pskit` is what a normal program with a
resource looks like, and the launcher reads it from its own section table.

The section is added after the last one, read-only, and the optional header's
SizeOfImage and NumberOfSections are updated. Nothing else in the image moves, so
imports, TLS and relocations are untouched.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

SECTION_NAME = b".pskit\0\0"
SCN_CNT_INITIALIZED_DATA = 0x00000040
SCN_MEM_READ = 0x40000000


def u16(blob: bytes, at: int) -> int:
    return struct.unpack_from("<H", blob, at)[0]


def u32(blob: bytes, at: int) -> int:
    return struct.unpack_from("<I", blob, at)[0]


def put_u16(blob: bytearray, at: int, value: int) -> None:
    struct.pack_into("<H", blob, at, value)


def put_u32(blob: bytearray, at: int, value: int) -> None:
    struct.pack_into("<I", blob, at, value)


def align(value: int, boundary: int) -> int:
    return (value + boundary - 1) // boundary * boundary


def embed(stub: Path, payload: Path, out: Path) -> None:
    image = bytearray(stub.read_bytes())
    data = payload.read_bytes()
    if not data:
        raise SystemExit("the payload is empty")

    pe = u32(image, 0x3C)
    if image[pe : pe + 4] != b"PE\0\0":
        raise SystemExit(f"{stub} is not a PE image")

    sections = u16(image, pe + 6)
    optional_size = u16(image, pe + 20)
    optional = pe + 24
    first_section = optional + optional_size

    file_align = u32(image, optional + 36)
    section_align = u32(image, optional + 32)
    size_of_headers = u32(image, optional + 60)
    size_of_image = u32(image, optional + 56)
    magic = u16(image, optional)

    entry_at = first_section + sections * 40
    if entry_at + 40 > size_of_headers:
        raise SystemExit("no room for another section header; the header page is full")

    last = first_section + (sections - 1) * 40
    last_raw_end = u32(image, last + 20) + align(u32(image, last + 16), file_align)
    last_virtual_end = u32(image, last + 12) + align(u32(image, last + 8), section_align)

    raw_pointer = align(last_raw_end, file_align)
    virtual_address = align(max(size_of_image, last_virtual_end), section_align)
    raw_size = align(len(data), file_align)

    if raw_pointer > len(image):
        image.extend(b"\0" * (raw_pointer - len(image)))
    image[raw_pointer : raw_pointer + len(data)] = data
    # The file has to contain the whole section, padding included: a raw section that
    # runs past EOF is STATUS_INVALID_IMAGE_FORMAT, which is how the first attempt at
    # this shipped an exe Windows would not start.
    if len(image) < raw_pointer + raw_size:
        image.extend(b"\0" * (raw_pointer + raw_size - len(image)))
    if len(image) != raw_pointer + raw_size:
        raise SystemExit("the section does not end where the header says it does")

    header = bytearray(40)
    header[0:8] = SECTION_NAME
    struct.pack_into("<I", header, 8, len(data))          # VirtualSize
    struct.pack_into("<I", header, 12, virtual_address)   # VirtualAddress
    struct.pack_into("<I", header, 16, raw_size)          # SizeOfRawData
    struct.pack_into("<I", header, 20, raw_pointer)       # PointerToRawData
    struct.pack_into("<I", header, 36, SCN_CNT_INITIALIZED_DATA | SCN_MEM_READ)
    image[entry_at : entry_at + 40] = header

    put_u16(image, pe + 6, sections + 1)
    put_u32(image, optional + 56, align(virtual_address + len(data), section_align))

    # The checksum covers the file and is only checked for drivers; zeroed is valid.
    if magic == 0x20B:
        struct.pack_into("<I", image, optional + 64, 0)
    else:
        struct.pack_into("<I", image, optional + 64, 0)

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(image)

    print(
        f"{out}: {len(image):,} bytes, .pskit at rva 0x{virtual_address:x} "
        f"({len(data):,} bytes of payload)"
    )


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(__doc__)
        return 1

    stub, payload, out = (Path(arg) for arg in argv[1:])
    for source in (stub, payload):
        if not source.is_file():
            print(f"missing: {source}")
            return 2

    embed(stub, payload, out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

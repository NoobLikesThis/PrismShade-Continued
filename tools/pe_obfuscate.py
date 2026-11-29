#!/usr/bin/env python3
"""Make a shipped image harder to read at a glance.

    python tools/pe_obfuscate.py <file> [file ...]

What it changes, all of it cosmetic to the loader and none of it a claim of
protection:

  * section names become random. Names mean nothing to the loader - it reads the
    characteristics - but they mean a lot to a person opening the file: `.text` and
    `.rsrc` are the first two anchors anyone grabs.
  * the linker timestamp becomes a plausible random date inside a window, so builds
    cannot be lined up by time.
  * a junk section is appended: random name, random bytes, discardable. It costs the
    image a few kilobytes and gives a reader something that decodes to nothing.

The section table order and every RVA stay as they were, so imports, TLS and
relocations are untouched. Verify with something that actually runs - this script
cannot prove an image still loads.
"""

from __future__ import annotations

import random
import struct
import sys
from pathlib import Path

ALPHABET = "abcdefghijklmnopqrstuvwxyz0123456789"


def u16(blob: bytes, at: int) -> int:
    return struct.unpack_from("<H", blob, at)[0]


def u32(blob: bytes, at: int) -> int:
    return struct.unpack_from("<I", blob, at)[0]


def put_u32(blob: bytearray, at: int, value: int) -> None:
    struct.pack_into("<I", blob, at, value)


def align(value: int, boundary: int) -> int:
    return (value + boundary - 1) // boundary * boundary


def random_name(rng: random.Random, taken: set[bytes]) -> bytes:
    while True:
        name = "".join(rng.choice(ALPHABET) for _ in range(7)).encode()
        if name not in taken:
            taken.add(name)
            return name


def obfuscate(path: Path, rng: random.Random) -> str:
    blob = bytearray(path.read_bytes())
    if len(blob) < 0x40 or blob[:2] != b"MZ":
        return f"{path.name}: not a PE image, left alone"

    pe = u32(blob, 0x3C)
    if blob[pe : pe + 4] != b"PE\0\0":
        return f"{path.name}: no PE header, left alone"

    sections = u16(blob, pe + 6)
    optional_size = u16(blob, pe + 20)
    optional = pe + 24
    first = optional + optional_size

    file_align = u32(blob, optional + 36)
    section_align = u32(blob, optional + 32)
    size_of_headers = u32(blob, optional + 60)
    size_of_image = u32(blob, optional + 56)

    # Names first. The old names are remembered only so the report says something.
    taken: set[bytes] = set()
    renamed = []
    for index in range(sections):
        at = first + index * 40
        old = blob[at : at + 8].rstrip(b"\0").decode(errors="replace")
        name = random_name(rng, taken)
        blob[at : at + 8] = name.ljust(8, b"\0")
        renamed.append(f"{old}->{name.decode()}")

    # A junk section: header at the end of the table, bytes at the end of the file.
    entry_at = first + sections * 40
    if entry_at + 40 <= size_of_headers:
        last = first + (sections - 1) * 40
        raw_end = max(
            u32(blob, first + index * 40 + 20) + align(u32(blob, first + index * 40 + 16), file_align)
            for index in range(sections)
        )
        virtual_end = max(
            u32(blob, first + index * 40 + 12) + align(u32(blob, first + index * 40 + 8), section_align)
            for index in range(sections)
        )
        del last

        raw_pointer = align(raw_end, file_align)
        virtual_address = align(max(size_of_image, virtual_end), section_align)
        payload = bytes(rng.randrange(256) for _ in range(4096))
        raw_size = align(len(payload), file_align)

        if raw_pointer > len(blob):
            blob.extend(b"\0" * (raw_pointer - len(blob)))
        blob[raw_pointer : raw_pointer + len(payload)] = payload
        if len(blob) < raw_pointer + raw_size:
            blob.extend(b"\0" * (raw_pointer + raw_size - len(blob)))

        header = bytearray(40)
        header[0:8] = random_name(rng, taken).ljust(8, b"\0")
        struct.pack_into("<I", header, 8, len(payload))
        struct.pack_into("<I", header, 12, virtual_address)
        struct.pack_into("<I", header, 16, raw_size)
        struct.pack_into("<I", header, 20, raw_pointer)
        struct.pack_into("<I", header, 36, 0x02000000 | 0x40000000)  # discardable, readable
        blob[entry_at : entry_at + 40] = header

        struct.pack_into("<H", blob, pe + 6, sections + 1)
        put_u32(blob, optional + 56, align(virtual_address + len(payload), section_align))
    else:
        renamed.append("(no room for a junk section)")

    # A plausible build date instead of a zero, so timestamps cannot sort builds.
    stamp = rng.randrange(1_700_000_000, 1_760_000_000)
    put_u32(blob, pe + 8, stamp)

    # The DOS stub is dead weight the linker never updates: "This program cannot be
    # run in DOS mode" plus the Rich header that names the toolchain and its build
    # ids. The loader reads only e_lfanew at 0x3c, so the whole region between the
    # DOS header and the PE header is replaced with noise.
    if pe > 0x40 and pe <= len(blob):
        for offset in range(0x40, pe):
            blob[offset] = rng.randrange(256)

    path.write_bytes(blob)
    return f"{path.name}: sections {', '.join(renamed[:3])}{' …' if len(renamed) > 3 else ''}, timestamp {stamp}"


def main(argv: list[str]) -> int:
    targets = [Path(arg) for arg in argv[1:]]
    if not targets:
        print(__doc__)
        return 1

    rng = random.Random()

    for target in targets:
        if not target.is_file():
            print(f"missing: {target}")
            return 2
        print(obfuscate(target, rng))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

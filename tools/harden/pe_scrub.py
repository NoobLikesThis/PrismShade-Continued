#!/usr/bin/env python3
"""Strip build identity from a shipped PE file.

Removes what lets a reader identify the toolchain, the build machine and the
exact source revision without touching a single instruction:

  * the Rich header (MSVC toolset build number),
  * the CodeView debug directory and the RSDS record, which carries the PDB
    path (``C:\\Users\\<name>\\...\\MSManualMap.pdb``) and the PDB GUID/age,
  * the PE TimeDateStamp,
  * any remaining ``.pdb`` reference in the image.

The file stays a valid image: no section is moved, no RVA changes, nothing the
loader reads is modified.  Checksums are left alone; they are only verified for
signed images, and these are not signed.

    python tools/harden/pe_scrub.py --report  <files...>
    python tools/harden/pe_scrub.py --scrub   <files...>
    python tools/harden/pe_scrub.py --verify  <files...>

``--verify`` exits non-zero if any identifier survived.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

RICH_MARKER = b"Rich"
DANS_MARKER = b"DanS"

# Strings that name the product, the capture or the tooling.  Only
# literals the image can lose are listed: no import name and no module
# name, since resolution reads those back at run time.
SENSITIVE = (
    b"PrismShade", b"prismshade", b"prism_runtime", b"ps_rt.log",
    b"MANUALMAP", b"ReShade", b"DEPTH frame", b"PRESENT frame",
    b"STAGE ", b"BYPASS ", b"RESULT ", b"depth publisher",
)
DEBUG_DIRECTORY_INDEX = 6

# Strings that give a reader a foothold.  ``PrismShade`` and the log path are
# product identity; ``.pdb`` and ``Rich`` are toolchain identity.
# Only identifiers that mean something here.  "Rich" and "MSVC" appear as
# ordinary bytes inside .rdata on a legitimately stripped image, so the Rich
# header is checked where it can only live: the DOS stub between 0x40 and the
# PE header.
IDENTIFIERS = (
    b".pdb",
    b"\\Users\\",
)


def _headers(data: bytearray) -> tuple[int, int, int, int]:
    """Return (pe_offset, size_of_headers, optional_magic, size_of_optional)."""
    if data[:2] != b"MZ":
        raise SystemExit("not a PE file")
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_offset:pe_offset + 4] != b"PE\0\0":
        raise SystemExit("missing PE signature")
    coff = pe_offset + 4
    size_of_optional = struct.unpack_from("<H", data, coff + 16)[0]
    optional = coff + 20
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic == 0x10B:      # PE32
        size_of_headers = struct.unpack_from("<I", data, optional + 60)[0]
        data_dirs = optional + 96
    elif magic == 0x20B:    # PE32+
        size_of_headers = struct.unpack_from("<I", data, optional + 60)[0]
        data_dirs = optional + 112
    else:
        raise SystemExit(f"unknown optional header magic 0x{magic:04x}")
    return pe_offset, size_of_headers, magic, data_dirs


def _strip_rich(data: bytearray, pe_offset: int) -> bool:
    """Zero the DanS..Rich block that records the MSVC toolset build.

    The block is normally inside the DOS stub, but the linker is free to place
    it further into the headers, so the whole pre-header region is searched.
    """
    stripped = False
    while True:
        end = data.rfind(RICH_MARKER, 0, pe_offset)
        if end < 0:
            return stripped
        start = data.rfind(DANS_MARKER, 0, end)
        if start < 0:
            # No DanS left to anchor on: blank the signature itself.
            data[end:end + 8] = b"\0" * 8
            stripped = True
            continue
        data[start:end + 8] = b"\0" * (end + 8 - start)
        stripped = True


def _strip_debug(data: bytearray, pe_offset: int, data_dirs: int) -> bool:
    """Zero the debug directory entries and the CodeView record they point at."""
    count_offset = data_dirs + DEBUG_DIRECTORY_INDEX * 8
    rva, size = struct.unpack_from("<II", data, count_offset)
    if rva == 0 or size == 0:
        return False
    section_table = pe_offset + 4 + 20 + struct.unpack_from("<H", data, pe_offset + 4 + 16)[0]
    sections = struct.unpack_from("<H", data, pe_offset + 6)[0]
    file_offset = None
    for index in range(sections):
        entry = section_table + index * 40
        virtual_size, virtual_address, raw_size, raw_pointer = struct.unpack_from("<IIII", data, entry + 8)
        span = max(virtual_size, raw_size)
        if virtual_address <= rva < virtual_address + span:
            file_offset = raw_pointer + (rva - virtual_address)
            break
    if file_offset is None:
        return False
    entries = size // 28
    for index in range(entries):
        entry = file_offset + index * 28
        _characteristics, _stamp, _major, _minor, _type, payload_size, payload_rva, payload_ptr = \
            struct.unpack_from("<IIHHIIII", data, entry + 4)
        if payload_ptr and payload_size:
            data[payload_ptr:payload_ptr + payload_size] = b"\0" * payload_size
        data[entry:entry + 28] = b"\0" * 28
    struct.pack_into("<II", data, count_offset, 0, 0)
    return True


def _scrub(path: Path) -> dict[str, bool]:
    data = bytearray(path.read_bytes())
    pe_offset, _size_of_headers, _magic, data_dirs = _headers(data)
    rich = _strip_rich(data, pe_offset)
    debug = _strip_debug(data, pe_offset, data_dirs)
    struct.pack_into("<I", data, pe_offset + 8, 0)
    # Living build paths: a PDB name or a source/build directory.  Blank them in
    # place, same length, so no RVA or offset moves.
    for fragment in (b".pdb", b"\\Users\\", b"\\Users", b"Visual Studio") + SENSITIVE:
        start = 0
        while True:
            at = data.find(fragment, start)
            if at < 0:
                break
            data[at:at + len(fragment)] = b"\0" * len(fragment)
            start = at + len(fragment)
    path.write_bytes(data)
    return {"rich": rich, "debug": debug}


def _report(path: Path) -> int:
    data = path.read_bytes()
    survivors = {name.decode(errors="replace"): data.count(name) for name in IDENTIFIERS if data.count(name)}
    try:
        pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
        stub = data[0:pe_offset]
        if b"DanS" in stub and b"Rich" in stub:
            survivors["rich-header"] = 1
        if pe_offset + 4 > len(data) or data[pe_offset:pe_offset + 4] != b"PE\0\0":
            survivors["not-a-pe"] = 1
    except struct.error:
        survivors["not-a-pe"] = 1
    print(f"{path.name:28} size={len(data):>9}  {survivors if survivors else 'clean'}")
    return sum(survivors.values())


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--scrub", action="store_true")
    group.add_argument("--report", action="store_true")
    group.add_argument("--verify", action="store_true")
    parser.add_argument("files", nargs="+", type=Path)
    options = parser.parse_args(argv)

    if options.report:
        for path in options.files:
            _report(path)
        return 0

    if options.verify:
        worst = 0
        for path in options.files:
            worst = max(worst, _report(path))
        return 1 if worst else 0

    for path in options.files:
        actions = _scrub(path)
        print(f"{path.name:28} rich={'stripped' if actions['rich'] else 'absent'}"
              f" debug={'stripped' if actions['debug'] else 'absent'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

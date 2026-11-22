#!/usr/bin/env python3
"""Append a payload to an executable, the way a self-extracting stub carries its kit.

    python tools/append_payload.py <stub.exe> <payload.zip> <out.exe>

Layout, read by launcher/src-tauri/src/payload.rs:

    [stub image][payload bytes][payload size: u64 little endian][16-byte magic]

The stub still runs as itself - Windows ignores the bytes past the last section -
and the launcher reads its own file back to find the kit it shipped with. Nothing
is extracted until the app runs, so Explorer shows one executable.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

MAGIC = b"PRISMSHADEKIT001"


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(__doc__)
        return 1

    stub, payload, out = (Path(arg) for arg in argv[1:])

    for source in (stub, payload):
        if not source.is_file():
            print(f"missing: {source}")
            return 2

    image = stub.read_bytes()
    if image[:2] != b"MZ":
        print(f"{stub} is not a Windows image")
        return 2

    data = payload.read_bytes()
    if not data:
        print("the payload is empty")
        return 2

    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("wb") as handle:
        handle.write(image)
        handle.write(data)
        handle.write(struct.pack("<Q", len(data)))
        handle.write(MAGIC)

    print(f"{out}: {len(image):,} byte image + {len(data):,} byte payload")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

#!/usr/bin/env python3
"""Keep the loader's baked payload key identical to tools/harden/keys/runtime.key.

The sealed blob ships with no key file, so windows/loaders/MSSeal.h carries the
same 32 bytes.  If the key file is regenerated and this header is not, sealing
and unsealing disagree and the mapper reports bad-dos-signature on a payload
that is perfectly valid.

    python tools/harden/sync_seal_header.py           # sync, print the state
    python tools/harden/sync_seal_header.py --check   # exit 1 when out of sync
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

KEY_BYTES = 32
root = Path(__file__).resolve().parents[2]
key_path = root / "tools" / "harden" / "keys" / "runtime.key"
header_path = root / "windows" / "loaders" / "MSSeal.h"

# The key file holds 64 hex characters; a raw 32-byte file is accepted too.
raw = key_path.read_bytes()
text_key = raw.decode("ascii", errors="ignore").strip()
if len(text_key) == 64:
    try:
        key = bytes.fromhex(text_key)
    except ValueError:
        raise SystemExit(f"{key_path}: not hex")
else:
    key = raw[:KEY_BYTES]
    if len(key) != KEY_BYTES:
        raise SystemExit(f"{key_path}: expected 64 hex characters or 32 raw bytes, got {len(raw)}")

text = header_path.read_text()
match = re.search(r"inline constexpr std::uint8_t kPayloadKey\[32\] = \{.*?\};", text, re.S)
if match is None:
    raise SystemExit(f"{header_path}: kPayloadKey[32] not found")

rows = []
for start in range(0, KEY_BYTES, 8):
    rows.append("   " + " ".join(f"0x{byte:02X}," for byte in key[start:start + 8]))
replacement = "inline constexpr std::uint8_t kPayloadKey[32] = {\n" + "\n".join(rows) + "\n};"

if replacement == match.group(0):
    print("seal header in sync")
    sys.exit(0)

if "--check" in sys.argv[1:]:
    print("seal header OUT OF SYNC with keys/runtime.key")
    sys.exit(1)

header_path.write_text(text[:match.start()] + replacement + text[match.end():])
print("seal header updated from keys/runtime.key")

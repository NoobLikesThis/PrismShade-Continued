#!/usr/bin/env python3
"""Seal the shipped payload so it is not a readable PE on disk.

The kit ships ``PrismShadeRuntime.dll`` as a sealed blob: magic, nonce, length,
then the image xored with a xorshift64 keystream seeded from the key file and
the nonce.  Nothing on disk is a PE file any more, so ``strings``, a PE parser
or a signature scanner sees none of the module names, path fragments or export
names that a shipped runtime otherwise leaks.

The key file is deliberately kept in the repository (``tools/harden/keys``), so
the payload can always be unsealed again for debugging:

    python tools/harden/seal.py --seal   <dll> [--key FILE]
    python tools/harden/seal.py --unseal <blob> [--key FILE]
    python tools/harden/seal.py --genkey [--key FILE]

The loader carries the same key (``windows/loaders/MSSeal.h``) and unseals in
memory before mapping; no key file ships in the kit.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

MAGIC = b"PSLD"
VERSION = 1
KEY_BYTES = 32
DEFAULT_KEY = Path(__file__).resolve().parent / "keys" / "runtime.key"
FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3
MASK64 = (1 << 64) - 1


def load_key(path: Path) -> bytes:
    raw = bytes.fromhex(path.read_text().strip())
    if len(raw) != KEY_BYTES:
        raise SystemExit(f"{path}: expected {KEY_BYTES} key bytes, got {len(raw)}")
    return raw


def keystream(key: bytes, nonce: int, length: int) -> bytes:
    """xorshift64 seeded from FNV-1a(key || nonce); same walk as the loader."""
    state = FNV_OFFSET
    for byte in key + nonce.to_bytes(8, "little"):
        state = ((state ^ byte) * FNV_PRIME) & MASK64
    out = bytearray(length)
    for index in range(length):
        state ^= (state << 13) & MASK64
        state ^= state >> 7
        state ^= (state << 17) & MASK64
        out[index] = state & 0xFF
    return bytes(out)


def seal(image: bytes, key: bytes, nonce: int) -> bytes:
    stream = keystream(key, nonce, len(image))
    body = bytes(a ^ b for a, b in zip(image, stream))
    return MAGIC + struct.pack("<I Q I", VERSION, nonce, len(image)) + body


def unseal(blob: bytes, key: bytes) -> bytes:
    if blob[:4] != MAGIC:
        return blob
    version, nonce, size = struct.unpack_from("<I Q I", blob, 4)
    if version != VERSION:
        raise SystemExit(f"unsupported seal version {version}")
    body = blob[20:20 + size]
    if len(body) != size:
        raise SystemExit("sealed payload is truncated")
    return bytes(a ^ b for a, b in zip(body, keystream(key, nonce, size)))


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--seal", type=Path)
    action.add_argument("--unseal", type=Path)
    action.add_argument("--genkey", action="store_true")
    parser.add_argument("--key", type=Path, default=DEFAULT_KEY)
    parser.add_argument("--nonce", type=lambda text: int(text, 0), default=None)
    parser.add_argument("--output", type=Path, default=None)
    options = parser.parse_args(argv)

    if options.genkey:
        options.key.parent.mkdir(parents=True, exist_ok=True)
        options.key.write_text(__import__("secrets").token_hex(KEY_BYTES) + "\n")
        print(f"wrote {options.key}")
        return 0

    key = load_key(options.key)
    if options.seal:
        image = options.seal.read_bytes()
        if image[:4] == MAGIC:
            # Re-seal an already sealed payload: recover the image first so the
            # build can run repeatedly over its own output.
            image = unseal(image, key)
        nonce = options.nonce if options.nonce is not None else int.from_bytes(
            __import__("secrets").token_bytes(8), "little")
        sealed = seal(image, key, nonce)
        target = options.output or options.seal
        target.write_bytes(sealed)
        print(f"sealed {options.seal.name} -> {target.name} nonce=0x{nonce:016x} "
              f"plain={len(image)} sealed={len(sealed)}")
        return 0

    blob = options.unseal.read_bytes()
    plain = unseal(blob, key)
    target = options.output or options.unseal.with_suffix(".unsealed.bin")
    target.write_bytes(plain)
    print(f"unsealed {options.unseal.name} -> {target.name} bytes={len(plain)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

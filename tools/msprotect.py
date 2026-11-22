#!/usr/bin/env python3
"""Build-time string and constant protection for PrismShade.

Scans first-party sources for MS_STR(id, "literal") and MS_IMM(id, value),
encrypts every value with a per-build ChaCha20 key and writes MSProtectData.h
next to windows/platform/MSProtect.h.

Commands:
    generate   scan the tree and write the generated header
    check      fail if the generated header is stale (use in CI)
    report     list what would be protected, without writing anything
    strip-pe   remove the debug directory (PDB path) from a built binary
    selftest   generate, compile a fixture and verify the round trip

The key is derived from a local seed file plus the git commit, so every build
gets different ciphertext. The seed file is gitignored: it is not a secret from
the person running the binary (the key ships in the binary regardless), it only
stops one build's recovered strings from decrypting another build.

This is a static-analysis speed bump, not secrecy. See windows/platform/MSProtect.h.
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import os
import re
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

SEED_MAGIC = b"prismshade/msprotect/v1"
BUILD_TAG_ID = 0xFFFFFFFFFFFFFFFF
SOURCE_SUFFIXES = {".cpp", ".cc", ".cxx", ".h", ".hpp", ".hh", ".inl"}
SKIP_DIRECTORIES = {"third_party", "tests", ".git", "out", "build", "node_modules", ".vs", "artifacts", "dist", "target"}

STR_PATTERN = re.compile(
    r"""MS_STR\(\s*(0x[0-9a-fA-F]+|[0-9]+)[uUlL]*\s*,\s*"((?:[^"\\]|\\.)*)"\s*\)"""
)
WSTR_PATTERN = re.compile(
    r"""MS_WSTR\(\s*(0x[0-9a-fA-F]+|[0-9]+)[uUlL]*\s*,\s*L"((?:[^"\\]|\\.)*)"\s*\)"""
)
IMM_PATTERN = re.compile(
    r"""MS_IMM\(\s*(0x[0-9a-fA-F]+|[0-9]+)[uUlL]*\s*,\s*(0x[0-9a-fA-F]+|[0-9]+)[uUlL]*\s*\)"""
)

ESCAPES = {
    "n": b"\n", "r": b"\r", "t": b"\t", "0": b"\0", "\\": b"\\",
    '"': b'"', "'": b"'", "a": b"\a", "b": b"\b", "f": b"\f", "v": b"\v",
}


class ProtectError(RuntimeError):
    pass


# --------------------------------------------------------------------- cipher

def _rotl(value: int, amount: int) -> int:
    value &= 0xFFFFFFFF
    return ((value << amount) | (value >> (32 - amount))) & 0xFFFFFFFF


def _quarter(state: list[int], a: int, b: int, c: int, d: int) -> None:
    state[a] = (state[a] + state[b]) & 0xFFFFFFFF
    state[d] = _rotl(state[d] ^ state[a], 16)
    state[c] = (state[c] + state[d]) & 0xFFFFFFFF
    state[b] = _rotl(state[b] ^ state[c], 12)
    state[a] = (state[a] + state[b]) & 0xFFFFFFFF
    state[d] = _rotl(state[d] ^ state[a], 8)
    state[c] = (state[c] + state[d]) & 0xFFFFFFFF
    state[b] = _rotl(state[b] ^ state[c], 7)


def chacha20_block(key: bytes, nonce: bytes, counter: int) -> bytes:
    state = [0x61707865, 0x3320646E, 0x79622D32, 0x6B206574]
    state += list(struct.unpack("<8I", key))
    state += [counter]
    state += list(struct.unpack("<3I", nonce))
    working = state[:]
    for _ in range(10):
        _quarter(working, 0, 4, 8, 12)
        _quarter(working, 1, 5, 9, 13)
        _quarter(working, 2, 6, 10, 14)
        _quarter(working, 3, 7, 11, 15)
        _quarter(working, 0, 5, 10, 15)
        _quarter(working, 1, 6, 11, 12)
        _quarter(working, 2, 7, 8, 13)
        _quarter(working, 3, 4, 9, 14)
    return struct.pack("<16I", *[(w + s) & 0xFFFFFFFF for w, s in zip(working, state)])


def chacha20_xor(key: bytes, nonce: bytes, data: bytes) -> bytes:
    out = bytearray()
    counter = 0
    for offset in range(0, len(data), 64):
        block = chacha20_block(key, nonce, counter)
        chunk = data[offset:offset + 64]
        out += bytes(a ^ b for a, b in zip(chunk, block))
        counter = (counter + 1) & 0xFFFFFFFF
    return bytes(out)


def key_layer(index: int) -> int:
    return (0xA5 + index * 31) & 0xFF


# ------------------------------------------------------------------- scanning

@dataclass(frozen=True)
class Found:
    id: int
    plaintext: bytes
    source: str
    line: int


def unescape_c(raw: str, where: str) -> bytes:
    out = bytearray()
    index = 0
    while index < len(raw):
        char = raw[index]
        if char != "\\":
            out += char.encode("utf-8")
            index += 1
            continue
        index += 1
        if index >= len(raw):
            raise ProtectError(f"{where}: trailing backslash in string literal")
        escape = raw[index]
        index += 1
        if escape in ESCAPES:
            out += ESCAPES[escape]
        elif escape == "x":
            digits = ""
            while index < len(raw) and len(digits) < 2 and raw[index] in "0123456789abcdefABCDEF":
                digits += raw[index]
                index += 1
            if not digits:
                raise ProtectError(f"{where}: \\x with no digits")
            out.append(int(digits, 16))
        elif escape in "01234567":
            digits = escape
            while index < len(raw) and len(digits) < 3 and raw[index] in "01234567":
                digits += raw[index]
                index += 1
            out.append(int(digits, 8) & 0xFF)
        else:
            raise ProtectError(f"{where}: unsupported escape \\{escape}")
    return bytes(out)


def iter_sources(root: Path):
    for path in sorted(root.rglob("*")):
        if path.suffix.lower() not in SOURCE_SUFFIXES:
            continue
        if any(part in SKIP_DIRECTORIES for part in path.parts):
            continue
        if path.name == "MSProtect.h" or path.name == "MSProtectData.h":
            continue
        yield path


def scan(root: Path) -> dict[int, Found]:
    found: dict[int, Found] = {}
    for path in iter_sources(root):
        try:
            text = path.read_text(encoding="utf-8", errors="strict")
        except (UnicodeDecodeError, OSError):
            continue
        relative = str(path.relative_to(root.parent))
        for pattern, kind in ((STR_PATTERN, "str"), (WSTR_PATTERN, "wstr"), (IMM_PATTERN, "imm")):
            for match in pattern.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                where = f"{relative}:{line}"
                ident = int(match.group(1), 0)
                if ident == BUILD_TAG_ID:
                    raise ProtectError(f"{where}: id 0x{BUILD_TAG_ID:x} is reserved for the build tag")
                if kind == "str":
                    plaintext = unescape_c(match.group(2), where)
                elif kind == "wstr":
                    plaintext = unescape_c(match.group(2), where).decode("utf-8").encode("utf-16-le")
                else:
                    value = int(match.group(2), 0)
                    if not 0 <= value <= 0xFFFFFFFFFFFFFFFF:
                        raise ProtectError(f"{where}: value does not fit in 64 bits")
                    plaintext = struct.pack("<Q", value)
                previous = found.get(ident)
                if previous is not None:
                    if previous.plaintext != plaintext:
                        raise ProtectError(
                            f"{where}: id 0x{ident:x} already used at {previous.source} "
                            f"with a different value"
                        )
                    continue
                found[ident] = Found(ident, plaintext, where, line)
    if BUILD_TAG_ID in found:
        del found[BUILD_TAG_ID]
    return found


def build_tag(root: Path, suffix: str) -> str:
    parts = []
    try:
        result = subprocess.run(
            ["git", "-C", str(root), "rev-parse", "--short=7", "HEAD"],
            capture_output=True, text=True, check=True,
        )
        parts.append(result.stdout.strip())
    except (subprocess.CalledProcessError, FileNotFoundError):
        parts.append("nogit")
    try:
        dirty = subprocess.run(
            ["git", "-C", str(root), "status", "--porcelain"],
            capture_output=True, text=True, check=True,
        ).stdout.strip()
        if dirty:
            parts.append("dirty")
    except (subprocess.CalledProcessError, FileNotFoundError):
        pass
    if suffix:
        parts.append(suffix)
    return "-".join(parts)


def load_seed(seed_file: Path) -> bytes:
    if seed_file.exists():
        seed = seed_file.read_bytes()
        if len(seed) != 32:
            raise ProtectError(f"{seed_file}: expected 32 bytes, found {len(seed)}")
        return seed
    seed = os.urandom(32)
    seed_file.write_bytes(seed)
    try:
        seed_file.chmod(0o600)
    except OSError:
        pass
    print(f"created seed {seed_file} (gitignored, keep it across builds)")
    return seed


def derive_key(seed: bytes, tag: str) -> bytes:
    return hmac.new(seed, SEED_MAGIC + tag.encode("utf-8"), hashlib.sha256).digest()


def derive_nonce(key: bytes, ident: int) -> bytes:
    return hmac.new(key, struct.pack("<Q", ident), hashlib.sha256).digest()[:12]


# ------------------------------------------------------------------ rendering

def render(values: dict[int, bytes], tag: str, seed: bytes) -> str:
    key = derive_key(seed, tag)
    # Deterministic so `check` can compare the generated header byte for byte.
    mask = hmac.new(key, b"msprotect/mask", hashlib.sha256).digest()
    masked = bytes(k ^ m ^ key_layer(i) for i, (k, m) in enumerate(zip(key, mask)))

    entries = []
    blob = bytearray()
    for ident in sorted(values):
        plaintext = values[ident]
        nonce = derive_nonce(key, ident)
        ciphertext = chacha20_xor(key, nonce, plaintext)
        offset = len(blob)
        blob += nonce + ciphertext
        entries.append((ident, offset, len(plaintext)))

    tag_bytes = tag.encode("utf-8")[:32]
    nonce = derive_nonce(key, BUILD_TAG_ID)
    ciphertext = chacha20_xor(key, nonce, tag_bytes)
    offset = len(blob)
    blob += nonce + ciphertext
    entries.append((BUILD_TAG_ID, offset, len(tag_bytes)))

    def byte_array(data: bytes, per_line: int = 16) -> str:
        lines = []
        for start in range(0, len(data), per_line):
            chunk = ", ".join(f"0x{value:02x}" for value in data[start:start + per_line])
            lines.append(f"   {chunk},")
        return "\n".join(lines) if lines else "   0x00,"

    entry_lines = "\n".join(
        f"   RawEntry{{0x{ident:016x}ull, 0x{offset:08x}u, static_cast<std::uint16_t>({length})}},"
        for ident, offset, length in entries
    )

    return f"""// Generated by tools/msprotect.py — do not edit.
// Build tag: {tag}
// Values: {len(values)} protected, {len(blob)} bytes of blob.
#pragma once

#include <cstddef>
#include <cstdint>

namespace prismshade::windows::protect::generated {{

struct RawEntry {{
   std::uint64_t id;
   std::uint32_t offset;
   std::uint16_t length;
}};

inline constexpr std::uint64_t kBuildTagId = 0x{BUILD_TAG_ID:016x}ull;

inline constexpr unsigned char kKey[32] = {{
{byte_array(masked)}
}};

inline constexpr unsigned char kKeyMask[32] = {{
{byte_array(mask)}
}};

inline constexpr unsigned char kBlob[] = {{
{byte_array(bytes(blob))}
}};

inline constexpr RawEntry kEntries[] = {{
{entry_lines}
}};

inline constexpr std::size_t kEntryCount = {len(entries)};

}} // namespace prismshade::windows::protect::generated
"""


HEADER_CANDIDATES = (
    Path("windows") / "platform" / "MSProtect.h",
    Path("platform") / "MSProtect.h",
    Path("MSProtect.h"),
)


def resolve_header(root: Path, explicit: str | None) -> Path:
    if explicit:
        header = Path(explicit).resolve()
        if not header.exists():
            raise ProtectError(f"{header} does not exist")
        return header
    for candidate in HEADER_CANDIDATES:
        header = root / candidate
        if header.exists():
            return header
    raise ProtectError(
        "cannot find MSProtect.h; pass --header or keep windows/platform/MSProtect.h"
    )


# -------------------------------------------------------------------- commands

def command_generate(args) -> int:
    root = Path(args.root).resolve()
    seed_file = Path(args.seed_file).resolve() if args.seed_file else root / ".msprotect.seed"

    values = {ident: item.plaintext for ident, item in scan(root).items()}
    tag = build_tag(root, args.tag or "")
    header = render(values, tag, load_seed(seed_file))
    output = Path(args.output).resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(header, encoding="utf-8")
    print(f"msprotect: {len(values)} values, build tag {tag}")
    print(f"msprotect: wrote {output}")
    return 0


def command_check(args) -> int:
    root = Path(args.root).resolve()
    seed_file = Path(args.seed_file).resolve() if args.seed_file else root / ".msprotect.seed"
    output = Path(args.output).resolve()
    if not output.exists():
        print(f"msprotect: {output} is missing; run generate", file=sys.stderr)
        return 1
    values = {ident: item.plaintext for ident, item in scan(root).items()}
    expected = render(values, build_tag(root, args.tag or ""), load_seed(seed_file))
    if output.read_text(encoding="utf-8") != expected:
        print("msprotect: generated header is stale; run generate", file=sys.stderr)
        return 1
    print(f"msprotect: {len(values)} values up to date")
    return 0


def command_report(args) -> int:
    root = Path(args.root).resolve()
    items = scan(root)
    if not items:
        print("msprotect: no MS_STR / MS_IMM uses found")
        return 0
    for ident in sorted(items):
        item = items[ident]
        preview = item.plaintext[:48]
        try:
            text = preview.decode("utf-8")
        except UnicodeDecodeError:
            text = preview.hex()
        print(f"0x{ident:04x}  {len(item.plaintext):4d}  {item.source:48s}  {text!r}")
    print(f"msprotect: {len(items)} values")
    return 0


def command_strip_pe(args) -> int:
    path = Path(args.binary).resolve()
    data = bytearray(path.read_bytes())
    if data[:2] != b"MZ":
        raise ProtectError(f"{path}: not a PE image")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if bytes(data[pe:pe + 4]) != b"PE\0\0":
        raise ProtectError(f"{path}: missing PE signature")
    coff = pe + 4
    section_count = struct.unpack_from("<H", data, coff + 2)[0]
    optional_size = struct.unpack_from("<H", data, coff + 16)[0]
    optional = coff + 20
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic == 0x20B:
        directories = optional + 112
    elif magic == 0x10B:
        directories = optional + 96
    else:
        raise ProtectError(f"{path}: unsupported optional header 0x{magic:x}")

    debug_rva, debug_size = struct.unpack_from("<II", data, directories + 6 * 8)
    if debug_rva == 0 or debug_size == 0:
        print("msprotect: no debug directory")
        return 0

    sections = []
    table = optional + optional_size
    for index in range(section_count):
        base = table + index * 40
        virtual_size, virtual_address = struct.unpack_from("<II", data, base + 8)
        raw_size, raw_pointer = struct.unpack_from("<II", data, base + 16)
        sections.append((virtual_address, virtual_size, raw_pointer, raw_size))

    def to_offset(rva: int) -> int | None:
        for virtual_address, virtual_size, raw_pointer, raw_size in sections:
            span = max(virtual_size, raw_size)
            if virtual_address <= rva < virtual_address + span:
                return raw_pointer + (rva - virtual_address)
        return None

    offset = to_offset(debug_rva)
    if offset is not None:
        end = min(offset + debug_size, len(data))
        data[offset:end] = b"\x00" * (end - offset)
    struct.pack_into("<II", data, directories + 6 * 8, 0, 0)
    path.write_bytes(data)
    print(f"msprotect: cleared debug directory ({debug_size} bytes) in {path}")
    return 0


FIXTURE = r"""
#include "MSProtect.h"
#include <cstdio>
#include <cstring>

int main() {
   const char *text = MS_STR(0x1001, "license expired");
   const char *other = MS_STR(0x1002, "pipe\\name");
   const unsigned long long offset = MS_IMM(0x2001, 0x2a7b4c);
   const char *tag = prismshade::windows::protect::build_tag();

   bool ok = std::strcmp(text, "license expired") == 0;
   ok = ok && std::strcmp(other, "pipe\\name") == 0;
   ok = ok && offset == 0x2a7b4cull;
   ok = ok && std::strlen(tag) > 0;
   std::printf("%s tag=%s offset=%llx\n", ok ? "ok" : "FAIL", tag, offset);
   return ok ? 0 : 1;
}
"""


def command_selftest(args) -> int:
    root = Path(args.root).resolve()
    header = resolve_header(root, args.header)

    with tempfile.TemporaryDirectory(prefix="msprotect-") as temporary:
        work = Path(temporary)
        (work / "MSProtect.h").write_text(header.read_text(encoding="utf-8"), encoding="utf-8")
        source = work / "fixture.cpp"
        source.write_text(FIXTURE, encoding="utf-8")

        seed = work / "seed.bin"
        seed.write_bytes(os.urandom(32))
        data_header = work / "MSProtectData.h"

        scan_root = work
        (work / "input.cpp").write_text(
            'MS_STR(0x1001, "license expired")\nMS_STR(0x1002, "pipe\\\\name")\nMS_IMM(0x2001, 0x2a7b4c)\n',
            encoding="utf-8",
        )
        values = {ident: item.plaintext for ident, item in scan(scan_root).items()}
        data_header.write_text(render(values, "selftest", seed.read_bytes()), encoding="utf-8")

        compiler = os.environ.get("CXX", "c++")
        binary = work / "fixture"
        build = subprocess.run(
            [compiler, "-std=c++17", "-O2", "-DMS_PROTECT_ENABLED=1",
             "-Wall", "-Wextra", "-Wconversion", "-Wshadow", "-Werror",
             "-I", str(work), str(source), "-o", str(binary)],
            capture_output=True, text=True,
        )
        if build.returncode != 0:
            print(build.stderr, file=sys.stderr)
            raise ProtectError("fixture did not compile")
        run = subprocess.run([str(binary)], capture_output=True, text=True)
        print(run.stdout.strip())
        if run.returncode != 0:
            raise ProtectError("fixture reported failure")
    print("msprotect: selftest passed")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default=str(Path(__file__).resolve().parent.parent),
                        help="repository root to scan (default: the checkout this script lives in)")
    parser.add_argument("--header", default=None,
                        help="path to MSProtect.h (default: search windows/platform, platform, then root)")
    sub = parser.add_subparsers(dest="command", required=True)

    generate = sub.add_parser("generate", help="scan sources and write MSProtectData.h")
    generate.add_argument("--output", default=None)
    generate.add_argument("--seed-file", default=None)
    generate.add_argument("--tag", default="", help="extra build tag, e.g. a customer id")
    generate.set_defaults(func=command_generate)

    check = sub.add_parser("check", help="fail if the generated header is stale")
    check.add_argument("--output", default=None)
    check.add_argument("--seed-file", default=None)
    check.add_argument("--tag", default="")
    check.set_defaults(func=command_check)

    report = sub.add_parser("report", help="list protected values")
    report.set_defaults(func=command_report)

    strip = sub.add_parser("strip-pe", help="clear the debug directory of a built binary")
    strip.add_argument("binary")
    strip.set_defaults(func=command_strip_pe)

    selftest = sub.add_parser("selftest", help="compile and run a fixture")
    selftest.set_defaults(func=command_selftest)

    args = parser.parse_args(argv)
    if getattr(args, "output", None) is None and args.command in {"generate", "check"}:
        args.output = str(resolve_header(Path(args.root).resolve(), args.header).parent / "MSProtectData.h")
    try:
        return args.func(args)
    except ProtectError as error:
        print(f"msprotect: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

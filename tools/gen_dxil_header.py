#!/usr/bin/env python3
"""Embed a compiled DXC DXIL binary as a C++ byte array header.

Usage: gen_dxil_header.py <input.dxil> <output.h> <array_name> <namespace>
"""
import pathlib
import sys


def main() -> int:
    if len(sys.argv) != 5:
        print(__doc__)
        return 2
    source = pathlib.Path(sys.argv[1])
    target = pathlib.Path(sys.argv[2])
    name = sys.argv[3]
    namespace = sys.argv[4]
    data = source.read_bytes()
    lines = [
        "// Generated from windows/overlay/shaders/MSRayTracing.hlsl with:",
        "//   dxc -T lib_6_3 -O3 -Fo MSRayTracing.dxil windows/overlay/shaders/MSRayTracing.hlsl",
        "// Regenerate with tools/gen_dxil_header.py after editing the HLSL; the",
        "// bytecode is embedded so builds need no DXC install.",
        "#pragma once",
        "#include <cstddef>",
        f"namespace {namespace} {{",
        f"inline constexpr unsigned char {name}[] = {{",
    ]
    for offset in range(0, len(data), 16):
        chunk = ", ".join(f"0x{byte:02x}" for byte in data[offset:offset + 16])
        lines.append(f"   {chunk},")
    lines += [
        "};",
        f"inline constexpr std::size_t {name}Size = sizeof({name});",
        f"}}  // namespace {namespace}",
        "",
    ]
    target.write_text("\n".join(lines), encoding="utf-8")
    print(f"{target}: {len(data)} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

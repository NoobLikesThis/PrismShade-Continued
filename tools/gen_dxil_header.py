#!/usr/bin/env python3
"""Embed one or more compiled DXC DXIL binaries as C++ byte arrays in a header.

Single-shader usage (legacy):
    gen_dxil_header.py <input.dxil> <output.h> <array_name> <namespace>

Multi-shader usage:
    gen_dxil_header.py --multi <output.h> <namespace> <array_name>=<input.dxil> ...
"""
import pathlib
import sys


def emit_array(lines: list[str], name: str, data: bytes) -> None:
    lines.append(f"inline constexpr unsigned char {name}[] = {{")
    for offset in range(0, len(data), 16):
        chunk = ", ".join(f"0x{byte:02x}" for byte in data[offset:offset + 16])
        lines.append(f"   {chunk},")
    lines.append("};")
    lines.append(f"inline constexpr std::size_t {name}Size = sizeof({name});")


def main() -> int:
    if len(sys.argv) >= 5 and sys.argv[1] == "--multi":
        target = pathlib.Path(sys.argv[2])
        namespace = sys.argv[3]
        pairs = []
        for spec in sys.argv[4:]:
            if "=" not in spec:
                print(__doc__)
                return 2
            name, path_str = spec.split("=", 1)
            pairs.append((name, pathlib.Path(path_str)))
        lines = [
            "// Generated from windows/overlay/shaders/MSRayTracing.hlsl with dxc -T cs_6_5 -O3.",
            "// Regenerate with tools/gen_dxil_header.py --multi after editing the HLSL;",
            "// the bytecode is embedded so builds need no DXC install.",
            "#pragma once",
            "#include <cstddef>",
            f"namespace {namespace} {{",
        ]
        total = 0
        for name, source in pairs:
            data = source.read_bytes()
            total += len(data)
            emit_array(lines, name, data)
        lines += [f"}}  // namespace {namespace}", ""]
        target.write_text("\n".join(lines), encoding="utf-8")
        print(f"{target}: {len(pairs)} shaders, {total} bytes total")
        return 0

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
        "//   dxc -T cs_6_5 -O3 -Fo MSRayTracing.dxil windows/overlay/shaders/MSRayTracing.hlsl",
        "// Regenerate with tools/gen_dxil_header.py after editing the HLSL; the",
        "// bytecode is embedded so builds need no DXC install.",
        "#pragma once",
        "#include <cstddef>",
        f"namespace {namespace} {{",
    ]
    emit_array(lines, name, data)
    lines += [f"}}  // namespace {namespace}", ""]
    target.write_text("\n".join(lines), encoding="utf-8")
    print(f"{target}: {len(data)} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Generate windows/engine/MSEffectPatchData.h from windows/engine/patches/*.patch.

Patches are applied in memory by MSEffectCompiler when compiling upstream
community .fx files whose SHA-256 matches; files on disk are never modified.
"""
import hashlib
import pathlib
import sys


def apply_unified_patch(src: bytes, patch_bytes: bytes) -> bytes:
    lines = src.splitlines(keepends=True)
    records = [r for r in patch_bytes.split(b"\n") if r != b""]
    out = bytearray()
    consumed = 0
    idx = 0
    while idx < len(records):
        rec = records[idx].decode("ascii")
        if not (rec.startswith("@@ -") and rec.endswith(" @@")):
            raise ValueError(f"Bad hunk header: {rec!r}")
        body = rec[4:-3]
        old_part, new_part = body.split(" +")
        if "," in old_part:
            old_first, old_count = map(int, old_part.split(","))
        else:
            old_first, old_count = int(old_part), 1
        if "," in new_part:
            _, new_count = map(int, new_part.split(","))
        else:
            new_count = 1
        first_index = old_first - 1 if old_count > 0 else old_first
        for i in range(consumed, first_index):
            out.extend(lines[i])
        idx += 1
        removed = 0
        added = 0
        while idx < len(records) and not records[idx].startswith(b"@@"):
            r = records[idx]
            ends = idx + 1 < len(records) and records[idx + 1].startswith(b"\\")
            content = r[1:]
            if r.startswith(b"-"):
                li = first_index + removed
                exp = content + (b"" if ends else b"\n")
                if lines[li] != exp:
                    raise ValueError(f"Mismatch at line {li}: {lines[li]!r} != {exp!r}")
                removed += 1
            elif r.startswith(b"+"):
                out.extend(content)
                if not ends:
                    out.extend(b"\n")
                added += 1
            else:
                raise ValueError(f"Unexpected record: {r!r}")
            idx += 2 if ends else 1
        if removed != old_count or added != new_count:
            raise ValueError(f"Hunk count mismatch: -{removed}/{old_count} +{added}/{new_count}")
        consumed = first_index + old_count
    for i in range(consumed, len(lines)):
        out.extend(lines[i])
    return bytes(out)


def main() -> int:
    repo = pathlib.Path(__file__).resolve().parent.parent
    patch_file = repo / "windows" / "engine" / "patches" / "qUINT_ssr.fx.patch"
    out_header = repo / "windows" / "engine" / "MSEffectPatchData.h"

    if len(sys.argv) >= 3:
        upstream_fx = pathlib.Path(sys.argv[1])
        mac_patch = pathlib.Path(sys.argv[2])
        patch_text = mac_patch.read_text(encoding="utf-8").replace("\r\n", "\n")
        old_layer = (
            "+uniform float SSR_RAY_LAYER <\n"
            "+\tui_type = \"drag\";\n"
            "+\tui_min = 0.0; ui_max = 1.0;\n"
            "+\tui_label = \"Ray Traced Layer\";\n"
            "+\tui_tooltip = \"How much of the runtime's ray traced reflection is used where the march found nothing.\\nZero leaves the screen-space march alone.\";\n"
            "+\tui_category = \"Ray Tracing\";\n"
            "+> = 0.0;"
        )
        new_layer = old_layer[:-4] + "1.0;"
        if old_layer not in patch_text:
            raise SystemExit("SSR_RAY_LAYER block not found in mac patch")
        patch_text = patch_text.replace(old_layer, new_layer, 1)
        patch_file.parent.mkdir(parents=True, exist_ok=True)
        patch_file.write_bytes(patch_text.encode("utf-8"))
    elif len(sys.argv) == 2:
        upstream_fx = pathlib.Path(sys.argv[1])
    else:
        print("Usage: gen_effect_patch_header.py <upstream_qUINT_ssr.fx> [mac_patch_source]")
        return 2

    src = upstream_fx.read_bytes()
    patch_bytes = patch_file.read_bytes()
    src_sha = hashlib.sha256(src).hexdigest()
    patched = apply_unified_patch(src, patch_bytes)
    patched_sha = hashlib.sha256(patched).hexdigest()

    hdr = [
        "// Generated from windows/engine/patches/qUINT_ssr.fx.patch.",
        "// In-memory effect patches applied at compile time; community .fx files on disk are never modified.",
        "#pragma once",
        '#include "MSEffectPatch.h"',
        "",
        "namespace {",
        "const unsigned char kPatchQuintSsr[] = {",
    ]
    for off in range(0, len(patch_bytes), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in patch_bytes[off : off + 16])
        hdr.append(f"   {chunk},")
    hdr += [
        "};",
        "",
        "const MSEffectPatchRecord kMSEffectPatchRecords[] = {",
        "   {",
        '      "qUINT_ssr.fx",',
        f'      "{src_sha}",',
        f'      "{patched_sha}",',
        "      kPatchQuintSsr,",
        "      sizeof(kPatchQuintSsr),",
        "   },",
        "};",
        "}  // namespace",
        "",
    ]
    out_header.write_text("\n".join(hdr), encoding="utf-8")
    print(f"upstream_sha: {src_sha}")
    print(f"patched_sha:  {patched_sha}")
    print(f"patch_bytes:  {len(patch_bytes)}, patched_fx_bytes: {len(patched)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

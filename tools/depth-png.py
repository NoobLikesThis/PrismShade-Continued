"""Turn a prismshade depth frame into a PNG.

Header: width, height, dxgi format (three uint32), then the rows.
  R32_TYPELESS / D32_FLOAT   float bits, reversed-Z (near is the large value)
  D24_UNORM_S8_UINT          24-bit depth in the low bits
Values are mapped through a log scale between their own 2nd and 98th percentile,
near bright, so the picture reads like a depth picture and not a wash.
"""
import binascii
import math
import struct
import sys
import zlib

FLOAT_FORMATS = {0x27, 0x28}          # R32_TYPELESS, D32_FLOAT
S8X24_FORMATS = {0x20, 0x21, 0x22, 0x23}


def chunk(tag, body):
    crc = binascii.crc32(tag + body) & 0xFFFFFFFF
    return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", crc)


def write_png(path, width, height, rows):
    raw = b"".join(b"\x00" + bytes(row) for row in rows)
    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    blob = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    with open(path, "wb") as handle:
        handle.write(blob)


def main(source, target):
    blob = open(source, "rb").read()
    width, height, fmt = struct.unpack("<III", blob[:12])
    stride = 8 if fmt in S8X24_FORMATS else 4
    body = blob[12:12 + width * height * stride]

    if fmt in FLOAT_FORMATS:
        depth = struct.unpack("<%df" % (width * height), body)
        depth = [v if v > 0 and v < 1e6 else 0.0 for v in depth]
    else:
        words = struct.unpack("<%dI" % (width * height), body)
        depth = [(v & 0xFFFFFF) / float(0xFFFFFF) for v in words]

    known = sorted(v for v in depth if v > 0)
    if not known:
        print("no depth values")
        return
    lo = known[int(len(known) * 0.02)]
    hi = known[int(len(known) * 0.98)]
    if fmt in FLOAT_FORMATS:
        lo, hi = math.log(lo), math.log(hi)
        project = lambda v: (math.log(v) - lo) / max(1e-12, hi - lo) if v > 0 else 0.0
    else:
        project = lambda v: (v - lo) / max(1e-12, hi - lo)

    rows = []
    for y in range(height):
        row = bytearray()
        for x in range(width):
            t = project(depth[y * width + x])
            t = 0.0 if t < 0 else 1.0 if t > 1 else t
            row.append(int(255 * (1.0 - t)))
        rows.append(row)
    write_png(target, width, height, rows)
    print("wrote %s %dx%d fmt=0x%x" % (target, width, height, fmt))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])

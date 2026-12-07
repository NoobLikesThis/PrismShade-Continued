# Offline analysis of the regions saved by mv_payload_locate.py.
# Finds MVFrame strings, then every RIP-relative reference to them in the saved
# executable/image regions, and disassembles around each hit.
# usage: python mv_payload_analyze.py <outdir> [needle]
import glob, os, re, struct, sys

import numpy as np
from capstone import Cs, CS_ARCH_X86, CS_MODE_64

out = sys.argv[1]
needle = (sys.argv[2] if len(sys.argv) > 2 else "MVFrameMap").encode()

md = Cs(CS_ARCH_X86, CS_MODE_64)


def va_of(fn):
    m = re.match(r"([0-9a-f]{12})_([0-9a-f]{8})_p([0-9a-f]{2})_t([0-9a-f]+)\.bin$", os.path.basename(fn))
    return int(m.group(1), 16), int(m.group(3), 16), int(m.group(4), 16)


regions = []
for fn in sorted(glob.glob(os.path.join(out, "*.bin"))):
    base, prot, typ = va_of(fn)
    data = open(fn, "rb").read()
    regions.append((base, prot, typ, data, fn))

targets = []
for base, prot, typ, data, fn in regions:
    for enc in (needle, needle.decode().encode("utf-16le")):
        start = 0
        while True:
            i = data.find(enc, start)
            if i < 0:
                break
            targets.append((base + i, fn))
            start = i + 1

print("regions=%d  targets=%d" % (len(regions), len(targets)))
for va, fn in targets:
    print("  needle @ %#x in %s" % (va, os.path.basename(fn)))

if not targets:
    sys.exit(0)

EXEC = 0x10 | 0x20 | 0x40 | 0x80
hits = 0
for base, prot, typ, data, fn in regions:
    if not (prot & EXEC or typ == 0x1000000):
        continue
    if len(data) < 8:
        continue
    arr = np.frombuffer(data[:len(data) // 4 * 4], dtype="<u4").astype(np.int64)
    pos = np.arange(arr.size, dtype=np.int64) * 4
    for tva, _ in targets:
        # RIP-relative: disp32 at i, next instruction at i+4 (approximation for lea/mov)
        dest = base + pos + 4 + np.where(arr >= 0x80000000, arr - (1 << 32), arr)
        idx = np.where(np.abs(dest - tva) < 0x40)[0]
        for i in idx[:6]:
            off = int(pos[i])
            lo = max(0, off - 32)
            code = data[lo:off + 12]
            print("\nREF  %#x  (disp at +%#x)  -> %#x   in %s" % (base + off, off, tva, os.path.basename(fn)))
            for ins in md.disasm(code, base + lo):
                mark = "  <<<" if ins.address == base + off else ""
                print("    %#x  %-8s %s%s" % (ins.address, ins.mnemonic, ins.op_str, mark))
            hits += 1
print("\nrefs=%d" % hits)

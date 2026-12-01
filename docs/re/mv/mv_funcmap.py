# Where did IDA put its functions in the reassembled MV loader image?
# headless: idat -A -S"tools/re/mv_funcmap.py <out>" <db.i64>
import idc, idautils, ida_funcs, ida_segment, sys

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "mv_funcmap.txt"
f = open(out, "w", encoding="utf-8", errors="replace")

f.write("segments:\n")
for s in idautils.Segments():
    f.write("  %-12s %#x..%#x perms=%#x type=%d\n" % (idc.get_segm_name(s), s, idc.get_segm_end(s),
                                                     idc.get_segm_attr(s, idc.SEGATTR_PERM),
                                                     idc.get_segm_attr(s, idc.SEGATTR_TYPE)))

buckets = {}
total = 0
for fn in idautils.Functions():
    b = fn >> 16
    buckets[b] = buckets.get(b, 0) + 1
    total += 1
f.write("\nfunctions total=%d\n" % total)
f.write("functions per 64KB page (top 40):\n")
for b, n in sorted(buckets.items(), key=lambda kv: -kv[1])[:40]:
    f.write("  %#x  %d\n" % (b << 16, n))

# sample functions inside the region holding the loader strings
f.write("\nsample functions in 0x140080000..0x1400b0000:\n")
n = 0
for fn in idautils.Functions(0x140080000, 0x1400b0000):
    f.write("  %s @ %#x\n" % (idc.get_func_name(fn), fn))
    n += 1
    if n > 25:
        break
f.write("  (%d shown)\n" % n)

f.close()
sys.stdout.write("funcmap done\n")
idc.qexit(0)

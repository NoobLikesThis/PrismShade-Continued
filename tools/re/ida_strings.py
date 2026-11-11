# Dump every string IDA found, with its address, plus the segment map.
import idc, idautils, ida_segment, ida_nalt, sys
out = idc.ARGV[1] if len(idc.ARGV) > 1 else "strings.txt"
f = open(out, "w", encoding="utf-8", errors="replace")
f.write("# imagebase %#x\n" % ida_nalt.get_imagebase())
n = 0
for s in idautils.Strings():
    t = str(s).replace("\n", " ")
    f.write("%08x %s\n" % (s.ea, t[:400]))
    n += 1
f.write("# total %d\n" % n)
f.close()
sys.stdout.write("strings done: %d\n" % n)
idc.qexit(0)

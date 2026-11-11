# Deep dump of an opened IDA database: entries, imports, all named functions,
# every string of interest, and decompiled bodies of the interesting functions.
import re, sys
import idc, idautils, ida_bytes, ida_segment, ida_funcs, ida_hexrays, ida_nalt

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "deep.txt"
KEY = re.compile(r"(?i)(inject|attach|process|thread|alloc|protect|mapping|section|shared|depth|present|swap|d3d|dxgi|imgui|hook|overlay|roblox|window|driver|ioctl|device|pipe|socket|connect|http|load|resolve|getproc|manual|module|scandata|esp|aim|silent)")
f = open(out, "w", encoding="utf-8", errors="replace")
def w(*a): f.write(" ".join(str(x) for x in a) + "\n")

import ida_nalt
w("# imagebase", hex(ida_nalt.get_imagebase()))
for i in range(ida_segment.get_segm_qty()):
    s = ida_segment.getnseg(i)
    if s:
        w("seg %-12s %08x-%08x perm=%s" % (ida_segment.get_segm_name(s), s.start_ea, s.end_ea,
          ("R" if s.perm&4 else "-")+("W" if s.perm&2 else "-")+("X" if s.perm&1 else "-")))
w("\n## entries")
for idx, ordinal, ea, name in idautils.Entries():
    w("  %-28s %08x" % (name, ea))

w("\n## imports")
for i in range(ida_segment.get_segm_qty()):
    s = ida_segment.getnseg(i)
    if s and ida_segment.get_segm_class(s) == "XTRN":
        for ea, name in idautils.Names():
            if s.start_ea <= ea < s.end_ea:
                w("  %08x %s" % (ea, name))

funcs = list(idautils.Functions())
w("\n## functions: %d" % len(funcs))

w("\n## named functions of interest")
cands = []
for ea in funcs:
    name = idc.get_func_name(ea)
    if KEY.search(name):
        fn = ida_funcs.get_func(ea)
        w("  %08x %-46s size=%d" % (ea, name, fn.size() if fn else 0))
        if KEY.search(name):
            cands.append((ea, name))

w("\n## strings of interest")
n = 0
for s in idautils.Strings():
    t = str(s)
    if KEY.search(t) and len(t) < 200:
        w("  %08x %s" % (s.ea, t[:160]))
        n += 1
        if n > 1500: w("  ... truncated"); break

if ida_hexrays.init_hexrays_plugin():
    g = open(out + ".c", "w", encoding="utf-8", errors="replace")
    for ea, name in cands[:40]:
        try:
            g.write("// ===== %s @ %#x =====\n%s\n\n" % (name, ea, ida_hexrays.decompile(ea)))
        except Exception as e:
            g.write("// %s @ %#x: %s\n" % (name, ea, e))
    g.close()
f.close()
sys.stdout.write("deep dump done\n")
idc.qexit(0)

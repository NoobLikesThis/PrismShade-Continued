# Decompile the function that references each string address listed in a file.
import sys, idc, idautils, ida_funcs, ida_hexrays, ida_nalt

lst = idc.ARGV[1]
out = idc.ARGV[2]
f = open(out, "w", encoding="utf-8", errors="replace")
ida_hexrays.init_hexrays_plugin()
seen = set()
for line in open(lst, encoding="utf-8"):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    ea = int(line, 16)
    f.write("// ===== refs to %#x: %s\n" % (ea, idc.get_strlit_contents(ea, -1, 0) or b""))
    for xref in idautils.XrefsTo(ea, 0):
        fn = ida_funcs.get_func(xref.frm)
        if not fn or fn.start_ea in seen:
            f.write("//   xref at %#x (no func / already dumped)\n" % xref.frm)
            continue
        seen.add(fn.start_ea)
        f.write("// ---- func %s @ %#x (xref %#x)\n" % (idc.get_func_name(fn.start_ea), fn.start_ea, xref.frm))
        try:
            f.write(str(ida_hexrays.decompile(fn.start_ea)) + "\n\n")
        except Exception as e:
            f.write("// decompile failed: %s\n\n" % e)
f.close()
sys.stdout.write("refs dumped\n")
idc.qexit(0)

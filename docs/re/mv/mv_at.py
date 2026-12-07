# Decompile the function containing each address in a list file (one hex per line).
# headless: idat -A -S"tools/re/mv_at.py <list.txt> <out.c>" <db.i64>
import idc, ida_funcs, ida_bytes, ida_hexrays, sys

lst = idc.ARGV[1]
out = idc.ARGV[2]
ida_hexrays.init_hexrays_plugin()
f = open(out, "w", encoding="utf-8", errors="replace")
seen = set()
for line in open(lst, encoding="utf-8"):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    ea = int(line, 16)
    fn = ida_funcs.get_func(ea)
    f.write("\n// ==== query %#x\n" % ea)
    if not fn:
        # the packed sections are not auto-analysed: force a function at the address
        for back in range(0, 0x40):
            cand = ea - back
            if not ida_bytes.is_unknown(cand) or back == 0x3F:
                break
        ida_funcs.add_func(ea)
        fn = ida_funcs.get_func(ea)
    if not fn:
        f.write("// could not create a function here; raw disassembly:\n")
        cur = max(0, ea - 0x40)
        for _ in range(40):
            f.write("   %#x  %s\n" % (cur, idc.generate_disasm_line(cur, 0) or "<undef>"))
            nxt = idc.next_head(cur, cur + 0x200)
            if nxt == idc.BADADDR or nxt <= cur:
                break
            cur = nxt
        continue
    f.write("// function %s @ %#x (query offset +%#x)\n"
            % (idc.get_func_name(fn.start_ea), fn.start_ea, ea - fn.start_ea))
    if fn.start_ea in seen:
        f.write("// already dumped\n")
        continue
    seen.add(fn.start_ea)
    try:
        f.write(str(ida_hexrays.decompile(fn.start_ea)) + "\n")
    except Exception as exc:
        f.write("// decompile failed: %s\n" % exc)
f.close()
sys.stdout.write("mv_at done (%d funcs)\n" % len(seen))
idc.qexit(0)

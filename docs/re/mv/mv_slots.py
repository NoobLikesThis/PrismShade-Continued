# Collect every decoded `call qword ptr [slot]` in the MV loader database.
# headless: idat -A -S"tools/re/mv_slots.py <out.txt>" <db.i64>
import idc, idautils, ida_funcs, ida_ua, sys

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "mv_slots.txt"
f = open(out, "w", encoding="utf-8", errors="replace")
n = 0
for fn in idautils.Functions():
    end = idc.get_func_attr(fn, idc.FUNCATTR_END)
    ea = fn
    while ea != idc.BADADDR and ea < end:
        line = idc.generate_disasm_line(ea, 0) or ""
        if line.startswith("call"):
            ins = ida_ua.insn_t()
            if ida_ua.decode_insn(ins, ea) > 0 and ins.ops[0].type == ida_ua.o_mem:
                f.write("%#x\t%#x\t%s\t%s\n" % (ins.ops[0].addr, ea, idc.get_func_name(fn), line))
                n += 1
        nxt = idc.next_head(ea, end)
        if nxt == idc.BADADDR or nxt <= ea:
            break
        ea = nxt
f.close()
sys.stdout.write("slots collected=%d\n" % n)
idc.qexit(0)

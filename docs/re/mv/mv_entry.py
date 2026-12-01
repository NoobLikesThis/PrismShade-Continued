# Show the disassembly at the loader's PE entry and at the first functions of the
# big code section, to tell real code from protector bytecode.
# headless: idat -A -S"tools/re/mv_entry.py <out>" <db.i64>
import idc, idautils, ida_funcs, sys

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "mv_entry.txt"
f = open(out, "w", encoding="utf-8", errors="replace")

def dump(ea, n=24, tag=""):
    f.write("\n-- %s @ %#x\n" % (tag, ea))
    cur = ea
    for _ in range(n):
        line = idc.generate_disasm_line(cur, 0) or "<undef>"
        fn = ida_funcs.get_func(cur)
        f.write("  %#x  %-46s %s\n" % (cur, line, idc.get_func_name(fn.start_ea) if fn else ""))
        nxt = idc.next_head(cur, cur + 0x200)
        if nxt == idc.BADADDR or nxt <= cur:
            break
        cur = nxt

dump(0x242f1d2, 30, "PE entry")

cnt = 0
for fn in idautils.Functions(0x141009000, 0x14288d000):
    dump(fn, 12, "code-section func")
    cnt += 1
    if cnt >= 3:
        break

f.write("\ncode bytes at 0x141009000:\n")
f.write(idc.get_bytes(0x141009000, 32).hex() + "\n")
f.write("entry bytes at 0x242f1d2:\n")
f.write(idc.get_bytes(0x242f1d2, 32).hex() + "\n")

f.close()
sys.stdout.write("entry done\n")
idc.qexit(0)

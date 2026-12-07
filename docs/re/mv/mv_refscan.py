# Find code that references MV's loader strings when IDA has no xrefs for them:
# walk every function's instructions and match operand values (o_mem/o_imm) against
# the string addresses found in the dumped image, then decompile the referrers.
# headless: idat -A -S"tools/re/mv_refscan.py <out> <image.bin>" <db.i64>
import idc, idautils, ida_funcs, ida_hexrays, ida_ua, ida_bytes, sys

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "mv_refs.txt"
binpath = idc.ARGV[2] if len(idc.ARGV) > 2 else "refs/dump-mv4/mv_loader.bin"
base = 0x140000000
data = open(binpath, "rb").read()

targets = [
    "hook into Roblox", "couldn't hook", "found Roblox's renderer",
    "attached to Roblox", "MVFrameMap-", "RobloxPlayerBeta",
    "No DLL shared block", "OpenProcess", "NtCreateThreadEx",
    "LoadLibrary", "GetProcAddress", "VirtualAlloc", "CreateRemoteThread",
    "QueueUserAPC", "SetThreadContext", "WriteProcessMemory", "ReShade",
]

wanted = {}
for pat in targets:
    for enc in ("utf-16le", "latin1"):
        needle = pat.encode(enc)
        off = 0
        while True:
            off = data.find(needle, off)
            if off < 0:
                break
            wanted.setdefault(base + off, []).append((pat, enc))
            off += 1

f = open(out, "w", encoding="utf-8", errors="replace")
f.write("// hexrays=%s  strings=%d  funcs=%d\n" % (ida_hexrays.init_hexrays_plugin(), len(wanted), ida_funcs.get_func_qty()))
hello = ", ".join("%#x" % a for a in sorted(wanted)[:12])
f.write("// first strings: %s\n" % hello)

hits = {}
for i, fn_ea in enumerate(idautils.Functions()):
    end = idc.get_func_attr(fn_ea, idc.FUNCATTR_END)
    ea = fn_ea
    guard = 0
    while ea != idc.BADADDR and ea < end and guard < 20000:
        guard += 1
        ins = ida_ua.insn_t()
        if ida_ua.decode_insn(ins, ea) > 0:
            for op in ins.ops:
                if op.type in (ida_ua.o_mem, ida_ua.o_imm, ida_ua.o_near, ida_ua.o_far,
                               ida_ua.o_displ, ida_ua.o_phrase):
                    v = op.addr if op.type in (ida_ua.o_mem, ida_ua.o_displ, ida_ua.o_phrase) else op.value
                    for cand in (v, v + base, v + 0x10000000, v + 0x400000):
                        if cand in wanted:
                            hits.setdefault(fn_ea, []).append((ea, cand))
                            break
        nxt = idc.next_head(ea, end)
        if nxt == idc.BADADDR or nxt <= ea:
            break
        ea = nxt

f.write("\n===== REFERRING FUNCTIONS: %d =====\n" % len(hits))
for fn_ea, refs in sorted(hits.items()):
    f.write("\n%s @ %#x\n" % (idc.get_func_name(fn_ea), fn_ea))
    for site, v in refs[:12]:
        f.write("   %#x -> %#x %r\n" % (site, v, wanted[v][0]))
        f.write("      %s\n" % (idc.generate_disasm_line(site, 0) or ""))

f.write("\n===== DECOMPILED REFERRERS =====\n")
for fn_ea in list(hits)[:10]:
    f.write("\n// ---- %s @ %#x\n" % (idc.get_func_name(fn_ea), fn_ea))
    try:
        f.write(str(ida_hexrays.decompile(fn_ea)) + "\n")
    except Exception as e:
        f.write("// decompile failed: %s\n" % e)

f.close()
sys.stdout.write("refscan done hits=%d\n" % len(hits))
idc.qexit(0)

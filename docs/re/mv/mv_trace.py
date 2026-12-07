# Trace MV's loader: import table, string xrefs, callees, decompilation.
# headless: idat -A -S"tools/re/mv_trace.py <out> <image.bin>" <db.i64>
import idc, idautils, ida_funcs, ida_hexrays, ida_nalt, ida_name, ida_bytes, sys

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "mv_trace.txt"
binpath = idc.ARGV[2] if len(idc.ARGV) > 2 else "refs/dump-mv4/mv_loader.bin"
base = 0x140000000
data = open(binpath, "rb").read()

f = open(out, "w", encoding="utf-8", errors="replace")
f.write("// hexrays=%s  image=%s bytes=%d\n" % (ida_hexrays.init_hexrays_plugin(), binpath, len(data)))
f.write("// functions in database: %d\n" % ida_funcs.get_func_qty())

f.write("\n===== IMPORT TABLE =====\n")
qty = ida_nalt.get_import_module_qty()
f.write("modules: %d\n" % qty)
for i in range(qty):
    mod = ida_nalt.get_import_module_name(i)
    f.write("\n[%s]\n" % mod)
    def cb(ea, name, ordinal):
        f.write("  %#x  %s\n" % (ea, name or ("#%d" % ordinal)))
        return True
    ida_nalt.enum_import_names(i, cb)

def callee_name(ea):
    n = idc.get_func_name(ea)
    if n:
        return n
    n = ida_name.get_ea_name(ea)
    return n or ("sub_%X" % ea)

def callees(fn_ea):
    seen = {}
    end = idc.get_func_attr(fn_ea, idc.FUNCATTR_END)
    ea = fn_ea
    while ea != idc.BADADDR and ea < end:
        line = idc.generate_disasm_line(ea, 0) or ""
        if line.startswith("call"):
            t = idc.get_operand_value(ea, 0)
            if t:
                nm = callee_name(t)
                seen[nm] = seen.get(nm, 0) + 1
        nxt = idc.next_head(ea, end)
        if nxt == idc.BADADDR or nxt <= ea:
            break
        ea = nxt
    return seen

targets = [
    "hook into Roblox",
    "couldn't hook",
    "found Roblox's renderer",
    "attached to Roblox",
    "MVFrameMap-",
    "RobloxPlayerBeta",
    "No DLL shared block",
    "DLL shared block",
    "OpenProcess",
    "NtCreateThreadEx",
]

seed_fns = []
f.write("\n===== STRINGS AND THEIR FUNCTIONS =====\n")
for pat in targets:
    f.write("\n--- %r\n" % pat)
    found = []
    for enc in ("utf-16le", "latin1"):
        needle = pat.encode(enc)
        off = 0
        while len(found) < 6:
            off = data.find(needle, off)
            if off < 0:
                break
            ea = base + off
            found.append((ea, enc))
            off += 1
    for ea, enc in found:
        f.write("  str @ %#x (%s)\n" % (ea, enc))
        try:
            ida_bytes.create_strlit(ea, ea + 2 * len(pat) + 2, 1)
        except Exception:
            pass
        refs = list(idautils.XrefsTo(ea, 0))
        if not refs:
            f.write("    no xrefs (data only)\n")
        for xr in refs:
            fn = ida_funcs.get_func(xr.frm)
            if not fn:
                f.write("    xref %#x (no func)\n" % xr.frm)
                continue
            f.write("    xref %#x in %s @ %#x\n" % (xr.frm, idc.get_func_name(fn.start_ea), fn.start_ea))
            if fn.start_ea not in seed_fns:
                seed_fns.append(fn.start_ea)

f.write("\n===== CALLEES OF SEED FUNCTIONS =====\n")
for fn in seed_fns:
    c = callees(fn)
    f.write("\n%s @ %#x  (%d calls, %d distinct)\n" % (idc.get_func_name(fn), fn, sum(c.values()), len(c)))
    for nm, n in sorted(c.items(), key=lambda kv: -kv[1]):
        f.write("   %-44s x%d\n" % (nm, n))

f.write("\n===== DECOMPILED SEEDS =====\n")
for fn in seed_fns[:12]:
    f.write("\n// ---- %s @ %#x\n" % (idc.get_func_name(fn), fn))
    try:
        f.write(str(ida_hexrays.decompile(fn)) + "\n")
    except Exception as e:
        f.write("// decompile failed: %s\n" % e)

f.close()
sys.stdout.write("mv_trace done seeds=%d\n" % len(seed_fns))
idc.qexit(0)

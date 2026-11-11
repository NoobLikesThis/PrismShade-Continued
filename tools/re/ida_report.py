# Headless IDA report + export decompilation.
# Usage: idat.exe -A -L<log> -S"ida_report.py <out.txt>" <input>
import re, sys
import idc, idautils, ida_bytes, ida_segment, ida_nalt, ida_funcs

KEY = re.compile(r"(?i)(d3d|dxgi|depth|inject|attach|execute|manual_?map|createthread|thread|present|shared|hook|swap|overlay|roblox|guard|shell|virtualalloc|virtualprotect|writeprocess|openprocess|mapping|section|coremodule|datamodel|luau|lua|script|http|socket|connect|resolve|loadlib|getproc)")

out_path = idc.ARGV[1] if len(idc.ARGV) > 1 else "ida-report.txt"
f = open(out_path, "w", encoding="utf-8", errors="replace")

def w(*a):
    f.write(" ".join(str(x) for x in a) + "\n")

w("# input:", ida_nalt.get_input_file_path())
w("# imagebase:", hex(ida_nalt.get_imagebase()))

w("\n## segments")
for i in range(ida_segment.get_segm_qty()):
    s = ida_segment.getnseg(i)
    if not s:
        continue
    w("  %-10s %08x-%08x perm=%s class=%s" % (
        ida_segment.get_segm_name(s), s.start_ea, s.end_ea,
        ("R" if s.perm & 4 else "-") + ("W" if s.perm & 2 else "-") + ("X" if s.perm & 1 else "-"),
        ida_segment.get_segm_class(s)))

w("\n## entries")
for idx, ordinal, ea, name in idautils.Entries():
    w("  %-24s %08x" % (name, ea))

w("\n## functions: %d" % len(list(idautils.Functions())))

w("\n## interesting names")
n = 0
for ea, name in idautils.Names():
    if not KEY.search(name):
        continue
    fn = ida_funcs.get_func(ea)
    kind = "func" if fn else "data"
    w("  %-4s %08x %-58s%s" % (kind, ea, name[:58], (" size=%d" % fn.size()) if fn else ""))
    n += 1
    if n > 2500:
        w("  ... truncated")
        break

w("\n## keyword strings")
shown = 0
try:
    for s in idautils.Strings():
        text = str(s)
        if KEY.search(text) and len(text) < 260:
            w("  %08x %s" % (s.ea, text[:200]))
            shown += 1
            if shown > 2000:
                w("  ... truncated")
                break
except Exception as e:
    w("  strings error:", e)

f.close()

try:
    import ida_hexrays
    ok = ida_hexrays.init_hexrays_plugin()
    g = open(out_path + ".c", "w", encoding="utf-8", errors="replace")
    g.write("// hexrays=%s\n" % ok)
    for name in ("Attach", "Execute", "GetClients", "Initialize", "SetSetting", "Version", "DllEntryPoint"):
        ea = idc.get_name_ea_simple(name)
        g.write("// lookup %s -> %#x\n" % (name, ea))
        if ea == idc.BADADDR:
            continue
        try:
            g.write("// ===== %s @ %#x =====\n" % (name, ea))
            g.write(str(ida_hexrays.decompile(ea)) + "\n\n")
        except Exception as e:
            g.write("// %s: decompile failed: %s\n" % (name, e))
    g.close()
except Exception as e:
    open(out_path + ".c", "w", encoding="utf-8").write("// no hexrays: %s\n" % e)

sys.stdout.write("ida_report done\n")
idc.qexit(0)

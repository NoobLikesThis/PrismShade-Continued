# Decompile exported entry points, following a leading jmp when the export is a thunk.
import idc, idautils, ida_funcs, ida_bytes, ida_ua, ida_hexrays, sys

out = idc.ARGV[1] if len(idc.ARGV) > 1 else "exports.c"
f = open(out, "w", encoding="utf-8", errors="replace")
f.write("// hexrays=%s\n" % ida_hexrays.init_hexrays_plugin())

def resolve(ea, depth=0):
    """Follow an unconditional jmp chain to the real body."""
    while depth < 6:
        fn = ida_funcs.get_func(ea)
        if not fn:
            return ea
        ins = ida_ua.insn_t()
        if ida_ua.decode_insn(ins, fn.start_ea) == 0:
            return fn.start_ea
        # near jmp opcode E9 with a 32-bit displacement
        b = ida_bytes.get_bytes(fn.start_ea, 5)
        if b and b[0] == 0xE9:
            target = fn.start_ea + 5 + int.from_bytes(b[1:5], "little", signed=True)
            ea = target
            depth += 1
            continue
        return fn.start_ea
    return ea

names = ["Attach", "Execute", "GetClients", "Initialize", "SetSetting", "Version"]
for name in names:
    ea = idc.get_name_ea_simple(name)
    f.write("// %s export %#x\n" % (name, ea))
    if ea == idc.BADADDR:
        continue
    target = resolve(ea)
    f.write("// %s body %#x\n// ===== %s =====\n" % (name, target, name))
    try:
        f.write(str(ida_hexrays.decompile(target)) + "\n\n")
    except Exception as e:
        f.write("// decompile failed: %s\n\n" % e)

f.close()
sys.stdout.write("exports written\n")
idc.qexit(0)

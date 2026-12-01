# Find what MV's payload writes into the d3d11 vtable slot.
# usage: python mv_find_slot_write.py refs/mvpayload/image.bin
import sys

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86 import X86_OP_MEM

BASE = 0x7FFAAF400000

path = sys.argv[1]
data = open(path, "rb").read()
md = Cs(CS_ARCH_X86, CS_MODE_64)
md.detail = True

# 1. every instruction whose memory operand is [reg + 0x108] or [reg + 0x100..0x110]
print("== writes/reads at +0x100..0x118 ==")
for insn in md.disasm(data, BASE):
    for op in insn.operands:
        if op.type != X86_OP_MEM:
            continue
        disp = op.mem.disp
        if 0x100 <= disp <= 0x118:
            print("%#x  %-24s %s %s" % (insn.address, insn.bytes.hex(), insn.mnemonic, insn.op_str))
            break

print()
print("== install window 0x3b40..0x3d20 ==")
start = 0x3B40
for insn in md.disasm(data[start:start + 0x1E0], BASE + start):
    print("%#x  %-24s %s %s" % (insn.address, insn.bytes.hex(), insn.mnemonic, insn.op_str))

print()
print("== detour head 0x38d0..0x3980 ==")
start = 0x38D0
for insn in md.disasm(data[start:start + 0xB0], BASE + start):
    print("%#x  %-24s %s %s" % (insn.address, insn.bytes.hex(), insn.mnemonic, insn.op_str))

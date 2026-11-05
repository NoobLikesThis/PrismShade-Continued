"""Execute packaged MinGW wrappers against Clang's MSVC-ABI vector returns.

Requires Clang, MinGW binutils and the Python unicorn package. This exercises
Windows x64 machine code without claiming Windows capture or GPU validation.
"""

import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_64, UC_HOOK_MEM_INVALID, UC_MEM_WRITE_UNMAPPED
from unicorn.x86_const import UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX
from unicorn.x86_const import UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_RSP
from unicorn.x86_const import UC_X86_REG_RIP, UC_X86_REG_XMM1
from unicorn.x86_const import UC_X86_REG_XMM3


ROOT = Path(__file__).resolve().parent.parent
STACK = 0x20000000
STOP = 0x21000000
TEXT = 0x22000000


def symbols(path, nm):
   output = subprocess.check_output([nm, "-C", str(path)], text=True)
   return [(int(address, 16), kind, name) for address, kind, name in
      re.findall(r"^([0-9a-f]+) ([A-Za-z]) (.+)$", output, re.MULTILINE)]


def load_image(machine, path):
   data = path.read_bytes()
   pe = struct.unpack_from("<I", data, 0x3c)[0]
   if data[pe:pe + 4] != b"PE\0\0":
      raise ValueError("Expected a PE image")
   architecture, count = struct.unpack_from("<HH", data, pe + 4)
   optional_size = struct.unpack_from("<H", data, pe + 20)[0]
   optional = pe + 24
   if architecture != 0x8664 or struct.unpack_from("<H", data, optional)[0] != 0x20b:
      raise ValueError("Expected an AMD64 PE32+ image")
   base = struct.unpack_from("<Q", data, optional + 24)[0]
   size, headers = struct.unpack_from("<II", data, optional + 56)
   machine.mem_map(base, (size + 4095) & ~4095)
   machine.mem_write(base, data[:headers])
   for index in range(count):
      section = optional + optional_size + 40 * index
      rva, raw_size, raw_offset = struct.unpack_from("<III", data, section + 12)
      if raw_size:
         machine.mem_write(base + rva, data[raw_offset:raw_offset + raw_size])


def main():
   parser = argparse.ArgumentParser(description=__doc__)
   parser.add_argument("--addon", type=Path, required=True)
   parser.add_argument("--clang", default="clang++")
   parser.add_argument("--nm", default="x86_64-w64-mingw32-nm")
   parser.add_argument("--ld", default="x86_64-w64-mingw32-ld")
   args = parser.parse_args()
   header = (ROOT / "third_party/imgui-docking/imgui.h").read_text()
   # Compile the pinned type itself, including its constructors. No Windows SDK
   # or C++ runtime is needed for these three foreign implementation fixtures.
   vector = re.search(r"struct ImVec2\n\{.*?\n\};", header, re.DOTALL).group()
   fixture = "typedef unsigned long long size_t;\n#define IM_ASSERT(x) ((void)0)\n" + vector + r'''
extern "C" ImVec2 foreign_position() { return ImVec2(1920, 1080); }
extern "C" ImVec2 foreign_text(const char *begin, const char *end, bool hidden, float wrap) {
   if (begin[0] != 'h' || end[0] != 'e' || !hidden || wrap != 123.5f) return ImVec2(-1, -1);
   return ImVec2(35, wrap);
}
extern "C" ImVec2 foreign_drag(int button, float threshold) {
   if (button != 2 || threshold != 7.5f) return ImVec2(-1, -1);
   return ImVec2(-9, 11);
}
'''
   with tempfile.TemporaryDirectory(prefix="prismshade-machine-abi-") as temporary:
      folder = Path(temporary)
      source, obj, image = folder / "foreign.cpp", folder / "foreign.obj", folder / "foreign.exe"
      source.write_text(fixture)
      subprocess.run([args.clang, "--target=x86_64-pc-windows-msvc", "-O2", "-std=c++17", "-Wno-return-type-c-linkage",
         "-fno-stack-protector", "-c", str(source), "-o", str(obj)], check=True)
      subprocess.run([args.ld, "--image-base=0x180000000", "-e", "foreign_position",
         str(obj), "-o", str(image)], check=True)
      foreign = {name: address for address, kind, name in symbols(image, args.nm) if kind == "T"}
      entries = symbols(args.addon, args.nm)
      source_tables = [address for address, kind, name in entries
         if kind == "D" and "ForeignStructReturn<imgui_function_table_" in name and name.endswith("::source_")]
      if len(source_tables) != 1:
         raise ValueError("Packaged add-on must contain exactly one foreign source table")
      wrappers = {}
      for address, kind, name in entries:
         match = re.search(r"::Wrapper<&imgui_function_table_\d+::(\w+),", name)
         if kind == "T" and match:
            wrappers[match[1]] = address
      table = (ROOT / "third_party/reshade-api/reshade_overlay.hpp").read_text().split("using imgui_function_table =", 1)[0]
      members = re.findall(r"^\s*[\w:*&<> ]+\(\*(\w+)\)", table, re.MULTILINE)
      required = set(re.findall(r"ImVec2\s*\(\*(\w+)\)", table))
      if set(wrappers) != required or len(required) != 14:
         raise ValueError("Packaged wrappers do not cover the pinned function table")
      machine = Uc(UC_ARCH_X86, UC_MODE_64)
      load_image(machine, args.addon)
      load_image(machine, image)
      machine.mem_map(STACK, 0x10000)
      machine.mem_map(STOP, 4096)
      machine.mem_map(TEXT, 4096)
      machine.mem_write(TEXT, b"hello\0end\0")

      def execute(address):
         stack = STACK + 0x8008
         machine.mem_write(stack, struct.pack("<Q", STOP))
         machine.reg_write(UC_X86_REG_RSP, stack)
         machine.reg_write(UC_X86_REG_RCX, TEXT)
         machine.reg_write(UC_X86_REG_RDX, TEXT + 6)
         machine.reg_write(UC_X86_REG_R8, 1)
         machine.reg_write(UC_X86_REG_R9, struct.unpack("<I", struct.pack("<f", 123.5))[0])
         # CalcTextSize's fourth local argument occupies XMM3, not R9.
         machine.reg_write(UC_X86_REG_XMM3, struct.unpack("<I", struct.pack("<f", 123.5))[0])
         machine.reg_write(UC_X86_REG_XMM1, struct.unpack("<I", struct.pack("<f", 7.5))[0])
         if address == wrappers["GetMouseDragDelta"]:
            machine.reg_write(UC_X86_REG_RCX, 2)
         machine.emu_start(address, STOP, timeout=1000000, count=10000)
         if machine.reg_read(UC_X86_REG_RIP) != STOP:
            raise RuntimeError("Machine-code test timed out before returning")
         return struct.unpack("<ff", struct.pack("<Q", machine.reg_read(UC_X86_REG_RAX)))

      # The original unadapted call demonstrably writes through an invalid
      # first argument; detecting this negative control guards the test itself.
      machine.reg_write(UC_X86_REG_RCX, 8)
      machine.reg_write(UC_X86_REG_RSP, STACK + 0x8008)
      faults = []
      def record_fault(_machine, access, address, size, _value, _data):
         faults.append((access, address, size))
         return False
      hook = machine.hook_add(UC_HOOK_MEM_INVALID, record_fault)
      try:
         machine.emu_start(foreign["foreign_position"], STOP, timeout=1000000, count=10000)
      except UcError:
         pass
      else:
         raise RuntimeError("Unadapted foreign return unexpectedly succeeded")
      machine.hook_del(hook)
      if not faults or faults[0][:2] != (UC_MEM_WRITE_UNMAPPED, 8):
         raise RuntimeError(f"Unadapted call did not reproduce the write at 0x8: {faults}")
      for name, address in wrappers.items():
         callee = "foreign_text" if name == "CalcTextSize" else "foreign_drag" if name == "GetMouseDragDelta" else "foreign_position"
         machine.mem_write(source_tables[0] + members.index(name) * 8, struct.pack("<Q", foreign[callee]))
         expected = (35, 123.5) if callee == "foreign_text" else (-9, 11) if callee == "foreign_drag" else (1920, 1080)
         for _ in range(100):
            actual = execute(address)
            if actual != expected:
               raise RuntimeError(f"{name} returned {actual}, expected {expected}")
      print("PASS: unadapted call faults; all 14 packaged Windows x64 wrappers pass 100 MSVC-ABI calls each")


if __name__ == "__main__":
   main()

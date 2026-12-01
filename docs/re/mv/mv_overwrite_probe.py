# Is MV's payload really written over a d3d9.dll image view?
# usage: python mv_overwrite_probe.py <pid> <d3d9 path>
import ctypes
import ctypes.wintypes as wt
import struct
import sys

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_VM_READ = 0x0010


class MEMORY_BASIC_INFORMATION64(ctypes.Structure):
    _fields_ = [
        ("BaseAddress", ctypes.c_ulonglong),
        ("AllocationBase", ctypes.c_ulonglong),
        ("AllocationProtect", wt.DWORD),
        ("__alignment1", wt.DWORD),
        ("RegionSize", ctypes.c_ulonglong),
        ("State", wt.DWORD),
        ("Protect", wt.DWORD),
        ("Type", wt.DWORD),
        ("__alignment2", wt.DWORD),
    ]


pid = int(sys.argv[1])
d3d9 = sys.argv[2]
h = k32.OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, pid)
if not h:
    raise SystemExit("OpenProcess failed %d" % ctypes.get_last_error())


def query(addr):
    mbi = MEMORY_BASIC_INFORMATION64()
    if not k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)):
        return None
    return mbi


def read(addr, size):
    buf = ctypes.create_string_buffer(size)
    got = ctypes.c_size_t()
    if not k32.ReadProcessMemory(h, ctypes.c_void_p(addr), buf, size, ctypes.byref(got)):
        return None
    return buf.raw[:got.value]


base = 0x7FFAAF400000
for label, addr in (("header", base), ("text", 0x7FFAAF40E000)):
    mbi = query(addr)
    print("%s 0x%x type=0x%x prot=0x%x allocbase=0x%x" %
          (label, addr, mbi.Type if mbi else 0, mbi.Protect if mbi else 0,
           mbi.AllocationBase if mbi else 0))

# real d3d9 on disk, first 64 bytes of .text (RVA 0x1000 is the first section)
disk = open(d3d9, "rb").read()
e = struct.unpack_from("<I", disk, 0x3C)[0]
nsec = struct.unpack_from("<H", disk, e + 6)[0]
opt = e + 24
first_raw = struct.unpack_from("<I", disk, opt + 96 + 20)[0]
first_rva = struct.unpack_from("<I", disk, opt + 96 + 12)[0]
print("d3d9 first section rva=0x%x raw=0x%x size=%d" % (first_rva, first_raw, len(disk)))

for label, addr in (("header", base), ("text", 0x7FFAAF40E000)):
    mem = read(addr, 48)
    if mem is None:
        print("%s unreadable" % label)
        continue
    off = first_raw if label == "text" else 0
    diskb = disk[off:off + 48]
    print("%s mem  %s" % (label, mem.hex()))
    print("%s disk %s" % (label, diskb.hex()))
    print("%s same=%s" % (label, mem == diskb))

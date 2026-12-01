# Reassemble one allocation (a hidden MEM_IMAGE) from a live process into a flat file.
# usage: python mv_grab_image.py <pid> <alloc-base-hex> <outdir>
import ctypes, ctypes.wintypes as wt, os, sys

k32 = ctypes.WinDLL("kernel32", use_last_error=True)


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_ulonglong), ("AllocationBase", ctypes.c_ulonglong),
                ("AllocationProtect", wt.DWORD), ("__a", wt.DWORD),
                ("RegionSize", ctypes.c_ulonglong), ("State", wt.DWORD),
                ("Protect", wt.DWORD), ("Type", wt.DWORD), ("__b", wt.DWORD)]


k32.OpenProcess.restype = wt.HANDLE
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.VirtualQueryEx.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.POINTER(MBI), ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]

pid = int(sys.argv[1], 0)
alloc = int(sys.argv[2], 16)
out = sys.argv[3]
os.makedirs(out, exist_ok=True)
h = k32.OpenProcess(0x0410, False, pid)
if not h:
    raise SystemExit("OpenProcess failed %d" % ctypes.get_last_error())

buf = ctypes.create_string_buffer(1024 * 1024)
read = ctypes.c_size_t(0)
mbi = MBI()
addr = alloc
parts = []
end = alloc
while True:
    if k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)) == 0:
        break
    if mbi.AllocationBase != alloc or mbi.State != 0x1000:
        break
    got = 0
    data = b""
    while got < mbi.RegionSize:
        n = min(len(buf), mbi.RegionSize - got)
        if not k32.ReadProcessMemory(h, ctypes.c_void_p(addr + got), buf, n, ctypes.byref(read)) or not read.value:
            break
        data += buf.raw[:read.value]
        got += read.value
    print("%#012x size=%#x prot=%02x read=%#x" % (addr, mbi.RegionSize, mbi.Protect, len(data)))
    open(os.path.join(out, "%012x_%08x_p%02x.bin" % (addr, mbi.RegionSize, mbi.Protect)), "wb").write(data)
    parts.append((addr, data))
    end = max(end, addr + mbi.RegionSize)
    addr += mbi.RegionSize

flat = bytearray(end - alloc)
for va, data in parts:
    flat[va - alloc:va - alloc + len(data)] = data
fn = os.path.join(out, "image.bin")
open(fn, "wb").write(flat)
print("image %s base=%#x size=%#x MZ=%s" % (fn, alloc, len(flat), bytes(flat[:2]) == b"MZ"))

# Stream every committed region of a live process looking for byte needles, with no
# size cap and no saving. Read-only.
# usage: python mv_scan_all.py <pid> [needle ...]
import ctypes, ctypes.wintypes as wt, sys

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

pid = int(sys.argv[1])
needles = [a.encode() for a in sys.argv[2:]] or [b"MVFrame", "MVFrame".encode("utf-16le")]
h = k32.OpenProcess(0x0410, False, pid)
if not h:
    raise SystemExit("OpenProcess failed %d" % ctypes.get_last_error())

CH = 1024 * 1024
buf = ctypes.create_string_buffer(CH + 64)
read = ctypes.c_size_t(0)
mbi = MBI()
addr = 0
regions = total = 0
misses = 0
big = []
while addr < 0x7fffffffffff:
    if k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)) == 0:
        addr += 0x10000
        misses += 1
        if misses > 100000:
            break
        continue
    base, size = mbi.BaseAddress, mbi.RegionSize
    if not size:
        break
    if mbi.State == 0x1000:
        regions += 1
        total += size
        if size >= 8 * 1024 * 1024:
            big.append((base, size, mbi.Protect, mbi.Type))
        got = 0
        tail = b""
        while got < size:
            n = min(CH, size - got)
            if not k32.ReadProcessMemory(h, ctypes.c_void_p(base + got), buf, n, ctypes.byref(read)) or not read.value:
                break
            d = tail + buf.raw[:read.value]
            for nd in needles:
                i = d.find(nd)
                if i >= 0:
                    va = base + got - len(tail) + i
                    print("HIT %#012x size=%#x prot=%02x type=%x  %r @ %#x" % (
                        base, size, mbi.Protect, mbi.Type, nd, va), flush=True)
            tail = d[-64:]
            got += read.value
    nxt = base + size
    if nxt <= addr:
        break
    addr = nxt

print("regions=%d committed=%#x gaps=%d" % (regions, total, misses))
for b, s, p, t in big:
    print("BIG %#012x size=%#x prot=%02x type=%x" % (b, s, p, t))

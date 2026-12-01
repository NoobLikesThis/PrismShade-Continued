# Read-only map of a live client, looking for MV's unlinked client-side payload.
# No writes, no handles beyond PROCESS_QUERY_INFORMATION|PROCESS_VM_READ.
# usage: python mv_payload_locate.py <pid> <outdir>
import ctypes, ctypes.wintypes as wt, os, struct, sys

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
psapi = ctypes.WinDLL('psapi')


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
k32.ReadProcessMemory.restype = wt.BOOL
psapi.EnumProcessModulesEx.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD,
                                       ctypes.POINTER(wt.DWORD), wt.DWORD]

pid = int(sys.argv[1])
out = sys.argv[2]
os.makedirs(out, exist_ok=True)

h = k32.OpenProcess(0x0410, False, pid)
if not h:
    raise SystemExit("OpenProcess failed %d" % ctypes.get_last_error())

arr = (ctypes.c_void_p * 8192)()
need = wt.DWORD(0)
psapi.EnumProcessModulesEx(h, ctypes.byref(arr), ctypes.sizeof(arr), ctypes.byref(need), 3)
known = set(arr[i] for i in range(need.value // ctypes.sizeof(ctypes.c_void_p)) if arr[i])

buf = ctypes.create_string_buffer(4 * 1024 * 1024)
read = ctypes.c_size_t(0)
CHUNK = 1024 * 1024
NEEDLES = [b"MVFrameMap", b"MVFrameReady", b"MVFrameDone", b"MVFR",
           "MVFrameMap".encode("utf-16le")]


def rpm(ea, n):
    got = ctypes.c_size_t(0)
    if not k32.ReadProcessMemory(h, ctypes.c_void_p(ea), buf, n, ctypes.byref(got)):
        return b""
    return buf.raw[:got.value]


def read_region(base, size, cap=64 * 1024 * 1024):
    parts = []
    got = 0
    while got < size and got < cap:
        n = min(CHUNK, size - got)
        d = rpm(base + got, n)
        if not d:
            break
        parts.append(d)
        got += len(d)
    return b"".join(parts)


rows = []
addr = 0
misses = 0
while addr < 0x7fffffffffff:
    mbi = MBI()
    if k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)) == 0:
        addr += 0x10000
        misses += 1
        if misses > 100000:
            break
        continue
    base, size = mbi.BaseAddress, mbi.RegionSize
    if not size:
        break
    if mbi.State == 0x1000:  # MEM_COMMIT
        prot, typ, alloc = mbi.Protect, mbi.Type, mbi.AllocationBase
        hits = []
        data = None
        if size <= 96 * 1024 * 1024:
            data = read_region(base, size)
            for n in NEEDLES:
                i = data.find(n)
                if i >= 0:
                    hits.append((n, i))
        pe = ""
        if alloc == base and data and len(data) >= 0x400:
            head = data[:0x400]
            if head[:2] == b"MZ":
                e = struct.unpack_from("<I", head, 0x3C)[0]
                if e + 0x60 < len(head) and head[e:e + 4] == b"PE\0\0":
                    nsec = struct.unpack_from("<H", head, e + 6)[0]
                    ep = struct.unpack_from("<I", head, e + 24 + 16)[0]
                    sz = struct.unpack_from("<I", head, e + 24 + 56)[0]
                    pe = "PE sec=%d entry=%#x sizeimage=%#x" % (nsec, ep, sz)
        rows.append((base, size, alloc, prot, typ, hits, pe, data))
        if data is not None and (hits or (typ == 0x20000 and alloc not in known) or
                                 (typ == 0x10000 and prot & 0xF0)):
            fn = os.path.join(out, "%012x_%08x_p%02x_t%x.bin" % (base, size, prot, typ))
            open(fn, "wb").write(data)
    nxt = base + size
    if nxt <= addr:
        break
    addr = nxt

EXEC = 0x10 | 0x20 | 0x40 | 0x80
with open(os.path.join(out, "map.txt"), "w") as f:
    for base, size, alloc, prot, typ, hits, pe, _ in rows:
        f.write("%012x %08x alloc=%012x prot=%02x type=%x%s%s %s\n" % (
            base, size, alloc, prot, typ,
            " EXEC" if prot & EXEC else "",
            " HIDDEN" if (typ == 0x1000000 and alloc not in known) else "",
            ",".join("%s@%x" % (n.decode("latin1"), i) for n, i in hits) + (" " + pe if pe else "")))

print("pid=%d modules=%d regions=%d gaps=%d out=%s" % (pid, len(known), len(rows), misses, out))
for base, size, alloc, prot, typ, hits, pe, _ in rows:
    if hits:
        print("HIT  %012x size=%08x prot=%02x type=%x alloc=%012x %s %s" % (
            base, size, prot, typ, alloc,
            ",".join("%s@%x" % (n.decode("latin1"), i) for n, i in hits), pe))
    elif typ == 0x1000000 and alloc not in known:
        print("HID  %012x size=%08x prot=%02x alloc=%012x %s" % (base, size, prot, alloc, pe))
    elif typ == 0x10000 and prot & EXEC:
        print("EXE  %012x size=%08x prot=%02x" % (base, size, prot))

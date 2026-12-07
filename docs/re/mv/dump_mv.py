import ctypes, ctypes.wintypes as wt, os, subprocess, sys, time

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_ulonglong), ("AllocationBase", ctypes.c_ulonglong),
                ("AllocationProtect", wt.DWORD), ("__a", wt.DWORD),
                ("RegionSize", ctypes.c_ulonglong), ("State", wt.DWORD),
                ("Protect", wt.DWORD), ("Type", wt.DWORD), ("__b", wt.DWORD)]
k32.OpenProcess.restype = wt.HANDLE
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.VirtualQueryEx.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.POINTER(MBI), ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]

PROC_READ = 0x10 | 0x400
MEM_COMMIT = 0x1000
GUARD = 0x100

exe = sys.argv[1]
out = sys.argv[2]
wait = float(sys.argv[3]) if len(sys.argv) > 3 else 10.0
os.makedirs(out, exist_ok=True)
min_base = int(sys.argv[4], 16) if len(sys.argv) > 4 else 0
if exe.isdigit():
    pid = int(exe)
    p = None
    print("attach pid", pid, flush=True)
else:
    p = subprocess.Popen([exe], cwd=os.path.dirname(exe))
    pid = p.pid
    print("pid", pid, flush=True)
    time.sleep(wait)
    print("alive:", p.poll() is None, flush=True)
h = k32.OpenProcess(PROC_READ, False, pid)
if not h:
    print("open failed", ctypes.get_last_error()); sys.exit(1)

addr = min_base
regions = 0
total = 0
buf = ctypes.create_string_buffer(1024 * 1024)
read = ctypes.c_size_t(0)
while addr < 0x7FFFFFFFFFFF:
    mbi = MBI()
    if k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)) == 0:
        break
    if mbi.State == MEM_COMMIT and not (mbi.Protect & GUARD) and mbi.Protect not in (0, 1):
        size = mbi.RegionSize
        base = mbi.BaseAddress
        if 0 < size <= 64 * 1024 * 1024 and total < 1200 * 1024 * 1024:
            got = 0
            chunks = []
            while got < size:
                n = min(len(buf), size - got)
                if not k32.ReadProcessMemory(h, ctypes.c_void_p(base + got), buf, n, ctypes.byref(read)) or read.value == 0:
                    break
                chunks.append(buf.raw[:read.value]); got += read.value
            if chunks:
                data = b"".join(chunks)
                if data.count(0) < len(data) * 0.97:
                    fn = os.path.join(out, "%08x_%08x_p%x_t%x.bin" % (base, size, mbi.Protect, mbi.Type))
                    open(fn, "wb").write(data)
                    total += len(data); regions += 1
    nxt = mbi.BaseAddress + mbi.RegionSize
    if nxt <= addr:
        break
    addr = nxt
print("regions dumped:", regions, "bytes:", total, flush=True)

keys = [b"Maxey", b"MVFrameMap-", b"couldn't hook", b"RobloxPlayerBeta", b"LoadLibrary",
        b"NtCreateThreadEx", b"QueueUserAPC", b"SetThreadContext", b"RtlCreateUserThread"]
for name in sorted(os.listdir(out)):
    d = open(os.path.join(out, name), "rb").read()
    for k in keys:
        for enc in (k.decode().encode("utf-16le"), k):
            i = d.find(enc)
            if i >= 0:
                print("  %-22s %-24s @%s" % (name, k.decode(), hex(i)))
                break

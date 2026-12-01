import ctypes, ctypes.wintypes as wt, os, time, subprocess, glob, json

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_ulonglong), ("AllocationBase", ctypes.c_ulonglong),
                ("AllocationProtect", wt.DWORD), ("__a", wt.DWORD), ("RegionSize", ctypes.c_ulonglong),
                ("State", wt.DWORD), ("Protect", wt.DWORD), ("Type", wt.DWORD), ("__b", wt.DWORD)]
class PE32W(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ProcessID", wt.DWORD),
                ("th32DefaultHeapID", ctypes.c_void_p), ("th32ModuleID", wt.DWORD),
                ("cntThreads", wt.DWORD), ("th32ParentProcessID", wt.DWORD),
                ("pcPriClassBase", wt.LONG), ("dwFlags", wt.DWORD), ("szExeFile", ctypes.c_wchar*260)]
class ME32W(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("th32ModuleID", wt.DWORD), ("th32ProcessID", wt.DWORD),
                ("GlblcntUsage", wt.DWORD), ("ProccntUsage", wt.DWORD),
                ("modBaseAddr", ctypes.c_void_p), ("modBaseSize", wt.DWORD),
                ("hModule", ctypes.c_void_p), ("szModule", ctypes.c_wchar*256), ("szExePath", ctypes.c_wchar*260)]
k32.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
k32.CreateToolhelp32Snapshot.argtypes = [wt.DWORD, wt.DWORD]
for f in ("Process32FirstW","Process32NextW"):
    getattr(k32,f).argtypes=[ctypes.c_void_p, ctypes.POINTER(PE32W)]; getattr(k32,f).restype=wt.BOOL
for f in ("Module32FirstW","Module32NextW"):
    getattr(k32,f).argtypes=[ctypes.c_void_p, ctypes.POINTER(ME32W)]; getattr(k32,f).restype=wt.BOOL
k32.OpenProcess.restype = wt.HANDLE
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.VirtualQueryEx.argtypes=[wt.HANDLE, ctypes.c_void_p, ctypes.POINTER(MBI), ctypes.c_size_t]
k32.ReadProcessMemory.argtypes=[wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
INV = 0xFFFFFFFFFFFFFFFF

def procs():
    h=k32.CreateToolhelp32Snapshot(0x2,0); out={}
    if not h or h==INV: return out
    e=PE32W(); e.dwSize=ctypes.sizeof(e); ok=k32.Process32FirstW(h,ctypes.byref(e))
    while ok: out[int(e.th32ProcessID)]=(e.szExeFile,int(e.th32ParentProcessID)); ok=k32.Process32NextW(h,ctypes.byref(e))
    k32.CloseHandle(ctypes.c_void_p(h)); return out
def mods(pid):
    h=k32.CreateToolhelp32Snapshot(0x8|0x10,pid); out={}
    if not h or h==INV: return out
    e=ME32W(); e.dwSize=ctypes.sizeof(e); ok=k32.Module32FirstW(h,ctypes.byref(e))
    while ok: out[e.szModule]=(int(e.modBaseAddr or 0),int(e.modBaseSize or 0),e.szExePath); ok=k32.Module32NextW(h,ctypes.byref(e))
    k32.CloseHandle(ctypes.c_void_p(h)); return out

base = procs()
rpid = next((p for p,(n,_) in base.items() if n.lower().startswith("robloxplayerbeta")), None)
print("roblox pid", rpid)
before = set(mods(rpid).keys())
print("modules before:", len(before))

SBX = os.path.abspath("refs/sandbox2")
log = open("refs/mv-stdout.txt","wb")
lp = subprocess.Popen([os.path.join(SBX,"eurotrucks2.exe")], cwd=SBX, stdout=log, stderr=subprocess.STDOUT)
print("loader pid", lp.pid)
lpid = lp.pid
t0=time.time()
hooked=None
while time.time()-t0 < 45:
    if lp.poll() is not None:
        print("!! loader exited code=%s at t=+%.1f" % (lp.returncode, time.time()-t0)); break
    cur = mods(rpid)
    for k,v in cur.items():
        if k not in before:
            print("NEW MODULE %-26s base=0x%x size=%-9d %s" % (k,v[0],v[1],v[2]))
            before.add(k); hooked=(k,v)
    if hooked: break
    time.sleep(0.5)

if not hooked:
    time.sleep(6)
    print("loader alive:", lp.poll() is None)

h = k32.OpenProcess(0x10|0x400, False, rpid)
print("roblox open for read:", bool(h))
marks = [s.encode("utf-16le") for s in ("MaxeyVisuals","MV Overlay","Maxey's Visuals","Maxey")]
found=[]
if h:
    buf=ctypes.create_string_buffer(1024*1024); rd=ctypes.c_size_t(0); addr=0; scanned=0
    while addr < 0x7FFFFFFFFFFF and scanned < 1_400_000_000:
        mbi=MBI()
        if k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi))==0: break
        if mbi.State==0x1000 and not (mbi.Protect & 0x100) and mbi.Protect not in (0,1) and 0<mbi.RegionSize<=64*1024*1024:
            g=0; parts=[]
            while g<mbi.RegionSize:
                n=min(len(buf), mbi.RegionSize-g)
                if not k32.ReadProcessMemory(h, ctypes.c_void_p(mbi.BaseAddress+g), buf, n, ctypes.byref(rd)) or rd.value==0: break
                parts.append(buf.raw[:rd.value]); g+=rd.value
            if parts:
                d=b"".join(parts); scanned+=len(d)
                for m in marks:
                    i=d.find(m)
                    if i>=0:
                        print("MARKER %-18s @0x%x region=0x%x size=0x%x prot=0x%x type=%d" %
                              (m.decode('utf-16le','ignore'), mbi.BaseAddress+i, mbi.BaseAddress, mbi.RegionSize, mbi.Protect, mbi.Type))
                        found.append((mbi.BaseAddress, mbi.RegionSize, mbi.Protect, mbi.Type, d))
                        break
        nxt=mbi.BaseAddress+mbi.RegionSize
        if nxt<=addr: break
        addr=nxt
    print("scanned bytes:", scanned)

for i,(b,sz,pr,ty,d) in enumerate(found[:4]):
    fn="refs/dump2/region_%d_%x.bin"%(i,b)
    open(fn,"wb").write(d)
    print("dumped", fn, len(d))

print("=== loader console ===")
try:
    print(open("refs/mv-stdout.txt","rb").read().decode("utf-8","replace")[:3000])
except Exception as e:
    print("no console:", e)

print("=== modules now ===")
for k,v in mods(rpid).items():
    if any(x in v[2].lower() for x in ("sandbox", "maxey", "mv", "dxgi", "reshade")):
        print("  %-26s 0x%x %s" % (k, v[0], v[2]))
print("LOADER=%s ROBLOX=%s" % (lpid, rpid))

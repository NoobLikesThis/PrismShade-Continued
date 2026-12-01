# What backs the image regions that are not in a process's module list?
# usage: python mv_backing.py <pid>
import ctypes
import ctypes.wintypes as wt
import sys

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)

PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_VM_READ = 0x0010
MEM_IMAGE = 0x1000000
TH32CS_SNAPMODULE = 0x00000008
TH32CS_SNAPMODULE32 = 0x00000010
MAX_PATH = 260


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


class MODULEENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD),
        ("th32ModuleID", wt.DWORD),
        ("th32ProcessID", wt.DWORD),
        ("GlblcntUsage", wt.DWORD),
        ("ProccntUsage", wt.DWORD),
        ("modBaseAddr", ctypes.POINTER(ctypes.c_byte)),
        ("modBaseSize", wt.DWORD),
        ("hModule", wt.HMODULE),
        ("szModule", wt.WCHAR * 256),
        ("szExePath", wt.WCHAR * MAX_PATH),
    ]


pid = int(sys.argv[1])
h = k32.OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, pid)
if not h:
    raise SystemExit("OpenProcess failed %d" % ctypes.get_last_error())

# module bases, so "not in the list" is a fact rather than a guess
snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid)
modules = {}
entry = MODULEENTRY32W()
entry.dwSize = ctypes.sizeof(entry)
if snap and snap != -1:
    if k32.Module32FirstW(snap, ctypes.byref(entry)):
        while True:
            base = ctypes.cast(entry.modBaseAddr, ctypes.c_void_p).value
            modules[base] = entry.szModule
            if not k32.Module32NextW(snap, ctypes.byref(entry)):
                break
    k32.CloseHandle(snap)

print("modules=%d" % len(modules))
mbi = MEMORY_BASIC_INFORMATION64()
addr = 0
found = 0
while addr < (1 << 47):
    got = k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi))
    if not got:
        break
    base = mbi.BaseAddress
    size = mbi.RegionSize
    if mbi.Type == MEM_IMAGE and base not in modules:
        buf = ctypes.create_unicode_buffer(MAX_PATH * 4)
        n = psapi.GetMappedFileNameW(h, ctypes.c_void_p(base), buf, len(buf))
        name = buf.value if n else "<no file name>"
        print("IMAGE base=0x%x size=0x%x prot=0x%x  %s" % (base, size, mbi.Protect, name))
        found += 1
    addr = base + size
print("unlisted images=%d" % found)

# Enumerate the session's BaseNamedObjects directory for MV frame sections.
# Read-only.
import ctypes
from ctypes import wintypes

ntdll = ctypes.WinDLL("ntdll")
k32 = ctypes.WinDLL("kernel32")

UNICODE_STRING = type("UNICODE_STRING", (ctypes.Structure,),
                      {"Length": wintypes.USHORT, "MaximumLength": wintypes.USHORT,
                       "Buffer": ctypes.c_wchar_p})
OBJECT_ATTRIBUTES = type("OBJECT_ATTRIBUTES", (ctypes.Structure,),
                         {"Length": wintypes.ULONG, "RootDirectory": wintypes.HANDLE,
                          "ObjectName": ctypes.POINTER(UNICODE_STRING),
                          "Attributes": wintypes.ULONG, "SecurityDescriptor": ctypes.c_void_p,
                          "SecurityQualityOfService": ctypes.c_void_p})

ntdll.NtOpenDirectoryObject.argtypes = [ctypes.POINTER(wintypes.HANDLE),
                                        wintypes.ULONG, ctypes.POINTER(OBJECT_ATTRIBUTES)]
ntdll.NtQueryDirectoryObject.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG,
                                         wintypes.BOOL, wintypes.BOOL,
                                         ctypes.POINTER(wintypes.ULONG),
                                         ctypes.POINTER(wintypes.ULONG)]

name = UNICODE_STRING()
text = "\\BaseNamedObjects"
name.Buffer = text
name.Length = len(text) * 2
name.MaximumLength = name.Length + 2
attrs = OBJECT_ATTRIBUTES()
attrs.Length = ctypes.sizeof(OBJECT_ATTRIBUTES)
attrs.ObjectName = ctypes.pointer(name)

handle = wintypes.HANDLE()
if ntdll.NtOpenDirectoryObject(ctypes.byref(handle), 0x0001, ctypes.byref(attrs)) != 0:
    raise SystemExit("open directory failed")

buf = ctypes.create_string_buffer(1 << 16)
ctx = wintypes.ULONG(0)
count = wintypes.ULONG(0)
found = []
while True:
    status = ntdll.NtQueryDirectoryObject(handle, buf, len(buf), False, True,
                                          ctypes.byref(ctx), ctypes.byref(count))
    if status != 0:
        break
    entry = ctypes.cast(buf, ctypes.POINTER(wintypes.ULONG * 4))
    # OBJECT_DIRECTORY_INFORMATION: Name (UNICODE_STRING), TypeName (UNICODE_STRING)
    raw = bytes(buf)
    # Parse the two UNICODE_STRINGs by hand: Length/MaxLength at 0, Buffer at 8.
    length = int.from_bytes(raw[0:2], "little")
    ptr = int.from_bytes(raw[8:16], "little")
    if length and ptr:
        s = ctypes.wstring_at(ptr, length // 2)
        found.append(s)
    if count.value == 0:
        break

for s in found:
    if "MVFrame" in s or "Prism" in s:
        print(s)
print("total", len(found))

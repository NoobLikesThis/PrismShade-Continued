# MV 2.7.1 loader — trace of the dumped image (2026-11-20)

Second database: `refs/dump-mv4/mv_loader.exe.i64` (115 MB, IDA 9.0, 11,418 functions).
Image: live dump of `eurotrucks2.exe` pid 57544, run that passed the ReShade check,
`version-2c6fd5e09aaf4cfa` client. 770 regions / 343,244,800 bytes dumped from
0x140000000 up; 10 regions land inside the image; reassembled to
`refs/dump-mv4/mv_loader.bin` (0x2900000 bytes, PE ok, entry 0x242f1d2, sizeimage 0x288e000).

## 1. Entry point is not readable in the dump

```
0x242f1d2  bytes ffff...ff   (page filled with 0xFF, not the file image)
```

The entry page reads as `0xFF` filler: the protector keeps it `PAGE_NOACCESS`/guard at
dump time. There is no code to disassemble at the PE entry in this dump, so a
static walk "from entry" cannot start — the only usable code is the unpacked
section described below.

## 2. Where the code actually is

```
segments (dump perms)
  seg000  0x140001000..0x140081000  RWX   section 1
  seg001  0x140081000..0x1400a9000  RWX   section 2  <- loader strings live here
  seg002  0x1400a9000..0x1400ac000  RWX   section 3
  seg003  0x1400ac000..0x1400b2000  RWX   section 4
  ...     0x1400b2000..0x1400b7000  R
  $_j__bY)0x1400b7000..0x141008000  RX    section 6 (VM bytecode, not resident)
  .idata  0x141008000..0x141008180  RW    import slot table (filled at runtime)
  _NDO_l__0x141009000..0x14288d000  RX    16 MB section, all 11,418 functions
```

`0x141009000` itself is zero bytes in the dump (not resident); real code starts at
`0x141009a30` and continues through the section. Entry bytes `0x242f1d2` and the
16 MB section head are therefore *not* proof of a working unpack — they are holes.

## 3. The loader strings are inert in this dump

Strings found in section 2 (`couldn't hook`, `hook into Roblox`,
`found Roblox's renderer`, `attached to Roblox`, `MVFrameMap-`, `RobloxPlayerBeta`,
`ReShade`, `OpenProcess`, ...) sit at `0x1400844a0..0x1400973xx`.

Scanned for references in three ways, all against the decoded 11,418 functions:

| scan | result |
|---|---|
| IDA xrefs (`XrefsTo`) after string creation | 0 |
| operand match: absolute `o_mem`/`o_imm`/`o_near`, image-relative, base+disp (`o_displ`, `o_phrase`) | 0 |
| 8-byte pointer slots in image pointing into 0x140080000..0x1400a0000 | 0 |

So those wide strings are copied payload data: nothing in the resident code addresses
them by immediate, RIP-relative displacement or table slot. They are the strings of the
overlay payload the host carries, not of code currently executing in this mapping.

## 4. What the loader does resolve (live, from the running process)

Method: every 8-byte value in the reassembled image that falls inside a loaded module
was read from pid 57544 and named through that module's export table
(`refs/scan_resolved.py`). 10,294 module targets were found; only 36 have a real export
name — the rest are data that happens to look like an address. The 36:

```
KERNEL32.DLL   GetProcAddress            x2   0x1400810d8
KERNEL32.DLL   LoadLibraryA              x2   0x140081078
KERNEL32.DLL   VirtualProtect            x1   0x140081350
KERNEL32.DLL   DisableThreadLibraryCalls x1   0x140081070
KERNEL32.DLL   ExitProcess               x1   0x1410081b0
KERNEL32.DLL   GetModuleHandleA          x1   0x141008188
KERNEL32.DLL   GetSystemTimeAsFileTime   x1   0x141008170
KERNEL32.DLL   GetTickCount64            x1   0x141008000
KERNEL32.DLL   HeapFree                  x1   0x1410081a8
ntdll.dll      RtlAllocateHeap           x1   0x1410081a0
d3d11.DLL      D3D11CreateDeviceAndSwapChain 0x141008040
dxGi.DLL       CreateDXGIFactory1       0x141008060        (dxgi.dll, name spoofed)
d3DCOMPIleR_47.DLL D3DCompile           0x141008050        (d3dcompiler_47.dll)
dWMapi.DLL     DwmSetWindowAttribute    0x141008070
SHELL32.dll    ShellExecuteW            0x141008020
USER32.dll     GetKeyState              0x141008010
win32u.dll     NtUserGetAsyncKeyState   0x1400ab7a0
avrT.DLL       AvSetMmThreadCharacteristicsW 0x141008080  (avrt.dll)
pdH.DLL        PdhCollectQueryData      0x141008090        (pdh.dll)
IMM32.DLL      ImmSetCandidateWindow    0x1410080a0
ucrtbase.dll   malloc, qsort, pow, _localtime64_s, _lock_file, _configthreadlocale,
               __p__commode, mbstowcs_s, towlower, _initialize_onexit_table
vcrUntImE140.DLL   __current_exception_context
vcruNTIme140_1.DLL __CxxFrameHandler4
msVCp140.DLL   ?_Id_cnt@id@locale@std@, ?always_noconv@codecvt_base@std@,
               ?id@?$codecvt@DDU_Mbstatet@@@std@
```

Module names are deliberately mangled (`dxGi.DLL`, `d3DCOMPIleR_47.DLL`, `avrT.DLL`,
`pdH.DLL`, `vcruNTIme...`) — the same spoofing style as the file on disk.

## 5. What it calls into Roblox: nothing, in this state

* No `OpenProcess`, `VirtualAllocEx`, `WriteProcessMemory`, `CreateRemoteThread`,
  `NtCreateThreadEx`, `QueueUserAPC`, `SetThreadContext`, `RtlCreateUserThread`
  appears among the resolved names.
* `D3D11CreateDeviceAndSwapChain` / `CreateDXGIFactory1` / `D3DCompile` are the
  overlay's *own* device creation path, not the client's swap chain.
* The client (pid 107880) contains none of MV's strings (`couldn't hook`,
  `MVFrameMap-`, `MaxeyVisualsOverlayExit`) — scanned over every private and image
  region, 0 hits.
* The client has no injected payload: private executable memory totals 0x17000
  (6 pages of stubs), which is baseline, not a mapped overlay.

So at the moment of this dump MV had started its own D3D11 overlay host but had not
placed anything in Roblox. The "hook into Roblox" path is not reached, and its code is
not in the resident pages of this dump — the strings exist, the consumer does not.

## 6. What this means for us

1. The promising MV mechanism (loader → overlay → client) is real but staged: the
   injector step is gated behind the overlay host coming up, and no evidence of it
   exists in memory yet.
2. Coupling our own work to this loader buys nothing until we can dump *after* MV
   reports an attach; then the client dump will hold a fileless module we can compare.
3. The DB is still useful: it gives the host's real import set (overlay/D3D11/CRT with
   spoofed module names), which is the full surface MV needs to boot — no client-side
   import at all.

## Reproduction

```
python refs/dump_mv.py <pid|exe> <outdir> <wait> [min_base]
python refs/reasm_run.py <outdir> <out.bin> 140000000 2900000
idat.exe -A -B <out.exe>
idat.exe -A -S"tools/re/mv_refscan.py out.txt image.bin" <out.i64>
idat.exe -A -S"tools/re/mv_funcmap.py out.txt" <out.i64>
idat.exe -A -S"tools/re/mv_slots.py slots.tsv" <out.i64>
python refs/scan_resolved.py <pid> <out.bin> resolved.txt
```

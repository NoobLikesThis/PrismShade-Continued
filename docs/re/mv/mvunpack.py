#!/usr/bin/env python
"""mvunpack.py - snapshot MV's loader while it unpacks itself, then rebuild one image.

One tool, no dependencies. Finds the loader process (or takes a pid), watches every
page of its image, keeps the pages that hold real content, and rebuilds a merged
image you can open in IDA.

usage:
  python refs/mvunpack.py                          # find eurotrucks2.exe, watch 300 s
  python refs/mvunpack.py --pid 57544 --seconds 60
  python refs/mvunpack.py --base 140000000 --seconds 900

output (default refs/snap-mv):
  pages/       changed pages, hash-named
  merged.bin   newest-page-wins rebuild of the image
  merged.exe   same bytes, PE extension for IDA
  report.txt   what happened
"""
import argparse
import ctypes
import hashlib
import os
import struct
import sys
import time
from ctypes import wintypes

PAGE = 0x1000
READ = 0x0010
QUERY = 0x0400
MEM_IMAGE = 0x1000000

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = wintypes.HANDLE
k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.ReadProcessMemory.restype = wintypes.BOOL
k32.VirtualQueryEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD,
                                           ctypes.c_wchar_p, ctypes.POINTER(wintypes.DWORD)]
psapi = ctypes.WinDLL("psapi", use_last_error=True)
psapi.EnumProcesses.argtypes = [ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)]


class MEMORY_BASIC_INFORMATION(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_void_p), ("AllocationBase", ctypes.c_void_p),
                ("AllocationProtect", wintypes.DWORD), ("PartitionId", wintypes.WORD),
                ("RegionSize", ctypes.c_size_t), ("State", wintypes.DWORD),
                ("Protect", wintypes.DWORD), ("Type", wintypes.DWORD)]


def enum_pids():
    arr = (ctypes.c_uint32 * 8192)()
    need = wintypes.DWORD(0)
    if not psapi.EnumProcesses(ctypes.byref(arr), ctypes.sizeof(arr), ctypes.byref(need)):
        return []
    return [arr[i] for i in range(need.value // 4) if arr[i]]


def exe_name_of(pid):
    h = k32.OpenProcess(QUERY, False, pid)
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(520)
        n = wintypes.DWORD(520)
        if not k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(n)):
            return ""
        return os.path.basename(buf.value)
    finally:
        k32.CloseHandle(h)


def find_pids(exe_name):
    """Every pid whose image name matches; some cannot be read, so try them all."""
    want = os.path.basename(exe_name).lower()
    return [pid for pid in enum_pids() if exe_name_of(pid).lower() == want]


def read_header(h, ea, n=0x400):
    buf = ctypes.create_string_buffer(n)
    got = ctypes.c_size_t(0)
    if not k32.ReadProcessMemory(h, ctypes.c_void_p(ea), buf, n, ctypes.byref(got)):
        return b""
    return buf.raw[:got.value]


def pe_extent(header):
    """(size_of_image, entry) from a PE header block, or (0, 0)."""
    if len(header) < 0x40 or header[:2] != b"MZ":
        return 0, 0
    e = struct.unpack_from("<I", header, 0x3C)[0]
    if e + 0x60 > len(header) or header[e:e + 4] != b"PE\0\0":
        return 0, 0
    sizeimg = struct.unpack_from("<I", header, e + 24 + 56)[0]
    entry = struct.unpack_from("<I", header, e + 24 + 16)[0]
    return sizeimg, entry


def detect_image(h, hint_base=0):
    """Largest PE image mapped in the process: that is the loader, not a system dll."""
    if hint_base:
        sizeimg, _ = pe_extent(read_header(h, hint_base))
        if sizeimg:
            return hint_base, sizeimg

    best = (0, 0)
    seen = set()
    addr = 0
    mbi = MEMORY_BASIC_INFORMATION()
    while addr < (1 << 46):
        if not k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), ctypes.sizeof(mbi)):
            break
        base = mbi.BaseAddress or 0
        size = mbi.RegionSize or 0
        if not size:
            break
        alloc = mbi.AllocationBase or 0
        if mbi.State == 0x1000 and mbi.Type == MEM_IMAGE and alloc and alloc not in seen:
            seen.add(alloc)
            sizeimg, _ = pe_extent(read_header(h, alloc))
            if 0 < sizeimg < 0x40000000 and sizeimg > best[1]:
                best = (alloc, sizeimg)
        addr = base + size
    return best


def readable(h, ea):
    mbi = MEMORY_BASIC_INFORMATION()
    if not k32.VirtualQueryEx(h, ctypes.c_void_p(ea), ctypes.byref(mbi), ctypes.sizeof(mbi)):
        return False
    if mbi.State != 0x1000 or mbi.Protect in (0x00, 0x01):
        return False
    return (mbi.BaseAddress or 0) + (mbi.RegionSize or 0) > ea


def read_page(h, ea):
    buf = ctypes.create_string_buffer(PAGE)
    got = ctypes.c_size_t(0)
    if not k32.ReadProcessMemory(h, ctypes.c_void_p(ea), buf, PAGE, ctypes.byref(got)):
        return b""
    if got.value != PAGE:
        return b""
    return buf.raw


def is_filler(d):
    return d.count(0) == len(d) or d.count(0xFF) == len(d)


def snapshot_pass(h, base, size, page_dir):
    seen = 0
    saved = 0
    for off in range(0, size, PAGE):
        ea = base + off
        if not readable(h, ea):
            continue
        d = read_page(h, ea)
        if not d:
            continue
        seen += 1
        if is_filler(d):
            continue
        hsh = hashlib.blake2b(d, digest_size=8).hexdigest()
        path = os.path.join(page_dir, "%08x_%s.bin" % (off, hsh))
        if not os.path.exists(path):
            with open(path, "wb") as fp:
                fp.write(d)
            saved += 1
    return seen, saved


def merge(page_dir, out_bin, size):
    pages = {}
    for name in os.listdir(page_dir):
        if not name.endswith(".bin"):
            continue
        off_hex, _, _hsh = name[:-4].partition("_")
        try:
            off = int(off_hex, 16)
        except ValueError:
            continue
        path = os.path.join(page_dir, name)
        prev = pages.get(off)
        if prev is None or os.path.getmtime(path) > os.path.getmtime(prev):
            pages[off] = path

    img = bytearray(size)
    filled = 0
    for off, path in pages.items():
        if off + PAGE > size:
            continue
        with open(path, "rb") as fp:
            img[off:off + PAGE] = fp.read(PAGE)
        filled += 1

    with open(out_bin, "wb") as fp:
        fp.write(img)
    return filled, size // PAGE - filled


def main():
    ap = argparse.ArgumentParser(description="snapshot MV's loader and rebuild its image")
    ap.add_argument("--pid", type=int, default=0)
    ap.add_argument("--exe", default="eurotrucks2.exe")
    ap.add_argument("--base", default="", help="image base hex, skips detection")
    ap.add_argument("--seconds", type=float, default=300)
    ap.add_argument("--interval", type=float, default=0.35)
    ap.add_argument("--wait", type=float, default=0, help="seconds to wait for the loader to appear")
    ap.add_argument("--out", default=os.path.join("refs", "snap-mv"))
    args = ap.parse_args()

    page_dir = os.path.join(args.out, "pages")
    os.makedirs(page_dir, exist_ok=True)

    candidates = [args.pid] if args.pid else find_pids(args.exe)
    if not candidates and args.wait > 0:
        t_wait = time.time()
        print("waiting %.0fs for %s to appear" % (args.wait, args.exe), flush=True)
        while time.time() - t_wait < args.wait and not candidates:
            time.sleep(0.5)
            candidates = find_pids(args.exe)
    if not candidates:
        raise SystemExit("loader not found (%s). start MV first, or pass --pid" % args.exe)

    hint = int(args.base, 16) if args.base else 0
    pid = 0
    h = 0
    base = size = 0
    for cand in candidates:
        ch = k32.OpenProcess(READ | QUERY, False, cand)
        if not ch:
            continue
        b, s = detect_image(ch, hint)
        if b:
            pid, h, base, size = cand, ch, b, s
            break
        k32.CloseHandle(ch)
    if not base:
        raise SystemExit("no readable PE image in: %s (run elevated)"
                         % ", ".join(str(c) for c in candidates))

    print("pid %d  image %#x + %#x  %.0fs -> %s" % (pid, base, size, args.seconds, args.out),
          flush=True)

    passes = 0
    peak = 0
    captured = 0
    t0 = time.time()
    last_report = t0
    while time.time() - t0 < args.seconds:
        seen, saved = snapshot_pass(h, base, size, page_dir)
        passes += 1
        peak = max(peak, seen)
        captured += saved
        if saved:
            print("  pass %d  +%d pages  %d live  %.0fs" % (passes, saved, seen, time.time() - t0),
                  flush=True)
        elif time.time() - last_report > 30:
            print("  pass %d  no change  %d live  %.0fs" % (passes, seen, time.time() - t0),
                  flush=True)
            last_report = time.time()
        time.sleep(args.interval)

    k32.CloseHandle(h)
    h = 0

    merged = os.path.join(args.out, "merged.bin")
    filled, missing = merge(page_dir, merged, size)
    exe = os.path.join(args.out, "merged.exe")
    with open(merged, "rb") as src, open(exe, "wb") as dst:
        dst.write(src.read())

    header = read_file_head(merged)
    sizeimg, entry = pe_extent(header)
    info = ("PE ok entry=%#x sizeimage=%#x" % (entry, sizeimg)) if sizeimg else "no PE header"

    report = [
        "pid: %d" % pid,
        "image: %#x + %#x" % (base, size),
        "passes: %d  seconds: %.1f" % (passes, time.time() - t0),
        "live pages at peak: %d of %d" % (peak, size // PAGE),
        "pages captured: %d" % captured,
        "merged: %d pages filled, %d missing" % (filled, missing),
        "image: %s" % info,
        "next: idat.exe -A -B %s" % exe,
    ]
    with open(os.path.join(args.out, "report.txt"), "w", encoding="utf-8") as fp:
        fp.write("\n".join(report) + "\n")
    print("\n".join(report))
    print("done")


def read_file_head(path, n=0x400):
    with open(path, "rb") as fp:
        return fp.read(n)


if __name__ == "__main__":
    main()

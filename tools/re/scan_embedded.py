"""Pure-python first look at a packed binary: sections, overlay, embedded PEs, keywords."""
import hashlib, math, os, re, struct, sys
import pefile

def entropy(b):
    if not b: return 0.0
    c = [0]*256
    for x in b: c[x] += 1
    n = len(b)
    return -sum((k/n)*math.log2(k/n) for k in c if k)

def embedded_pe_offsets(data):
    hits = []
    start = 0x200
    while True:
        i = data.find(b"MZ", start)
        if i < 0: break
        start = i + 1
        if i + 0x40 > len(data): break
        lfanew = struct.unpack_from("<I", data, i + 0x3c)[0]
        if lfanew < 0x40 or lfanew > 0x1000: continue
        p = i + lfanew
        if p + 0x18 > len(data): continue
        if data[p:p+4] != b"PE\0\0": continue
        sig = data[p+0x18]  # magic
        if sig not in (0x10b, 0x20b): continue
        hits.append(i)
    return hits

for path in sys.argv[1:]:
    print("="*78)
    print(os.path.basename(path), os.path.getsize(path), "bytes", "md5", hashlib.md5(open(path,'rb').read()).hexdigest())
    data = open(path, "rb").read()
    pe = pefile.PE(path, fast_load=True)
    last = max(s.PointerToRawData + s.SizeOfRawData for s in pe.sections)
    overlay = data[last:]
    print("  sections end 0x%x, overlay %d bytes, overlay entropy %.2f" % (last, len(overlay), entropy(overlay[:4_000_000])))
    # what does the overlay look like at its head
    head = overlay[:64]
    print("  overlay head:", head[:16].hex(), "|", re.sub(rb"[^\x20-\x7e]", b".", head[:40]).decode())
    offs = embedded_pe_offsets(data[last:])
    print("  embedded PE candidates in overlay:", len(offs))
    outdir = "out/re/emb"
    os.makedirs(outdir, exist_ok=True)
    base = os.path.basename(path).replace(".exe", "").replace(".bin", "")
    for n, o in enumerate(offs[:24]):
        blob = overlay[o:]
        dest = os.path.join(outdir, "%s-%02d-%x.dll" % (base, n, last + o))
        open(dest, "wb").write(blob)
        try:
            sub = pefile.PE(data=blob, fast_load=True)
            print("   [%02d] file+0x%08x  machine=%#x size~%d sections=%d" % (
                n, last + o, sub.FILE_HEADER.Machine, sub.OPTIONAL_HEADER.SizeOfImage, len(sub.sections)))
        except Exception as e:
            print("   [%02d] file+0x%08x  pefile could not parse the tail: %s" % (n, last + o, e))
    # keyword survey across the whole file, ascii and utf-16
    terms = ["Xeno", "inject", "Injector", "script", "lua", "api/", "http", "license", "hwid",
             "Roblox", "RobloxPlayerBeta", "d3d11", "dxgi", "Present", "ResolveSubresource",
             "CreateShaderResourceView", "OMSetRenderTargets", "NtCreateThreadEx",
             "RtlCreateUserThread", "ManualMap", "VirtualAllocEx", "WriteProcessMemory",
             "shared", "depth", "ImGui", "CefSharp", "Electron", "dotnet", "mscoree"]
    print("  keyword survey (ascii / utf16):")
    for t in terms:
        a = data.count(t.encode())
        u = data.count(t.encode("utf-16-le"))
        if a or u:
            print("    %-26s %6d / %6d" % (t, a, u))

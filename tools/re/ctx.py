"""Print context around marker strings, ascii and utf-16, plus packer/section facts."""
import math, re, sys

def entropy(b):
    if not b: return 0.0
    c=[0]*256
    for x in b: c[x]+=1
    n=len(b)
    return -sum((k/n)*math.log2(k/n) for k in c if k)

path = sys.argv[1]
d = open(path, "rb").read()
print("  size", len(d))
for t in (b"VMP", b"Themida", b"vmprotect", b"enigma", b"UPX", b".vmp", b"MPRESS", b"ASPack"):
    c = d.count(t)
    if c: print("  packer marker %-10s %d" % (t.decode(), c))
terms = ["Roblox","RobloxPlayerBeta","eurotrucks2","Local\\","Global\\","shared","Shared","Depth","depth",
         "addon","ReShade","ImGui","d3d11","dxgi","OpenProcess","VirtualAllocEx","WriteProcessMemory",
         "CreateRemoteThread","NtCreateThreadEx","ManualMap","inject","Inject","overlay","Overlay","ESP","esp"]
for t in terms:
    for enc in ("ascii","utf-16-le"):
        needle = t.encode(enc)
        hits=0; start=0
        while hits < 2:
            i = d.find(needle, start)
            if i < 0: break
            s=max(0,i-70); e=min(len(d), i+len(needle)+70)
            blob = re.sub(rb"[^\x20-\x7e]", b".", d[s:e]).decode()
            print("  %-16s %-9s %-9s %s" % (t, enc, hex(i), blob))
            hits += 1
            start = i+1

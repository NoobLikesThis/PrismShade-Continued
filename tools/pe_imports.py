import struct, sys, os

def sections(data, pe):
    nsec, = struct.unpack_from('<H', data, pe + 6)
    optsz, = struct.unpack_from('<H', data, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from('<H', data, opt)
    dirs = opt + (112 if magic == 0x20b else 96)
    secs = []
    sbase = opt + optsz
    for i in range(nsec):
        s = sbase + i * 40
        vsz, va, rsz, raw = struct.unpack_from('<IIII', data, s + 8)
        secs.append((va, vsz, raw, rsz))
    return dirs, secs

def off(secs, rva):
    for va, vsz, raw, rsz in secs:
        if va <= rva < va + max(vsz, rsz):
            return raw + (rva - va)
    return None

def cstr(data, o):
    return data[o:data.index(b'\0', o)].decode('latin1')

def report(path):
    data = open(path, 'rb').read()
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    dirs, secs = sections(data, pe)
    imp_rva, = struct.unpack_from('<I', data, dirs + 8)
    delay_rva, = struct.unpack_from('<I', data, dirs + 13 * 8)
    names = []
    if imp_rva:
        d = off(secs, imp_rva)
        while d:
            ilt, ts, fc, nm, iat = struct.unpack_from('<IIIII', data, d)
            if nm == 0 and iat == 0:
                break
            names.append(cstr(data, off(secs, nm)))
            d += 20
    delay = []
    if delay_rva:
        d = off(secs, delay_rva)
        while d:
            if struct.unpack_from('<I', data, d)[0] == 0:
                break
            delay.append(cstr(data, off(secs, struct.unpack_from('<I', data, d + 4)[0])))
            d += 32
    print(os.path.basename(path), "imports:", len(names), "delay:", len(delay))
    print("   dxgi/d3d:", [n for n in names + delay if 'dxgi' in n.lower() or 'd3d' in n.lower()])

for p in sys.argv[1:]:
    try:
        report(p)
    except Exception as e:
        print(os.path.basename(p), "parse error", repr(e))

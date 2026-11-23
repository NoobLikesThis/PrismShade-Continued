"""XOR-packs the .text of an x64 PE with a per-build key and prepends a decryptor.

What this does, precisely:

* the file's .text bytes are XOR-encrypted with a random key
* .text is marked writable in memory (the loader has to be able to write the
  decrypted bytes, and a stub cannot call VirtualProtect without an import)
* a new section `.pks` is appended holding ~57 bytes of position-independent
  machine code, and the entry point is moved to it
* at run time the stub computes its image base, decrypts .text in place, then
  jumps to the original entry

Limits, stated plainly - this is not a commercial virtualiser:

* the key sits in the stub, so a reader who finds the stub can decrypt the file
* .text is writable while the image lives, which is itself a signal to a scanner
* a debugger that breaks after the decrypt sees ordinary code

It raises the cost of a static read; it does not make the image unreadable.
"""

import os
import struct
import sys


def align(value, boundary):
    return (value + boundary - 1) & ~(boundary - 1)


def sections(data, pe, nsec, opt, optsz):
    magic, = struct.unpack_from('<H', data, opt)
    dirs = opt + (112 if magic == 0x20b else 96)
    sbase = opt + optsz
    out = []
    for index in range(nsec):
        at = sbase + index * 40
        name = data[at:at + 8].rstrip(b'\0').decode('latin1')
        vsize, va, rsize, raw = struct.unpack_from('<IIII', data, at + 8)
        characteristics, = struct.unpack_from('<I', data, at + 36)
        out.append({'at': at, 'name': name, 'vsize': vsize, 'va': va,
                    'rsize': rsize, 'raw': raw, 'characteristics': characteristics})
    return dirs, sbase, out


def build_stub(stub_va, text_va, text_size, key, original_entry, gate_on_reason=True):
    """The entry trampoline.

    It decrypts only on DLL_PROCESS_ATTACH / process start (RDX == 1), because the
    loader calls the entry again for detach and a second XOR would re-encrypt the
    code under the CRT's feet. RCX/RDX/R8 carry the startup arguments and RBX is
    callee-saved, so all four are preserved around the work.
    """
    stub = bytearray()
    stub += b'\x53'                            # push rbx
    stub += b'\x51'                            # push rcx
    stub += b'\x52'                            # push rdx
    stub += b'\x41\x50'                       # push r8
    lea_at = len(stub)
    stub += b'\x48\x8D\x1D\x00\x00\x00\x00'  # lea rbx,[rip+0]
    stub += b'\x48\x81\xEB' + struct.pack('<I', (stub_va + lea_at + 7) & 0xFFFFFFFF)
    if gate_on_reason:
        stub += b'\x48\x83\xFA\x01'                          # cmp rdx, 1
        jne_at = len(stub)
        stub += b'\x75\x00'                                    # jne past decrypt
    else:
        jne_at = None
    stub += b'\x48\x89\xD9'                                  # mov rcx, rbx
    stub += b'\x48\x81\xC1' + struct.pack('<I', text_va)
    stub += b'\x48\xBA' + struct.pack('<Q', text_size)        # mov rdx, size
    stub += b'\xB0' + bytes([key])                             # mov al, key
    stub += b'\x30\x01'                                       # xor [rcx], al
    stub += b'\x48\xFF\xC1'                                  # inc rcx
    stub += b'\x48\xFF\xCA'                                  # dec rdx
    stub += b'\x75\xF6'                                       # jnz -10
    after = len(stub)
    if jne_at is not None:
        stub[jne_at + 1] = (after - (jne_at + 2)) & 0xFF
    stub += b'\x48\x89\xD8'                                  # mov rax, rbx
    stub += b'\x48\x05' + struct.pack('<I', original_entry & 0xFFFFFFFF)
    stub += b'\x41\x58'                                       # pop r8
    stub += b'\x5A'                                            # pop rdx
    stub += b'\x59'                                            # pop rcx
    stub += b'\x5B'                                            # pop rbx
    stub += b'\xFF\xE0'                                       # jmp rax
    return bytes(stub)


def pack(source, target, key):
    data = bytearray(open(source, 'rb').read())
    pe, = struct.unpack_from('<I', data, 0x3c)
    nsec, = struct.unpack_from('<H', data, pe + 6)
    optsz, = struct.unpack_from('<H', data, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from('<H', data, opt)
    if magic != 0x20b:
        raise SystemExit('only PE32+ is packed')
    entry, = struct.unpack_from('<I', data, opt + 16)
    image_size, = struct.unpack_from('<I', data, opt + 56)
    size_headers, = struct.unpack_from('<I', data, opt + 60)
    dirs, sbase, secs = sections(data, pe, nsec, opt, optsz)

    # The shipped image has its section names randomised, so the entry point is the
    # authority: the section that contains it is the code to pack.
    text = next((s for s in secs
                 if s['raw'] != 0 and s['va'] <= entry < s['va'] + max(s['vsize'], s['rsize'])), None)
    if text is None:
        text = next((s for s in secs if s['raw'] != 0 and (s['characteristics'] & 0x20000000)), None)
    if text is None or text['raw'] == 0:
        raise SystemExit('no executable section to pack')

    if sbase + (nsec + 1) * 40 > size_headers:
        raise SystemExit('no room for another section header')

    # The loader applies base relocations to the code before it runs, so the memory
    # it maps is not the file's bytes and decrypting would wipe those relocations.
    # The image is pinned instead: ASLR off, relocation directory emptied, so the
    # mapped bytes are exactly the file's and the stub's XOR is exact.
    dll_characteristics, = struct.unpack_from('<H', data, opt + 70)
    struct.pack_into('<H', data, opt + 70, dll_characteristics & ~0x0040)   # no DYNAMIC_BASE
    struct.pack_into('<II', data, dirs + 5 * 8, 0, 0)                        # no relocations
    # Bind the plaintext to the image: FNV-1a of the first 256 code bytes goes into
    # the DOS header's reserved words, which nothing else uses and the loader ignores.
    # The runtime hashes its own code through the VM and compares; a patched page
    # fails the comparison even though file and memory are both encrypted/decrypted.
    span = text['vsize'] or text['rsize']
    sample = min(256, span)
    digest = 1469598103934665603
    for index in range(sample):
        digest ^= data[text['raw'] + index]
        digest = (digest * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    struct.pack_into('<Q', data, 0x28, digest)

    # Encrypt the file bytes of .text.
    for offset in range(span):
        data[text['raw'] + offset] ^= key

    # .text must be writable for the stub; RX becomes RWX.
    struct.pack_into('<I', data, text['at'] + 36, text['characteristics'] | 0xE0000020)

    new_va = align(max(s['va'] + max(s['vsize'], s['rsize']) for s in secs), 0x1000)
    raw_at = align(len(data), 0x200)
    characteristics, = struct.unpack_from('<H', data, pe + 22)
    is_dll = (characteristics & 0x2000) != 0
    stub = build_stub(new_va, text['va'], span, key, entry, gate_on_reason=is_dll)
    raw_size = align(len(stub), 0x200)
    data += b'\0' * (raw_at - len(data))
    data += stub + b'\0' * (raw_size - len(stub))

    # The section is the one landmark left if it keeps a fixed name. Eight random
    # lowercase letters, different every build.
    name = ('.' + ''.join(chr(97 + b % 26) for b in os.urandom(7))).encode('latin1')[:8].ljust(8, b'\0')
    header = bytearray(40)
    header[0:8] = name
    struct.pack_into('<I', header, 8, len(stub))
    struct.pack_into('<I', header, 12, new_va)
    struct.pack_into('<I', header, 16, raw_size)
    struct.pack_into('<I', header, 20, raw_at)
    struct.pack_into('<I', header, 36, 0x60000020)
    at = sbase + nsec * 40
    if any(data[at:at + 40]):
        raise SystemExit('section header slot is not empty')
    data[at:at + 40] = header

    struct.pack_into('<H', data, pe + 6, nsec + 1)
    struct.pack_into('<I', data, opt + 16, new_va)
    struct.pack_into('<I', data, opt + 56, align(new_va + raw_size, 0x1000))

    open(target, 'wb').write(data)
    return new_va, len(stub)


if __name__ == '__main__':
    if len(sys.argv) != 4:
        raise SystemExit('usage: pe_pack.py <in.exe> <out.exe> <key 0-255>')
    key = int(sys.argv[3], 0) & 0xff
    stub_va, stub_size = pack(sys.argv[1], sys.argv[2], key)
    print(f'packed {sys.argv[2]} entry=0x{stub_va:x} stub={stub_size}B key=0x{key:02x}')

#!/usr/bin/env python3
"""Read a Windows minidump and report what faulted.

Prints the exception record, the module that contains the faulting address (if
any), and a rough backtrace for the faulting thread built by scanning its stack
image for values that land inside a loaded module.

Usage: python tools/dumpinfo.py <file.dmp> [<file.dmp> ...]
"""

import os
import struct
import sys

ThreadListStream = 3
ModuleListStream = 4
ExceptionStream = 6


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def parse(path):
    data = open(path, "rb").read()

    if data[:4] != b"MDMP":
        raise ValueError("not a minidump")

    count = u32(data, 8)
    directory = u32(data, 12)

    streams = {}
    for index in range(count):
        entry = directory + index * 12
        kind, size, rva = u32(data, entry), u32(data, entry + 4), u32(data, entry + 8)
        streams.setdefault(kind, (size, rva))

    return data, streams


def read_string(data, rva):
    length = u32(data, rva)
    return data[rva + 4:rva + 4 + length].decode("utf-16-le", "replace")


def modules(data, streams):
    if ModuleListStream not in streams:
        return []
    _, rva = streams[ModuleListStream]
    count = u32(data, rva)
    found = []
    for index in range(count):
        entry = rva + 4 + index * 108
        base = u64(data, entry)
        size = u32(data, entry + 8)
        try:
            name = read_string(data, u32(data, entry + 20))
        except Exception:
            name = "<unreadable>"
        found.append((base, size, name))
    found.sort()
    return found


def threads(data, streams):
    if ThreadListStream not in streams:
        return []
    _, rva = streams[ThreadListStream]
    count = u32(data, rva)
    found = []
    for index in range(count):
        entry = rva + 4 + index * 48
        found.append({
            "id": u32(data, entry),
            "stack_start": u64(data, entry + 24),
            "stack_size": u32(data, entry + 32),
            "stack_rva": u32(data, entry + 36),
        })
    return found


def container(address, table):
    for base, size, name in table:
        if base <= address < base + size:
            return name, address - base
    return None, None


def describe(path):
    data, streams = parse(path)
    table = modules(data, streams)
    print("=" * 78)
    print(os.path.basename(path), "-", len(data), "bytes,", len(table), "modules")

    if ExceptionStream not in streams:
        print("  no exception stream: this dump was not taken during a crash")
    else:
        _, rva = streams[ExceptionStream]
        thread_id = u32(data, rva)
        code = u32(data, rva + 8)
        flags = u32(data, rva + 12)
        address = u64(data, rva + 24)
        params = u32(data, rva + 32)
        values = [u64(data, rva + 40 + index * 8) for index in range(min(params, 2))]

        print("  exception   : 0x%08X  (thread %d)" % (code, thread_id))
        print("  address     : 0x%016X" % address)
        if values:
            print("  parameters  : " + ", ".join("0x%016X" % value for value in values))

        name, offset = container(address, table)
        if name:
            print("  location    : %s + 0x%X" % (name, offset))
        else:
            print("  location    : NOT inside any loaded module -- unbacked, freed or corrupted memory")

        # For an access violation the first parameter is the access type, not
        # an address: 0 read, 1 write, 8 execute (DEP).  Reading it as a
        # pointer is how an execute fault gets misreported as a bad write.
        access = {0: "read", 1: "write", 8: "EXECUTE (DEP)"}.get(values[0] if values else -1, "unknown")
        print("  access type : %s" % access)
        if access == "EXECUTE (DEP)":
            print("                -> the CPU was told to run code at that address;")
            print("                   a return, call or jump landed on non-code memory")
        elif access == "write":
            print("                -> a store went to a bad address")
        elif access == "read":
            print("                -> a load came from a bad address")

        stack = next((t for t in threads(data, streams) if t["id"] == thread_id), None)
        if stack and stack["stack_size"] and stack["stack_rva"]:
            lo = stack["stack_start"]
            image = data[stack["stack_rva"]:stack["stack_rva"] + stack["stack_size"]]
            hits = []
            for offset in range(0, len(image) - 8, 8):
                value = struct.unpack_from("<Q", image, offset)[0]
                hit, at = container(value, table)
                if hit:
                    hits.append((lo + offset, hit, at))
            print("  returning through (nearest frame last):")
            for _, hit, at in hits[:12]:
                print("    %s + 0x%X" % (hit, at))
            if not hits:
                print("    no module return addresses on the faulting stack")

    print("  modules near the fault:")
    if ExceptionStream in streams:
        _, rva = streams[ExceptionStream]
        address = u64(data, rva + 24)
        near = sorted(table, key=lambda m: abs(m[0] - address))[:4]
        for base, size, name in near:
            print("    0x%012X  %-10d %s" % (base, size, os.path.basename(name)))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    for path in sys.argv[1:]:
        try:
            describe(path)
        except Exception as error:
            print(path, "-", error)
    return 0


if __name__ == "__main__":
    sys.exit(main())

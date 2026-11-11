"""Electron asar reader. Layout: u32 4 | u32 header_size | u32 header_size-4 | u32 json_len | json | padding."""
import json, struct, sys

def load(path):
    f = open(path, "rb")
    magic, header_size, _pad, json_len = struct.unpack("<IIII", f.read(16))
    header = json.loads(f.read(json_len).decode("utf-8", "replace"))
    return f, header, 8 + header_size

def walk(node, prefix=""):
    for name, child in node.get("files", {}).items():
        path = prefix + "/" + name if prefix else name
        if "files" in child:
            yield from walk(child, path)
        else:
            yield path, child

f, header, base = load(sys.argv[1])
mode = sys.argv[2] if len(sys.argv) > 2 else "list"
entries = list(walk(header))
if mode == "list":
    print("  entries: %d  data base: %#x" % (len(entries), base))
    for path, meta in entries:
        if len(sys.argv) > 3 and sys.argv[3].lower() not in path.lower():
            continue
        print("   %10d %s" % (meta.get("size", 0), path))
else:
    meta = dict(entries)[sys.argv[3]]
    f.seek(base + int(meta["offset"]))
    sys.stdout.buffer.write(f.read(meta["size"]))

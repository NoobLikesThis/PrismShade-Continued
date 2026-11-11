"""ASCII + UTF-16LE string extraction with a minimum length, written to a file."""
import re, sys
path, out = sys.argv[1], sys.argv[2]
minlen = int(sys.argv[3]) if len(sys.argv) > 3 else 6
d = open(path, "rb").read()
seen = set()
with open(out, "w", encoding="utf-8", errors="replace") as f:
    for m in re.finditer(rb"[\x20-\x7e]{%d,}" % minlen, d):
        t = m.group().decode()
        if t not in seen:
            seen.add(t)
            f.write("%08x %s\n" % (m.start(), t[:300]))
    for m in re.finditer(rb"(?:[\x20-\x7e]\x00){%d,}" % minlen, d):
        t = m.group().decode("utf-16-le", "ignore")
        if t not in seen:
            seen.add(t)
            f.write("%08x %s\n" % (m.start(), t[:300]))
print("  %s -> %d strings" % (out, len(seen)))

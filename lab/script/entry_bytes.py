#!/usr/bin/env python3
# entry_bytes.py VALORES: for each "probe: entry xN=V" line (reconstruct_frames.py), copies the byte lines of
# regs-at-crash for the register with the same value V, as "probe: entry xN=V +0xOO: bytes". On 2026-10-30 the
# investigation asked for "the field at offset 0x56 of x0 at the entry". The bytes were in the x28 lines, and the model
# did not see that x28 kept x0.
import re, sys

path = sys.argv[1]
lines = open(path, encoding="utf-8", errors="replace").read().split("\n")
entries = {}
for l in lines:
    m = re.search(r"probe: entry (x\d+)=([0-9a-f]+)\b", l)
    if m:
        entries.setdefault(int(m.group(2), 16), m.group(1))
out = []
for l in lines:
    m = re.search(r"probe: reg (x\d+)=([0-9a-f]+) (\+0x[0-9a-f]+: .*)$", l)
    if m and int(m.group(2), 16) in entries:
        arg = entries[int(m.group(2), 16)]
        out.append("probe: entry %s=%s %s (the same as %s at the crash)" % (arg, m.group(2), m.group(3).strip(), m.group(1)))
if out:
    open(path, "a").write("\n".join(out) + "\n")
print("%d entry byte lines" % len(out))

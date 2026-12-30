#!/usr/bin/env python3
# crash_history.py LOG: the last change of a block (probe "mem-changes") that covers the game address of the crash,
# as one "probe:" line for valores.txt. Nothing when the log has no crash on a game address or no block change.
# On 2026-10-29 the Mac's Z-A read 0x18f7a5010 in a free block, and nothing told if that memory had been freed.
import re, sys

text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
m = re.search(r"game address ([0-9a-f]+)", text)
if not m:
    sys.exit(0)
a = int(m.group(1), 16)
last, n = None, 0
for l in text.split("\n"):
    c = re.search(r"probe: mem set ([0-9a-f]+) size ([0-9a-f]+) state ([0-9a-f]+) perm ([0-9a-f]+)", l)
    if not c:
        continue
    n += 1
    lo, size = int(c.group(1), 16), int(c.group(2), 16)
    if lo <= a < lo + size:
        last = l.strip()
if not n:
    sys.exit(0)
if last:
    print("probe: the crash address %x was last changed by: %s" % (a, re.sub(r"^\[[^]]*\]\s*probe: ", "", last)))
else:
    print("probe: the crash address %x: none of the %d block changes covers it (the runtime never mapped it)" % (a, n))

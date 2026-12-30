#!/usr/bin/env python3
# pcs_needed.py RUN_DIR/investigacao.json: the game addresses where the investigation asks for a register ("w9 at
# e2b6164", "x8 at 0xe2b6190"), with the next instruction of each, as hex with commas for SNX_PROBE_PCS (pcs-at.patch).
# The hook logs the registers before the instruction, so the address + 4 gives the value that the instruction wrote.
# Nothing printed when the investigation asks for no register at an address.
import json, os, re, sys

need = json.load(open(sys.argv[1])).get("values_needed") or []
pcs = set()
for v in need:
    if not re.search(r"\b[wx]([0-9]|[12][0-9]|30)\b|\bsp\b|return value", str(v)):
        continue
    for a in re.findall(r"\bat (?:0x)?([0-9a-f]{6,12})\b", str(v)):
        addr = int(a, 16)
        # If the condition specifies entry, probe only at the function entry point
        if re.search(r"\bentry\b", str(v)):
            pcs.add(addr)
        else:
            pcs.update((addr, addr + 4))
# Keep only the addresses that the disassembly of the run shows. Without disasm.txt, keep all of them.
disasm = os.path.join(os.path.dirname(sys.argv[1]), "disasm.txt")
if os.path.exists(disasm):
    known = set(int(a, 16) for a in re.findall(r"(?m)^\s*([0-9a-f]+):", open(disasm).read()))
    pcs = set(p for p in pcs if p in known)
print(",".join("%x" % p for p in sorted(pcs)[:32]))

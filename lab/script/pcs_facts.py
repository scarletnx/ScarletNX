#!/usr/bin/env python3
# pcs_facts.py MEDICAO_LOG PCS [CALLER]: the "probe: at pc" lines of step 6d (pcs-at.patch) as facts that a model can use.
# CALLER (optional, hex, "caller" of investigacao.json) is the call that the first frame returns to: it says if it ran.
# On 2026-10-30 the investigation got 30 lines of raw registers and asked for the same values again: it did not see
# which addresses ran, nor what each instruction wrote. This prints, for the first pass of the thread that hit first:
#   - the listed addresses that ran, and those that never ran
#   - for an address that ran and whose next address never ran: the code left the straight path there
#   - for an address and its next address that both ran: the registers that the instruction changed
#   - the registers at each address that ran
import re, sys

log, pcs = sys.argv[1], [int(a, 16) for a in sys.argv[2].split(",") if a]
caller = int(sys.argv[3], 16) if len(sys.argv) > 3 and sys.argv[3] else None
regs = {}
for line in open(log, encoding="utf-8", errors="replace"):
    m = re.search(r"probe: at pc ([0-9a-f]+)\s+(?:thread \S+:)?(.*)", line)
    if not m:
        continue
    pc = int(m.group(1), 16)
    d = regs.setdefault(pc, {})
    for k, v in re.findall(r"\b(x\d+|sp|nzcv)=([0-9a-f]+)", m.group(2)):
        d.setdefault(k, v)   # the first pass only
ran = [p for p in pcs if p in regs]
never = [p for p in pcs if p not in regs]
print("measured path (step 6d, the hook before each listed instruction):")
print("- these listed addresses ran: %s" % (", ".join("%x" % p for p in ran) or "none"))
print("- these listed addresses never ran: %s" % (", ".join("%x" % p for p in never) or "none"))
if caller is not None:
    print("- the cited caller at %x %s" % (caller, "ran" if caller in regs else "never ran" if caller in pcs
                                           else "is not in the listed addresses, so it was not measured"))
for p in ran:
    if p + 4 in pcs and p + 4 not in regs:
        print("- the instruction at %x ran, and the code never reached %x: it branched away, or it called a function "
              "that did not return" % (p, p + 4))
    if p + 4 in regs:
        a, b = regs[p], regs[p + 4]
        ch = ["%s %s -> %s" % (k, a[k], b[k]) for k in a if k in b and a[k] != b[k]]
        print("- the instruction at %x changed: %s" % (p, ", ".join(ch) or "no register"))
for p in ran:
    r = regs[p]
    print("- registers before %x: %s" % (p, " ".join("%s=%s" % (k, r[k]) for k in sorted(r, key=lambda k: (len(k), k)))))

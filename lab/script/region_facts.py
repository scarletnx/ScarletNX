#!/usr/bin/env python3
# region_facts.py MEDICAO_LOG: the svcGetInfo answers of the memory-svcs probe with their Switchbrew names, and the size
# of each region in GiB. On 2026-10-30 the values were only numbers ("id0=3 out=200000000"), and no model saw which
# region of the game's address space each one was.
import re, sys

NAMES = {0: "CoreMask", 1: "PriorityMask", 2: "AliasRegionAddress", 3: "AliasRegionSize", 4: "HeapRegionAddress",
         5: "HeapRegionSize", 6: "TotalMemorySize", 7: "UsedMemorySize", 12: "AslrRegionAddress", 13: "AslrRegionSize",
         14: "StackRegionAddress", 15: "StackRegionSize", 16: "SystemResourceSizeTotal",
         17: "SystemResourceSizeUsed", 21: "TotalNonSystemMemorySize", 22: "UsedNonSystemMemorySize"}
# the sizes of the console's regions for a 39-bit address space (Switchbrew, and Horizon's KAddressSpaceInfo table),
# so that a model can compare what the runtime reports with what a game gets on the console
CONSOLE = {3: 0x1000000000, 5: 0x180000000, 13: 0x7FF8000000, 15: 0x80000000}
seen = {}
for line in open(sys.argv[1], encoding="utf-8", errors="replace"):
    m = re.search(r"probe: svcGetInfo id0=(\d+) handle=ffff8001 id1=0 -> 0 out=([0-9a-f]+)", line)
    if m and int(m.group(1)) in NAMES:
        seen.setdefault(int(m.group(1)), int(m.group(2), 16))
if seen:
    print("memory that the runtime reports to the game (svcGetInfo, Switchbrew names, first answer):")
    for k in sorted(seen):
        v = seen[k]
        size = " (%.2f GiB)" % (v / 2 ** 30) if "Size" in NAMES[k] else ""
        if k in CONSOLE:
            size += ", on the console with a 39-bit address space: %.2f GiB" % (CONSOLE[k] / 2 ** 30)
        print("- %s = 0x%x%s" % (NAMES[k], v, size))

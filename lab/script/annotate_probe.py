#!/usr/bin/env python3
# annotate_probe.py FILE: adds a name to each "probe: svcGetInfo id0=N" line of FILE, in place.
# The ids are the InfoType of svcGetInfo, as Switchbrew lists them. On 2026-10-29 the generator read the bare numbers
# and lost its answer guessing what id0=4 meant.
import re, sys

NAMES = {0: "CoreMask", 1: "PriorityMask", 2: "AliasRegionAddress", 3: "AliasRegionSize", 4: "HeapRegionAddress",
         5: "HeapRegionSize", 6: "TotalMemorySize", 7: "UsedMemorySize", 8: "DebuggerAttached", 9: "ResourceLimit",
         10: "IdleTickCount", 11: "RandomEntropy", 12: "AslrRegionAddress", 13: "AslrRegionSize",
         14: "StackRegionAddress", 15: "StackRegionSize", 16: "SystemResourceSizeTotal",
         17: "SystemResourceSizeUsed", 18: "ProgramId", 19: "InitialProcessIdRange",
         20: "UserExceptionContextAddress", 21: "TotalNonSystemMemorySize", 22: "UsedNonSystemMemorySize",
         23: "IsApplication", 24: "FreeThreadCount", 25: "ThreadTickCount", 26: "IsSvcPermitted",
         27: "IoRegionHint", 28: "AliasRegionExtraSize"}
# Horizon kernel results (module 1): the description is (result >> 9) & 0x1fff. On 2026-10-29 a failed
# svcMapPhysicalMemory showed only "-> 10801" (LimitReached)
KERNEL = {7: "OutOfSessions", 14: "InvalidArgument", 33: "NotImplemented", 54: "StopProcessingException",
          57: "NoSynchronizationObject", 59: "TerminationRequested", 70: "NoEvent", 101: "InvalidSize",
          102: "InvalidAddress", 103: "OutOfResource", 104: "OutOfMemory", 105: "OutOfHandles",
          106: "InvalidCurrentMemory", 108: "InvalidNewMemoryPermission", 110: "InvalidMemoryRegion",
          112: "InvalidPriority", 113: "InvalidCoreId", 114: "InvalidHandle", 115: "InvalidPointer",
          116: "InvalidCombination", 117: "TimedOut", 118: "Cancelled", 119: "OutOfRange", 120: "InvalidEnumValue",
          121: "NotFound", 122: "Busy", 123: "SessionClosed", 124: "NotHandled", 125: "InvalidState",
          126: "ReservedUsed", 127: "NotSupported", 128: "Debug", 129: "NoThread", 130: "UnknownThread",
          131: "PortClosed", 132: "LimitReached", 133: "InvalidMemoryPool", 258: "ReceiveListBroken",
          259: "OutOfAddressSpace", 260: "MessageTooLarge", 520: "InvalidProcessId", 521: "InvalidThreadId",
          522: "InvalidId", 523: "ProcessTerminated"}


def result_name(mm):
    v = int(mm.group(1), 16)
    if v and (v & 0x1ff) == 1 and ((v >> 9) & 0x1fff) in KERNEL:
        return "-> %s (%s)" % (mm.group(1), KERNEL[(v >> 9) & 0x1fff])
    return mm.group(0)


path = sys.argv[1]
out = []
for line in open(path, encoding="utf-8", errors="replace"):
    m = re.search(r"svcGetInfo id0=(\d+)\b(?! \()", line)
    if m and int(m.group(1)) in NAMES:
        line = line.replace(m.group(0), "%s (%s)" % (m.group(0), NAMES[int(m.group(1))]), 1)
    # a size or an address in hex also in GiB or MiB: on 2026-10-29 the generator read out=cc500000 as 8 GiB
    def human(mm):
        v = int(mm.group(2), 16)
        if v < 1 << 20 or "[" in mm.group(0):
            return mm.group(0)
        txt = ("%.2f GiB" % (v / (1 << 30))) if v >= 1 << 30 else ("%.1f MiB" % (v / (1 << 20)))
        return "%s=%s [%s]" % (mm.group(1), mm.group(2), txt)
    if "probe:" in line and " (" not in line.split("->", 1)[-1][:12]:
        line = re.sub(r"-> ([0-9a-f]+)\b", result_name, line, count=1)
    if "probe:" in line and "RandomEntropy" not in line:
        line = re.sub(r"\b(out|size|addr)=([0-9a-f]+)\b(?! \[)", human, line)
    out.append(line)
open(path, "w").write("".join(out))

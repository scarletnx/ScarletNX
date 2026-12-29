#!/usr/bin/env python3
# memoria.py LOG [SECONDS]: the memory timeline before the failure of a game log, as short facts, one a line.
# On 2026-11-02 the Z-A failed 5 rounds in a row on a GPU out-of-memory on the iPhone. Each plan pointed at the guest
# memory. A person found the cause by hand: the read of what grew in the seconds before the failure (the descriptor
# pools went from 5 to 15 in 0.3 s, and MoltenVK backs each one with Metal memory that VMA does not count).
# It reads these lines from the SECONDS (10) before the failure:
#   probe: heap N usage U MiB of B, VMA blocks V MiB, allocations A, descriptor pools P   (vma-heaps, each second)
#     on iOS since 2026-11-02 also ", footprint F MiB, free M MiB": the memory of the process as jetsam counts it
#   probe: descriptor pool N made (...)                                                    (vma-heaps)
#   probe: oom heap N: usage U MiB, budget B MiB, VMA blocks n (V MiB), allocations n (A MiB), heap size S MiB
#   vulkan: out of memory, heap N (device local): use U MiB, ... (the same, from the runtime since bb0ba146)
#   resources: footprint F MiB, may still take M MiB, Metal X of Y MiB, ...               (iOS, each 5 s)
#   [console] [mvk-error] VK_ERROR_OUT_OF_DEVICE_MEMORY: ... of size N bytes.             (the app console, at the end)
#   probe: vk alloc ...; device memory of VMA D MiB, images alive I MiB; ...            (vk-allocs, each big allocation)
#   probe: vk ring R of slot S from A to B MiB for K KiB ...; the slot keeps N dead objects, X MiB of memory, ...;
#     rings of all slots T MiB                                                            (vk-allocs, each ring growth)
#     The planner saw no use of the GPU memory before 2026-11-04: VMA held 1830 MiB at the cutscene's death, of which the
#     images alive were 655 MiB and the rings 480 MiB, and each plan went to the descriptor pools
# The failure is the first "probe: oom", "vulkan: out of memory", Vulkan out-of-memory, FATAL, crash or abort line. With none, the end of the log.
# Prints nothing when the log has none of these lines.
import re, sys

TS = re.compile(r"^\[\s*([0-9]+(?:\.[0-9]+)?)\]\s*(.*)")
HEAP = re.compile(r"probe: heap (\d+) usage (\d+) MiB of (\d+), VMA blocks (\d+) MiB, allocations (\d+), descriptor pools (\d+)"
                  r"(?:, footprint (\d+) MiB(?:, free (\d+) MiB)?)?")
POOL = re.compile(r"probe: descriptor pool (\d+) made")
# the probe of the lab (vma-heaps before 2026-11-02), and the runtime's own report since bb0ba146 (device.c)
OOM = re.compile(r"(?:probe: oom heap (\d+)|vulkan: out of memory, heap (\d+)(?: \(device local\))?): (?:usage|use) (\d+) MiB, "
                 r"budget (\d+) MiB, VMA blocks (\d+) \((\d+) MiB\), allocations (\d+) \((\d+) MiB\), heap size (\d+) MiB")
OOM_POOLS = re.compile(r"(?:probe: oom|vulkan: out of memory) with (\d+) descriptor pools")
RES = re.compile(r"resources: footprint (\d+) MiB, may still take (\d+) MiB, Metal (\d+) of (\d+) MiB")
FAIL = re.compile(r"probe: oom|vulkan: out of memory|VK_ERROR_OUT_OF_DEVICE_MEMORY|FATAL|Crash \(signal|Shutdown: abort")
MVK_OOM = re.compile(r"VK_ERROR_OUT_OF_DEVICE_MEMORY: vkAllocateMemory\(\).* of size (\d+) bytes")


def peak_footprint(path, end=None, secs=10.0):
    """(the peak footprint of the probe lines in the secs before end, end). With no end, end is the failure of this log:
    its first FAIL line, or its last line. The peak is None when the window has no footprint. veredito.py compares the
    peak of the run with a patch in the window of the base run (2026-11-03)."""
    rows = [(float(m.group(1)), m.group(2)) for m in map(TS.match, open(path, encoding="utf-8", errors="replace")) if m]
    if not rows:
        return None, end
    if end is None:
        end = next((t for t, s in rows if FAIL.search(s)), rows[-1][0])
    fp = [int(m.group(7)) for t, s in rows if end - secs <= t <= end and (m := HEAP.search(s)) and m.group(7)]
    return (max(fp) if fp else None), end


def burst_peak(path, after=5.0):
    """The peak footprint in the burst of the scene: from the first probe sample where the descriptor pools grow by 20
    or more, or the VMA blocks by 400 MiB or more, against the sample before, to after s later. None with no burst: the
    run did not reach the scene. A window by time took the peak before the burst of a run whose burst came later, and
    the verdict saw a cut that was not there (2026-11-03: 2506 MiB in a run with 4 pools, against 3947 MiB)."""
    rows = []
    for m in map(TS.match, open(path, encoding="utf-8", errors="replace")):
        if m and (h := HEAP.search(m.group(2))) and h.group(7):
            rows.append((float(m.group(1)), int(h.group(4)), int(h.group(6)), int(h.group(7))))
    for (t0, vma0, pools0, _), (t, vma, pools, _) in zip(rows, rows[1:]):
        if pools - pools0 >= 20 or vma - vma0 >= 400:
            fp = [f for tt, _, _, f in rows if t0 <= tt <= t + after]
            return max(fp), t
    return None, None


CENA_MIB = 3000   # the footprint where the cutscene starts: about 2.5 GiB before it, about 4.1 GiB at the kill
FP_ANY = re.compile(r"footprint (\d+) MiB")


def scene(path):
    """The cutscene of a run, measured from its start: (the time where the footprint first reaches CENA_MIB, the end of
    the log or the failure, the footprint samples as (t, MiB)). None when the footprint never gets there. A run that dies
    by memory caps its peak near the limit of the phone, with or without a change, so the peak alone cannot tell a cut.
    The time after the start of the scene, and the footprint at a fixed time after it, can (2026-11-04). The samples
    come from each line with a footprint: the probe each 1.2 s, the resources line each second, the floor lines."""
    samples, all_rows = [], []
    for m in map(TS.match, open(path, encoding="utf-8", errors="replace")):
        if not m:
            continue
        t, text = float(m.group(1)), m.group(2)
        all_rows.append((t, text))
        if (f := FP_ANY.search(text)):
            samples.append((t, int(f.group(1))))
    if not all_rows:
        return None
    end = next((t for t, s in all_rows if FAIL.search(s)), all_rows[-1][0])
    start = next((t for t, f in samples if f >= CENA_MIB and t <= end), None)
    return (start, end, samples) if start is not None else None


def footprint_at(samples, t):
    """The footprint of the last sample at or before t, None before the first."""
    got = [f for tt, f in samples if tt <= t]
    return got[-1] if got else None


PERF = re.compile(r"perf: ([0-9.]+) frames a second over ([0-9.]+) s")


def scene_perf(path):
    """The frame rate of the cutscene of a run: (its first second, its last second, the mean fps, the mean frame time
    in ms). The window is the one of scene(). The means come from the "perf: N frames a second over S s" lines with a
    time in the window: the frames are the sum of N times S, the seconds the sum of S. The mean frame time is the
    seconds over the frames. None when scene() is None. The means are None when the window has no perf line (M648)."""
    s = scene(path)
    if s is None:
        return None
    start, end, _ = s
    frames = secs = 0.0
    for m in map(TS.match, open(path, encoding="utf-8", errors="replace")):
        if m and start <= float(m.group(1)) <= end and (p := PERF.search(m.group(2))):
            frames += float(p.group(1)) * float(p.group(2))
            secs += float(p.group(2))
    return (start, end, frames / secs if secs else None, 1000.0 * secs / frames if frames else None)


def growth(series, frac=0.1):
    """series: [(t, v)] in time order. Returns (v_from, v1, t_from, t_to) of a rise, or None with no rise.
    t_from is the last sample still near the first value, t_to the first sample near the last value (frac of the
    change): the 1 s samples of heap 0 go up and down by a few MiB, and that is not the growth. v_from is the value at
    t_from, the value just before the growth."""
    if len(series) < 2:
        return None
    v0, v1 = series[0][1], series[-1][1]
    if v1 <= v0:
        return None
    tol = (v1 - v0) * frac
    k = next(i for i, (_, v) in enumerate(series) if v >= v1 - tol)
    near0 = [(t, v) for t, v in series[:k] if v <= v0 + tol]
    t_from, v_from = near0[-1] if near0 else series[0]
    if v1 <= v_from:
        return None
    return v_from, v1, t_from, series[k][0]


def say(name, g, unit=""):
    v0, v1, a, b = g
    u = " " + unit if unit else ""
    return "%s %d to %d%s (%+d%s) in %.2f s (%.2f to %.2f s)" % (name, v0, v1, u, v1 - v0, u, b - a, a, b)


ALLOC = re.compile(r"probe: vk alloc .*?device memory of VMA (\d+) MiB, images alive (\d+) MiB")
RING = re.compile(r"probe: vk ring (\w+) of slot (\d+) from (\d+) to (\d+) MiB for (\d+) KiB.*?keeps (\d+) dead objects, "
                  r"(\d+) MiB of memory.*?rings of all slots (\d+) MiB")


def main():
    path = sys.argv[1]
    secs = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0
    rows, console = [], []
    for line in open(path, encoding="utf-8", errors="replace"):
        m = TS.match(line)
        if m:
            rows.append((float(m.group(1)), m.group(2)))
        elif line.startswith("[console]"):
            console.append(line.rstrip("\n"))
    if not rows:
        return
    t_fail = next((t for t, s in rows if FAIL.search(s)), None)
    end = t_fail if t_fail is not None else rows[-1][0]
    win = [(t, s) for t, s in rows if end - secs <= t <= end]
    heaps, pools, ooms, res, oom_pools, proc = {}, [], {}, [], None, []
    for t, s in win:
        if (m := HEAP.search(s)):
            heaps.setdefault(int(m.group(1)), []).append((t, *map(int, m.groups()[1:6])))
            if m.group(7) is not None:   # (t, footprint, free or None), each second
                proc.append((t, int(m.group(7)), int(m.group(8)) if m.group(8) is not None else None))
        elif (m := POOL.search(s)):
            pools.append((t, int(m.group(1))))
        elif (m := OOM.search(s)):
            g = m.groups()
            ooms.setdefault(int(g[0] if g[0] is not None else g[1]), (t, *map(int, g[2:])))
        elif (m := OOM_POOLS.search(s)):
            oom_pools = oom_pools or (t, int(m.group(1)))
        elif (m := RES.search(s)):
            res.append((t, *map(int, m.groups())))
    mvk = [int(m.group(1)) for l in console if (m := MVK_OOM.search(l))]
    # these come at a burst, not each second: the last one before the end, and the ring growths of the last 30 s
    # (the rings of the cutscene grew 20 s before its death, out of the window of 10 s)
    allocs = [(t, int(m.group(1)), int(m.group(2))) for t, s in rows if t <= end and (m := ALLOC.search(s))]
    rings = [(t, *m.groups()) for t, s in rows if end - 30 <= t <= end and (m := RING.search(s))]
    out = []
    # what the GPU memory of VMA holds by use: images, rings, and the rest (buffers, readback)
    if allocs:
        t, vma, img = allocs[-1]
        r_all = int(rings[-1][8]) if rings else None
        out.append("memory: at %.2f s VMA holds %d MiB: images alive %d MiB, %s" % (
            t, vma, img, "rings of all slots %d MiB, the rest (buffers, readback) %d MiB" % (r_all, vma - img - r_all)
            if r_all is not None else "the rest (rings, buffers, readback) %d MiB" % (vma - img)))
    # each ring that grew, with what its slot keeps dead: a ring doubles for one request
    for t, name, slot, a, b, kib, dead_n, dead_mib, r_all in rings[-4:]:
        out.append("memory: at %.2f s ring %s of slot %s grew from %s to %s MiB for a request of %d KiB; the slot keeps "
                   "%s dead objects (%s MiB); rings of all slots %s MiB" % (t, name, slot, a, b, int(kib), dead_n, dead_mib, r_all))
    # the descriptor pools: the count of the samples of heap 0, then each pool made, then the count at the oom
    ps = [(t, p) for t, _, _, _, _, p in heaps.get(0, [])] + pools + ([oom_pools] if oom_pools else [])
    ps.sort()
    if (g := growth(ps, 0)):
        # each "made" line is the growth itself: the growth starts at the first pool above the count before it
        first = next((t for t, n in pools if n > g[0]), None)
        if first is not None:
            g = (g[0], g[1], first, g[3])
        out.append("memory: " + say("descriptor pools", g) + (", %d pools made in the last 10 s" % len(pools) if pools else ""))
    for h in sorted(set(heaps) | set(ooms)):
        sm = heaps.get(h, [])   # (t, usage, of, vma, allocs, pools)
        o = ooms.get(h)          # (t, usage, budget, vma_n, vma_mib, alloc_n, alloc_mib, size)
        use = [(t, u) for t, u, _, _, _, _ in sm] + ([(o[0], o[1])] if o else [])
        vma = [(t, v) for t, _, _, v, _, _ in sm] + ([(o[0], o[4])] if o else [])
        cnt = [(t, a) for t, _, _, _, a, _ in sm] + ([(o[0], o[5])] if o else [])
        outv = [(t, u - v) for (t, u), (_, v) in zip(use, vma)]
        for name, ser, unit in (("usage", use, "MiB"), ("VMA blocks", vma, "MiB"), ("allocations", cnt, ""),
                                ("memory outside VMA (usage minus VMA blocks)", outv, "MiB")):
            if (g := growth(ser)):
                out.append("memory: heap %d %s" % (h, say(name, g, unit)))
        if outv and not growth(outv):
            out.append("memory: heap %d memory outside VMA (usage minus VMA blocks) %d MiB, with no growth" % (h, outv[-1][1]))
        if o:
            out.append("memory: at the failure (%.2f s) heap %d usage %d MiB of a budget of %d MiB (%d%%), heap size %d MiB, "
                       "VMA blocks %d (%d MiB), VMA allocations %d (%d MiB)"
                       % (o[0], h, o[1], o[2], 100 * o[1] // max(1, o[2]), o[7], o[3], o[4], o[5], o[6]))
    if proc:
        # the probe gives the memory of the process each second: the footprint that grew, and the free memory that fell
        if (g := growth([(t, f) for t, f, _ in proc])):
            out.append("memory: " + say("process footprint (probe, each second)", g, "MiB"))
        free = [(t, m) for t, _, m in proc if m is not None]
        if (g := growth([(t, -m) for t, m in free])):
            out.append("memory: " + say("free memory of the process (probe, each second)", (-g[0], -g[1], g[2], g[3]), "MiB"))
        t, f, m = proc[-1]
        out.append("memory: at %.2f s (the last probe line) footprint %d MiB%s" % (
            t, f, ", the OS may still give %d MiB" % m if m is not None else ""))
    if res:
        for name, i in (("process footprint", 1), ("Metal memory", 3)):
            if (g := growth([(r[0], r[i]) for r in res])):
                out.append("memory: " + say(name, g, "MiB"))
        r = res[-1]
        out.append("memory: at %.2f s footprint %d MiB, the OS may still give %d MiB, Metal %d of %d MiB" % r)
    if mvk:
        sizes = {}
        for b in mvk:
            sizes[b] = sizes.get(b, 0) + 1
        out.append("memory: MoltenVK could not allocate device memory %d times (app console): %s" % (
            len(mvk), ", ".join("%d MiB x%d" % (b >> 20, n) if b >= 1 << 20 else "%d bytes x%d" % (b, n)
                                for b, n in sorted(sizes.items(), reverse=True))))
    # only resources lines with no change and no failure: no memory fact
    if out and not (heaps or ooms or pools or mvk or proc or allocs or rings) and all("at %.2f s footprint" % res[-1][0] in l for l in out):
        return
    if out:
        print("memory: the window is %.2f to %.2f s, %s" % (
            max(0.0, end - secs), end, "the failure at %.2f s" % t_fail if t_fail is not None else "the end of the log (no failure line)"))
        print("\n".join(out))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# sistema_ios.py DIR: what iOS said about an iPhone run, as a "[system] " block for the end of DIR/game.log, where the
# scan, memoria.py and the planner read it (Fernando, 2026-11-03: "atualize nosso script para pegar todos esses logs e
# dados"). iOS ends the app for memory with no line in the game log, so these are the only record of why:
#   - syslog.txt: the system log of the run (jogar_com_toques), the lines of memorystatus and RunningBoard on the app
#   - jetsam/*.ips: the memory report of iOS (JetsamEvent), the app's pages, limit and reason, and the largest process
#   - metrickit/*.json: the MetricKit reports of the app (crashes, hangs, CPU and disk exceptions, with the call stack)
#   - console.log: the launcher's lines of the last start (last start, lifecycle, state, memory, disk)
#   - error.log: the lines of the app's error log from the start of the run
# The block never has "FATAL" or "Crash (signal)", those words make a crash of the run for the scan and for the loop.
import bisect, glob, gzip, json, os, re, sys, time

d = sys.argv[1]
out = []


def say(text):
    out.append("[system] " + " ".join(str(text).split())[:300])


def lines(path):
    try:
        return open(path, encoding="utf-8", errors="replace").read().split("\n")
    except OSError:
        return []


# the system log: the kill and the app's end, each message one time (the same line comes from several processes)
# the process name comes from SNX_PROC_NOME (livecontainer when the game runs in the LiveContainer), scarletnx by default
seen, kill = set(), []
proc = os.environ.get("SNX_PROC_NOME") or "scarletnx"
for l in lines(os.path.join(d, "syslog.txt")):
    if not re.search(re.escape(proc), l, re.I):
        continue
    # the end of the app only: RunningBoard writes a state update of the app each second, with "termination" in it
    if not re.search(r"memorystatus|jetsam|killing|termination reported|exceeded|crashed|exited (with|due)", l, re.I):
        continue
    msg = re.sub(r"^\w{3}\s+\d+\s+[\d:.]+\s+", "", l)   # no date, for the check of the same line
    key = re.sub(r"\d+", "#", msg)
    if key not in seen:
        seen.add(key)
        kill.append(msg)
if kill:
    say("== the system log of the run: the end of the app (%d lines, syslog.txt) ==" % len(kill))
    for m in kill[-8:]:
        say(m)

# the JetsamEvent reports: a first line of JSON (the header), then the report
for f in sorted(glob.glob(os.path.join(d, "jetsam", "*.ips"))):
    try:
        text = open(f, encoding="utf-8", errors="replace").read()
        body = json.loads(text[text.index("\n") + 1:])
    except (OSError, ValueError):
        continue
    page = body.get("memoryStatus", {}).get("pageSize") or 16384
    app = [p for p in body.get("processes", []) if "scarletnx" in str(p.get("name", "")).lower()]
    say("== the memory report of iOS (%s), the largest process: %s ==" % (os.path.basename(f), body.get("largestProcess")))
    for p in app:
        say("app pid %s: %d MiB resident, at most %d MiB in its life, reason %s, states %s" % (
            p.get("pid"), (p.get("rpages") or 0) * page >> 20, (p.get("lifetimeMax") or 0) * page >> 20,
            p.get("reason", "none"), ",".join(p.get("states", []))))
    top = sorted(body.get("processes", []), key=lambda p: -(p.get("rpages") or 0))[:3]
    say("the most resident: " + ", ".join("%s %d MiB" % (p.get("name"), (p.get("rpages") or 0) * page >> 20) for p in top))

# the MetricKit reports: each diagnostic with its kind, its cause and the top of the stack of the thread at fault
KINDS = {"crashDiagnostics": "crash report", "hangDiagnostics": "hang", "cpuExceptionDiagnostics": "CPU exception",
         "diskWriteExceptionDiagnostics": "disk write exception", "appLaunchDiagnostics": "slow launch"}


SYMS = {}   # UUID: (the offsets of the functions in __TEXT, their names), from guarda_simbolos of snx-etapas.sh


def symbols(uuid):
    if uuid not in SYMS:
        SYMS[uuid] = None
        path = os.path.join(os.environ.get("SNX_SIMBOLOS", ""), "%s.txt.gz" % uuid)
        try:
            with gzip.open(path, "rt", encoding="utf-8", errors="replace") as f:
                text = int(f.readline().split()[1], 16)
                rows = [l.split(" ", 2) for l in f]
            SYMS[uuid] = ([int(r[0], 16) - text for r in rows], [r[2].strip() for r in rows])
        except (OSError, ValueError, IndexError):
            pass
    return SYMS[uuid]


def frame(node):
    """binary+offset, and the function with its offset when the symbols of that build are kept."""
    name, off = node.get("binaryName", "?"), node.get("offsetIntoBinaryTextSegment")
    s = symbols(node.get("binaryUUID")) if isinstance(off, int) else None
    if s:
        i = bisect.bisect_right(s[0], off) - 1
        if i >= 0:
            return "%s(%s+%d)" % (name, s[1][i][:80], off - s[0][i])
    return "%s+%s" % (name, off if off is not None else "?")


def frames(stack, n=8):
    """The frames from the top of a callStackTree thread: each root frame's subFrames is its caller."""
    got = []
    node = (stack.get("callStackRootFrames") or [None])[0]
    while node and len(got) < n:
        got.append(frame(node))
        node = (node.get("subFrames") or [None])[0]
    return got


for f in sorted(glob.glob(os.path.join(d, "metrickit", "*.json"))):
    try:
        j = json.load(open(f, encoding="utf-8"))
    except (OSError, ValueError):
        continue
    for kind, name in KINDS.items():
        for x in j.get(kind, [])[:4]:
            m = x.get("diagnosticMetaData", {})
            cause = ", ".join("%s %s" % (k, m[k]) for k in ("exceptionType", "exceptionCode", "signal",
                                                            "terminationReason", "hangDuration", "totalCPUTime",
                                                            "totalSampledTime", "writesCaused") if m.get(k) is not None)
            say("== MetricKit, %s (%s, %s to %s): %s ==" % (name, os.path.basename(f), j.get("timeStampBegin", "?"),
                                                            j.get("timeStampEnd", "?"), cause or "no cause given"))
            stacks = x.get("callStackTree", {}).get("callStacks", [])
            at = next((s for s in stacks if s.get("threadAttributed")), stacks[0] if stacks else None)
            if at:
                say("its stack: " + " < ".join(frames(at)))
            region = m.get("virtualMemoryRegionInfo")
            if region:
                say("its address: " + region.split("\n")[0])

# the launcher's lines of the last start, from the app console
cons = lines(os.path.join(d, "console.log"))
start = max((i for i, l in enumerate(cons) if "===== ScarletNX starts" in l), default=0)
# and an exception that nothing caught (apple.m's handler, or libc++abi), with the first frames of its stack
keep, frames_left = [], 0
for l in cons[start:]:
    if re.match(r"\s*(uncaught exception|libc\+\+abi)", l):
        keep.append(l)
        frames_left = 8
    elif frames_left and l.startswith("  "):
        keep.append(l)
        frames_left -= 1
    else:
        frames_left = 0
        if re.match(r"\s*(last start|lifecycle|state|memory|disk|metrickit|threads):", l):
            keep.append(l)
if keep:
    say("== the app console of the last start: what the system did to the app (%d lines) ==" % len(keep))
    for l in keep[:24]:
        say(l)

# the lines of this run only, from 3 min before it (.inicio): the old lines of the file made the analysts give
# JIT_NOT_ENABLED to a run that ended by std::bad_alloc (2026-11-03 23:11). A line with no time stays
def of_run(l):
    m = re.match(r"(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)", l)
    if not m or since is None:
        return True
    return time.mktime(time.strptime(m.group(1), "%Y-%m-%d %H:%M:%S")) >= since


try:
    since = os.path.getmtime(os.path.join(d, ".inicio")) - 180
except OSError:
    since = None
err = [l for l in lines(os.path.join(d, "error.log")) if l.strip() and of_run(l)]
if err:
    say("== the app's error log of this run (error.log) ==")
    for l in err[-5:]:
        say(l)

print("\n".join(out))

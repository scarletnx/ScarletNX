#!/usr/bin/env python3
# hang_scan.py SCAN_JSON GAME_LOG [FACTS_FILE]
# A game that shows no frame and whose guest threads all wait is a hang (2026-10-30, the capability test: Z-A on the
# Mac showed 0 frames in 60 s, the runtime logged "No new frame for 15 seconds" with the state of 42 guest threads,
# and the scan may report "no failure logged". Runs after travamento.py, in step 2 and in step 9. When the
# summary has no failure (or the hang of travamento.py) and the last thread report of the log comes with no frame
# after it, this writes into SCAN_JSON:
#   - outcome "hang", a signature with no numbers (the wait of the thread below and its SDK function),
#   - failure.frames: the frames of one waiting thread, the first thread of the rarest wait that another SVC must end
#     (the idle workers of a pool share one wait, so a rare wait says more), for investigate.py,
#   - "hang": each wait with its count, its SVC, the SVC that wakes it and the SDK function that waits.
# With FACTS_FILE (step 2: RUN/fatos.txt), the same as "hang: ..." fact lines. Prints the failure, or nothing.
# hang_scan.py --self-test runs the parser on a small log.
import json, os, re, subprocess, sys

# the states of kernel_dump_threads (debug.c, thread_state): (pattern, wait, its SVC, the SVC that ends it)
KINDS = [
    (re.compile(r"waiting for the mutex at"), "mutex", "svcArbitrateLock", "svcArbitrateUnlock"),
    (re.compile(r"waiting on the condition variable"), "condition variable", "svcWaitProcessWideKeyAtomic",
     "svcSignalProcessWideKey"),
    (re.compile(r"waiting on the address"), "address", "svcWaitForAddress", "svcSignalToAddress"),
    (re.compile(r"waiting on .* \(thread \d+\)"), "thread", "svcWaitSynchronization", "svcExitThread"),
    (re.compile(r"waiting on "), "objects", "svcWaitSynchronization", None),   # an event of a service, mostly
    (re.compile(r"pausing a thread"), "pause", "svcSetThreadActivity", "svcSetThreadActivity"),
]
TS = re.compile(r"^\[\s*[0-9.]+\] ?")
THREAD = re.compile(r"^  thread (\d+) '([^']*)' prio \d+ \(base \d+\) core -?\d+(?: \([^)]*\))?: (.*)$")
SYM = re.compile(r"([0-9a-f]+) <([^>]*)>")


def demangle(names):
    """The demangled names (c++filt), or the names as they are."""
    try:
        out = subprocess.run(["c++filt"], input="\n".join(names), capture_output=True, text=True, timeout=20).stdout
        d = out.split("\n")
        return d[:len(names)] if len(d) >= len(names) else names
    except (OSError, subprocess.SubprocessError):
        return names


def frame(addr, sym):
    name, _, off = sym.rpartition("+") if "+" in sym else (sym, "", "0")
    return {"address": addr, "symbol": {"name": name, "offset": off, "demangled": name}}


def parse(lines):
    """(time of the last stall, threads of its report) of the last "No new frame" report that has no subsequent frame,
    or None. Each thread: id, name, state, kind, frames (pc, lr, then #1...). One report only, with the end of the log
    less than 30 s after it, is None: it can be a load screen."""
    stall, at = None, None   # the last report, and the time of the first report since the last frame
    n, end = 0, None   # the count of reports since the last frame, and the time of the last line of the log
    for i, l in enumerate(lines):
        if TS.match(l):
            end = TS.match(l).group(0).strip(" []")
        m = re.search(r"perf: ([0-9.]+) frames a second", l)
        if m and float(m.group(1)) >= 0.5:
            stall, at, n = None, None, 0   # frames again: a stall before this line is not a hang
        elif "No new frame for" in l:
            stall = i
            n += 1
            at = at or (TS.match(l).group(0).strip(" []") if TS.match(l) else "?")
    if stall is None:
        return None
    try:
        if n < 2 and float(end) - float(at) < 30:
            return None   # the runtime writes the report at 15 s: one report at the end can be a load screen
    except (TypeError, ValueError):
        pass   # no time in the log: a hang, as before
    threads = []
    for l in lines[stall + 1:]:
        t = TS.sub("", l.rstrip("\n"), count=1)
        if t.startswith("threads ("):
            continue
        m = THREAD.match(t)
        if m:
            kind = next((k for k in KINDS if k[0].search(m.group(3))), None)
            threads.append({"id": int(m.group(1)), "name": m.group(2), "state": m.group(3), "kind": kind, "frames": []})
        elif threads and t.startswith("    lr="):
            s = SYM.findall(t)
            if len(s) >= 2:   # lr, then pc: the pc is the SVC stub, the frame of the first call
                threads[-1]["frames"] += [frame(*s[1]), frame(*s[0])]
        elif threads and re.match(r"    #\d+ ", t):
            s = SYM.findall(t)
            if s:
                threads[-1]["frames"].append(frame(*s[0]))
        elif threads and not t.startswith(("    ", "  code at")):
            break
    return (at, threads) if threads else None


def scan_hang(lines):
    """(failure text, signature, hang dict, facts) of a log, or None."""
    p = parse(lines)
    if not p:
        return None
    at, threads = p
    names = [f["symbol"]["name"] for t in threads for f in t["frames"]]
    dem = dict(zip(names, demangle(names))) if names else {}
    for t in threads:
        for f in t["frames"]:
            f["symbol"]["demangled"] = dem.get(f["symbol"]["name"], f["symbol"]["name"])
    waits = {}
    for t in threads:
        if t["kind"]:
            waits.setdefault(t["kind"][1], []).append(t)
    out = []
    for kind, ts in waits.items():
        k = ts[0]["kind"]
        # the SDK function that waits: the most common caller of the SVC stub (the lr frame) in this wait
        sdk = [t["frames"][1]["symbol"]["demangled"] for t in ts if len(t["frames"]) > 1]
        sdk = max(set(sdk), key=sdk.count) if sdk else ""
        out.append({"kind": kind, "count": len(ts), "svc": k[2], "wakes": k[3], "sdk": sdk,
                    "first_thread": "%d '%s'" % (ts[0]["id"], ts[0]["name"])})
    if not out:
        return None
    out.sort(key=lambda w: (w["wakes"] is None, w["count"]))   # the rarest wait that another SVC ends first
    pick = next((w for w in out if w["wakes"]), out[0])
    t = next(x for x in waits[pick["kind"]])
    rest = sorted(out, key=lambda w: -w["count"])
    failure = "hang: no new frame from %s s to the end of the log, %d guest threads in the report" % (at, len(threads))
    caller = t["frames"][1]["symbol"]["demangled"] if len(t["frames"]) > 1 else ""
    sig = "hang: no new frame, a thread waits in %s from %s" % (pick["svc"], re.sub(r"\(.*", "", caller) or "?")
    facts = [failure]
    for w in rest:
        facts.append("hang: %d thread%s wait%s on %s (%s). %s. The SDK function that waits: %s" % (
            w["count"], "s" if w["count"] > 1 else "", "" if w["count"] > 1 else "s", "the " + w["kind"], w["svc"],
            "%s ends this wait" % w["wakes"] if w["wakes"] else "Only the object (an event of a service) ends this wait",
            w["sdk"] or "unnamed"))
    facts.append("hang: the frames of the failure are of thread %s, the first of the rarest wait that another SVC "
                 "must end (%s, %d thread%s)" % (pick["first_thread"], pick["kind"], pick["count"],
                                                 "s" if pick["count"] > 1 else ""))
    hang = {"stall_s": at, "threads": len(threads), "waits": rest, "thread": pick["first_thread"]}
    return failure, sig, hang, facts, t["frames"]


def handlers(src, svcs):
    """(path, line) of the handler of each SVC: the comment "/* svcName" in src/nx/hle/ (the sync SVCs are in
    kernel/sync.c), then the first "u32 svc_" function after it. In the order of svcs, each one time."""
    out = []
    for name in dict.fromkeys(s for s in svcs if s):
        r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^/\* %s([^A-Za-z0-9_]|$)" % name, "--", "src/nx/hle/"],
                           capture_output=True, text=True)
        for hit in r.stdout.splitlines()[:1]:
            path, num, _ = hit.split(":", 2)
            body = open(os.path.join(src, path), encoding="utf-8", errors="replace").read().split("\n")
            at = next((k for k in range(int(num), min(len(body), int(num) + 40) + 1)
                       if re.match(r"^u32 svc_\w+\(", body[k - 1])), int(num))
            out.append((name, path, at))
    return out


def main(scan_path, log_path, facts_path=None):
    d = json.load(open(scan_path))
    if d.get("outcome") not in ("no failure logged", "hang"):
        return
    r = scan_hang(open(log_path, encoding="utf-8", errors="replace").read().split("\n"))
    if not r:
        return
    failure, sig, hang, facts, frames = r
    d["outcome"] = "hang"
    d["failure"] = {"kind": "hang", "fatal": failure, "frames": frames}   # a dict, as the scanner writes it
    d["signature"] = sig
    d["hang"] = hang
    json.dump(d, open(scan_path, "w"), ensure_ascii=False)
    if facts_path:
        # the facts of this scan once: a second step 2 of the same round writes them again, not two times
        old = open(facts_path, encoding="utf-8", errors="replace").read().split("\n") if os.path.exists(facts_path) else []
        keep = [l for l in old if l and not l.startswith("hang: ")]
        open(facts_path, "w").write("\n".join(keep + facts) + "\n")
    print(failure)


def self_test():
    log = """[  6.56] perf: 0.0 frames a second over 5.0 s (0 shown in all)
[ 16.56] No new frame for 15 seconds (0 shown, 1 GPU submissions): the game's threads
[ 16.56] threads (4):
[ 16.56]   thread 80 'MainThread' prio 44 (base 44) core 0: waiting on the address 145400220 (00000001)
[ 16.56]     lr=e2bc684 <_ZN2nn2os21SendLightMessageQueueEPNS0_21LightMessageQueueTypeEm+b4> pc=e2f2330 <sdk+170330> sp=13000ffc20
[ 16.56]     #1 9b1c56c <main+1b1656c>
[ 16.56]   code at a caller 9b1c54c: 54001309  52800309
[ 16.56]   thread 82 'Worker' prio 46 (base 46) core 2 (ideal -1, mask 7): waiting on the condition variable 1438006ac (00000001), mutex 1438006a0 (00000000)
[ 16.56]     lr=e2c7930 <_ZN2nn2os6detail38InternalConditionVariableImplByHorizon4WaitEPNS1_23InternalCriticalSectionE+48> pc=e2f2128 <sdk+170128> sp=131f273e80
[ 16.56]   thread 84 'Worker' prio 46 (base 46) core 2 (ideal -1, mask 7): waiting on the condition variable 14380112c (00000001), mutex 143801120 (00000000)
[ 16.56]     lr=e2c7930 <_ZN2nn2os6detail38InternalConditionVariableImplByHorizon4WaitEPNS1_23InternalCriticalSectionE+48> pc=e2f2128 <sdk+170128> sp=131f273e80
[ 16.56]   thread 81 'Sys' prio 28 (base 28) core 2: waiting on am:gpu error
[ 16.56] vulkan: something else
[ 21.56] perf: 0.0 frames a second over 5.0 s (0 shown in all)""".split("\n")
    # cut after 1 report, the end less than 30 s after it: maybe a load screen, not a hang
    assert scan_hang(log[:13]) is None
    # a second report with no frame between: a hang
    log = log + [l.replace("[ 16.56]", "[ 36.56]") for l in log[1:12]]
    failure, sig, hang, facts, frames = scan_hang(log)
    assert failure.startswith("hang: no new frame from 16.56 s") and "4 guest threads" in failure, failure
    assert hang["thread"] == "80 'MainThread'", hang
    assert [w["kind"] for w in hang["waits"]] == ["condition variable", "address", "objects"], hang["waits"]
    assert hang["waits"][0]["count"] == 2 and hang["waits"][0]["wakes"] == "svcSignalProcessWideKey", hang["waits"]
    assert "svcWaitForAddress" in sig and "SendLightMessageQueue" in sig and not re.search(r"\d", sig), sig
    assert frames[0]["symbol"]["name"] == "sdk" and frames[1]["symbol"]["offset"] == "b4", frames
    assert frames[2]["address"] == "9b1c56c" and len(frames) == 3, frames
    assert any("2 threads wait on the condition variable (svcWaitProcessWideKeyAtomic)" in f for f in facts), facts
    # frames again after the report: a stall, not a hang
    assert scan_hang(log + ["[ 26.56] perf: 30.0 frames a second over 5.0 s (150 shown in all)"]) is None
    assert scan_hang(log[:1]) is None   # no report
    print("self-test OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        sys.exit(0)
    main(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else None)

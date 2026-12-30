#!/usr/bin/env python3
# classify.py MODEL SCAN...: one scan-log JSON in, one classification JSON out, through Ollama. MODEL "regras": the
# rules only, and UNCLASSIFIED when no rule matches.
# classify.py --morte SCAN LOG [RUN_DIR]: when the log stops before the end of the run with no failure line, writes the
# death into SCAN as the failure (outcome "killed by system") and prints it. RUN_DIR is the folder of the run.
import json, os, re, sys, time, urllib.request

CATS = ["ADDRESS_SPACE_RESERVE_FAILED", "GUEST_HEAP_INIT_FAILED", "HOST_THREAD_LIMIT", "JIT_NOT_ENABLED",
        "CODE_MISSED_BY_RECOMPILER", "KILLED_BY_SYSTEM", "GPU_OOM", "GPU_DRIVER_CRASH", "HOST_ABORT_OOM_OR_DRIVER", "GUEST_CRASH",
        "GUEST_HANG", "LOADING_STUCK", "IMAGE_WRONG", "SERVICE_COMMAND_MISSING", "NO_FAILURE", "NULL_CALLBACK_CALL"]
SYSTEM = """You classify one ScarletNX run summary. ScarletNX runs recompiled Switch games.
The input is the JSON output of `scarletnx --scan-log`.
Pick one category from the list. Use only the facts in the input.
Categories:
- ADDRESS_SPACE_RESERVE_FAILED: the runtime cannot reserve the address space for the game's memory.
- GUEST_HEAP_INIT_FAILED: svcBreak or Abort in the game's startup, in nn::mem or nn::init.
- HOST_THREAD_LIMIT: the runtime cannot start a host thread for a guest thread.
- JIT_NOT_ENABLED: iOS does not let the app make memory executable, because JIT is not enabled.
- CODE_MISSED_BY_RECOMPILER: the game reached code that the recompiler missed.
- KILLED_BY_SYSTEM: the log stops long before the end of the run, with no FATAL, crash or shutdown line: the system ended the app (iOS jetsam, for its memory).
- GPU_OOM: the GPU ran out of memory before the failure: VK_ERROR_OUT_OF_DEVICE_MEMORY, or a "probe: oom" line. Pick it before GPU_DRIVER_CRASH and HOST_ABORT_OOM_OR_DRIVER.
- GPU_DRIVER_CRASH: a crash inside the GPU driver or MoltenVK (AGX, MVK names), or the GPU device was lost.
- HOST_ABORT_OOM_OR_DRIVER: "host abort" with no driver frame: the OS killed the app, often for memory.
- GUEST_CRASH: a crash (signal or invalid access) in the game's code or the SDK.
- GUEST_HANG: the outcome is "hang": the game shows no new frame, and its guest threads wait (the "hang" facts).
- LOADING_STUCK: the outcome is "loading stuck": the game shows frames, but it reads no file at the end of the run, and an IPC command repeats many times a second (the "loading" facts).
- IMAGE_WRONG: the outcome is "image wrong" or "image differs": the game runs, but many captures in a row are almost all white or black (the "image" facts), or differ from a gameplay video of the game (the "referencia" facts: the time of the video and the brightness gap).
- SERVICE_COMMAND_MISSING: the failure follows an IPC command that the runtime does not know.
- NO_FAILURE: the outcome says no failure.
- NULL_CALLBACK_CALL: a call to address 0 (null function pointer), not code missed by recompiler.
IPC lines with "not served" are normal. They alone are not a failure.
Copy the evidence as exact strings from the input. Do not invent file names, line numbers or fixes."""
SCHEMA = {"type": "object", "properties": {
    "category": {"type": "string", "enum": CATS},
    "evidence": {"type": "array", "items": {"type": "string"}, "maxItems": 3}}, "required": ["category", "evidence"]}


# the second analyst (2026-11-02): a round stopped because the analyst did not answer, a fault of the lab and not of the
# game. When the model fails two times, another small model gets one try before the round stops. "" turns it off
RESERVE = os.environ.get("SNX_ANALISTA_RESERVA", "hermes3:8b")  # installed here: qwen2.5:3b, the first choice, is not


def compact(d):
    f = d.get("failure") or {}
    return {"build": d.get("build"), "system": d.get("system"), "seconds": d.get("seconds"),
            "outcome": d.get("outcome"), "signature": d.get("signature"),
            "failure_kind": f.get("kind"), "fatal": f.get("fatal"), "signal": f.get("signal"),
            "frames": [(x.get("symbol") or {}).get("demangled") for x in (f.get("frames") or [])][:8],
            "warnings": d.get("warnings", [])[:5], "missed": d.get("missed", [])[:5], "ipc": d.get("ipc", [])[:5],
            "tail": d.get("tail", [])[-6:]}


# GPU_OOM with no model (2026-11-02): the Z-A failed 5 rounds on a GPU out-of-memory, and the analysts said
# GUEST_CRASH, GPU_DRIVER_CRASH and ADDRESS_SPACE_RESERVE_FAILED. The out-of-memory line is in the log (the probe
# vma-heaps, the vulkan: line) or in the app console lines at its end, so a search finds it. Only for a failure: an
# out-of-memory that the runtime survives is a warning
# "vulkan: out of memory, heap" and "... with N descriptor pools": the runtime's own report since bb0ba146 (device.c)
OOM = re.compile(r"VK_ERROR_OUT_OF_DEVICE_MEMORY|probe: oom\b|vulkan: out of memory(?:,| with)")


def log_of(scan_path):
    """The game log next to a summary: RUN/scan.json -> RUN/jogo.log, X.scan.json -> X.log."""
    d, b = os.path.split(scan_path)
    for name in (["jogo.log"] if b == "scan.json" else []) + ([b[:-len(".scan.json")] + ".log"] if b.endswith(".scan.json") else []):
        if os.path.exists(os.path.join(d, name)):
            return os.path.join(d, name)
    return None


def strings(x):
    if isinstance(x, str):
        yield x
    elif isinstance(x, dict):
        for v in x.values():
            yield from strings(v)
    elif isinstance(x, list):
        for v in x:
            yield from strings(v)


def rule_gpu_oom(scan, scan_path):
    if scan.get("outcome") == "no failure logged":
        return None
    hits = [x for x in strings(scan) if OOM.search(x)]
    lp = log_of(scan_path)
    if lp:
        with open(lp, encoding="utf-8", errors="replace") as f:
            for line in f:
                if OOM.search(line) and len(hits) < 6:
                    hits.append(line.rstrip("\n"))
    if not hits:
        return None
    seen, ev = set(), []
    for h in hits:
        k = re.sub(r"^\[\s*[0-9.]+\]\s*", "", h)
        if k not in seen:
            seen.add(k); ev.append(k[:300])
    return {"category": "GPU_OOM", "evidence": ev[:3],
            "rule": "an out-of-memory line of Vulkan or of the probe vma-heaps, with no model"}


# KILLED_BY_SYSTEM with no model (2026-11-02): iOS ends an app at its memory limit (jetsam) with no signal that the
# app sees, so the log just stops. The Z-A log of 17:58 stops at 70.67 s of a wait of about 280 s, with no FATAL, and its
# last resources line says footprint 2445 MiB, may still take 1650 MiB. The summary said "no failure logged", and the
# round ended with "nothing to fix". The end lines: a fatal error, a crash, the shutdown of an abort or an exception,
# and the report of a clean exit ("kernel: over N s, cores ...", after --seconds)
END = re.compile(r"FATAL|Crash \(signal|\*\*\* Shutdown:|kernel: over [0-9.]+ s, cores")
TS = re.compile(r"^\[\s*([0-9]+(?:\.[0-9]+)?)\]")
RES = re.compile(r"resources: footprint (\d+) MiB, may still take (\d+) MiB")
PROBE_MEM = re.compile(r"probe: heap \d+ usage .*, footprint (\d+) MiB(?:, free (\d+) MiB)?")
# the game log is read each 10 s, and the game starts some seconds after the wait starts: a gap below this is the end
# of the wait, not a death
GAP = float(__import__("os").environ.get("SNX_MORTE_FOLGA", "20"))
# a log that stops with this little memory left is a death even when it stops close to the end of the run: the
# launch takes part of the run's time (2026-11-02: 186 MiB left at 71.67 s, the log at 72.4 s of a 91 s run)
LOW_FREE = int(__import__("os").environ.get("SNX_MORTE_LIVRE", "400"))


def run_seconds(log_path, run_dir=None):
    """(seconds, how) of the run that wrote the log, or (None, None). duracao.txt (the wait of the run, which
    jogar_com_toques and ios_sem_jit_hints.sh write) beside the log, in run_dir or in the run folder that fonte.txt
    beside the log names. Else an estimate from that run folder: the last write of its game.log minus its birth."""
    d = os.path.dirname(os.path.abspath(log_path))
    runs = [run_dir] if run_dir else []
    fonte = os.path.join(d, "fonte.txt")
    if os.path.exists(fonte):
        runs.append(os.path.dirname(open(fonte).read().strip()))
    elif os.path.basename(log_path) == "game.log":
        runs.append(d)   # the log is in its run folder
    for x in [d] + runs:
        f = os.path.join(x, "duracao.txt")
        if os.path.exists(f):
            try:
                return float(open(f).read().split()[0]), "measured"
            except (ValueError, IndexError):
                pass
    # never the folder of a round: its game log is a copy, with the time of the copy
    for x in runs:
        g = os.path.join(x, "game.log")
        born = getattr(os.stat(x), "st_birthtime", None) if os.path.isdir(x) else None
        if born and os.path.exists(g):
            return os.path.getmtime(g) - born, "estimated from the file times"
    return None, None


def killed(log_path, run_dir=None):
    """The death of a log with no end line, as a dict, or None."""
    last = None
    mem = None   # (t, footprint, free, source)
    with open(log_path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if END.search(line):
                return None
            m = TS.match(line)
            if not m:
                continue
            last = float(m.group(1))
            if (r := RES.search(line)):
                mem = (last, int(r.group(1)), int(r.group(2)), "resources")
            elif (r := PROBE_MEM.search(line)):
                mem = (last, int(r.group(1)), int(r.group(2)) if r.group(2) else None, "probe vma-heaps")
    if last is None:
        return None
    secs, how = run_seconds(log_path, run_dir)
    # the last read of the log failed after 3 tries (leitura-perdida.txt, jogar_com_toques): the log can be old, so a
    # lost Wi-Fi link is no death
    if run_dir and os.path.exists(os.path.join(run_dir, "leitura-perdida.txt")):
        return None
    # the wait loop saw the log stop (parado.txt): a death, whatever the gap to the end of the wait
    stop = next((os.path.join(x, "parado.txt") for x in ([run_dir] if run_dir else [])
                 if os.path.exists(os.path.join(x, "parado.txt"))), None)
    low = bool(stop) or (mem is not None and mem[2] is not None and mem[2] < LOW_FREE and last - mem[0] < 5)
    # with parado.txt no gap is needed: the clock of the wait can start after the game (42 s against a log of 72 s)
    if not stop and (secs is None or secs - last < (2 if low else GAP)):
        return None
    if secs is None:
        secs, how = last, "unknown, the log stopped (parado.txt)"
    k = {"last_line_s": last, "run_s": round(secs, 1), "run_s_source": how, "gap_s": round(secs - last, 1)}
    if mem:
        k.update(memory_at_s=mem[0], footprint_mib=mem[1], free_mib=mem[2], memory_source=mem[3])
    return k


def killed_text(k):
    t = "the log stops at %.2f s of a run of %s%.0f s (%s), with no FATAL, crash or shutdown line" % (
        k["last_line_s"], "about " if k["run_s_source"] != "measured" else "", k["run_s"], k["run_s_source"])
    t2 = "%.0f s from the last log line to the end of the run" % k["gap_s"]
    t3 = None
    if "footprint_mib" in k:
        t3 = "the last memory line (%s) at %.2f s: footprint %d MiB%s" % (
            k["memory_source"], k["memory_at_s"], k["footprint_mib"],
            ", may still take %d MiB" % k["free_mib"] if k.get("free_mib") is not None else "")
    return [x for x in (t, t2, t3) if x]


def mark_killed(scan_path, log_path, run_dir=None):
    """Writes the death into the summary as its failure. Prints the failure, or nothing."""
    d = json.load(open(scan_path))
    if d.get("outcome") != "no failure logged":
        return
    k = killed(log_path, run_dir)
    if not k:
        return
    d["outcome"] = "killed by system"
    # a dict, as the scanner writes it: plan.py and investigate.py read failure.get("fatal") (2026-11-02)
    d["failure"] = {"kind": "killed by system", "fatal": "; ".join(killed_text(k)), "frames": []}
    # no numbers: each round with this death finds the same diary of the failure
    d["signature"] = "killed by system: the log stops with no failure line"
    d["killed"] = k
    json.dump(d, open(scan_path, "w"), ensure_ascii=False)
    print(d["failure"]["fatal"])


def rule_killed(scan, scan_path):
    if scan.get("outcome") != "killed by system":
        return None
    k = scan.get("killed") or {}
    return {"category": "KILLED_BY_SYSTEM", "evidence": killed_text(k) if k else [(scan.get("failure") or {}).get("fatal") or ""],
            "rule": "the log stops before the end of the run with no failure line, with no model",
            "killed": k}


# GUEST_HANG with no model (2026-10-30): hang_scan.py found the thread report of a game with no frame. The scan has the
# waits of the guest threads ("hang"), and the analysts had no category for a hang
def rule_hang(scan, scan_path):
    if scan.get("outcome") != "hang" or not scan.get("hang"):
        return None
    return {"category": "GUEST_HANG", "evidence": [(scan.get("failure") or {}).get("fatal") or "", scan.get("signature") or ""],
            "rule": "the thread report of a game with no frame (hang_scan.py), with no model"}


# LOADING_STUCK with no model (M424, 2026-11-07): travamento.py found a load screen that never ends. The scan has the
# last file read, the poll command and its rate ("loading")
def rule_loading(scan, scan_path):
    if scan.get("outcome") != "loading stuck" or not scan.get("loading"):
        return None
    return {"category": "LOADING_STUCK", "evidence": [(scan.get("failure") or {}).get("fatal") or "", scan.get("signature") or ""],
            "rule": "a load screen with frames, no file read and a poll at the end (travamento.py), with no model"}


# IMAGE_WRONG with no model (M697, 2026-11-10): imagem.py found many captures in a row almost all white or black
def rule_image(scan, scan_path):
    if not (scan.get("outcome") == "image wrong" and scan.get("image")) and scan.get("outcome") != "image differs":
        return None
    return {"category": "IMAGE_WRONG", "evidence": [(scan.get("failure") or {}).get("fatal") or "", scan.get("signature") or ""],
            "rule": "captures in a row almost all white or black after content (imagem.py), with no model"}


# NULL_CALLBACK_CALL with no model (2026-11-05): a call to address 0 (null function pointer) is not code the
# recompiler missed. The fatal line says "The game reached code at N (lr N)" - when N is 0 or below a page, it is
# a null callback, not a recompiler gap. The lr tells which code made the call.
NULL_FATAL = re.compile(r"reached code at (0x[0-9a-fA-F]+|0)\s*\(lr\s+(0x[0-9a-fA-F]+)\)")
PAGE_SIZE = 0x1000


def rule_null_callback(scan, scan_path):
    if scan.get("outcome") == "no failure logged":
        return None
    fatal = (scan.get("failure") or {}).get("fatal") or ""
    m = NULL_FATAL.search(fatal)
    if not m:
        return None
    addr_str = m.group(1)
    try:
        addr = int(addr_str, 0)
    except ValueError:
        return None
    if addr != 0 and addr >= PAGE_SIZE:
        return None
    lr = m.group(2)
    return {"category": "NULL_CALLBACK_CALL",
            "evidence": [fatal, "guest address %s (null or below page), lr %s" % (addr_str, lr)],
            "rule": "fatal address is 0 or below one page, not code missed by recompiler",
            "lr": lr}

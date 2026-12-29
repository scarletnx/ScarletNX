#!/usr/bin/env python3
# write_probe.py RUN_DIR SRC CATEGORY: step 6b. A free model of opencode writes a new lab probe for the values that
# the investigation still asks for after the measure (investigacao.json "values_needed"). Fernando's option C,
# 2026-10-30: the pipeline writes its own probes, and Claude does not.
#
# What leaves the machine: the values that the investigation asks for (registers, game addresses), the runtime source
# (a public repository) and the existing probes. No game file. Since 2026-11-05 also the log lines near the crash
# (oc.linhas_do_log, Fernando).
#
# Checks with no model, each one or no probe:
#   1. the diff only adds lines (a probe logs and changes nothing),
#   2. it adds a LOG line with "probe:" and a "LAB PROBE" comment,
#   3. it applies with the probes of CATEGORY, before them and after them (the measure applies them in name order),
#   4. each changed .c file compiles for macOS and for iOS (check_compile.py).
# Writes probes/auto-<date>-<time>.patch and its .txt, prints the name and exits 0. Exit 3: the model says that no
# probe can read the values, or each value is a return value or a value at entry at a game address, which step 6d
# reads (no model). Exit 1: no probe passed the checks.
import datetime, glob, json, os, re, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
from oc import ask, FREE, linhas_do_log, filtra_jogo  # noqa: E402
from repair_diff import repair  # noqa: E402



def files_of(diff):
    """The paths that a diff changes (its +++ b/ lines)."""
    return [re.sub(r"^\+\+\+ (b/)?", "", l).split("\t")[0].strip() for l in diff.split("\n") if l.startswith("+++ ")]


def thread_report(text):
    """The thread report of debug.c: from thread_state() to the end of kernel_dump_threads(), or the first 9000
    characters of the file."""
    a = text.find("static const char* thread_state(")
    b = text.find("void kernel_dump_threads(void)")
    e = text.find("\n}", b) if b >= 0 else -1
    return text[a:e + 2] if 0 <= a < b and e > 0 else text[:9000]


def logged(patch, log):
    """The log has a line of the probe: the fixed text of one of its LOG("probe: ...") calls. A probe whose text is
    all values ("probe: %s") counts as logged: nothing tells."""
    fixed = [m.strip() for m in re.findall(r'LOG\w*\s*\(\s*"(probe:[^"%\\]*)', patch) if len(m.strip()) >= 8]
    return not fixed or any(f in log for f in fixed)


def leave_category(txt, category, round_name):
    """The .txt of a probe that logged nothing in its first run, without the name of the category: step 6 picks a
    probe by that name (2026-10-30: a crash.c probe for a hang came back in the next round, and logged nothing again)."""
    keep = [l for l in txt.split("\n") if l.strip() and category not in l]
    return "\n".join(keep + ["Logged nothing in its first run, for %s in round %s." % (category.lower(), round_name)]) + "\n"


# write_probe.py --logou PROBE LOG CATEGORY ROUND (step 6c): exit 0 when LOG has a line of probes/PROBE.patch. Else its
# .txt leaves CATEGORY, and exit 1
if sys.argv[1:2] == ["--logou"]:
    _p, _log, _cat, _round = sys.argv[2:6]
    if logged(open(_p + ".patch", encoding="utf-8", errors="replace").read(),
              open(_log, encoding="utf-8", errors="replace").read()):
        sys.exit(0)
    open(_p + ".txt", "w").write(leave_category(open(_p + ".txt", encoding="utf-8", errors="replace").read(), _cat, _round))
    sys.exit(1)

if sys.argv[1:] == ["--self-test"]:
    pt = '+    /* LAB PROBE */\n+    LOG("probe: hang key %llx value %d\\n", k, v);\n'
    assert logged(pt, "[ 1.0] probe: hang key 1 value 2") and not logged(pt, "[ 1.0] probe: other")
    assert logged('+ LOG("probe: %s\\n", s);\n', "nothing")
    tx = "Written by m on d (write_probe.py, step 6b). Logs: x.\nUse it for (GUEST_HANG).\n"
    out = leave_category(tx, "GUEST_HANG", "2026-10-30_1200")
    assert "GUEST_HANG" not in out and out.endswith("for guest_hang in round 2026-10-30_1200.\n") and "Written by" in out, out
    d = "--- a/src/nx/runtime/crash.c\n+++ b/src/nx/runtime/crash.c\n@@ -1 +1,2 @@\n x\n+y\n"
    assert files_of(d) == ["src/nx/runtime/crash.c"], files_of(d)
    t = "a\nstatic const char* thread_state(KThread* t) {\n}\nvoid kernel_dump_threads(void) {\n  x;\n}\nvoid z(void) {\n}\n"
    assert thread_report(t) == t[2:t.index("void z")].rstrip("\n"), repr(thread_report(t))
    assert thread_report("no report") == "no report"
    print("self-test OK")
    sys.exit(0)

run, src, category = sys.argv[1:4]
# a hang never runs crash_report (2026-10-30: a probe of step 6b in crash.c logged nothing): its probes go to the
# thread report (kernel_dump_threads in debug.c) and to the handlers of the SVCs that the hang facts name
_scan = json.load(open(os.path.join(run, "scan.json"))) if os.path.exists(os.path.join(run, "scan.json")) else {}
HANG = _scan.get("outcome") == "hang" and bool(_scan.get("hang"))
# SNX_GENCHECK: the iPhone pass has its own, because it runs beside the Mac pass (2026-10-30)
CHECK = os.path.expanduser(os.environ.get("SNX_GENCHECK") or "~/Documents/ScarletNX/lab/wt-gencheck")
# the inputs of this step: a missing worktree or investigacao.json stops the step with 2 and its name, before any work.
# In a linked worktree .git is a file, so the test accepts a file or a folder
if not os.path.isdir(CHECK) or not os.path.exists(os.path.join(CHECK, ".git")):
    print("write_probe.py: the SNX_GENCHECK worktree is missing or has no .git: %s" % CHECK, file=sys.stderr)
    sys.exit(2)
if not os.path.isfile(os.path.join(run, "investigacao.json")):
    print("write_probe.py: the input file is missing: %s" % os.path.join(run, "investigacao.json"), file=sys.stderr)
    sys.exit(2)
inv = json.load(open(os.path.join(run, "investigacao.json")))
needed = inv.get("values_needed") or []
# 2026-11-07: in 29 rounds of a load stall the investigator gave no value, and the plan said in "missing" which measure
# confirms it. 6b never ran, and 8 generators a round wrote fixes for a guess that each reviewer refused. Now the plan's
# missing text and its places are the values to measure
_pp = os.path.join(run, "plano.json")
plan = json.load(open(_pp)) if os.path.exists(_pp) else {}
places = [p for p in plan.get("places") or [] if isinstance(p, dict) and p.get("file")]
FROM_PLAN = not needed and bool(str(plan.get("missing") or "").strip())
if FROM_PLAN:
    needed = ["what the plan says that it does not know: " + " ".join(str(plan["missing"]).split())[:1500]] + [
        "whether %s (%s, lines %s to %s) runs, and when: before the failure and after the game stops progressing, "
        "with its arguments" % (p.get("signature") or p.get("place"), p["file"], p.get("first"), p.get("last"))
        for p in places[:4]]
if not needed:
    sys.exit("no values needed")
# 2026-11-05 12:15: the values were return values of past calls at game addresses, and the model of 6b answered NONE
# after 5 minutes (a crash_report probe reads only the memory at the crash). Step 6d reads the registers at those
# addresses. The test is the one of pcs_needed.py, so that each value skipped here is a value that 6d reads
if not HANG and not FROM_PLAN and all(
        re.search(r"\b[wx]([0-9]|[12][0-9]|30)\b|\bsp\b|return value", str(v))
        and re.search(r"\bat (?:0x)?([0-9a-f]{6,12})\b", str(v))
        and re.search(r"return value|at entry", str(v), re.I) for v in needed):
    print("NONE: each value is a return value or a value at entry at a game address, for step 6d (no model)")
    sys.exit(3)


def read(path, limit=None):
    t = open(path, encoding="utf-8", errors="replace").read() if os.path.exists(path) else ""
    return t[:limit] if limit else t


def git(*a, cwd=CHECK):
    return subprocess.run(["git", "-C", cwd] + list(a), capture_output=True, text=True)


probes = sorted(p for p in glob.glob(os.path.join(here, "probes", "*.patch")) if not os.path.basename(p).startswith("_"))
mine = [p for p in probes if category in read(p[:-6] + ".txt")]
# the copy for this base (probes/switch2/ on the Switch 2 branch), as probe_patch of lib/config.sh picks it
_pb = os.environ.get("PROBES_BASE", "")
mine_base = [os.path.join(_pb, os.path.basename(p)) if _pb and os.path.isfile(os.path.join(_pb, os.path.basename(p))) else p
        for p in mine]
listing = "\n".join("- %s: %s" % (os.path.basename(p)[:-6], " ".join(read(p[:-6] + ".txt").split())[:300]) for p in mine)
example = read(os.path.join(here, "probes", "regs-at-crash.patch"), 4000)
source = "\n\n".join("%s:\n%s" % (f, read(os.path.join(src, f), limit))
                     for f, limit in (("src/nx/runtime/crash.c", 9000), ("src/nx/memory/mem.h", 5000)))
if HANG:
    from hang_scan import handlers  # noqa: E402
    _w = _scan["hang"].get("waits", [])
    _parts = ["src/nx/hle/kernel/debug.c (the thread report):\n" +
              thread_report(read(os.path.join(src, "src/nx/hle/kernel/debug.c")))[:9000]]
    for _name, _path, _at in handlers(src, [x for w in _w for x in (w.get("wakes"), w.get("svc"))])[:4]:
        _lines = read(os.path.join(src, _path)).split("\n")
        _parts.append("%s, lines %d to %d (the handler of %s):\n%s" % (
            _path, max(1, _at - 5), min(len(_lines), _at + 60), _name, "\n".join(_lines[max(0, _at - 6):_at + 60])))
    source = "\n\n".join(_parts + ["src/nx/memory/mem.h:\n" + read(os.path.join(src, "src/nx/memory/mem.h"), 5000)])
if FROM_PLAN and not HANG:
    # the code of the plan's places: a probe for "does this place run" goes there, not in crash.c
    _parts = []
    for p in places[:4]:
        _lines = read(os.path.join(src, p["file"])).split("\n")
        _a, _b = max(1, int(p.get("first") or 1) - 30), min(len(_lines), int(p.get("last") or 1) + 30)
        _parts.append("%s, lines %d to %d:\n%s" % (p["file"], _a, _b, "\n".join(_lines[_a - 1:_b])))
    source = "\n\n".join(_parts + ["src/nx/memory/mem.h:\n" + read(os.path.join(src, "src/nx/memory/mem.h"), 5000)])

# the log lines near the crash (Fernando, 2026-11-05): the crash report and the probes that ran tell the model what is
# logged already and where the game stopped
log_text = filtra_jogo("\n".join(linhas_do_log(os.path.join(run, "jogo.log"), 40, 30))[:6000])

prompt = """You write one lab probe for ScarletNX, a static recompiler and runtime for Switch games, in C99.
A lab probe is a patch of the runtime that only logs values for a person who looks for the cause of a game crash.
It changes no behavior and is never committed.

The investigation of the %s still needs these values:
%s

%s

Rules:
- Only add lines. Do not change or remove a line.
- Put the comment "/* LAB PROBE (not a fix, never commit): ... */" above the code.
- Log each value with LOG("probe: ...\\n", ...), with a name that tells what it is.
- Read game memory only after mem_query says that it is mapped and readable.
- Do not log a value that a probe below already logs.
- Log always the rare events (failure, limit 0, hypothesis cases) and only 1 in N of the rest, with a counter beside; never a fixed line limit that fills in the first seconds.

The probes that already run for this crash:
%s

An example probe (regs-at-crash.patch):
%s

The runtime source:
%s

The game log near the crash (error, crash and probe lines, then the end of the log):
%s

Give one unified diff in a ```diff block, with paths a/<file> and b/<file>. If no value can be read in the runtime,
answer only the word NONE and one sentence why.""" % (
    "hang" if HANG else "crash", "\n".join("- " + str(v) for v in needed),
    """The game hangs: it shows no new frame, and its guest threads wait. No crash report runs, so a probe in crash.c
logs nothing. Each 15 s with no new frame, the thread report (kernel_dump_threads in debug.c) logs the state of each
guest thread. The SVC handlers below run on the guest thread that calls the SVC, with its KThread t. Put the probe in
the thread report or in these handlers. GP(addr) gives the host pointer of a game address, and mem_query(addr, &block)
tells if that memory is mapped and readable.""" if HANG else
    """The game does not crash. It keeps running, but it stops progressing (for example a load that does not end), so
no crash report runs, and a probe in crash.c logs nothing. Put the probe in the code of the places below. The log
gives the time of each line. A place can run hundreds of times a second, so log a count and the last arguments at most
one time each second, and log the first call. A probe that never prints shows that the place does not run.""" if FROM_PLAN else
    """The crash report (crash_report in crash.c) runs on the crashing game thread. It has the thread t, and t->cpu.x[0..30]
holds the game's registers at the crash. GP(addr) gives the host pointer of a game address, and mem_query(addr, &block)
tells if that memory is mapped and readable. The recompiled game code calls no runtime function at the entry of a game
function, so a probe cannot read an argument at a function's entry. Say so for such a value.""",
    listing or "none", example, source, log_text or "none")


def checks(diff):
    """None when the diff passes, else the reason."""
    plus = [l[1:] for l in diff.split("\n") if l.startswith("+") and not l.startswith("+++")]
    minus = [l for l in diff.split("\n") if l.startswith("-") and not l.startswith("---")]
    if minus:
        return "it removes or changes %d lines" % len(minus)
    if not any(re.search(r'\bLOG\w*\s*\(\s*"probe:', l) for l in plus):
        return 'no LOG("probe: ...") line'
    if not any("LAB PROBE" in l for l in plus):
        return "no LAB PROBE comment"
    if HANG and "src/nx/runtime/crash.c" in files_of(diff):
        return "it changes crash.c, and a hang never runs crash_report: put it in the thread report or the SVC handlers"
    base = subprocess.run(["git", "-C", src, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    open(os.path.join(run, "probe-auto.diff"), "w").write(diff)
    # a probe of the category that does not apply alone on this base is never in a build (jogo.sh skips it). On
    # 2026-11-11 auto-20261111-0627 (svc_mem.c:140) refused each new probe of an IMAGE_WRONG round for that reason
    stack = []
    for p in mine_base:
        git("checkout", "-q", "--detach", base)
        git("checkout", "-q", "--", ".")
        if not git("apply", "--check", "--recount", p).returncode or not git("apply", "--check", "--recount", "-C1", p).returncode:
            stack.append(p)
    for order in ("after", "before"):
        git("checkout", "-q", "--detach", base)
        git("checkout", "-q", "--", ".")
        seq = stack + [os.path.join(run, "probe-auto.diff")] if order == "after" else [os.path.join(run, "probe-auto.diff")] + stack
        for p in seq:
            r = git("apply", "--recount", p)
            # a probe applies with one line of context where its neighbours changed (2026-11-01: memory-svcs on the
            # Switch 2 branch, whose svcGetInfo has more ids), as medir.sh's aplica_lab applies it. The new probe too
            if r.returncode:
                r = git("apply", "--recount", "-C1", p)
            # M871: a probe of the stack that conflicts with another one of the stack is left out, as aplica_lab
            # leaves it out of the build. On 2026-11-11/12 draw-skip-reasons.patch did not apply after the other
            # probes in 9 rounds, and each new probe was refused for it, though the new probe had nothing to do with it
            if r.returncode and p in stack:
                continue
            if r.returncode:
                git("checkout", "-q", "--", ".")
                return "it does not apply %s the other probes (%s): %s" % (order, os.path.basename(p),
                                                                           r.stderr.strip()[:120])
        r = subprocess.run([sys.executable, "-I", os.path.join(here, "check_compile.py"), CHECK], capture_output=True,
                           text=True)
        git("checkout", "-q", "--", ".")
        if r.returncode:
            return "it does not compile: " + " ".join(l for l in r.stdout.split("\n") if "error:" in l)[:300]
    return None


import time  # added for total timeout tracking
left, why = (os.environ["SNX_OC_MODEL"].split(",") if os.environ.get("SNX_OC_MODEL") else list(FREE)), ""
_total_start = time.time()  # total time limit start

#!/usr/bin/env python3
# reconstruct_frames.py LOG WORK_DIR SRC FUNCTION
# Reads back, after a svcBreak, the registers that FUNCTION had when it made its failing call, and its arguments.
# No model: it uses the probe "frames-at-break" (the memory of each guest frame record), the backtrace and the
# register dump of LOG, and the prologues of the functions in the disassembly (tools/disasm.py on WORK_DIR).
#   1. Each callee of FUNCTION saves some of FUNCTION's callee-saved registers (x19 to x28) in its frame, at an offset
#      that its prologue gives. The first callee (from FUNCTION inward) that saves a register holds its value. A
#      register that no callee saves still has it at the break.
#   2. FUNCTION's own code, from its start to the call, tells which argument each callee-saved register copies
#      ("mov x21, x2"). That gives the arguments at the entry.
# Prints "probe:" lines, for valores.txt.
import os, re, subprocess, sys

log_path, work, src = sys.argv[1:4]
funcs = sys.argv[4:]
log = open(log_path, encoding="utf-8", errors="replace").read().split("\n")
env = dict(os.environ, SNX_SCARLETNX=os.path.join(src, "build/macos/scarletnx"))
env["PATH"] = "/opt/homebrew/opt/llvm/bin:" + env.get("PATH", "")


def disasm(*args):
    r = subprocess.run([sys.executable, "-I", os.path.join(src, "tools/disasm.py"), work] + list(args), cwd=src, env=env,
                       capture_output=True, text=True)
    out = []
    for l in r.stdout.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*?)(?:\s*;.*)?$", l)
        if m:
            out.append((int(m.group(1), 16), m.group(2), m.group(3).strip()))
    return out


# the break: the registers, the backtrace (#0 is the lr register), the frame records of the probe
regs, bt, recs, pointees, texts = {}, [], [], {}, {}
for l in log:
    for m in re.finditer(r"\bx(\d+)\s*=\s*([0-9a-f]{16})", l):
        regs.setdefault(int(m.group(1)), int(m.group(2), 16))
    m = re.search(r"^\[[^]]*\]\s+#(\d+) ([0-9a-f]+) <([^>]*)>", l)
    if m and int(m.group(1)) == len(bt):
        bt.append((int(m.group(2), 16), m.group(3)))
    m = re.search(r'probe: frame \d+ word \d+ ([0-9a-f]+) text "(.*)"$', l)
    if m:
        texts[int(m.group(1), 16)] = m.group(2)
    m = re.search(r"probe: frame \d+ word \d+ ([0-9a-f]+) -> ([0-9a-f]{16})", l)
    if m:
        pointees[int(m.group(1), 16)] = int(m.group(2), 16)
    m = re.search(r"probe: frame (\d+) fp=([0-9a-f]+) mem=(.*)", l)
    if m and int(m.group(1)) == len(recs):
        recs.append((int(m.group(2), 16), [int(w, 16) for w in m.group(3).split()]))
if not recs or not bt:
    sys.exit("no frame probe lines or no backtrace in the log")

def start_of(addr):
    """The first instruction of the function that holds addr: the nearest prologue before it."""
    code = disasm("%x" % max(0, addr - 0x1000), "%x" % (addr + 4))
    code = [c for c in code if c[0] <= addr]
    for i in range(len(code) - 1, -1, -1):
        a, op, ar = code[i]
        if op == "stp" and ar.startswith("x29, x30, [sp"):
            j = i
            while j > 0 and i - j < 4 and (code[j - 1][1] == "sub" and code[j - 1][2].startswith("sp, sp")
                                             or code[j - 1][1] in ("paciasp", "pacibsp", "bti")):
                j -= 1
            return code[j][0]
    return None


def saves(start):
    """{register: offset from fp} that the prologue at start stores."""
    sp, fp, stored = 0, None, []
    for a, op, ar in disasm("%x" % start, "%x" % (start + 0x50)):
        if op in ("paciasp", "pacibsp", "bti", "nop"):
            continue
        m = re.match(r"(x\d+), (x\d+), \[sp, #(-?0x[0-9a-f]+|-?\d+)\](!?)", ar)
        if op == "stp" and m:
            off = int(m.group(3), 0)
            if m.group(4):
                sp += off
                off = 0
            stored += [(m.group(1), sp + off), (m.group(2), sp + off + 8)]
            continue
        m = re.match(r"(x\d+), \[sp, #(-?0x[0-9a-f]+|-?\d+)\](!?)", ar)
        if op == "str" and m:
            off = int(m.group(2), 0)
            if m.group(3):
                sp += off
                off = 0
            stored.append((m.group(1), sp + off))
            continue
        m = re.match(r"sp, sp, #(0x[0-9a-f]+|\d+)", ar)
        if op == "sub" and m:
            sp -= int(m.group(1), 0)
            continue
        if op == "mov" and ar == "x29, sp":
            fp = sp
            continue
        m = re.match(r"x29, sp, #(0x[0-9a-f]+|\d+)", ar)
        if op == "add" and m:
            fp = sp + int(m.group(1), 0)
            continue
        break
    if fp is None:
        return {}
    return {r: off - fp for r, off in stored if r not in ("x29", "x30")}



def run(func, k_given=None):
    # the frame that FUNCTION owns: the record k whose return address #k is inside FUNCTION
    want = re.sub(r"\W", "", func.split("(")[0].split("::")[-1])
    k_func = k_given if k_given is not None else \
        next((k for k, (_, name) in enumerate(bt) if want in re.sub(r"\W", "", name)), None)
    if k_func is None:
        print("probe: %s is not in the backtrace" % func)
        return


    # the values of FUNCTION's callee-saved registers at its call, from its callees, the direct one first
    vals, where = {}, {}
    for k in range(k_func - 1, -1, -1):
        if k >= len(recs):
            continue
        start = start_of(bt[k][0] - 4)
        if start is None:
            continue
        fp, mem = recs[k]
        for r, off in saves(start).items():
            if r not in vals and 0 <= off < 0x80 and off % 8 == 0:
                vals[r] = mem[off // 8]
                where[r] = "saved by the callee at %x, frame %d" % (start, k)
    for n in range(19, 29):
        r = "x%d" % n
        if r not in vals and n in regs:
            vals[r], where[r] = regs[n], "no callee saved it: the register at the break"

    # FUNCTION's own moves of its arguments into callee-saved registers, before the call
    fstart = start_of(bt[k_func][0] - 4)
    args = {}
    for a, op, ar in disasm("%x" % fstart, "%x" % bt[k_func][0]):
        m = re.match(r"([xw])(\d+), ([xw])(\d+)$", ar)
        if op == "mov" and m and 19 <= int(m.group(2)) <= 28 and int(m.group(4)) <= 7:
            args["%s%s" % (m.group(3), m.group(4))] = "x" + m.group(2)
    name = bt[k_func][1] if k_given is None else func
    print("probe: %s, at the call before %x (frame %d)" % (name, bt[k_func][0], k_func))
    for arg, reg in sorted(args.items()):
        if reg in vals:
            print("probe: entry %s=%x (copied to %s, %s)" % (arg, vals[reg], reg, where[reg]))
            if vals[reg] in pointees:  # little endian: the first byte is the low one
                q = pointees[vals[reg]]
                print("probe: entry [%s] = byte %02x, 8 bytes %016x (memory at %x at the break)" % (arg, q & 0xff, q, vals[reg]))
            if vals[reg] in texts:
                print('probe: entry %s points at the text "%s"' % (arg, texts[vals[reg]]))
    for r in sorted(vals, key=lambda r: int(r[1:])):
        print("probe: %s %s=%x (%s)" % (name.split("+")[0], r, vals[r], where[r]))
    missing = [a for a in ("x0", "x1", "x2", "x3") if a not in args and "w" + a[1:] not in args]
    if missing:
        print("probe: not recoverable from the frames: %s (no callee-saved copy before the call)" % ", ".join(missing))


def name_at(addr):
    """The name that tools/disasm.py gives the function holding addr (the backtrace leaves some unnamed)."""
    r = subprocess.run([sys.executable, "-I", os.path.join(src, "tools/disasm.py"), work, "%x" % addr, "%x" % (addr + 4)],
                       cwd=src, env=env, capture_output=True, text=True)
    first = (r.stdout.splitlines() or [""])[0]
    return first.rstrip(":") if first and not first.startswith(" ") else ""


# the functions asked for, then each frame whose function aborts (its arguments name the check that failed).
# The backtrace leaves some unnamed ("sdk+9ab48"), so the name comes from the disassembly of the function's start
for f in funcs:
    m = re.match(r"function at ([0-9a-f]+)", f)
    if m:  # a function with no name, by its start (investigate.py names it so): the frame whose code is in it
        start = int(m.group(1), 16)
        k = next((k for k in range(len(bt)) if start_of(bt[k][0] - (0 if k == 0 else 4)) == start), None)
        if k is None:
            print("probe: %s is in no frame of this run (the crash can move from run to run)" % f)
        else:
            run(f, k)
    else:
        run(f)
for k in range(1, len(bt)):
    st = start_of(bt[k][0] - 4)
    nm = name_at(st) if st else ""
    if "Abort" in nm and not any(re.sub(r"\W", "", f.split("(")[0].split("::")[-1]) in re.sub(r"\W", "", nm) for f in funcs):
        run(nm, k)

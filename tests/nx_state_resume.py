#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""Does a save state resume? A synthetic 64-bit program that counts in its own data and prints DONE at the limit.

The program is assembled for aarch64, packed into an NRO (the shape tests/nx_runtime_smoke.py builds), and run twice by
the runtime under test: once to save a state while it is counting, once to load that state. A load that resumes reaches
the limit and prints DONE; a load that does not leaves the counter where the state left it.

    nx_state_resume.py --runtime build/scarletnx [--keep]
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ASM = r"""
    .text
    .globl _start
_start:
    adr     x19, counter
    mov     x20, #0
loop:
    ldr     x20, [x19]
    add     x20, x20, #1
    str     x20, [x19]
    mov     x9, #0
    movk    x9, #0x2, lsl #32          // 0x200000000 iterations (a few seconds)
    cmp     x20, x9
    b.lt    loop
    adr     x0, marker
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("DONE\n")
    mov     x0, x20
    svc     #7                         // ExitProcess
1:  b       1b
counter:
    .quad   0
marker:
    .ascii  "DONE\n"
"""


ASM_SLEEP = r"""
    .text
    .globl _start
_start:
    adr     x21, count
    adr     x22, nextc
    str     wzr, [x21]
    mov     w9, #1
    str     w9, [x22]
loop:
    movz    w0, #0x9680
    movk    w0, #0x98, lsl #16         // 10,000,000 ns: 10 ms
    svc     #0x0B                      // SleepThread
    ldr     w9, [x21]
    add     w9, w9, #1
    str     w9, [x21]
    ldr     w11, [x22]
    cmp     w9, w11
    b.ne    1f
    adr     x0, tickmsg
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("TICK\n") every 100 sleeps
    add     w11, w11, #100
    str     w11, [x22]
1:  mov     w10, #600
    cmp     w9, w10
    b.lt    loop
    adr     x0, marker
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("DONE\n")
    svc     #7                         // ExitProcess
9:  b       9b
count:
    .word   0
nextc:
    .word   1
marker:
    .ascii  "DONE\n"
tickmsg:
    .ascii  "TICK\n"
"""


ASM_THREADS = r"""
    .text
    .globl _start
_start:
    adr     x19, mword
    adr     x20, cvkey
    adr     x21, count
    adr     x22, nextc
    str     wzr, [x19]
    str     wzr, [x20]
    str     wzr, [x21]
    mov     w9, #1
    str     w9, [x22]
    adr     x1, producer
    mov     x2, #0
    sub     x3, sp, #0x1000
    mov     w4, #0x30
    mov     w5, #-2
    svc     #0x08                      // CreateThread(entry, arg, stack, prio, core)
    cbnz    w0, fail
    mov     w0, w1
    svc     #0x09                      // StartThread
    cbnz    w0, fail
mloop:
    mov     x0, x19
    mov     x1, x20
    mov     w2, #0
    mov     x3, #-1
    svc     #0x1C                      // WaitProcessWideKeyAtomic(mword, cvkey, 0, for ever)
    ldr     w9, [x21]
    add     w9, w9, #1
    str     w9, [x21]
    ldr     w11, [x22]
    cmp     w9, w11
    b.ne    1f
    adr     x0, tickmsg
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("TICK\n") every 100 wakes
    add     w11, w11, #100
    str     w11, [x22]
1:  mov     w10, #600
    cmp     w9, w10
    b.lt    mloop
    adr     x0, marker
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("DONE\n")
    mov     x0, x21
    svc     #7                         // ExitProcess
producer:
    adr     x19, cvkey
    adr     x23, ptick
    adr     x24, pnext
    mov     w9, #1
    str     w9, [x24]
ploop:
    mov     x0, x19
    mov     w1, #1
    svc     #0x1D                      // SignalProcessWideKey(cvkey, 1)
    ldr     w9, [x23]
    add     w9, w9, #1
    str     w9, [x23]
    ldr     w11, [x24]
    cmp     w9, w11
    b.ne    1f
    adr     x0, pmsg
    mov     x1, #2
    svc     #0x27                      // OutputDebugString("P\n") every 100 signals
    add     w11, w11, #100
    str     w11, [x24]
1:  movz    w0, #0x9680
    movk    w0, #0x98, lsl #16         // 10,000,000 ns: 10 ms
    svc     #0x0B                      // SleepThread
    b       ploop
fail:
    adr     x0, failmsg
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("FAIL\n")
    svc     #7
1:  b       1b
mword:
    .word   0
cvkey:
    .word   0
count:
    .word   0
nextc:
    .word   1
ptick:
    .word   0
pnext:
    .word   1
marker:
    .ascii  "DONE\n"
tickmsg:
    .ascii  "TICK\n"
pmsg:
    .ascii  "P\n"
failmsg:
    .ascii  "FAIL\n"
"""


def build(tmp: Path, asm: str = None) -> Path:
    src = tmp / "resume.S"
    obj = tmp / "resume.o"
    flat = tmp / "resume.bin"
    src.write_text(asm or ASM)
    subprocess.run(["clang", "--target=aarch64-none-elf", "-c", str(src), "-o", str(obj)], check=True)
    objcopy = "/opt/homebrew/opt/llvm/bin/llvm-objcopy"
    if not os.path.exists(objcopy):
        objcopy = "llvm-objcopy"
    subprocess.run([objcopy, "-O", "binary", str(obj), str(flat)], check=True)
    code = flat.read_bytes()
    # the NRO header nx_runtime_smoke.py builds: B +0x80, NRO0, sizes, then the code at 0x80
    text = 0x100
    image = bytearray(text + len(code) + 0x100)
    struct.pack_into("<I", image, 0, 0x14000020)
    image[0x10:0x14] = b"NRO0"
    struct.pack_into("<I", image, 0x18, len(image))
    for off, value in ((0x20, 0), (0x24, text + len(code)), (0x28, text + len(code)), (0x2C, 0x80),
                       (0x30, text + len(code) + 0x80), (0x34, 0x80)):
        struct.pack_into("<I", image, off, value)
    image[0x80:0x80 + len(code)] = code   # the entry: B +0x80 lands here
    nro = tmp / "resume.nro"
    nro.write_bytes(image)
    return nro


def recompile(runtime: Path, nro: Path, tmp: Path) -> Path:
    out = tmp / "out"
    r = subprocess.run([str(runtime), "-r", str(nro), "--name", "resume", "--outdir", str(out)],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600)
    game = out / "resume"
    if r.returncode or not (game / "resume").exists():
        print(r.stdout.decode("utf-8", "replace")[-800:])
        raise SystemExit("the recompile failed")
    return game


def run(game: Path, extra: list, seconds: int, label: str):
    """one bounded run; returns (rc, the runtime's own log, seconds)"""
    t0 = time.time()
    r = subprocess.run([str(game / "resume"), f"--game={game}", "-H", f"--seconds={seconds}", "--log=1", *extra],
                       cwd=str(game), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=seconds + 90)
    log = game / "resume.log"
    text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else ""
    (game / f"{label}.log").write_text(text)
    return r.returncode, text, time.time() - t0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--runtime", required=True, type=Path)
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--threads", action="store_true", help="the producer/waiter shape")
    ap.add_argument("--sleep", action="store_true", help="timed waits only")
    a = ap.parse_args()
    a.runtime = a.runtime.resolve()
    tmp = Path(tempfile.mkdtemp(prefix="snx-resume-"))
    asm = ASM_SLEEP if a.sleep else (ASM_THREADS if a.threads else None)
    nro = build(tmp, asm)
    game = recompile(a.runtime, nro, tmp)

    rc1, t1, d1 = run(game, ["--state_save=2500:0"], 6, "save")
    saved = "state: saved" in t1
    print(f"  save run: rc={rc1} {d1:.1f}s saved={saved} done={'DONE' in t1}")
    if not saved:
        print(t1[-800:])
        return 1

    rc2, t2, d2 = run(game, ["--state_load=500:0"], 8, "load")
    loaded = "state: loaded" in t2
    done = "DONE" in t2
    print(f"  load run: rc={rc2} {d2:.1f}s loaded={loaded} done={done}")
    if a.keep:
        print(f"  logs in {tmp}")
    else:
        pass
    if not loaded:
        print("  the state did not load")
        return 1
    if not done:
        print("  the load did not resume: the counter never reached its limit")
        tail = [l for l in t2.splitlines() if "state:" in l or "perf:" in l][-4:]
        for line in tail:
            print("    " + line[:120])
        return 1
    print("  the load resumed: the program reached its limit after the load")
    return 0


if __name__ == "__main__":
    sys.exit(main())

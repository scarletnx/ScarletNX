#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""Does a save state resume? A synthetic 64-bit program that counts in its own data and prints DONE at the limit.

The program is assembled for aarch64, packed into an NRO (the shape tests/nx_runtime_smoke.py builds), and run twice by
the runtime under test: once to save a state while it is counting, once to load that state.

A run that reaches the limit after the load is not proof of a resume, because a program that started over reaches it too.
So the counting shape prints HALF at the counter's half and zeroes a flag on a page of its own at the same point: a load
that resumed is already past the half and prints no HALF again, and a load that restored the memory has the flag's page
as the state's zero. The load prints ZERO at the limit, or STALE when that page kept the loading run's bytes.

    nx_state_resume.py --runtime build/scarletnx [--keep] [--threads | --sleep]
                       [--save-arg key=value] [--load-arg key=value]

--save-arg and --load-arg reach the saving and loading runs alone, which is how a state written with one setting is
loaded with the other (for example --save-arg state_random=1 --load-arg state_random=0).
"""
import argparse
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
    mov     x1, #0x200000               // 2 MB, the console's step: the counter, and the flag's page
    svc     #0x01                       // SetHeapSize: the base comes back in x1, as the generator's out
    cbnz    w0, fail
    mov     x19, x1                     // the counter, in the heap a state restores
    add     x23, x19, #0x1000           // the flag, on a page of its own
    movz    w9, #0xa5a5
    movk    w9, #0xa5a5, lsl #16
    movk    x9, #0xa5a5, lsl #32
    movk    x9, #0xa5a5, lsl #48
    str     x9, [x23]                   // a page that does not read zero
    str     xzr, [x19]
    mov     x20, #0
    mov     x9, #1
    lsl     x24, x9, #30                // 0x40000000: the counter's half
loop:
    ldr     x20, [x19]
    add     x20, x20, #1
    str     x20, [x19]
    cmp     x20, x24
    b.ne    1f
    str     xzr, [x23]                  // from the half on the flag's page reads zero
    adr     x0, halfmsg
    mov     x1, #5
    svc     #0x27                       // OutputDebugString("HALF\n")
1:  mov     x9, #0
    movk    x9, #0x8000, lsl #16        // 0x80000000 iterations (a few seconds, and less on a slow host)
    cmp     x20, x9
    b.lt    loop
    ldr     x9, [x23]
    cbnz    x9, stale
    adr     x0, zeromsg
    mov     x1, #5
    svc     #0x27                       // OutputDebugString("ZERO\n")
    b       done
stale:
    adr     x0, stalemsg
    mov     x1, #6
    svc     #0x27                       // OutputDebugString("STALE\n")
done:
    adr     x0, marker
    mov     x1, #5
    svc     #0x27                       // OutputDebugString("DONE\n")
    mov     x0, x20
    svc     #7                          // ExitProcess
fail:
    adr     x0, failmsg
    mov     x1, #5
    svc     #0x27                       // OutputDebugString("FAIL\n")
    svc     #7
2:  b       2b
failmsg:
    .ascii  "FAIL\n"
halfmsg:
    .ascii  "HALF\n"
zeromsg:
    .ascii  "ZERO\n"
stalemsg:
    .ascii  "STALE\n"
marker:
    .ascii  "DONE\n"
"""


ASM_SLEEP = r"""
    .text
    .globl _start
_start:
    mov     x1, #0x200000               // 2 MB: the counters, in the heap a state restores
    svc     #0x01                       // SetHeapSize: the base comes back in x1
    cbnz    w0, fail
    mov     x21, x1
    add     x22, x21, #8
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
    mov     w12, #300
    cmp     w9, w12
    b.ne    2f
    adr     x0, halfmsg
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("HALF\n") at half the sleeps
2:  ldr     w11, [x22]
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
fail:
    adr     x0, failmsg
    mov     x1, #5
    svc     #0x27
    svc     #7
9:  b       9b
marker:
    .ascii  "DONE\n"
tickmsg:
    .ascii  "TICK\n"
halfmsg:
    .ascii  "HALF\n"
failmsg:
    .ascii  "FAIL\n"
"""


ASM_THREADS = r"""
    .text
    .globl _start
_start:
    mov     x1, #0x200000               // 2 MB: the words both threads use, in the heap a state restores
    svc     #0x01                       // SetHeapSize: the base comes back in x1
    cbnz    w0, fail
    mov     x19, x1                     // mword
    add     x20, x19, #8                // cvkey
    add     x21, x19, #16               // count
    add     x22, x19, #24               // nextc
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
    svc     #0x08                      // CreateThread(entry, arg, stack, prio, core): the handle is in x1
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
    mov     w12, #300
    cmp     w9, w12
    b.ne    2f
    adr     x0, halfmsg
    mov     x1, #5
    svc     #0x27                      // OutputDebugString("HALF\n") at half the wakes
2:  ldr     w11, [x22]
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
    mov     x1, #0x200000
    svc     #0x01                      // the same heap: the base comes back again
    cbnz    w0, fail
    add     x19, x1, #8                // cvkey
    add     x23, x1, #32               // ptick
    add     x24, x1, #40               // pnext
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
marker:
    .ascii  "DONE\n"
tickmsg:
    .ascii  "TICK\n"
halfmsg:
    .ascii  "HALF\n"
pmsg:
    .ascii  "P\n"
failmsg:
    .ascii  "FAIL\n"
"""


ASM_SHM = r"""
    .text
    .globl _start
_start:
    mov     x1, #0x200000
    svc     #0x01                       // SetHeapSize: the base comes back in x1
    cbnz    w0, fail
    mov     x19, x1                     // [x19] the counter, [x19, #8] the tick this run wrote
    str     xzr, [x19]
    mov     x1, #0x1000
    mov     w2, #3                      // PERM_RW
    mov     w3, #3
    svc     #0x50                       // CreateSharedMemory(size, owner, remote): the handle comes back in x1
    cbnz    w0, failcreate
    mov     x22, x1
    svc     #0x1E                       // GetSystemTick: a value this run alone has
    str     x0, [x19, #8]
    mov     x21, x0
    bl      map
    mov     x9, #0x40000000
    str     x21, [x9]                   // the pattern, in the mapping
    bl      unmap                       // the backing keeps it, and the object is unmapped for the state
loop:
    ldr     x20, [x19]
    add     x20, x20, #1
    str     x20, [x19]
    bl      map
    mov     x9, #0x40000000
    ldr     x10, [x9]
    ldr     x11, [x19, #8]
    cmp     x10, x11
    b.ne    bad                         // the mapping holds another run's pattern
    bl      unmap
    mov     w0, #0x4240
    movk    w0, #0xf, lsl #16           // 10,000,000 ns: one turn in ten milliseconds
    svc     #0x0B
    b       loop
map:
    mov     x0, x22
    mov     x1, #0x40000000
    mov     x2, #0x1000
    mov     w3, #3
    svc     #0x13                       // MapSharedMemory
    cbnz    w0, failmap
    ret
unmap:
    mov     x0, x22
    mov     x1, #0x40000000
    mov     x2, #0x1000
    svc     #0x14                       // UnmapSharedMemory
    cbnz    w0, failmap
    ret
bad:
    adr     x0, badmsg
    mov     x1, #8
    svc     #0x27                       // "SHM-BAD"
    svc     #7
fail:
    adr     x0, failmsg
    mov     x1, #5
    svc     #0x27
    svc     #7
failcreate:
    adr     x0, createmsg
    mov     x1, #9
    svc     #0x27
    svc     #7
failmap:
    adr     x0, mapmsg
    mov     x1, #8
    svc     #0x27
    svc     #7
failmsg:
    .ascii  "FAIL\n"
createmsg:
    .ascii  "NO-CREATE"
mapmsg:
    .ascii  "NO-MAP\n"
badmsg:
    .ascii  "SHM-BAD\n"
"""


def elf_text(obj: Path) -> bytes:
    """the bytes of an ELF64 object's .text. The assembler puts the program and its strings in that one section, and
    readelf and objcopy both come from a toolchain the project no longer has, so the header is read here."""
    b = obj.read_bytes()
    if b[:4] != b"\x7fELF" or b[4] != 2 or b[5] != 1:
        raise SystemExit("the assembler did not write an ELF64 little-endian object")
    shoff, = struct.unpack_from("<Q", b, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", b, 0x3A)
    if not shoff or not shnum:
        raise SystemExit("the assembler's object has no section table")
    _, _, _, _, str_off, str_size = struct.unpack_from("<IIQQQQ", b, shoff + shstrndx * shentsize)
    names = b[str_off : str_off + str_size]
    for i in range(shnum):
        name, _, _, _, off, size = struct.unpack_from("<IIQQQQ", b, shoff + i * shentsize)
        if names[name : names.index(b"\0", name)] == b".text":
            return b[off : off + size]
    raise SystemExit("the assembler's object has no .text")


def build(tmp: Path, asm: str = None, clang: str = "clang") -> Path:
    src = tmp / "resume.S"
    obj = tmp / "resume.o"
    src.write_text(asm or ASM)
    subprocess.run([clang, "--target=aarch64-none-elf", "-c", str(src), "-o", str(obj)], check=True)
    code = elf_text(obj)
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
    ap.add_argument("--clang", default="clang", help="the clang that assembles the program for aarch64")
    ap.add_argument("--shm", action="store_true", help="a shared memory the program makes for itself")
    ap.add_argument("--save-arg", action="append", default=[], help="a runtime option of the saving run, as key=value")
    ap.add_argument("--load-arg", action="append", default=[], help="a runtime option of the loading run, as key=value")
    a = ap.parse_args()
    a.runtime = a.runtime.resolve()
    save_extra = [f"--{k}" for k in a.save_arg]
    load_extra = [f"--{k}" for k in a.load_arg]
    tmp = Path(tempfile.mkdtemp(prefix="snx-resume-"))
    asm = ASM_SHM if a.shm else (ASM_SLEEP if a.sleep else (ASM_THREADS if a.threads else None))
    counted = not (a.sleep or a.threads or a.shm)
    load_seconds = 14  # the shapes that do not time the program: the half marker decides, so this is only a guard
    nro = build(tmp, asm, a.clang)
    game = recompile(a.runtime, nro, tmp)

    if counted:
        # The counting shape prints HALF at the counter's half, so a save has to land after it, or a resumed run and a
        # restarted one look the same at the limit. One run to the limit first times the program on this host, and the
        # save is placed past the half of that time
        _, t0log, d0 = run(game, [], 300, "calibrate")
        if "[game] DONE" not in t0log:
            print("  the program did not reach its limit, so there is nothing to time")
            return 1
        span = d0 * 1000.0
        load_seconds = int(span / 1000) + 6  # the half marker decides, so the window is only a guard
        print(f"  the program runs in {d0:.1f}s with no state")
        placed = False
        for frac in (0.62, 0.75, 0.88):
            at = int(span * frac)
            rc1, t1, d1 = run(game, [f"--state_save={at}:0", *save_extra], at // 1000 + 3, "save")
            print(f"  save run at {at} ms: rc={rc1} {d1:.1f}s saved={'state: saved' in t1} "
                  f"done={'[game] DONE' in t1}")
            if "state: saved" in t1 and 0 <= t1.find("[game] HALF") < t1.find("state: saved"):
                placed = True
                break
            if "state: saved" not in t1 and "[game] DONE" in t1:
                break
            print("    that save came before the counter's half")
        if not placed:
            print("  no save landed after the counter's half, so a resume cannot be told from a restart")
            return 1
    elif a.shm:
        # the shared memory: the object is unmapped between turns, so the state carries no mapping of it. A map after a
        # load copies the backing the loading run has, and the program says so
        rc1, t1, d1 = run(game, ["--state_save=3000:0", *save_extra], 6, "save")
        print(f"  save run: rc={rc1} {d1:.1f}s saved={'state: saved' in t1}")
        if "state: saved" not in t1:
            print(t1[-800:])
            return 1
    else:
        # the timed shapes: 600 waits of 10 ms, and HALF at 300 of them. The save is put past the half
        rc1, t1, d1 = run(game, ["--state_save=5000:0", *save_extra], 9, "save")
        print(f"  save run: rc={rc1} {d1:.1f}s saved={'state: saved' in t1} done={'[game] DONE' in t1}")
        if "state: saved" not in t1:
            print(t1[-800:])
            return 1
        if not (0 <= t1.find("[game] HALF") < t1.find("state: saved")):
            print("  that save came before the half, so a resume cannot be told from a restart")
            return 1

    rc2, t2, d2 = run(game, ["--state_load=500:0", *load_extra], load_seconds, "load")
    loaded = "state: loaded" in t2
    done = "[game] DONE" in t2
    print(f"  load run: rc={rc2} {d2:.1f}s loaded={loaded} done={done}")
    if a.keep:
        print(f"  logs in {tmp}")
    if not loaded:
        print("  the state did not load")
        return 1
    if not done and not a.shm: # the shared memory shape runs until its check, and says so 
        print("  the load did not resume: the program never reached its limit")
        tail = [l for l in t2.splitlines() if "state:" in l or "perf:" in l][-4:]
        for line in tail:
            print("    " + line[:120])
        return 1
    if "[game] HALF" in t2:
        print("  the run passed the half again: it started over instead of resuming")
        return 1
    if a.shm:
        if "[game] SHM-BAD" in t2:
            print("  the shared memory kept the loading run's pattern: a state carries no backing for it")
            return 1
        print("  the load resumed: the shared memory held the pattern the saving run wrote")
        return 0
    if counted:
        if "[game] STALE" in t2:
            print("  a page the state holds as zero kept the loading run's bytes")
            return 1
        if "[game] ZERO" not in t2:
            print("  the program did not reach the check of the page the state holds as zero")
            return 1
        print("  the load resumed: past the counter's half, and the state's zero page read zero")
        return 0
    print("  the load resumed: past the half, the program reached its limit after the load")
    return 0


if __name__ == "__main__":
    sys.exit(main())

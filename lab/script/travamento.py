#!/usr/bin/env python3
# travamento.py SCAN_JSON GAME_LOG [SHOT_DIR]
# travamento.py --self-test
# A hang is a failure. The log summary (logscan.c) knows crashes, svcBreak and fatal errors only: on 2026-11-02 the
# game drew no frame from 8.7 s ("perf: 0.0 frames a second" each 5 s), its host threads waited on mutexes (the dump
# "host thread N waits on a condition"), and the summary said "no failure logged", so the round ended with "nothing to
# fix". When the summary has no failure and the log shows a hang, this writes the hang into SCAN_JSON as the failure:
# outcome "hang", a failure text and a signature with no numbers. Prints the failure, or nothing.
#
# M422 (2026-11-07): only the no-frame reports and the thread waits after the last frames count. A load screen with no
# frame at 24 s and 10 fps from 150 s to the end was a "hang" before.
#
# M424 (2026-11-07): a load screen that never ends is a failure too, "loading stuck". The game shows frames (an animated
# icon), but it reads no file for the last LOAD_S seconds (45), an IPC command comes more than RATE times a second (the
# loader's poll), and, when the frame-time probe is in the log, each frame has at most DRAWS draws. Prints it in the
# same way. The signature has the interface and the command, not the numbers. "loading" in SCAN_JSON has the numbers.
#
# 2026-11-11 (gameplay): with no frame-time probe, the captures of SHOT_DIR decide. A game polls hid and audio each
# frame in any scene, and can read no file for minutes, so the poll and the quiet files also match gameplay. A load
# screen keeps its image: at most 1.6% of the 64x36 thumbnail of the last MOVE_N captures differs from the first of
# them (the two load screens of 2026-11-07). Gameplay changes it (99% to 100% in 40 Z-A runs). Above MOVE: no judgment.
import collections, json, os, re, sys

LOAD_S, RATE, DRAWS = 45.0, 10.0, 10   # 45 s: a Mac run of 60 s reads its last file at 6 s
MOVE, MOVE_N, MOVE_D = 0.10, 45, 16   # the share of changed cells, the captures, the gray step of a changed cell
TS = re.compile(r"^\[\s*([0-9.]+)\]")
PERF = re.compile(r"^\[\s*([0-9.]+)\] perf: ([0-9.]+) frames a second")
IPC = re.compile(r"^\[\s*([0-9.]+)\] IPC (\S+) cmd (\d+)")
DRAW = re.compile(r"^\[\s*([0-9.]+)\] probe: frame-time .*?, (\d+) draws")
C_PERF = re.compile(r"^\[console\] perf: .*?\((\d+) shown in all\)")


def hang(lines):
    zero, first, waits, shown = 0, None, 0, []
    for line in lines:
        m = PERF.match(line)
        if m:
            if float(m.group(2)) < 0.5:
                zero += 1
                first = first or m.group(1)
            else:
                zero, first, waits = 0, None, 0   # frames again: only a hang to the end counts (M422)
        elif (m := C_PERF.match(line)):
            shown.append(int(m.group(1)))
        elif re.search(r"host thread \d+ waits on a condition", line):
            waits += 1
    # two reports of no frame in a row (10 s), to the end of the log, or the dump of the waiting host threads
    if zero < 2 and not waits:
        return None
    # M1375: the app console keeps drawing frames after the game.log stopped growing (each perf report covers 5 s, so
    # the last 6 of them are ~30 s): when the total "shown in all" grows to the end, this is no hang without a frame
    if len(shown) >= 2 and shown[-1] > shown[max(0, len(shown) - 6)]:
        return None
    failure = "hang: no frame from %s s" % (first or "?")
    if waits:
        failure += ", %d host threads wait on a condition" % waits
    return failure, "hang: no frame, host threads wait on a condition" if waits else "hang: no frame"


def loading(lines):
    end, last_read, fps, ipc, draws = 0.0, None, None, [], []
    for line in lines:
        m = TS.match(line)
        if not m:
            continue
        end = max(end, float(m.group(1)))
        if (p := PERF.match(line)):
            fps = float(p.group(2))
        elif (i := IPC.match(line)):
            if i.group(2).startswith("nn::fssrv::"):
                last_read = float(i.group(1))
            ipc.append((float(i.group(1)), i.group(2), i.group(3)))
        elif (d := DRAW.match(line)):
            draws.append((float(d.group(1)), int(d.group(2))))
    # no file read at all (a log level with no IPC lines) or a short quiet time: no judgment
    if last_read is None or end - last_read < LOAD_S or not fps or fps < 0.5:
        return None
    since = end - LOAD_S
    top = collections.Counter((n, c) for t, n, c in ipc if t >= since).most_common(1)
    if not top or top[0][1] / LOAD_S < RATE:
        return None
    late = [n for t, n in draws if t >= since]
    if late and max(late) > DRAWS:
        return None
    (name, cmd), count = top[0]
    rate = count / LOAD_S
    failure = ("loading stuck: frames at %.1f fps, no file read from %.1f s to the end (%.1f s), %s cmd %s %.0f times "
               "a second" % (fps, last_read, end, name, cmd, rate))
    if late:
        failure += ", at most %d draws a frame" % max(late)
    info = {"last_read_s": last_read, "end_s": end, "fps": fps, "poll": "%s cmd %s" % (name, cmd), "rate": round(rate, 1),
            "draws": max(late) if late else None}
    return failure, "loading stuck: %s cmd %s" % (name, cmd), info


def image_change(shot_dir):
    """The largest share of thumbnail cells of the last MOVE_N captures that differ from the first of them, or None
    with fewer than 10 captures."""
    # shortcut: MOVE_N captures stand for the last LOAD_S s, true for the 1 s --shot_every of the runs; read the
    # capture times if the cadence changes
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from referencia import gray, thumb_ppm
    names = sorted(f for f in os.listdir(shot_dir) if re.fullmatch(r"shot_\d+\.ppm", f))[-MOVE_N:] \
        if os.path.isdir(shot_dir) else []
    g = [gray(t) for t in (thumb_ppm(os.path.join(shot_dir, f)) for f in names) if t]
    if len(g) < 10:
        return None
    return max(sum(abs(x - y) > MOVE_D for x, y in zip(g[0], b)) / len(b) for b in g[1:])


def main(scan_path, log_path, shot_dir=None):
    d = json.load(open(scan_path))
    if d.get("outcome") != "no failure logged":
        return
    lines = open(log_path, encoding="utf-8", errors="replace").read().split("\n")
    if (h := hang(lines)):
        d["outcome"] = "hang"
        d["failure"] = {"kind": "hang", "fatal": h[0], "frames": []}  # a dict, as the scanner writes it
        d["signature"] = h[1]
    elif (l := loading(lines)) and (l[2]["draws"] is not None or not shot_dir or
                                    (mv := image_change(shot_dir)) is None or mv <= MOVE):
        if shot_dir and l[2]["draws"] is None and mv is not None:
            l[2]["image_change"] = round(mv, 3)
        d["outcome"] = "loading stuck"
        d["failure"] = {"kind": "loading", "fatal": l[0], "frames": []}
        d["signature"] = l[1]
        d["loading"] = l[2]
    else:
        return
    json.dump(d, open(scan_path, "w"), ensure_ascii=False)
    print(d["failure"]["fatal"])


def self_test():
    early = ["[  24.31] perf: 0.0 frames a second over 15.6 s", "[  36.23] perf: 0.0 frames a second over 11.9 s",
             "[  24.40] host thread 5 waits on a condition"]
    fs = ["[  30.00] IPC nn::fssrv::sf::IStorage cmd 0"]
    poll = ["[ %6.2f] IPC nn::hid::IHidServer cmd 214" % (40 + k / 20) for k in range(20 * 80)]
    late = ["[ 115.00] perf: 10.0 frames a second over 5.0 s", "[ 119.00] probe: frame-time 98.5 ms (x), 5 draws, 2 submits",
            "[ 120.00] end"]
    assert hang(early) and hang(early)[1] == "hang: no frame, host threads wait on a condition"
    assert hang(early + late) is None, "M422: frames after the no-frame reports are no hang"
    assert hang(early + ["[console] perf: 8.4 frames a second over 5.0 s (500 shown in all)",
                         "[console] perf: 8.4 frames a second over 5.0 s (742 shown in all)"]) is None, \
        "M1375: the console drawing frames to the end is no hang"
    l = loading(early + fs + poll + late)
    assert l and l[1] == "loading stuck: nn::hid::IHidServer cmd 214" and l[2]["draws"] == 5, l
    assert loading(early + fs + late) is None, "no poll: no judgment"
    assert loading(early + poll + late) is None, "no file read in the log: no judgment"
    assert loading(early + fs + poll + late[:1] + ["[ 119.00] probe: frame-time 9 ms (x), 400 draws, 2 submits",
                                                   "[ 120.00] end"]) is None, "a scene with many draws is no load screen"
    assert loading(["[ 100.00] IPC nn::fssrv::sf::IStorage cmd 0"] + poll + late) is None, "a read 20 s before the end"
    # the probe _frame-time of 2026-11-13 (plan explora-60fps 1.3): one line each second, with the slowest frame first
    each = ["[ %6.2f] probe: frame-time 98.5 ms (present %d, the game had the buffer 1.0 ms): x, 5 draws, 2 submits. In "
            "the last 1000 ms: 10 frames, 10 above 40 ms, 10 above 22.2 ms, the slowest 98.5 ms" % (100 + k, k) for k in range(20)]
    l = loading(early + fs + poll + each + late[:1] + ["[ 120.00] end"])
    assert l and l[2]["draws"] == 5, l
    assert loading(early + fs + poll + [x.replace(", 5 draws", ", 400 draws") for x in each] + late[:1] +
                   ["[ 120.00] end"]) is None, "a line each second of a scene with many draws is no load screen"
    import tempfile
    t = tempfile.mkdtemp(prefix="snx-trav-")

    def shots(moving):   # 20 captures 8x8: a fixed image with a small icon, or a scene that changes
        for i in range(20):
            px = bytearray()
            for k in range(64):
                v = (k * 37 + i * 50) % 256 if moving else (200 if k == i % 64 else 40)
                px += bytes((v, v, v))
            open(os.path.join(t, "shot_%04d.ppm" % i), "wb").write(b"P6\n8 8\n255\n" + bytes(px))
    shots(False)
    assert image_change(t) <= MOVE, image_change(t)
    shots(True)
    assert image_change(t) > MOVE, image_change(t)
    assert image_change(os.path.join(t, "none")) is None
    print("self-test OK")


if __name__ == "__main__":
    self_test() if sys.argv[1:] == ["--self-test"] else main(*sys.argv[1:4])

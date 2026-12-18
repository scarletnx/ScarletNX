#!/usr/bin/env python3
"""tas.py (M1247): trim .snxtas recordings and track fps_limit metadata."""
import os
import re
import shutil
import sys

EVENT_RE = re.compile(r"^(\d+):(.*)$")
FPS_RE = re.compile(r"^#\s*fps_limit=(\d+)\s*$")


def trim_lines(lines, primeiro):
    """Shift event frames so the first event lands on primeiro, keeping intervals."""
    events = []
    for idx, line in enumerate(lines):
        m = EVENT_RE.match(line.rstrip("\r\n"))
        if m:
            events.append((idx, int(m.group(1)), m.group(2)))
    if not events:
        return list(lines)
    delta = events[0][1] - int(primeiro)
    out = list(lines)
    for idx, frame, rest in events:
        out[idx] = f"{max(0, frame - delta)}:{rest}\n"
    return out


def trim_file(path, primeiro=700):
    """Save path.original (once) and rewrite path with the first event at primeiro."""
    orig = path + ".original"
    if not os.path.exists(orig):
        shutil.copy2(path, orig)
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    new_lines = trim_lines(lines, primeiro)
    with open(path, "w", encoding="utf-8") as f:
        f.writelines(new_lines)
    return orig


def read_fps_limit(path):
    """Return recorded fps_limit from '# fps_limit=N' comment, or None."""
    if not os.path.isfile(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = FPS_RE.match(line.strip())
            if m:
                return int(m.group(1))
    return None


def tag_fps_limit(path, fps_limit):
    """Insert or update '# fps_limit=N' at the top of a .snxtas file."""
    if not os.path.isfile(path):
        return False
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = [l for l in f.readlines() if not FPS_RE.match(l.strip())]
    tag = f"# fps_limit={int(fps_limit)}\n"
    insert_at = 1 if lines and lines[0].startswith("#") else 0
    lines.insert(insert_at, tag)
    with open(path, "w", encoding="utf-8") as f:
        f.writelines(lines)
    return True


def check_fps_limit(path, current_fps_limit):
    """Return warning text if recorded fps_limit differs from current_fps_limit."""
    rec = read_fps_limit(path)
    if rec is not None and int(rec) != int(current_fps_limit):
        return f"AVISO tas: gravacao feita com fps_limit={rec}, mas a run usa fps_limit={int(current_fps_limit)} ({os.path.basename(path)})"
    return ""


def _self_test():
    sample = ["# input_record of test\n", "13973:1:0,0,0,0\n", "14013:0:0,0,0,0\n", "14200:2:10,0,0,0\n"]
    trimmed = trim_lines(sample, 700)
    assert trimmed[1] == "700:1:0,0,0,0\n", trimmed
    assert trimmed[2] == "740:0:0,0,0,0\n", trimmed
    assert trimmed[3] == "927:2:10,0,0,0\n", trimmed
    print("self-test OK")


def main(argv):
    if argv == ["--self-test"]:
        _self_test()
        return 0
    cmd = argv[0] if argv else ""
    if cmd == "trim" and len(argv) >= 2:
        primeiro = 700
        if "--primeiro" in argv:
            i = argv.index("--primeiro")
            primeiro = int(argv[i + 1])
        trim_file(argv[1], primeiro)
        return 0
    if cmd == "tag-fps" and len(argv) >= 3:
        tag_fps_limit(argv[1], int(argv[2]))
        return 0
    if cmd == "check-fps" and len(argv) >= 3:
        msg = check_fps_limit(argv[1], int(argv[2]))
        if msg:
            print(msg)
        return 0
    print("uso: tas.py trim ARQUIVO [--primeiro N] | tag-fps ARQUIVO FPS | check-fps ARQUIVO FPS | --self-test", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

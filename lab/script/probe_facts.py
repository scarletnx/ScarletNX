#!/usr/bin/env python3
# probe_facts.py LOG BASE8: the facts of the probe lines of the game with the patch (step 9). On 2026-11-11 the probes
# present-targets and draw-targets gave 40 lines in round 203328 ("the present shows 413ce0000, the scene goes to
# 41e820000"), and the next 2 rounds did not get them: only the valores.txt of step 6 went to the planner. For each
# probe (the first word after "probe: "), this prints one line with the count, the time span, and its first, middle
# and last line. The lines go to fatos-patch.txt, which historico.sh gives to the rounds on the same base.
# probe_facts.py --self-test
import re, sys

LINE = re.compile(r"^\[\s*([\d.]+)\]\s*probe:\s*(\S+)\s*(.*)$")
CUT = 220


def facts(log, base8, most=12):
    by = {}
    for l in log.split("\n"):
        m = LINE.match(l)
        if m:
            by.setdefault(m.group(2).rstrip(":"), []).append((float(m.group(1)), m.group(3).strip()))
    out = []
    for tag, rows in sorted(by.items(), key=lambda x: -len(x[1]))[:most]:
        pick = [rows[0]] if len(rows) == 1 else [rows[0], rows[len(rows) // 2], rows[-1]] if len(rows) > 2 else rows
        seen = "; ".join("at %.0f s: %s" % (t, txt[:CUT]) for t, txt in pick)
        out.append("probe %s with the patch (build %s): %d lines from %.0f s to %.0f s. %s" % (
            tag, base8, len(rows), rows[0][0], rows[-1][0], seen))
    return out


def self_test():
    log = ("[  1.0] probe: present-src at present 150: 413ce0000\n[  2.0] x\n[  3.0] probe: present-src at present 300: a\n"
           "[  5.0] probe: present-src at present 450: b\n[  6.0] probe: mem_total count=1\n")
    f = facts(log, "99fc15a1")
    assert len(f) == 2 and f[0].startswith("probe present-src with the patch (build 99fc15a1): 3 lines from 1 s to 5 s"), f
    assert "at 3 s: at present 300: a" in f[0] and "at 5 s: at present 450: b" in f[0], f
    assert f[1].startswith("probe mem_total") and "1 lines" in f[1], f
    assert facts("no probes\n", "x") == []
    print("self-test OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
    else:
        print("\n".join(facts(open(sys.argv[1], encoding="utf-8", errors="replace").read(), sys.argv[2])))

#!/usr/bin/env python3
# regras.py DIFF: checks the added lines of a patch against the hard rules of ScarletNX's AGENTS.md, with no model.
# Before 2026-11-02 only the plan had a check for "this game" (plan.py), and no step looked at the diff itself.
# The rules: no title-ID special case, no timing tweak or retry (find the mechanism), SPDX header on a new file, no game
# data in the tree. Prints "OK", or one "REGRA: ..." line for each fault. Exit 0 for OK, 1 for a fault.
# regras.py --self-test runs the checks on small diffs.
import re, sys

SRC_EXT = (".c", ".h", ".cpp", ".hpp", ".inc", ".swipc", ".py", ".sh", ".cmake")
TITLE_ID = re.compile(r"\b(?:0x)?0[14]00[0-9A-Fa-f]{12}\b|\b(?:title_id|program_id|tid)\s*[!=]=")
# shortcut: a patch to the runtime's own svcSleepThread is flagged too, and the generator explains it in the rewrite
TIMING = re.compile(r"\b(?:usleep|nanosleep|sleep|Sleep|SDL_Delay|thrd_sleep|sleep_for)\s*\(")
RETRY = re.compile(r"\bretr(?:y|ies|ied)\b|\bgoto\s+again\b", re.I)
GAME_DATA = re.compile(r"\.(?:keys|nsp|nsz|xci|nca)$|^(?:work|recompiled)/")


def check(diff):
    faults, path, new_file, has_spdx, line_no = [], None, False, False, 0

    def close():
        if path and new_file and path.endswith(SRC_EXT) and not has_spdx:
            faults.append("new file %s has no SPDX-License-Identifier: GPL-3.0-or-later line" % path)

    lines = diff.split("\n")
    for i, l in enumerate(lines):
        if l.startswith("--- "):
            close()
            new_file, has_spdx, path = l.startswith("--- /dev/null"), False, None
        elif l.startswith("+++ "):
            path = re.sub(r"^\+\+\+ (?:b/)?", "", l).split("\t")[0].strip()
            if GAME_DATA.search(path):
                faults.append("%s is game data, and game data never goes in the tree" % path)
        elif l.startswith("@@"):
            m = re.search(r"\+(\d+)", l)
            line_no = int(m.group(1)) - 1 if m else 0
        elif l.startswith("+"):
            line_no += 1
            text = l[1:]
            if "SPDX-License-Identifier" in text:
                has_spdx = True
            where = "%s:%d" % (path, line_no)
            if TITLE_ID.search(text):
                faults.append("%s has a title-ID special case (%s). Fix the mechanism for every game" % (where, text.strip()[:80]))
            if TIMING.search(text):
                faults.append("%s adds a sleep or delay (%s). A timing tweak hides the mechanism" % (where, text.strip()[:80]))
            if RETRY.search(text):
                faults.append("%s adds a retry (%s). A retry hides the mechanism" % (where, text.strip()[:80]))
        elif not l.startswith("-"):
            line_no += 1
    close()
    return faults


def self_test():
    ok = "--- a/src/nx/a.c\n+++ b/src/nx/a.c\n@@ -1,2 +1,3 @@\n int a;\n+int b = 2;\n int c;\n"
    assert check(ok) == [], check(ok)
    tid = ok.replace("+int b = 2;", "+if (title_id == 0x0100E8B01EBEE000) return;")
    assert len(check(tid)) == 1 and "title-ID" in check(tid)[0], check(tid)
    slp = ok.replace("+int b = 2;", "+usleep(1000);")
    assert len(check(slp)) == 1 and "src/nx/a.c:2" in check(slp)[0], check(slp)
    rty = ok.replace("+int b = 2;", "+for (int retries = 0; retries < 3; retries++)")
    assert len(check(rty)) == 1 and "retry" in check(rty)[0], check(rty)
    new = "--- /dev/null\n+++ b/src/nx/n.c\n@@ -0,0 +1,1 @@\n+int n;\n"
    assert len(check(new)) == 1 and "SPDX" in check(new)[0], check(new)
    spdx = new.replace("+int n;", "+// SPDX-License-Identifier: GPL-3.0-or-later\n+int n;")
    assert check(spdx) == [], check(spdx)
    data = "--- /dev/null\n+++ b/work/game/prod.keys\n@@ -0,0 +1,1 @@\n+x\n"
    assert any("game data" in f for f in check(data)), check(data)
    print("self-test OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        sys.exit(0)
    faults = check(open(sys.argv[1], encoding="utf-8", errors="replace").read())
    print("\n".join("REGRA: " + f for f in faults) if faults else "OK")
    sys.exit(1 if faults else 0)

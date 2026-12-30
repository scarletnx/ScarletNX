#!/usr/bin/env python3
# log_patch_facts.py PATCH LOG GENERATOR BASE8: the facts of a patch that only adds log lines (M833, Fernando,
# 2026-11-11). On 2026-11-11 a generator added one LOG_LIMIT after the draw_shaders() skip of render.c, the game with
# the patch skipped 379854 draws, and the line came 0 times. The verdict was IGUAL, and the next round did not know the
# fact: its plan asked again for the reason of the skips. When each added line of PATCH is a part of a log call
# (LOG, LOG_LIMIT, fprintf, printf, puts), a comment or a blank line, and PATCH removes no line, this prints one line
# for each call: the fixed text of its format, the place, and how many times the text is in LOG. Else nothing.
# log_patch_facts.py --self-test
import re, sys

CALL = re.compile(r"\b(LOG_LIMIT|LOG|fprintf|printf|puts|fputs)\s*\(")
HUNK = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)")


def calls(patch):
    """-> [(file, line, format)] of the added log calls, or None when the patch is not only log lines."""
    out, f, line, depth, cur = [], None, 0, 0, None
    for l in patch.split("\n"):
        if l.startswith("+++ "):
            f = l[6:] if l.startswith("+++ b/") else l[4:]
        elif l.startswith("--- "):
            continue
        elif (m := HUNK.match(l)):
            line = int(m.group(1))
        elif l.startswith("-"):
            return None   # a removed line changes the code, not only the log
        elif l.startswith("+"):
            body = l[1:].strip()
            if depth == 0:
                if not body or body.startswith(("//", "/*", "*")):
                    line += 1
                    continue
                if not CALL.search(body):
                    return None
                cur = [f, line, body]
            else:
                cur[2] += " " + body
            depth += body.count("(") - body.count(")")
            if depth <= 0:
                depth = 0
                out.append(tuple(cur))
            line += 1
        elif l.startswith(" "):
            line += 1
    return out if out and depth == 0 else None


def fixed_text(call):
    """The longest piece of the first string of the call with no format directive, at least 8 characters."""
    m = re.search(r'"((?:[^"\\]|\\.)*)"', call)
    if not m:
        return None
    parts = [p.strip() for p in re.split(r"%[-+ #0-9.*]*(?:hh|h|ll|l|z|j|t|L)?[a-zA-Z%]|\\n|\\t", m.group(1))]
    best = max(parts, key=len, default="")
    return best if len(best) >= 8 else None


def facts(patch, log, gen, base8):
    found = calls(patch)
    if not found:
        return []
    out = []
    for f, line, call in found:
        t = fixed_text(call)
        if t:
            n = log.count(t)
            out.append('medido com o patch de log de %s (build %s): "%s" (%s:%d) apareceu %d vezes no jogo com o patch'
                       % (gen, base8, t, f.rsplit("/", 1)[-1], line, n))
    return out


def self_test():
    p = ("--- a/src/nx/gpu/vk/render.c\n+++ b/src/nx/gpu/vk/render.c\n@@ -3758,6 +3758,8 @@\n"
         "                 draw_differs(\"shaders\");\n"
         "+            LOG_LIMIT(4, \"vulkan: draw skipped (shaders not made): vs=%llx fs=%llx\\n\",\n"
         "+                      (unsigned long long)a, (unsigned long long)b);\n             g_vk_skipped++;\n")
    f = facts(p, "x\n[ 1.0] vulkan: draw skipped (shaders not made): vs=1 fs=2\n", "qwen3.8-t0.5", "99fc15a1")
    assert len(f) == 1 and "apareceu 1 vezes" in f[0] and "render.c:3759" in f[0] and "shaders not made" in f[0], f
    assert "apareceu 0 vezes" in facts(p, "", "g", "b")[0]
    assert facts(p.replace("+            LOG_LIMIT", "+            x = 1;\n+            LOG_LIMIT"), "", "g", "b") == []
    assert facts(p + "-    old();\n", "", "g", "b") == []
    assert facts("--- a/x.c\n+++ b/x.c\n@@ -1 +1,2 @@\n+    /* only a comment */\n", "", "g", "b") == []
    print("self-test OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
    else:
        patch = open(sys.argv[1], encoding="utf-8", errors="replace").read()
        log = open(sys.argv[2], encoding="utf-8", errors="replace").read()
        print("\n".join(facts(patch, log, sys.argv[3], sys.argv[4])))

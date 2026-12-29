#!/usr/bin/env python3
# onde_patch.py DIFF SRC: one line "where: file:line, in function()" for each hunk of DIFF, for tentativas.txt. The line
# is the first changed line of the hunk in SRC (the base, before the patch), and the function is the C function that
# holds it. On 2026-10-30 qwen3.8 wrote that "the previous patches targeted svc_signal_addr", but the three refuted
# patches were in the condition variable code: tentativas.txt kept only the "-" and "+" lines.
# onde_patch.py --self-test runs the parser on a small diff.
import os, re, sys

HUNK = re.compile(r"^@@ -(\d+)(?:,\d+)? \+(\d+)(?:,\d+)? @@")
DEF = re.compile(r"^[A-Za-z_][A-Za-z0-9_ *]*?\b([A-Za-z_]\w*)\s*\(")
NOT_DEF = {"if", "for", "while", "switch", "return", "sizeof"}


def hunks(diff):
    """(path, first line of the hunk, first changed line) of each hunk, in the numbers of the old file. A hunk that
    only adds gives the old line before which it adds."""
    # the counts of the "@@" line can be wrong (the generators' diffs apply with --recount): a file header is a
    # "--- " line with a "+++ " line after it
    out, path, old, first, inside = [], None, 0, None, False
    lines = diff.split("\n")
    for i, l in enumerate(lines):
        header = l.startswith("--- ") and i + 1 < len(lines) and lines[i + 1].startswith("+++ ")
        if l.startswith("diff --git") or header:
            inside = False
        if header:
            p = re.sub(r"^--- (a/)?", "", l).split("\t")[0].strip()
            path = p if p != "/dev/null" else None
        elif l.startswith("+++ ") and not inside:
            p = re.sub(r"^\+\+\+ (b/)?", "", l).split("\t")[0].strip()
            path = p if p != "/dev/null" else path
        elif HUNK.match(l):
            start = old = int(HUNK.match(l).group(1))
            first, inside = None, True
        elif inside and path:
            if l[:1] in ("-", "+") and first is None:
                first = old
                out.append((path, start, first))
            if l[:1] in (" ", "-"):
                old += 1
    return out


def function_at(lines, n):
    """The name of the C function whose body holds line n (1 is the first line), or None between functions."""
    for k in range(min(n, len(lines)), 0, -1):
        l = lines[k - 1]
        if l.startswith("}") and k < n:
            return None
        m = DEF.match(l)
        if m and m.group(1) not in NOT_DEF and not l.rstrip().endswith(";") and not l.startswith("#"):
            return m.group(1)
    return None


def where(diff, src):
    out = []
    for path, _, line in hunks(diff):
        f = os.path.join(src, path or "")
        lines = open(f, encoding="utf-8", errors="replace").read().split("\n") if path and os.path.isfile(f) else []
        fn = function_at(lines, line) if lines else None
        out.append("where: %s:%d, %s" % (path, line, "in %s()" % fn if fn else "outside a function" if lines else "a new file"))
    return out


def self_test():
    import tempfile
    c = "int g;\nstatic void a(int x) {\n    x++;\n    x--;\n}\nu32 svc_signal_cv(u64 key,\n                  i32 count) {\n    if (count)\n        wake(key);\n    return 0;\n}\n"
    d = ("diff --git a/k.c b/k.c\n--- a/k.c\n+++ b/k.c\n@@ -2,3 +2,3 @@ static void a(int x) {\n static void a(int x) {\n"
         "-    x++;\n+    x += 2;\n     x--;\n@@ -8,2 +8,3 @@ u32 svc_signal_cv(u64 key,\n     if (count)\n+        log();\n"
         "         wake(key);\n--- /dev/null\n+++ b/n.c\n@@ -0,0 +1 @@\n+int n;\n")
    assert hunks(d) == [("k.c", 2, 3), ("k.c", 8, 9), ("n.c", 0, 0)], hunks(d)
    assert hunks(d.replace("@@ -8,2 +8,3 @@", "@@ -8,9 +8,1 @@")) == hunks(d)   # wrong counts, as --recount takes them
    with tempfile.TemporaryDirectory() as t:
        open(os.path.join(t, "k.c"), "w").write(c)
        w = where(d, t)
        assert w == ["where: k.c:3, in a()", "where: k.c:9, in svc_signal_cv()", "where: n.c:0, a new file"], w
    assert function_at(c.split("\n"), 1) is None and function_at(c.split("\n"), 6) == "svc_signal_cv"
    print("self-test OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        sys.exit(0)
    for w in where(open(sys.argv[1], encoding="utf-8", errors="replace").read(), sys.argv[2]):
        print(w)

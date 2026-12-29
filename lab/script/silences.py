#!/usr/bin/env python3
# silences.py RUN_DIR [DIFF]: exit 1 when the diff (RUN_DIR/patch.diff by default) only hides the goal warning of
# alvo-linha.txt. It removes or edits the LOG line that prints the warning, or the last word of the warning as a string
# literal. On 2026-10-29 a generator for an "interpreted" MME macro put the LOG_LIMIT under "if (k >= 0)": the
# warning went, and the macro still ran in the interpreter.
import os, re, sys

run = sys.argv[1]
_here = os.path.dirname(os.path.abspath(__file__))
diff = sys.argv[2] if len(sys.argv) > 2 else os.path.join(run, "patch.diff")
def read(path):
    return open(path, encoding="utf-8", errors="replace").read().strip() if os.path.exists(path) else ""
goal_line = read(os.path.join(run, "alvo-linha.txt")) or read(os.path.join(run, "alvo.txt"))
if not os.path.exists(diff):
    sys.exit(0)
# a diff that a person rejected (aceitos/rejeitados) is no attempt: on 2026-10-30 the judge accepted a Galaxy patch that
# made a pushbuffer header eat a method word
def changes(t):
    return sorted(l for l in t.split("\n") if l[:1] in "+-" and not l.startswith(("+++", "---")) and l[1:].strip())
mine = changes(read(diff))
rej = os.path.join(_here, "aceitos", "rejeitados")
for f in sorted(os.listdir(rej)) if os.path.isdir(rej) else []:
    if f.endswith(".diff") and mine and changes(read(os.path.join(rej, f))) == mine:
        print("the diff is the rejected patch %s (PATCHES.md tells why)" % f)
        sys.exit(1)
# "reject diff: REGEX" in the run's facts (from fatos/<id>.txt): a change that a person ruled out. On 2026-10-30 a
# patch let RED's 64-bit size into a 32-bit atomic add (Arceus), which gives wrong values with no warning
for fact in read(os.path.join(run, "fatos.txt")).split("\n"):
    m = re.match(r"\s*reject diff: (.+?)\s+--\s+(.+)$", fact)
    if not m:
        continue
    for l in read(diff).split("\n"):
        if l.startswith("+") and not l.startswith("+++") and re.search(m.group(1), l):
            print("rejected patch by a fact (%s): %s" % (m.group(2)[:100], l[1:].strip()[:80]))
            sys.exit(1)
if read(os.path.join(run, "objetivo.txt")) != "aviso" or not goal_line:
    sys.exit(0)
allw = [w for w in re.split(r"[^A-Za-z]+", goal_line) if len(w) >= 4]
words, last = allw[:4], (allw[-1:] or [""])[0]
hits = [l for l in read(diff).split("\n") if l.startswith("-") and not l.startswith("---")
        and (re.search(r"\b(LOG|WARN|ERR|INFO)\w*\s*\(", l) and sum(w in l for w in words) >= 2 or last and '"%s"' % last in l)]
# a LOG call over many lines: "LOG_LIMIT(4," on one line and the text on the next. On 2026-10-31 qwen3.6 replaced the
# whole LOG_LIMIT of the storage image warning with "return VK_NULL_HANDLE", and kimi-k3 approved "only the log noise"
if not hits:
    _minus = [l for l in read(diff).split("\n") if l.startswith("-") and not l.startswith("---")]
    for _i, _l in enumerate(_minus):
        if re.search(r"\b(LOG|WARN|ERR|INFO)\w*\s*\(", _l) and sum(w in " ".join(_minus[_i:_i + 4]) for w in words) >= 2:
            hits = [_l + " " + " ".join(x[1:].strip() for x in _minus[_i + 1:_i + 2])]
            break
# "X is not implemented, its commands answer without doing anything": a service of @stub commands and a registration
# also answers without doing anything, with no warning. A patch for it must add C code that does something
if not hits and "not implemented" in goal_line:
    cur, real = "", 0
    for l in read(diff).split("\n"):
        if l.startswith("+++ "):
            cur = l[4:]
        elif l.startswith("+") and not l.startswith("+++") and cur.endswith(".c"):
            t = l[1:].strip()
            if t and not re.match(r"(/\*|\*|//|#include|\{|\}|\)|;)", t) and not re.search(r"register|\bsvc_add|\{\s*\"", t):
                real += 1
    # a registration of an interface that the runtime already has (ssl:s next to ssl) is real: only new @stub
    # commands with no C code are a stand-in
    if real == 0 and re.search(r"^\+.*@stub", read(diff), re.M):
        hits = ["new @stub commands and a registration, no C code that does something"]
# "not translated": a patch that only says that an instruction is supported, with no code that translates it, makes
# the translator emit a wrong shader with no warning. On 2026-10-30 qwen3.8 and gpt-oss both added
# "case O_LDC: return 1;" to supported() for Galaxy 2
if not hits and "not translated" in goal_line:
    plus = [l[1:].strip() for l in read(diff).split("\n") if l.startswith("+") and not l.startswith("+++")]
    plus = [t for t in plus if t and not re.match(r"(/\*|\*|//)", t)]
    if plus and all(re.fullmatch(r"(case O_\w+:\s*)*(return 1;)?", t) for t in plus):
        hits = ["only \"case ...: return 1;\": the instruction is called supported, and no code translates it"]
# a new condition that compares with a value of the warning line (0x0001fff0, 2026-10-30: qwen3.8 and gpt-oss both
# wrote "w != 0x0001fff0") hides that one case and decodes nothing
vals = {v.lstrip("0") for v in re.findall(r"\b[0-9a-f]{6,16}\b", goal_line) if v.lstrip("0")}
for l in read(diff).split("\n"):
    if not hits and l.startswith("+") and not l.startswith("+++") and re.search(r"[!=]=|\bif\b|case\b", l):
        if any(re.search(r"0x0*%s\b" % re.escape(v), l, re.I) for v in vals):
            hits = ["a condition on the value %s of the warning line" % l[1:].strip()[:80]]
if hits:
    h = hits[0]
    if h.startswith("-"):  # a line of the diff
        print("the diff changes the line that prints the goal warning: %s" % h[1:].strip()[:120])
    else:
        print("the diff hides the goal warning: %s" % h[:160])
    sys.exit(1)

#!/usr/bin/env python3
# gen_patch.py MODEL RUN_DIR SRC FILE[:FIRST-LAST]...
# Asks a local model (Ollama) for a change, from the run's scan (scan.json), the analysis (analysis.json)
# and the parts of the source files given. Writes RUN_DIR/patch-reply.md (the whole answer) and RUN_DIR/patch.diff.
# The patch is not applied here: the test step applies it in its own worktree.
# The change comes as blocks of old and new text (2026-11-03), the format of aplica_melhoria.py: about half of the
# diffs of the generators did not apply in the night of 11-02. The blocks become the unified diff that the next steps
# read (repair_diff.blocks_to_diff), and a ```diff block is the fallback.
# Env: SNX_TEMPERATURA (the temperature of a local model, 0.2), SNX_GEN_RESPOSTA (a file with an answer, in place of
# the model, for testa-pipeline.sh), SNX_GERADOR_LIMITE (the time limit of this generator in seconds, default from oc.ORCAMENTO_GERADOR, 0 for none).
import json, os, re, signal, subprocess, sys

# M149, M217: one time limit for the whole generator, all its calls and retries. On 2026-11-05 each call of qwen3.8
# took more than 1 hour, and 3 calls took more than 3 hours with no patch. The limit is a BaseException, so the
# "except OSError" of the model calls does not take it for a failed call and ask the next model. subprocess.run kills
# its child (opencode, claude) when the exception goes through it.
# shortcut: subprocess.run is used with ``start_new_session=True`` and ``oc.py`` (lines 215‑221) calls ``killpg``,
# which terminates the entire process group, so the timeout applies to all grandchildren as well.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import oc  # noqa: E402
LIMITE = int(os.environ.get("SNX_GERADOR_LIMITE", str(oc.orcamento_gerador())) or 0)
LIMITE_TEXTO = "no answer: the generator time limit of %d s (SNX_GERADOR_LIMITE)"


class _Limite(BaseException):
    pass


def _alarme(_sig, _frame):
    raise _Limite()


def _fim_do_limite(tipo, valor, tb):
    if not issubclass(tipo, _Limite):
        return sys.__excepthook__(tipo, valor, tb)
    if len(sys.argv) > 2 and os.path.isdir(sys.argv[2]):
        open(os.path.join(sys.argv[2], "patch-reply.md"), "w").write(LIMITE_TEXTO % LIMITE + "\n")
    print("gen_patch.py: " + LIMITE_TEXTO % LIMITE, file=sys.stderr)


if LIMITE > 0 and not os.environ.get("SNX_GEN_RESPOSTA"):
    sys.excepthook = _fim_do_limite
    signal.signal(signal.SIGALRM, _alarme)
    signal.alarm(LIMITE)



def length_messages(system, user, first):
    """The messages of the call after an answer that the token limit cut with no diff: the first answer as the model's
    turn, then a request for the assumptions and the diff only (2026-10-30: qwen3.8 reasoned until num_predict ran out,
    in the middle of a sentence, two rounds in a row)."""
    return [{"role": "system", "content": system}, {"role": "user", "content": user},
            {"role": "assistant", "content": first},
            {"role": "user", "content": "Your answer stopped at the token limit, before the change. Do not reason again. "
                                        "Give only \"Assumptions:\" (one line for each value that you assume) and "
                                        "then the change as blocks of old and new text."}]


def cut_with_no_diff(done_reason, has_diff):
    return done_reason == "length" and not has_diff


def truncated_diff(text, diff, done_reason=None):
    """True when a reply was cut mid-diff: token limit, unclosed ```diff fence, or a @@ hunk with fewer lines than declared."""
    if done_reason == "length":
        return True
    i = text.rfind("```diff\n")
    if i >= 0 and "```" not in text[i + 8:]:
        return True
    if not diff:
        return False
    hunks = re.split(r"(?m)^(?=@@ )", diff)
    for h in hunks:
        m = re.match(r"^@@ -\d+(?:,(\d+))? \+\d+(?:,(\d+))? @@", h)
        if not m:
            continue
        lines = h.split("\n")[1:]
        if m.group(1) and sum(1 for l in lines if l.startswith((" ", "-"))) < int(m.group(1)):
            return True
        if m.group(2) and sum(1 for l in lines if l.startswith((" ", "+"))) < int(m.group(2)):
            return True
    return False


def outside_hunks(diff, places, slack=10):
    """(file, line, distance) of each hunk whose first changed line is more than slack lines from each place of the
    plan in its file (2026-10-30: two patches changed sync.c:232 and 262, outside the places 283-343 and 360-420, and
    each one cost a build, a ctest and a game run). A file with no place of the plan, or a plan with no place: no check."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from onde_patch import hunks
    out = []
    for path, _, line in hunks(diff):
        mine = [(int(x["first"]), int(x["last"])) for x in places if isinstance(x, dict) and x.get("file") == path
                and isinstance(x.get("first"), int) and isinstance(x.get("last"), int)]
        dist = min((max(a - line, line - b, 0) for a, b in mine), default=None)
        if dist is not None and dist > slack:
            out.append((path, line, dist))
    return out


if sys.argv[1:] == ["--self-test"]:
    _d = "--- a/k.c\n+++ b/k.c\n@@ -230,3 +230,3 @@\n a\n-b\n+c\n@@ -290,2 +290,2 @@\n-d\n+e\n--- a/h.h\n+++ b/h.h\n@@ -5 +5,2 @@\n x\n+y\n"
    _pl = [{"file": "k.c", "first": 283, "last": 343}, {"file": "k.c", "first": 360, "last": 420}]
    assert outside_hunks(_d, _pl) == [("k.c", 231, 52)], outside_hunks(_d, _pl)
    assert outside_hunks(_d, [{"file": "k.c", "first": 241, "last": 300}]) == []   # 231 is 10 lines from 241
    assert outside_hunks(_d, []) == []
    _m = length_messages("S", "U", "the first answer")
    assert [x["role"] for x in _m] == ["system", "user", "assistant", "user"] and _m[2]["content"] == "the first answer"
    assert cut_with_no_diff("length", False) and not cut_with_no_diff("length", True) and not cut_with_no_diff("stop", False)
    assert truncated_diff("```diff\n@@ -1,2 +1,2 @@\n a\n", "", None)
    assert truncated_diff("x", "--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n a\n-b\n", None)
    assert not truncated_diff("```diff\n@@ -1,2 +1,2 @@\n a\n-b\n+c\n```", "--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n-b\n+c\n", "stop")
    print("self-test OK")
    sys.exit(0)

model, run, src = sys.argv[1], sys.argv[2], sys.argv[3]
specs = sys.argv[4:]
# Fernando, 2026-11-21: the script never calls Claude Code. A claude/ generator (the level 3 list, a queued candidate)
# then asks the free models, as the menu label says. On 2026-12-11 the 3 generators of a round each stopped in 8 s
# with "no answer from claude/claude-sonnet-5-5", and the pass ended with no patch in the game
if model.startswith("claude/") and oc.SEM_CLAUDE:
    print("gen_patch: Claude desligado, %s vira %s (a cascata gratis)" % (model, oc.FREE[0]), flush=True)
    model = oc.FREE[0]
# the inputs of this step: a file that is missing stops the step with 2 and its name, before any work. plano.json is
# not one of them: the generator runs with no plan too
for _need in ("scan.json", "analysis.json"):
    if not os.path.isfile(os.path.join(run, _need)):
        print("gen_patch.py: the input file is missing: %s" % os.path.join(run, _need), file=sys.stderr)
        sys.exit(2)
_done = None   # the done_reason of the local model (Ollama): "length" when num_predict cut the answer
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from classify import compact  # noqa: E402

scan = compact(json.load(open(os.path.join(run, "scan.json"))))
analysis = json.load(open(os.path.join(run, "analysis.json")))
# the planner's plan (etapa 4), when there is one: until 2026-10-29 the generator never read it, and only the code
# ranges of the plan reached it
plan = {}
# the plan's critics (SNX_CRITIC=off turns them off, SNX_CRITIC=a,b sets them), chosen by their test on 10 plans: each
# one had 7 of 9 right and no missed contradiction. They read the final plan one time: the first generator that reads
# plano.json runs them and writes their problems into its check, and the next generators find "critic" in it. Until
# 2026-11-07 plan.py ran them in each plan (4, 4b, 4c), and they repeated the 4v
# off by default since 2026-11-15 (the automatic-session plan, part B): 50 plans had the critics, and they kept 0
# contradictions. SNX_CRITIC=on turns these two on again
CRITIC = "qwen3.6:35b-a3b-coding,hf.co/HauhauCS/Gemma4-26B-A4B-QAT-Uncensored-HauhauCS-Balanced-MTP:Q4_K_M"
if os.path.exists(os.path.join(run, "plano.json")):
    p = json.load(open(os.path.join(run, "plano.json")))
    _critic = os.environ.get("SNX_CRITIC") or "off"
    _critic = CRITIC if _critic == "on" else _critic
    if _critic != "off" and "critic" not in p and not os.environ.get("SNX_PASSO") and not os.environ.get("SNX_GEN_RESPOSTA"):
        from critic import critique_all  # noqa: E402
        print("the critics (%s) read the final plan" % _critic, flush=True)
        _left = signal.alarm(0)   # the time of the critics is not the time of the generator (SNX_GERADOR_LIMITE)
        p["critic"] = _critic
        try:
            kept, p["critics"] = critique_all(_critic.split(","), p, p.get("lines") or {})
            for c in kept:
                p.setdefault("check", []).append("contradicts %s (%s, by %s): %s" % (
                    c["line"], c["item"], "+".join(c["by"]), c["why"][:160]))
        except Exception as e:
            p.setdefault("check", []).append("the critic failed: %s" % str(e)[:100])
        if _left:
            signal.alarm(_left)
        json.dump(p, open(os.path.join(run, "plano.json"), "w"), ensure_ascii=False, indent=1)
    plan = {k: p.get(k) for k in ("hypothesis", "evidence", "places", "steps", "edge_cases", "verify", "missing", "diagnostic")}
    plan["problems found in the plan"] = p.get("check", [])

parts = []
given = []   # (path, first, last) of each part, for the second question below
for spec in specs:
    path, _, rng = spec.partition(":")
    lines = open(os.path.join(src, path), encoding="utf-8", errors="replace").read().split("\n")
    first, last = 1, min(len(lines), 400)
    if rng:
        a, _, b = rng.partition("-")
        first, last = max(1, int(a)), min(len(lines), int(b or a))
    body = "\n".join("%d: %s" % (i, lines[i - 1]) for i in range(first, last + 1))
    parts.append("File %s, lines %d to %d (of %d). Each line starts with its number:\n%s"
                 % (path, first, last, len(lines), body))
    given.append((path, first, last))

# where the identifiers that the plan lists as missing, and those of the goal line's condition, get their value
# (trace_ident.py, no model). 2026-10-30: the plan said "Falta: the definition of needs_f64 and can_preserve_f64",
# no step sent it, and the 3 generators gave no diff because "the files do not show where it is set"
from trace_ident import trace  # noqa: E402
_idents = re.findall(r"`([A-Za-z_]\w*)`", str(plan.get("missing") or ""))
for _pl in (plan.get("places") or [])[:1]:
    _path = os.path.join(src, str(_pl.get("file", "")))
    if isinstance(_pl.get("first"), int) and os.path.isfile(_path):
        # each if of the place, not only its first line, and the names of "missing" with no backticks that occur in
        # the place. 2026-10-31: the place began at 4419, the goal's if was at 4422, the plan wrote can_subgroup with no
        # backticks, so trace() got no name, and 6 generators in 2 rounds said "no code in the input sets it"
        _all = open(_path, encoding="utf-8", errors="replace").read().split("\n")
        _last = _pl.get("last") if isinstance(_pl.get("last"), int) else _pl["first"]
        _text = "\n".join(_all[_pl["first"] - 1:min(len(_all), max(_last, _pl["first"]), _pl["first"] + 15)])
        for _c in re.finditer(r"\bif\s*\((.*?)\)\s*(return|\{|[a-z_]+\(|$)", _text, re.M):
            _idents += [w for w in re.findall(r"\b([a-z_]\w*)\b", _c.group(1)) if w not in _idents]
        _words = set(re.findall(r"\b([a-z_]\w*)\b", _text))
        _idents += [w for w in re.findall(r"\b([a-z_][a-z0-9]*_[a-z0-9_]+)\b", str(plan.get("missing") or ""))
                    if w in _words and w not in _idents]
# the names that "missing" quotes, in any form, first: trace() takes 6 (2026-10-31, can_subgroup was the 5th of 9)
_miss = str(plan.get("missing") or "")
_idents.sort(key=lambda w: not re.search(r"\b%s\b" % re.escape(w), _miss))
# only those, when there are some: the 6 names of the ifs took more than 2 min, can_subgroup alone 0.1 s
_idents = [w for w in _idents if re.search(r"\b%s\b" % re.escape(w), _miss)] or _idents
_traced = trace(src, _idents[:6]) if _idents else ""
# one hop more for a global in the traced lines (g_vk_subgroup_stages, 2026-10-31): Opus got to pipeline.c:145 and
# asked for the lines that assign it. trace() shows one line around each hit, so the whole statement, to its ";"
# the globals of the expression that a call passes as a traced name first ("passes (g_x & s) != 0 as can_subgroup")
_gx = " ".join(e for e, n in re.findall(r"passes (.+?) as (\w+)\):", _traced) if n in _idents)
for _gv in [w for w in dict.fromkeys(re.findall(r"\b(g_[a-z0-9_]+)\b", _gx + " " + _traced)) if w not in _idents][:2]:
    _r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^[[:space:]]*%s[[:space:]]*(=([^=]|$)|\|=|&=)" % _gv, "--", "src/"],
                        capture_output=True, text=True)
    for _h in _r.stdout.splitlines()[:2]:
        _p, _n, _ = _h.split(":", 2)
        _ls = open(os.path.join(src, _p), encoding="utf-8", errors="replace").read().split("\n")
        _n = int(_n)
        _e = next((k for k in range(_n, min(len(_ls), _n + 14) + 1) if _ls[k - 1].rstrip().endswith(";")), _n)
        _traced += "\n\n%s:%d (%s is set here):\n%s" % (_p, _n, _gv, "\n".join(
            "%d: %s" % (i, _ls[i - 1]) for i in range(max(1, _n - 2), _e + 1)))
if _traced:
    parts.append("Where these identifiers get their value (%s), found in the source without a model:\n%s"
                 % (", ".join(_idents[:6]), _traced))

SYSTEM = """You write one small patch for ScarletNX, a recompiler and runtime for Switch games, in C99.
Rules:
- Change only the files that the user gives. Keep their style.
- First write "Values in this run:". List the values from the log that choose the code path of the code you change
  (quote the log line), the branch that these values take, and what that branch gives now. On 2026-10-29, 7 of 10
  patches changed a branch that the run never took.
- The diff must change what runs with these values. If the change depends on a value that nobody knows yet (see
  the investigation's "values_needed"), say which one and give no diff.
- Then explain the mechanism: what the game expects, and what the runtime gives instead. Use 5 sentences or fewer.
- Do not add delays, retries or special cases for one game.
- Write the smallest diff that fixes the cause. Before you write new code, reuse the helpers, macros and tables that
  the files already have. Add no option, flag, abstraction or code for later. Keep the checks and the error handling
  of the code that you change. (From the Ponytail skill, 2026-11-02.)
- If the files do not show the cause, say so and give no change.
- If the warning is expected (comes from the game's data or design, not from a bug in the runtime), answer with
  "SEM_CORRECAO: <motivo>" and give no diff. The motivo must explain why the runtime cannot fix this.
"""
FORMAT = """- Give the change as blocks of old and new text, one block for each place, in this form:
FILE: path/of/the/file.c
<<<<<<< OLD
(lines copied exactly from the file, without the line-number prefixes, enough of them to be found one time)
=======
(the new lines)
>>>>>>> NEW
- A new file is a block with an empty OLD text.
- If you cannot write blocks, give one unified diff in a ```diff block instead."""
SYSTEM += FORMAT
# a diagnostic plan (plan.py): the places do not show the cause, so the patch only measures. On 2026-11-11 the plan
# asked for LOG lines in the present path, and 3 generators changed its conditions instead (IGUAL each time)
if plan.get("diagnostic"):
    SYSTEM += ("\n- This plan is diagnostic: it measures, it fixes nothing. Add LOG or LOG_LIMIT lines (and the locals "
               "that they print) and change no existing line. A patch that removes or changes a line is refused.")
# the investigation (etapa 5) and the values that somebody measured since (valores.txt, written by hand)
inv = json.load(open(os.path.join(run, "investigacao.json"))) if os.path.exists(os.path.join(run, "investigacao.json")) else {}
inv = {k: inv.get(k) for k in ("functions", "conditions", "values_needed", "how_to_get_them")} if inv else {}
measured = open(os.path.join(run, "valores.txt")).read().strip() if os.path.exists(os.path.join(run, "valores.txt")) else ""
# the patches already tried in this run and what the test or the game said (tentativas.txt). On 2026-10-29 a heap
# that grew from 8 to 33 GiB gave the same failure in the game: the next model must not try it again
tried = open(os.path.join(run, "tentativas.txt")).read().strip() if os.path.exists(os.path.join(run, "tentativas.txt")) else ""
# the last 8 attempts only: on 2026-10-31 the sim's tentativas.txt grew to 61 KB, and a local generator took 20 min
_tries = re.split(r"(?m)^(?=## )", tried)
if len(_tries) > 9:
    tried = "(%d older attempts left out)\n\n%s" % (len(_tries) - 9, "".join(_tries[-8:]).strip())
# a value is measured when its register or address shows in valores.txt: on 2026-10-29 the lock opened with a
# valores.txt of svcGetInfo answers, and none of the x1, x2 that the investigation asked for

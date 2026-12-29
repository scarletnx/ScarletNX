#!/usr/bin/env python3
# feature.py: the feature mode of the rounds (2026-11-03). A night of rounds did not get a game past its first cutscene
# on the iPhone: the game needs about 4 GiB, and the iOS limit is about 4 GiB. Small patches cannot fix that. A feature
# of features/<CATEGORY>.txt can: Opus writes a design of small steps (one file, about 40 lines and a check each), the
# generators write one step at a time, and the game runs at the end (rodada_feature in snx-etapas.sh).
# The state of each feature is in features/estado/<issue>.md, and the sum of its steps in <issue>.diff, so that the next
# round or pass continues it.
# Commands:
#   proxima CAT                  the issue of the first feature of features/CAT.txt that is not done
#   desenho ISSUE CAT RUN SRC    Opus writes the design, when the state has none. Then 3 EGM reviewers read it, and
#                                Opus writes it again once (review)
#   desenho-issue N ISSUE_MD RUN SRC   the design for an open GitHub issue (the option "Issues abertas", plan
#                                issues-option.md revision 4), state key i<N>. Each model call goes through
#                                oc.em_cascata. Exit 3: no place in the code, 5: PRECISA DE DECISAO, 6: a sensitive
#                                text (seguro.py), 7: no answer, 1: two failed designs. The reason is in RUN/feature-fim.txt
#   passo ISSUE SRC              the next step, "N|FILE|SPEC|CHECK" (SPEC for gen_patch.py), nothing at the end
#   prompt ISSUE N [ERRO] [WT]        the text of step N for gen_patch.py (SNX_PASSO), with the error of the last try; WT is an optional worktree path
#   marca ISSUE ok N MODEL | falhou N TEXT | lab N EXCEPTION | jogo VERDICT    one line in the history, and the state
# Env: SNX_FEATURE_MODELO (claude/claude-sonnet-5-5: Sonnet, then Opus), SNX_FEATURE_RESPOSTA (a file with a design, in place of the model,
# or a folder: then each model call reads the next file 1.txt, 2.txt, ... and a missing file is no answer).
import datetime, json, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
EST = os.path.join(HERE, "features", "estado")
MAX_FALHAS = 3          # rounds with the same step failing: then the feature stops for a person
MAX_JOGO = 2            # ends with no verdict of the game
# the reviewers of a new design: the EGM agent prompts, always Opus, never a local model. Step 6 of #731 changed the
# parameters of tex_create and left the call at texture.c:1400 for a later step, and the feature stopped after 3 rounds
# of "too few arguments" (2026-11-03). A reviewer with no context reads only the design and the code that it names
REVISORES = ("implementation_readiness", "codebase_details", "design_critic")
# Sonnet, then Opus (oc.CLAUDE, the automatic-session plan, part A, 2026-11-15)
REVISOR_MODELO = "online e local" if os.environ.get("SNX_CLAUDE") != "1" else "claude (Sonnet, depois Opus)"
# the default model of the design: oc.chat asks the named Claude model first, then the other one
FEATURE_MODELO = os.environ.get("SNX_FEATURE_MODELO", "claude/claude-sonnet-5-5")
REVISOR_DIR = os.path.expanduser("~/.claude/plugins/marketplaces/egm/agents")
FIELD = re.compile(r"^- ([a-z][a-z ]*): (.*)$")
STEP = re.compile(r"^STEP (\d+)\b.*$", re.M)


def features(cat):
    out = []
    for line in open(os.path.join(HERE, "features", cat + ".txt"), encoding="utf-8"):
        parts = [p.strip() for p in line.split("|")]
        if line.startswith("#") or len(parts) < 3 or not parts[0].isdigit():
            continue
        out.append({"issue": parts[0], "title": parts[1], "desc": " | ".join(parts[2:])})
    return out


def path(issue):
    return os.path.join(EST, "%s.md" % issue)


def load(issue):
    """{"fields": {name: value}, "design": text, "history": [lines]} of the state file, or None."""
    if not os.path.exists(path(issue)):
        return None
    st = {"fields": {}, "design": "", "history": [], "head": ""}
    part = "fields"
    for line in open(path(issue), encoding="utf-8").read().split("\n"):
        if line.startswith("# "):
            st["head"] = line
        elif line == "## desenho":
            part = "design"
        elif line == "## historico":
            part = "history"
        elif part == "fields" and (m := FIELD.match(line)):
            st["fields"][m.group(1)] = m.group(2)
        elif part == "design":
            st["design"] += line + "\n"
        elif part == "history" and line.strip():
            st["history"].append(line)
    st["design"] = st["design"].strip()
    return st


def save(issue, st, note=None):
    if note:
        st["history"].append("- %s %s" % (datetime.datetime.now().strftime("%Y-%m-%d %H:%M"), " ".join(note.split())[:400]))
    os.makedirs(EST, exist_ok=True)
    text = st["head"] + "\n\n" + "".join("- %s: %s\n" % kv for kv in st["fields"].items())
    text += "\n## desenho\n\n%s\n\n## historico\n\n%s\n" % (st["design"] or "(nenhum ainda)", "\n".join(st["history"]))
    tmp = path(issue) + ".tmp"
    open(tmp, "w", encoding="utf-8").write(text)
    os.replace(tmp, path(issue))


def steps(design):
    """[{"n", "title", "file", "where", "change", "check"}] of a design text."""
    out = []
    marks = list(STEP.finditer(design))
    for i, m in enumerate(marks):
        body = design[m.end():marks[i + 1].start() if i + 1 < len(marks) else len(design)]
        st, key = {"n": int(m.group(1)), "title": m.group(0)}, None
        for line in body.split("\n"):
            f = re.match(r"^\s*(file|where|change|check):\s*(.*)$", line, re.I)
            if f:
                key = f.group(1).lower()
                st[key] = f.group(2).strip()
            elif key == "change" and line.strip():
                st[key] += "\n" + line.rstrip()
        st["file"] = st.get("file", "").strip("`").strip()
        out.append(st)
    return out


def problems(design, src):
    sts = steps(design)
    if not sts:
        return ["the design has no STEP"]
    out = []
    for k, s in enumerate(sts, 1):
        if s["n"] != k:
            out.append("the steps are not numbered 1, 2, 3 in order")
        if not s.get("file") or not s.get("check") or not s.get("change"):
            out.append("step %d has no file, change or check" % k)
        elif not os.path.isfile(os.path.join(src, s["file"])) and not (
                s.get("where", "").lower().startswith("new file") and s["file"].startswith(("src/", "tests/", "cmake/"))):
            out.append("step %d: %s is not a file of the tree (a new file says \"where: new file\")" % (k, s["file"]))
    if len(sts) > 12:
        out.append("the design has %d steps, more than 12" % len(sts))
    return list(dict.fromkeys(out))


_RESPOSTA_N = [0]


def resposta_pronta():
    """The text of SNX_FEATURE_RESPOSTA: the file, or the next file of the folder (None when it is missing)."""
    r = os.environ["SNX_FEATURE_RESPOSTA"]
    if not os.path.isdir(r):
        return open(r, encoding="utf-8").read()
    _RESPOSTA_N[0] += 1
    p = os.path.join(r, "%d.txt" % _RESPOSTA_N[0])
    return open(p, encoding="utf-8").read() if os.path.exists(p) else None


def ask(system, user):
    if os.environ.get("SNX_FEATURE_RESPOSTA"):
        return resposta_pronta() or ""
    import oc
    return oc.chat(FEATURE_MODELO, system, user, timeout=1800)


SYSTEM = """You design a change to ScarletNX, a recompiler and runtime for Switch games, in strict C99 (Clang only).
A game dies on an iPhone because it needs more memory than iOS gives. Small patches did not fix it. You design one
feature that makes the runtime take less memory. Rules of the project: no delays, no retries, no special case for a
title ID. GPU work stays on the GPU. Code for tests stays in tests/. A new file starts with the two lines
"/* SPDX-License-Identifier: GPL-3.0-or-later" and "   Copyright 2026 the ScarletNX contributors */". A new setting
goes in src/nx/runtime/settings.txt (the build generates snx_settings.h from it)."""

FORMAT = """Split the feature into steps, in order. Each step changes one file, with at most about 40 lines, and has a
check. The check is "ctest NAME" (a test of tests/ that the step makes pass, a regular expression for ctest -R) or
"compile". Each step must compile and pass its check on top of the steps before it. The game runs only at the end.
A step that changes the parameters of a function also changes each call of that function in the same file, so that the
step compiles alone. A call in another file goes in the same step only if the step names that file too.
Write each step in this form, and nothing after the last step:
STEP 1: a short title
file: path/of/the/file.c
where: a function name or a short text that is in the file now, or "new file"
change: what to change, so that a small model can write it from this text and the code of the file
check: ctest NAME, or compile"""


def review(issue, text, src, issue_md=None):
    """[(reviewer, findings)] of the 3 reviewers, in parallel, also in features/estado/<issue>-revisao.md. For an issue
    (a key i<N>), review_issue()."""
    if issue.startswith("i"):
        return review_issue(issue, text, src, issue_md)
    import concurrent.futures
    import oc
    code, total = "", 0
    for p in dict.fromkeys(s["file"] for s in steps(text)):
        if not os.path.isfile(os.path.join(src, p)):
            continue
        lines = open(os.path.join(src, p), encoding="utf-8", errors="replace").read().split("\n")[:3000]
        if total + len(lines) > 12000:
            break
        total += len(lines)
        code += "\n=== %s (%d lines)\n%s\n" % (p, len(lines), "\n".join(lines))
    user = ("A design of a feature for ScarletNX, a recompiler and runtime for Switch games, in strict C99 (Clang only). "
            "Small models write it one step at a time, and each step must compile and pass its check alone. You have no "
            "tool: the design and the code that it names are below.\n\nThe rules of the steps:\n%s\n\nTHE DESIGN:\n%s\n\n"
            "THE CODE THAT THE DESIGN NAMES:%s" % (FORMAT, text, code or " none (only new files)"))

    def one(name):
        try:
            system = open(os.path.join(REVISOR_DIR, name + ".md"), encoding="utf-8").read()
            # with read tools in the source tree: a reviewer must find the callers and the users that the design does
            # not name (the shaders, render.c and a test of the first #731 design)
            # the online models first (they read the copy of the tree when Claude is off), then the local one, then Claude
            # only with SNX_CLAUDE=1 (Fernando, 2026-12-11: no call to the WS models before the others)
            text, _ = oc.em_cascata(LOCAL_ISSUE, system, user, oc.tem_texto, timeout=1800,
                                    claude_user=user + "\n\nYou can read and search the source tree with your tools: look "
                                    "also at the code that the design does not name.", tools="Read,Grep,Glob", cwd=src)
            if not text:
                raise RuntimeError("no answer from %s" % REVISOR_MODELO)
            return name, text.strip()
        except Exception as e:
            return name, "(no answer: %s)" % " ".join(str(e).split())[:300]
    with concurrent.futures.ThreadPoolExecutor(len(REVISORES)) as ex:
        out = list(ex.map(one, REVISORES))
    os.makedirs(EST, exist_ok=True)
    rev = "# Revisao do desenho da feature #%s (%s, %s)\n" % (
        issue, datetime.datetime.now().strftime("%Y-%m-%d %H:%M"), REVISOR_MODELO)
    rev += "".join("\n## %s\n\n%s\n" % (n, f or "(empty answer)") for n, f in out)
    open(os.path.join(EST, "%s-revisao.md" % issue), "w", encoding="utf-8").write(rev)
    return out



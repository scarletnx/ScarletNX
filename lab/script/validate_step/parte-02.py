def ask_local(prompt, model, timeout=None):
    # level 2 (2026-11-15): only the local model. Level 1 already asked the online models. Before, the free online
    # models came first here too (oc.online_primeiro, Fernando 2026-11-05)
    # oc.REVISOR_LOCAL_TIMEOUT is read here, not in the default: the fake oc of testa-pipeline.sh has no constants
    if not model:   # each local reviewer is an author of this round (local_model): the reviewers of fora
        return fora(prompt)
    timeout = timeout or oc.REVISOR_LOCAL_TIMEOUT
    body = {"model": model, "stream": False, "think": False,
            "options": {"temperature": 0, "num_ctx": 16384, "num_predict": 1024},
            "messages": [{"role": "user", "content": prompt}]}
    mm = (sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))) or __import__("memoria_mac"))
    try:
        # through oc.py, with a line in oc-chamadas.tsv, under the lock of the large local model and after its memory wait
        text = oc.pede_local_com_memoria(body, timeout, "http://127.0.0.1:11434/api/chat").get("message", {}).get("content", "").strip()
    except RuntimeError:
        # M112: no room for the local reviewer in MAX_JANELAS windows: the free opencode models, then Opus. The caller
        # sees the name of the one that answered
        mm.log("revisor: sem memoria para %s, revisa um modelo online do opencode, ou o Claude" % model)
        mm.na_tela("Revisor: sem memoria para %s, revisa um modelo online do opencode, ou o Claude" % model)
        return fora(prompt)
    except (OSError, ValueError) as e:
        print("# %s: %s" % (model, e), file=sys.stderr)
        text = ""
    if text:
        return text, model
    # the local model failed or gave nothing: opencode, then Claude (Fernando, 2026-11-04), never an author (USADOS)
    print("# %s falhou: revisa um modelo online do opencode, ou o Claude" % model, file=sys.stderr)
    return fora(prompt)


# The lenses (from the goldfish reviewers of Google's elephant-goldfish-model, 2026-11-02 and 2026-11-04): each lens is a
# fresh question with only one angle. "causa" asks if the change hits the cause. On 2026-10-30 the judge and the reviewer passed a Galaxy patch that made
# a pushbuffer header eat a method word: the warning went, and the command stream broke. A person caught it.
# Levels 2 and 3 only (SNX_LENTES sets it). It runs only when the first question finds no problem, so it costs one more call
LENS = {"causa": {
    "plan": "Does the hypothesis explain WHY the failure happens (the state or value that is wrong, and where it comes "
            "from), or only WHERE it shows? A plan that skips a check, a warning or an error path, or that returns "
            "success without the work, hides the cause.",
    "patch": "Does the patch fix the cause, or does it only silence the symptom? A patch that adds support that was "
             "missing, or that removes a check that the facts or the code show is wrong, fixes the cause: answer OK. "
             "Answer PROBLEM only when you can quote a line of the patch that makes the runtime consume, skip or drop "
             "data (words, bytes, commands, arguments) that the code shown does not justify, or that answers success "
             "without doing the work, so that the message goes away while the state stays wrong.",
},
    # "simples" (the zoom-out reviewer, 2026-11-04): a change that the runtime already has, or more code than the goal needs
    "simples": {
        "plan": "Is there a simpler change? Does the runtime code shown already have a helper, a path or a service "
                "command that does what a step asks? Answer PROBLEM only when you can name that code or the step that "
                "the goal does not need.",
        "patch": "Does the patch add code that the runtime code shown already has, or lines that the goal does not "
                 "need? Answer PROBLEM only when you can name the existing code or quote the lines to remove.",
    },
    # "claro" (the comprehension and readiness reviewers, 2026-11-04): a plan that the generator must guess at gives a
    # patch that guesses. Plan only: the patch is the code itself
    "claro": {
        "plan": "Read the plan as a model that never saw this project and must write the patch from it alone. Does each "
                "step name the file, the function and the value or the condition to change? Answer PROBLEM only when "
                "you can name a step that makes the writer guess, and say what the step must name.",
    },
}
QUESTIONS = {
    "causa": "Answer OK, or PROBLEM: and one to three sentences that name the symptom it hides and the cause to fix instead.",
}
# The test of 2026-11-02 (the Galaxy patch of aceitos/rejeitados and the 2 patches of aceitos/, which the game proved):
# devstral-small-2:24b (level 1) refused all 3 with a first, looser wording, and passed all 3 with this one, so level 1
# has no lens. glm-5.3-flash-free (level 2) refused the Galaxy patch with the right mechanism ("case 0: makes pb_decode
# treat a mode-0 word as a method-call header"), passed one good patch, and refused the other because no measured fact
# showed the removed budget check was wrong


def lens_q(lens):
    diag = ("\nPlan (diagnostic — LOG lines and counters requested here are the goal):\n" + plan_text
            if step == "patch" and (plan.get("diagnostic") or plan.get("so_medicoes")) else "")
    return ("You check one %s for ScarletNX, a C99 runtime for Switch games. You do not check style or the details. "
            "You check only one thing.\n\nGoal: %s\n\nFacts that measures proved:\n%s%s\n\nThe %s:\n%s\n\nThe runtime code "
            "around the places:\n%s\n\n%s\n%s" % (step, goal, facts or "none", diag, step,
                                                diff if step == "patch" else plan_text + resolved, code or "none", LENS[lens][step],
                                                QUESTIONS.get(lens, "Answer OK, or PROBLEM: and one to three sentences "
                                                                    "that say what is wrong and what to do instead.")))


level = os.environ.get("SNX_NIVEL", "1")
# level 2 is a local model, so only the general question (a lens costs one more Ollama run of minutes). The comments
# below from before 2026-11-15 use the old numbers: their level 1 is the local reviewer, and their level 2 the online one
lenses = [l for l in os.environ.get("SNX_LENTES", "geral" if level == "2" else "geral,causa,simples,claro").split(",")
          if l == "geral" or (l in LENS and step in LENS[l])] or ["geral"]

# Fernando, 2026-11-03: on 2026-11-02 devstral-small-2:24b refused all 3 patches of a round. Each patch that a level 1
# reviewer refuses goes to RECUSAS (model and sha1 of the diff). A level 1 reviewer that refused a patch that the game
# then approved (a diff in aceitos/ of the candidate queue, SNX_FILA) does not review again: the next model of
# SNX_REVISOR_LOCAL_ALT (default gpt-oss:20b, another family) that has no such refusal reviews instead
RECUSAS = os.environ.get("SNX_RECUSAS", os.path.join(os.path.dirname(os.path.abspath(run)), "recusas-revisor.txt"))
FILA = os.environ.get("SNX_FILA", os.path.join(os.path.dirname(os.path.abspath(__file__)), "fila"))


def sha(text):
    return hashlib.sha1(text.strip().encode("utf-8", "replace")).hexdigest()


def refused_approved(model):
    d = os.path.join(FILA, "aceitos")
    approved = set(sha(read(os.path.join(d, f))) for f in (os.listdir(d) if os.path.isdir(d) else [])
                   if f.endswith((".diff", ".patch")))
    return [l for l in read(RECUSAS).split("\n") if "\t" in l and l.split("\t")[0] == model
            and l.split("\t")[1].strip() in approved]


def local_model():
    """The local reviewer of level 2, or None when each local reviewer wrote a plan or a patch of this round."""
    first = os.environ.get("SNX_REVISOR_LOCAL", "devstral-small-2:24b")
    others = [m for m in os.environ.get("SNX_REVISOR_LOCAL_ALT", "gpt-oss:20b").split(",") if m and m != first]
    # 2026-11-15: gen_patch.py also writes the local generator into online-usados.txt. A local model never reviews its
    # own patch, the same rule as levels 1 and 3
    cands = [m for m in [first] + others if m not in USADOS]
    for m in cands:
        bad = refused_approved(m)
        if not bad:
            return m
        print("# %s refused %d patch(es) that the game approved" % (m, len(bad)), file=sys.stderr)
    return cands[-1] if cands else None


# Fernando, 2026-11-03: on 2026-11-02 glm-5.3-flash-free (level 2) refused all 4 patches of a round. A level 2 refusal
# also goes to RECUSAS. When a level 2 reviewer that refused a patch that the game then approved refuses again, the
# question runs one more time with STRICT, and that answer counts. On 2026-11-03 claude-opus-5-5 (level 3) refused
# both patches of a round, so a level 3 refusal also goes to RECUSAS and gets the same STRICT question
STRICT = ("\n\nThis reviewer refused patches that the game test then approved. A step that no measure of this run "
          "proves is not a fault by itself. Answer PROBLEM only when you can quote a line of the %s and say what it "
          "breaks." % step)


def record_refusal(model):
    # only a refused patch of level 1, 2 or 3, so that the game verdict of the same diff can show a wrong refusal later
    if level in ("1", "2", "3") and step == "patch":
        with open(RECUSAS, "a") as f:
            f.write("%s\t%s\n" % (model, sha(read(os.path.join(run, "patch.diff")))))


def ask_online(q):
    """Level 1: the free online models, with no model that wrote a plan or a patch of this round (USADOS)."""
    models = [m for m in oc.ordena(oc.FREE) if m not in USADOS]
    return oc.ask(q, models) if models else (None, None)


def ask_claude(q):
    """Level 3: Sonnet, then Opus, with no model that wrote the patch (the generator 14 is claude/claude-sonnet-5-5)."""
    models = [m for m in oc.CLAUDE if "claude/" + m not in USADOS]
    return oc.ask_claude(q, models) if models else (None, None)


def ask_level(q):
    if level in ("1", "3"):
        ask = ask_claude if level == "3" else ask_online
        text, model = ask(q)
        if text and model and problem(text) and refused_approved(model):
            print("# %s refused %d patch(es) that the game approved: ask again with STRICT"
                  % (model, len(refused_approved(model))), file=sys.stderr)
            t2, m2 = ask(q + STRICT)
            if t2:
                return t2, m2
        return text, model
    # level 2: when each local model is an author, ask_local gives the question to the online reviewers (fora). That
    # reviewer can also have refused a patch that the game approved (2026-11-12: gpt-oss-120b refused 3 of 3). The retry
    # runs the same path again, not the model that answered, because that model may be online
    text, model = ask_local(q, local_model())
    if text and model and problem(text) and refused_approved(model):
        print("# %s refused %d patch(es) that the game approved: ask again with STRICT"
              % (model, len(refused_approved(model))), file=sys.stderr)
        t2, m2 = ask_local(q + STRICT, local_model())
        if t2:
            return t2, m2
    return text, model


def problem(text):
    # only a PROBLEM at the start of a line: a "no PROBLEM here" in the prose of an OK is no verdict
    m = re.search(r"^\s*PROBLEM:?\s*(.*)", text, re.S | re.M)
    return " ".join(m.group(1).split())[:1200] if m and not re.match(r"\s*OK\b", text) else None


out = os.path.join(run, "valida-%s.txt" % step)


def finish(verdict, code):
    open(out, "w").write(verdict + "\n")
    print(verdict)
    sys.exit(code)


# All the lenses run at the same time, and none sees the others. The problems of all the lenses go into one verdict
# (the consolidator of elephant-goldfish-model, 2026-11-04): before, the first problem stopped the review, so the step
# ran again, fixed one fault and met the next lens on the next round
from concurrent.futures import ThreadPoolExecutor  # noqa: E402

with ThreadPoolExecutor(max_workers=len(lenses)) as pool:
    answers = dict(zip(lenses, pool.map(lambda l: ask_level(question if l == "geral" else lens_q(l)), lenses)))
verdict, code, problems, refused = None, 0, [], None
for lens in lenses:
    text, model = answers[lens]
    if not text:
        continue
    name = model.split("/")[-1] + ("" if lens == "geral" else ", " + lens)
    p = problem(text)
    u = re.search(r"^\s*UNPROVEN:?\s*(.*)", text, re.S | re.M) if lens == "geral" else None
    if dicas and u and not re.search(r"PROBLEM:", text):
        verdict, code = "SEM PROVA (%s): %s" % (name, " ".join(u.group(1).split())[:1200]), 3
    elif p:
        problems.append("(%s): %s" % (name, p[:1000]))
        refused = refused or model
    elif re.search(r"^\s*OK\b", text, re.M):
        verdict = verdict or "OK (%s)" % name
    # an answer with no OK, PROBLEM or UNPROVEN at the start of a line is no answer (SEM RESPOSTA, exit 2, if no lens answers)
if problems:
    record_refusal(refused)
    finish("PROBLEMA " + " | ".join(problems)[:3000], 1)
if not verdict:
    finish("SEM RESPOSTA: nenhum revisor do nivel %s respondeu" % level, 2)


# M227 (rodadas-switch2/2026-11-05_120131/relatorio.md:18): a SEM PROVA of the plan that doubts that a runtime object
# exists ("no measure proves that ScarletNX already has ... `session_new`") is a question that a search in src/ answers.
# Only the names in backquotes or with nn:: in a sentence that asks if something exists, and only with the form of a C
# name (an "_", a "::" or a capital after a small letter). RUN_DIR/valida-plan-busca.txt gets one line for each name,
# and etapas/auto.sh sends it to a revision 4c, or stops the plan when no name is in src/. A SEM PROVA with no such
# name, or a search that failed, keeps the old path (no file)
def runtime_names(text):
    names = []
    for s in re.split(r"(?<=[.;])\s+", text):
        if not re.search(r"\bexist\w*|\balready ha(?:s|ve)\b|\b(?:is|are) (?:defined|declared)\b|\bno such\b", s, re.I):
            continue
        for a, b in re.findall(r"`([A-Za-z_][\w:]*)(?:\(\))?`|\b(nn(?:::\w+)+)", s):
            n = a or b
            if ("_" in n or "::" in n or re.search(r"[a-z][A-Z]", n)) and n not in names:
                names.append(n)
    return names[:6]


def in_src(name):
    root = os.path.join(src, "src") if os.path.isdir(os.path.join(src, "src")) else src
    try:
        r = subprocess.run(["grep", "-rlIF", "--", name.split("::")[-1], root], capture_output=True, text=True,
                           timeout=120)
    except (OSError, subprocess.SubprocessError):
        return None
    if r.returncode > 1:
        return None
    return [os.path.relpath(p, src) for p in r.stdout.split("\n") if p][:3]


if step == "plan":
    busca = os.path.join(run, "valida-plan-busca.txt")
    if os.path.exists(busca):
        os.remove(busca)
    if code == 3:
        hits = [(n, in_src(n)) for n in runtime_names(verdict)]
        if hits and all(h is not None for _, h in hits):
            open(busca, "w").write(
                "The plan reviewer could not prove a step: %s\n\nA search of the runtime source (src/) for the names "
                "in that objection:\n%s\n\nUse only names that are in src/. Name the file and the function of each "
                "object that a step uses, or change the step that uses a name that does not exist.\n"
                % (verdict, "\n".join("- `%s`: in src/ (%s)" % (n, ", ".join(h)) if h else
                                      "- `%s`: no file of src/ has this name" % n for n, h in hits)))
finish(verdict, code)

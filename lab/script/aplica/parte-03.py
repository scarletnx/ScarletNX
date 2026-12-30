def _diff_of_user(e, code, erro):
    # the local models that exist here: a patch named one that this machine does not have (2026-11-02, M008)
    try:
        import json, urllib.request
        tags = [m["name"] for m in json.load(urllib.request.urlopen("http://localhost:11434/api/tags", timeout=10))["models"]]
    except Exception:
        tags = []
    user = "The entry:\n%s\nfile: %s\nevidence: %s\nchange: %s\n\nThe local Ollama models on this machine: %s\n\nThe files:%s" % (
        e["ideia"], e.get("arquivo", ""), e.get("evidencia", ""), e.get("mudanca", "") +
        # the approach that Fernando chose in the menu "Decidir melhorias" (decidir.py)
        ("\nThe approach that the owner chose (do it this way): " + e["decisao"] if e.get("decisao") else ""),
        ", ".join(tags) or "?", code)
    # the round that made the entry: the end of its report and of its .err files. Without them the model gave SKIP to
    # entries on the time of a step ("the files do not show what step 7 waited for", M084, 2026-11-04)
    user += round_context(e.get("rodada", ""))
    antes = falha_antes(e)
    if antes:  # 2026-11-07: without the reason, the second try made the same defect again
        user += "\n\nA try before was undone for this reason. Do not make the same defect:\n%s" % antes
    if erro:  # the second try: the blocks before did not apply
        user += "\n\nYour blocks before did not apply:\n%s\nCopy each OLD text exactly from the files above." % erro
    # with tools (2026-11-04): with only the text of the named files, Opus gave SKIP to 8 of 10 entries for a
    # helper or a caller that it could not see (M106: oc.py and jsonfix.py)
    # the other models get only the files above. Their answer counts only when its blocks apply (no SKIP or MOVE)
    tools = ("\n\nYou can read and search the other files of this folder with your tools: read the callers, the "
             "helpers and the files that the scripts write before you answer. You can also read (never write) the "
             "ScarletNX trees and lab scripts that the pipeline uses: %s. Read them when the change needs their code, "
             "for example the functions under a probe patch, a log line that a script greps, or a command line." %
             ", ".join(TREES))
    return user, tools, antes

def _diff_of_code(e, files):
    code = ""
    for f in files:
        if f.startswith(CASOS) and not os.path.isfile(os.path.join(HERE, f)):   # plan autonomia, step 4
            n = os.path.basename(f)[:-3]
            code += ("\n=== %s (a new test case: write it first, with one block with an empty OLD text. It must fail on "
                     "the files as they are now, and pass after your other blocks. testa-pipeline.sh sources it, with "
                     "HERE (this folder), OUT (a temporary folder) and the compara function. Use exactly this form, and "
                     "no exit, no other compara, no write to testes-pipeline:\n# caso %s: <one sentence of what it "
                     "checks>\ncasos=$((casos + 1))\n(   unset SNX_CLAUDE\n    <commands that run the changed code, "
                     "for example python3 -I \"$HERE/x.py\" or a function of \"$HERE/y.sh\">\n) > \"$OUT/%s.txt\" 2>&1\n"
                     "printf '%%s\\n' \"<line 1 of the expected output>\" \"<line 2>\" > \"$OUT/%s.esperado\"\n"
                     "compara %s \"$OUT/%s.txt\" \"$OUT/%s.esperado\" || falhas=$((falhas + 1))\n\n"
                     "Example of a working test case (write the new case in this form):\n"
                     "# caso %s: example test case\ncasos=$((casos + 1))\n(   unset SNX_CLAUDE\n"
                     "    echo \"hello\"\n) > \"$OUT/%s.txt\" 2>&1\n"
                     "printf '%%s\\n' \"hello\" > \"$OUT/%s.esperado\"\n"
                     "compara %s \"$OUT/%s.txt\" \"$OUT/%s.esperado\" || falhas=$((falhas + 1))\n" % (
                         f, n, n, n, n, n, n, n, n, n, n, n, n))
            continue
        if not os.path.isfile(os.path.join(HERE, f)):   # M837: a new probe
            m = NEW_PROBE.fullmatch(f)
            code += ("\n=== %s (a new file: write it with one block with an empty OLD text. It is a unified diff for "
                     "git apply in %s, made from the code of that tree)\n" % (f, os.path.expanduser("~/Documents/ScarletNX/lab/" + PROBE_TREES[m.group(1)])))
            continue
        body = open(os.path.join(HERE, f), encoding="utf-8", errors="replace").read().split("\n")
        partes = [] if (EXTERNA_PROMPT or EXTERNA) else trechos(f, body, e)   # an external AI gets the files whole
        if partes:
            code += "\n=== %s (%d lines, only the parts that the entry names. Copy each OLD text from these lines)\n%s\n" % (
                f, len(body), "\n".join("--- lines %d to %d ---\n%s" % (a + 1, b, "\n".join(body[a:b])) for a, b in partes))
            continue
        code += "\n=== %s (%d lines%s)\n%s\n" % (f, len(body), ", the first %d" % MAX_LINES if len(body) > MAX_LINES else "",
                                              "\n".join(body[:MAX_LINES]))
    return code

# parte 03 do aplica_melhoria.py (M1255): executada pelo aplica_melhoria.py no mesmo namespace, em ordem de nome.

def _diff_of_env(e, files):
    if os.environ.get("SNX_MELHORIA_PATCH"):
        QUEM[0] = os.environ.get("SNX_MELHORIA_QUEM", "SNX_MELHORIA_PATCH")
        return open(os.environ["SNX_MELHORIA_PATCH"], encoding="utf-8").read()
    if os.environ.get("SNX_MELHORIA_RESPOSTA"):   # an answer of the model in a file, for the self-test
        QUEM[0] = os.environ.get("SNX_MELHORIA_QUEM", "SNX_MELHORIA_RESPOSTA")
        t = open(os.environ["SNX_MELHORIA_RESPOSTA"], encoding="utf-8").read()
        if t.strip().startswith(("SKIP:", "MOVE:", "NEED:", "DONE:")):
            raise {"SKIP:": Skip, "MOVE:": Move, "NEED:": Need, "DONE:": Done}[t.strip()[:5]](t.strip()[5:].split("\n")[0].strip())
        return blocks_to_diff(t, files)
    return None

_DIFF_SYSTEM = ("You change the scripts of a test pipeline for a game runtime. Make the smallest change that does what the "
              "entry asks. Keep the style and the comments of the file. Do not change any other behavior. Answer only "
              "with blocks in this form, one for each change:\nFILE: path\n<<<<<<< OLD\n(lines copied exactly from the "
              "file, enough of them to be found one time)\n=======\n(the new lines)\n>>>>>>> NEW\nChange only the files below. If the entry is vague, or the change needs a "
              "format or a behavior that no file of the folder shows, do not guess. Then answer only "
              "with one line: SKIP: the reason. If the change belongs in other files of this folder than the files "
              "below (the entry named the wrong file), answer only with one line: MOVE: path, path (at most 3 "
              "paths, relative to this folder). If the change needs a thing that this pipeline cannot give you (a "
              "tool, a build, a place to read or write, a step), answer only with one line: NEED: what the pipeline "
              "must get so that a later try can make the change. If the files already do what the entry asks, answer only "
              "with one line: DONE: path:line, the code that does it. Use SKIP only when the change is not worth it or "
              "cannot be made at all. Never change a "
              "doc that is not one of the files below. If the change makes a doc or a README out of date, add one line after the blocks for each doc: "
              "DOC: path: what is now out of date")

def _diff_check(t, files, caso, recusa):
    try:
        d = blocks_to_diff(t, files)
        # plan autonomia, step 4 (Fernando, 2026-11-20): an answer with no case, or with a case out of the form, goes
        # to the next model. So a try that fails here means that no free model wrote the case (para_decidir)
        if caso and caso not in BODIES:
            raise ValueError("o patch nao tem o caso novo (%s)" % caso)
        regra = caso and forma_do_caso(BODIES[caso], os.path.basename(caso)[:-3])
        if regra:
            raise ValueError("o caso nao tem a forma: %s" % regra)
        return d
    except Exception as x:
        recusa[0] = str(x)
        raise

def _diff_claude_ok(t, check):
    if sem_claude() and t.strip().startswith("SKIP:"):   # Fernando, 2026-11-20: cohere/command-a-03-2025 answered
        # "file not found" first, about 25 times in one afternoon, and the other online models were never asked
        raise ValueError("um SKIP de um modelo online, pergunta o proximo: %s" % " ".join(t.split())[:100])
    if not t.strip().startswith(("SKIP:", "MOVE:", "NEED:", "DONE:")):
        check(t)

def diff_of(e, files, erro="", claude=False):
    """claude: go to Claude directly (oc.em_cascata so_claude), as for a file of so_do_claude (plan part C)."""
    _r = _diff_of_env(e, files)
    if _r is not None:
        return _r
    import oc
    code = _diff_of_code(e, files)
    system = _DIFF_SYSTEM
    user, tools, antes = _diff_of_user(e, code, erro)
    recusa = [""]   # M1036: the reason of the last answer that the check refused, for the line of a failure
    caso = next((f for f in files if f.startswith(CASOS)), None)

    if EXTERNA_PROMPT:
        erros = sorted(glob.glob(os.path.join(externa_dir(e["id"]), "erro-*.txt")))
        if erros:   # the error of the external try before, whole
            user += "\n\nYour answer before was refused for this reason. Do not make the same defect:\n%s" % open(
                erros[-1], encoding="utf-8").read()
        open(EXTERNA_PROMPT, "w", encoding="utf-8").write(oc.sem_jogo(system + "\n\n" + user))
        raise Prompt(EXTERNA_PROMPT)
    if EXTERNA:
        if erro:   # no second answer in the same run: the error goes to the next prompt (erro-N.txt)
            raise RuntimeError(erro)
        QUEM[0] = os.environ.get("SNX_MELHORIA_QUEM", "externo/?")
        t = tira_cercas(open(EXTERNA, encoding="utf-8").read()).strip()
        if t.startswith(("SKIP:", "MOVE:", "NEED:", "DONE:")):
            raise Externa(" ".join(t.split("\n")[0].split())[:300])
        return _diff_check(t, files, caso, recusa)
    arvore = arvore_da_probe(e, files) if sem_claude() else ""
    le = leitura(arvore)
    text, who = oc.em_cascata(LOCAL, system, user, check=lambda t: _diff_check(t, files, caso, recusa),
                              claude_check=lambda t: _diff_claude_ok(t, lambda x: _diff_check(x, files, caso, recusa)),
                              claude_user=user + tools + arvore, tools="Read,Grep,Glob" if le else "",
                              cwd=HERE if le else None,
                              # M837: a new probe needs the tree, and only Claude reads it (M824 and M838: the free
                              # models wrote a corrupt patch on the first try). Since 2026-11-15 also each file that
                              # only Claude can change (plan part C, items 3, 4, 8 and 9: so_do_claude)
                              so_claude=claude or bool(antes) or any(not os.path.isfile(os.path.join(HERE, f)) or
                                                                    so_do_claude(f) for f in files),
                              dirs=TREES)
    QUEM[0] = who or ""
    if not text:
        # a block for a file out of the entry: the place is wrong, a failure of the entry (tipo_falha), not of the system
        if "not a file of the entry" in recusa[0]:
            raise Move("o modelo apontou um arquivo fora da entrada: %s" % recusa[0][:120])
        if recusa[0]:
            raise RuntimeError("no usable answer, the last one was refused: %s" % recusa[0][:160])
        raise RuntimeError("no answer from opencode, %s%s" % (LOCAL, "" if oc.SEM_CLAUDE else " or Claude (%s)" % ", ".join(oc.CLAUDE)))
    print("# aplica_melhoria: o patch veio de %s" % who, file=sys.stderr)
    open(os.path.join(HERE, "melhorias-resposta.txt"), "w", encoding="utf-8").write(text)   # the last answer, to read later
    if text.strip().startswith("SKIP:"):
        raise Skip(" ".join(text.strip()[5:].split())[:200])
    if text.strip().startswith("MOVE:"):
        raise Move(text.strip()[5:].split("\n")[0])
    if text.strip().startswith("DONE:"):
        raise Done(" ".join(text.strip()[5:].split("\n")[0].split())[:300])
    if text.strip().startswith("NEED:"):
        # 2026-11-16: no [:300] here. need_entry writes the NEED into a new entry, and a cut text made Claude drop that
        # entry as "cortada" (M1122, M1129)
        raise Need(" ".join(text.strip()[5:].split("\n")[0].split()))
    return blocks_to_diff(text, files)


def falha_antes(e):
    """The reason of the last failed try of entry e (its "tentativas:" field), or ""."""
    t = e.get("tentativas", "")
    return t.split("a ultima:", 1)[1].strip().rstrip(")") if "a ultima:" in t else ""


assert falha_antes({"tentativas": "1 (a ultima: revisao: PROBLEM: x)"}) == "revisao: PROBLEM: x"
assert falha_antes({}) == "" and falha_antes({"tentativas": "0"}) == ""


class Skip(Exception):
    """The model found the entry too vague to change the files with no guess."""


class Done(Exception):
    """M1041: the code already does what the entry asks. The argument: the place (path:line) that does it."""


class Need(Exception):
    """NEED: the change needs a thing that the pipeline cannot give the model. A new entry asks for it (2026-11-10)."""


class Prompt(Exception):   # the prompt for an external AI is written (SNX_MELHORIA_EXTERNA_PROMPT)
    pass


class Externa(Exception):   # an external AI answered SKIP, MOVE, NEED or DONE: no effect, and no try
    pass


def externa_dir(n):
    return os.path.join(HERE, "testes", "externa", "M%03d" % n)


def externa_base(e, files):
    """The SHA-1 of each file of the entry, for the check of the answer run (the files must not change between the
    prompt and the answer). No HEAD (2026-11-23): a commit of another file, by a worker or a session, refused the
    answer of M1275 with its files the same."""
    return "\n".join([
        "%s %s" % (hashlib.sha1(open(os.path.join(HERE, f), "rb").read()).hexdigest() if os.path.isfile(
            os.path.join(HERE, f)) else "-", f) for f in files]) + "\n"


def tira_cercas(t):
    """An answer copied from a browser, with no code fence lines (```, ```diff)."""
    return re.sub(r"(?m)^\s*```[\w+-]*\s*$\n?", "", t)


assert tira_cercas("```diff\nFILE: x\n```\n") == "FILE: x\n"


class Busy(Exception):
    """Worker mode: another worker holds a file of the entry. The entry waits for another pass, with no try counted."""


class Move(Exception):
    """The model says that the change belongs in other files (M124). The argument: the paths, as the model wrote them."""

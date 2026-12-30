def rule_unclassified():
    try:
        a = json.load(open(os.path.join(run, "analysis.json")))
    except (OSError, ValueError):
        return []
    if a.get("category") != "UNCLASSIFIED":
        return []
    sig = failure_sig(run) or "?"
    return [entry("regra-analista:" + norm(sig)[:60], "nenhuma regra do classify.py classificou a falha: %s" % sig[:140],
                  "classify.py", "%s:1 (category UNCLASSIFIED)" % rel(os.path.join(run, "analysis.json")),
                  "escrever uma regra rule_* para esta falha, pelas linhas do scan.json e do jogo.log, e chamar a "
                  "regra no main antes do rules-only", "regra analista")]


def rule_slow():
    path = os.path.join(HERE, "tempos.tsv")
    rows = [l.split("\t") for l in read_lines(path)]
    if offset is None or offset > len(rows):
        return []
    plat = platform_of(run)
    # the rounds of a Switch 2 pass write their times as TARGET-sw2 (lib/historico.sh painel_tempo, 2026-11-06)
    if "switch2" in os.path.basename(os.path.dirname(os.path.normpath(run))):
        plat += "-sw2"
    out = []
    for i in range(offset, len(rows)):
        r = rows[i]
        if len(r) != 3 or r[0] != plat or not r[2].isdigit():
            continue
        before = [int(x[2]) for x in rows[:offset] if len(x) == 3 and x[0] == plat and x[1] == r[1] and x[2].isdigit()][-20:]
        if len(before) < 3:
            continue
        usual = statistics.median(before)
        secs = int(r[2])
        if secs > 2 * usual and secs - usual >= 60:
            out.append(entry("etapa-lenta:%s:%s" % (plat, r[1]), "a etapa %s levou %d s, mais que o dobro do tempo de "
                             "sempre (%d s, a mediana das ultimas %d)" % (r[1], secs, usual, len(before)), "etapas/auto.sh",
                             "tempos.tsv:%d" % (i + 1), "achar o que a etapa %s esperou nesta rodada (o relatorio e os "
                             ".err da rodada) e dar a ela um limite de tempo ou um aviso" % r[1], "regra etapa lenta"))
    return out


EXP = re.compile(r"^## \d\d:\d\d, experimento (\S+): (\w+)")


def rule_repeat():
    out = []
    lines = []
    d = read_lines(os.path.join(run, ".diario"))
    if d and d[0] and os.path.exists(d[0]):
        lines = [(d[0], n, l) for n, l in enumerate(read_lines(d[0]), 1)]
    lines += [(os.path.join(run, "tentativas.txt"), n, l) for n, l in enumerate(read_lines(os.path.join(run, "tentativas.txt")), 1)]
    seen = {}
    for f, n, l in lines:
        m = EXP.match(l)
        if not m:
            continue
        k = (m.group(1), m.group(2))
        seen.setdefault(k, []).append((f, n))
    for (kv, v), at in seen.items():
        places = {(os.path.realpath(f), n) for f, n in at}
        files = {f for f, _ in places}
        # the same line in the diary and in the tentativas.txt of the round (a copy) is one run
        if len(places) < 2 or (len(files) == 2 and len({n for _, n in places}) == 1):
            continue
        f, n = at[-1]
        out.append(entry("experimento-repetido:" + kv, "o experimento %s rodou de novo com o mesmo resultado (%s)" % (kv, v),
                         "lib/experimentos.sh", "%s:%d" % (rel(f), n),
                         "no experimentos_da_falha, procurar a chave tambem nos diarios das outras assinaturas do mesmo "
                         "jogo e plataforma antes de rodar", "regra experimento repetido"))
    # a probe: the probe lines of this round are the same as those of the round before with the same failure
    def probe_lines(r):
        return sorted({re.sub(r"^\[[^]]*\]\s*", "", l) for l in read_lines(os.path.join(r, "valores.txt")) if "probe:" in l})
    sig = failure_sig
    mine = probe_lines(run)
    if mine:
        for r in reversed(rounds_same_platform()[:-1]):
            if sig(r) == sig(run) and os.path.exists(os.path.join(r, "valores.txt")):
                if probe_lines(r) == mine:
                    out.append(entry("probe-repetida:" + norm(sig(run))[:60], "a medicao (as linhas probe:) deu o mesmo "
                                     "resultado da rodada %s, com a mesma falha" % os.path.basename(r), "etapas/medir.sh",
                                     "%s:1" % rel(os.path.join(run, "valores.txt")),
                                     "na etapa 6, usar os valores da rodada de antes quando a base e a falha sao as mesmas, "
                                     "e rodar so uma probe nova", "regra probe repetida"))
                break
    return out


# ---- the model
SYSTEM = """You read the report of one round of a lab pipeline. The pipeline runs a game on a phone or a Mac, reads the
log, classifies the failure, plans a fix in the runtime, asks models for patches, tests them and runs the game again.
You find improvements of the pipeline itself, not of the game or the runtime. Examples: a step that stops the round for
a reason of the lab, a step that repeats work, a step whose input misses a fact that an earlier step had, a prompt that
leads the models to the same wrong place.
Give all the ideas that you find. For each idea give:
- idea: one sentence, the improvement.
- file: the file of the pipeline to change. Use only a name from the list of files.
- evidence: one line of the report, copied exactly.
- change: what to change in that file, in one to three sentences, so that a programmer can do it.
Do not repeat an idea of the list of existing ideas. Answer in Portuguese."""
SCHEMA = {"type": "object", "properties": {"ideas": {"type": "array", "items": {"type": "object", "properties": {
    "idea": {"type": "string"}, "file": {"type": "string"}, "evidence": {"type": "string"}, "change": {"type": "string"}},
    "required": ["idea", "file", "evidence", "change"]}}}, "required": ["ideas"]}
# Claude Code takes no JSON schema: an example with values goes in the prompt (as in plan.py)
EXAMPLE = '{"ideas": [{"idea": "text", "file": "name.py", "evidence": "text", "change": "text"}]}'


def model_ideas(existing):
    model = os.environ.get("SNX_MELHORIAS_MODELO", "qwen3.8:27b")
    if model == "nenhum":
        return []
    rp = os.path.join(run, "relatorio.md")
    text = "\n".join(read_lines(rp))[-12000:]
    files = sorted(os.path.basename(p) for p in glob.glob(os.path.join(HERE, "*.py")) + glob.glob(os.path.join(HERE, "*.sh")))
    files += sorted("etapas/" + os.path.basename(p) for p in glob.glob(os.path.join(HERE, "etapas", "*.sh")))
    user = "Files of the pipeline: %s\n\nExisting ideas:\n%s\n\nThe report of the round:\n%s" % (
        ", ".join(files), "\n".join("- " + e["ideia"] for e in existing) or "none", text)
    if model.startswith("claude/"):
        # Claude Code (oc.chat, as aplica_melhoria.py): no JSON schema, so the shape goes in the prompt
        import oc, jsonfix
        answer = oc.chat(model, SYSTEM + "\nAnswer with one JSON object and nothing else, in this shape:\n" + EXAMPLE,
                         user, timeout=900)
        ideas = jsonfix.loads(answer).get("ideas") or []
    else:
        # online, then the local model, then Opus (oc.em_cascata). The list of ideas is ~20k tokens: num_ctx 32768
        import oc, jsonfix
        answer, model = oc.em_cascata(model, SYSTEM + "\nAnswer with one JSON object and nothing else, in this shape:\n" +
                                      EXAMPLE, user, check=lambda t: jsonfix.loads(t)["ideas"], timeout=900)
        ideas = (jsonfix.loads(answer).get("ideas") or []) if answer else []
    rep_lines = read_lines(rp)
    out = []
    for x in ideas:
        ev = (x.get("evidence") or "").strip().strip('"')
        f = (x.get("file") or "").strip().replace("\\", "/")
        fb = os.path.basename(f)
        # the evidence must be a line of the report, and the file a file of the pipeline: a model invents both
        n = next((i for i, l in enumerate(rep_lines, 1) if ev and ev in l), None)
        if n is None or (f not in files and fb not in files) or not x.get("idea") or not x.get("change"):
            continue
        out.append(entry("modelo:" + norm(x["idea"])[:70], x["idea"].strip(), f if f in files else fb, "%s:%d" % (rel(rp), n),
                         x["change"].strip(), "modelo %s" % model))
    return out


# ---- the file
ENTRY = re.compile(r"^- \*\*M(\d+)\*\*, (aberta|feita|descartada)(?: \([^)]*\))?: (.*)$")  # "feita (commit X): "


def parse(text):
    """The entries of MELHORIAS.md as dicts with ideia, arquivo, mudanca and chave."""
    out, cur = [], None
    for l in text.split("\n"):
        m = ENTRY.match(l)
        if m:
            cur = {"id": int(m.group(1)), "estado": m.group(2), "ideia": m.group(3)}
            out.append(cur)
        elif cur and (m := re.match(r"^  - (\w+): (.*)$", l)):
            cur[m.group(1)] = m.group(2)
    return out


def triagem(e):
    """The automatic-session plan, part C, item 11 (2026-11-15): a script checks a new entry, with no model. Each file of
    arquivo: exists (a new probe, probes/<dir>/<name>.patch in a dir that exists, too), and each name in backticks of
    mudanca: is in one of these files as a whole word (as grep -w). -> the first name that is not there, with the reason,
    or ""."""
    fs = sorted(files_of(e))
    for f in fs:
        p = os.path.join(HERE, os.path.expanduser(f))
        if not os.path.isfile(p) and not (re.fullmatch(r"probes/[\w.-]+/[\w.-]+\.patch", f) and os.path.isdir(os.path.dirname(p))):
            return "%s nao existe" % f
    textos = []
    for f in fs:
        try:
            textos.append(open(os.path.join(HERE, os.path.expanduser(f)), encoding="utf-8", errors="replace").read())
        except OSError:
            pass
    for n in re.findall(r"`([^`\n]+)`", str(e.get("mudanca") or "")):
        if textos and not any(re.search(r"(?<!\w)%s(?!\w)" % re.escape(n), t) for t in textos):
            return "`%s` nao esta em %s" % (n, ", ".join(fs))
    return ""


def render(i, e):
    # the category (categoria.py, Fernando 2026-11-06): from the idea, the files and the change
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    cat = __import__("categoria").de("\n".join((e["ideia"], e["arquivo"], e["mudanca"])))
    # an entry that fails the triage goes after the others, and the MOVE answer of the applier fixes its file
    tri = triagem(e)
    return ("- **M%03d**, aberta: %s\n  - data: %s\n  - rodada: %s (%s)\n  - arquivo: %s\n  - evidencia: %s\n"
            "  - mudanca: %s\n  - origem: %s\n  - chave: %s\n  - categoria: %s\n%s" % (
                i, e["ideia"], time.strftime("%Y-%m-%d"), os.path.basename(run), platform_of(run) or "?",
                e["arquivo"], e["evidencia"], e["mudanca"], e["origem"], e["chave"], cat,
                "  - prioridade: 2\n  - triagem: %s\n" % tri if tri else ""))


# one function for the ID of every entry (Fernando, 2026-11-14): porta_probes.py and decidir_sem_jogo.py call it too.
# Shared lock path is now derived from os.path.realpath(md) in adiciona() (and in need_entry/doc_entries), so that
# worktrees lock the same file. This constant is kept for compatibility only.
ID_LOCK = os.path.join(HERE, "testes", ".melhorias-id.lock")
ANY_ID = re.compile(r"^- \*\*M(\d+)\*\*", re.M)
SAME_SYSTEM = """You compare a new entry of a list of improvements of a lab pipeline with the entries of the list that
change the same file. Two entries are the same when they ask for the same change, also in other words.
Answer with the ID of the entry that asks for the same change (for example M123), or NONE when no entry asks for it.
Answer with the ID or NONE and nothing else."""


def files_of(e):
    """The files that an entry gives in its arquivo field. "nenhum (decisao do Fernando)" is no file."""
    out = set()
    for x in str(e.get("arquivo") or "").split(","):
        x = x.strip().split(" ")[0] if x.strip() else ""
        if x and x != "nenhum":
            out.add(x)
    return out


def describe(e):
    return "%s\n  arquivo: %s\n  mudanca: %s" % (e.get("ideia", ""), e.get("arquivo", ""), e.get("mudanca", ""))



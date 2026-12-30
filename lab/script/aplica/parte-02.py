# parte 02 do aplica_melhoria.py (M1255): executada pelo aplica_melhoria.py no mesmo namespace, em ordem de nome.

def pick(entries):
    if only_id is not None:
        e = next((x for x in entries if x["id"] == only_id), None)
        if e and e["estado"] == "aberta" and not e["ideia"].lower().startswith("decidir") and files_of(e) and too_big(e):
            e["dividir"] = True   # main splits it (divide), with no claim: the split changes only the list
            return e, 0
        if e and e["estado"] == "aberta" and not e["ideia"].lower().startswith("decidir") and files_of(e) and claim(files_of(e)):
            return e, int((re.match(r"(\d+)", e.get("tentativas", "0")) or ["", "0"])[1])
        return None, 0
    # the highest "  - prioridade: N" (0 to 10, Fernando 2026-11-17) goes first, then the entries of the rules and of the
    # sessions, then the ideas of the local model ("origem: modelo ..."), the oldest first in each
    for e in sorted(entries, key=lambda x: (-prioridade(x), x.get("origem", "").startswith("modelo"), x["id"])):
        if only_cat and e.get("categoria", "Script").strip().lower() != only_cat:
            continue
        if e["id"] in pula:
            continue
        tries = int((re.match(r"(\d+)", e.get("tentativas", "0")) or ["", "0"])[1])
        if e["estado"] == "aberta" and not e["ideia"].lower().startswith("decidir") and tries < limite(e.get("tentativas", "")) and files_of(e):
            if too_big(e):   # Fernando, 2026-11-13: the pipeline splits the entry itself (divide), not a person
                e["dividir"] = True
                return ocupadas(e, tries)
            if not claim(files_of(e)):
                OCUPADAS.append(e["id"])
                continue
            return ocupadas(e, tries)
    return ocupadas(None, 0)


OCUPADAS = []   # the entries that pick passed over: a file of each one is with another worker


def ocupadas(e, tries):
    """One line for the entries that wait for a file of another worker (Fernando, 2026-11-18: 68 entries name plan.py,
    and a worker wrote one line for each of them). -> (e, tries)."""
    if OCUPADAS:
        print("aplica_melhoria: %d entrada(s) puladas, com um arquivo de outro worker (%s)" % (
            len(OCUPADAS), " ".join("M%03d" % i for i in OCUPADAS[:8]) + (" ..." if len(OCUPADAS) > 8 else "")),
            file=sys.stderr)
    return e, tries


def git(*a, d=HERE):
    return subprocess.run(["git", "-C", d] + list(a), capture_output=True, text=True)


@contextlib.contextmanager
def integra():
    """Worker mode: MAIN/testes/.melhorias-integra.lock, so that one worker at a time changes the main tree, its list and
    the shared wt-switch2 (porta_probes.py in checks). A call inside another one takes nothing. Out of worker mode:
    nothing."""
    if not WORKER or _INTEGRA:
        yield
        return
    os.makedirs(os.path.join(MAIN, "testes"), exist_ok=True)
    with open(os.path.join(MAIN, "testes", ".melhorias-integra.lock"), "w") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        _INTEGRA.append(f)
        try:
            yield
        finally:
            _INTEGRA.clear()


def no_main(files):
    """Worker mode, under integra(): the commit at HEAD of the worktree goes to the main tree by a fast-forward. When the
    main tree moved since BASE, the commit goes on top of it first (cherry-pick), and testa-pipeline.sh runs again. A
    move of only the list files needs no new test. -> None when the main tree has the commit, else (kind, why). kind:
    "tentativa" (a try of the entry), "passada" (the entry waits for another pass) or "falhou" (the merge failed)."""
    head = git("rev-parse", "HEAD", d=MAIN).stdout.strip()
    if head != BASE:
        meu = git("rev-parse", "HEAD").stdout.strip()
        git("reset", "-q", "--hard", head)
        r = git("cherry-pick", meu)
        if r.returncode:
            conflito = " ".join(git("diff", "--name-only", "--diff-filter=U").stdout.split())
            git("cherry-pick", "--abort")
            git("reset", "-q", "--hard", head)
            return "tentativa", "o patch nao aplica sobre o main de agora (conflito em %s)" % (conflito or "?")
        lista = [os.path.relpath(p, MAIN) for p in [md] + arquiva_melhorias.caminhos(md)]
        if [f for f in git("diff", "--name-only", BASE, head).stdout.split() if f not in lista]:
            why = checks(files)
            if why:
                git("reset", "-q", "--hard", head)
                return "tentativa", "sobre o main de agora: " + why
    # the check of the start of main(), now on the main tree: a session can edit it while this worker runs
    if git("status", "--porcelain", "--", *files, "testes-pipeline", d=MAIN).stdout.strip():
        git("reset", "-q", "--hard", head)
        return "passada", "o main tem mudancas sem commit em %s" % " ".join(files)
    r = git("merge", "-q", "--ff-only", git("rev-parse", "HEAD").stdout.strip(), d=MAIN)
    if r.returncode:
        git("reset", "-q", "--hard", head)
        return "falhou", "merge --ff-only no main: " + " ".join(r.stderr.split())[:120]
    # plan autonomia, step 1: the tree of the new HEAD of main passed testa-pipeline.sh (checks of this try, or the run
    # above). melhorias-paralelo.sh does not test this HEAD again at the start of the next pass
    with open(os.path.join(MAIN, "testes", ".teste-main-ok"), "w") as f:
        f.write(git("rev-parse", "HEAD", d=MAIN).stdout.strip() + "\n")
    return None


def commit_estado(tentativas):
    """The state of the open entries (tries, decidir marks) of this run, as one commit, when the lists changed. The
    commits of feita and descartada are made already (commit_lista). Without this, a run that only counts its tries
    leaves MELHORIAS.md dirty (2026-12-11: 34 tries, one commit). Only the lists and their archive files are added."""
    a = arquiva(md)
    if not git("status", "--porcelain", "--", *a, d=MAIN).stdout.strip():
        return
    git("add", "--", *a, d=MAIN)
    git("commit", "-q", "-m", "melhorias: estado da passada, %s" % tentativas, "--", *a, d=MAIN)


def commit_lista(msg):
    """The commit of the list and of its archive files (arquiva), in the tree of the list: the main tree of a worker."""
    a = arquiva(md)
    git("add", "--", *a, d=MAIN)
    git("commit", "-q", "-m", msg, "--", *a, d=MAIN)


def para_decidir(e, note):
    """Fernando, 2026-11-13: an entry that needs him goes to MELHORIAS-DECIDIR.md (decidir.py), and does not wait as an
    open entry with its tries. -> the reason, or "". note is the new tentativas field, or None (no try).
    Since 2026-11-15 (plan part C, item 4) a GATE file is no reason: juiz_ok protects it. A falta: line (a file outside
    logcls that is read-only, item 9) is one: only Fernando can make the file writable."""
    if e["ideia"].lower().startswith("decidir"):
        return ""
    if e.get("falta") and not files_of(e):
        if "is read-only" in e["falta"]:
            arq = e["falta"].split(" is read-only")[0].strip()
            return "liberar a escrita em %s" % arq
        return "falta: " + e["falta"][:80]
    tent = note if note is not None else e.get("tentativas", "")
    gastas = int((re.match(r"(\d+)", tent) or ["", "0"])[1]) >= limite(tent)
    if "da trava" in tent or "decisao:" in tent:
        return "pede uma decisao"
    # plan autonomia, step 4 (Fernando, 2026-11-20): the case of the test first failed in each try, with each free model
    if gastas and CASO_FALHOU.search(tent):
        return "nenhum modelo gratis conseguiu fazer o caso de teste, %d tentativas" % MAX_TRIES_CASO
    # 2026-12-11: a model that gives a patch git cannot read (no header, corrupt) again and again: after 2 of these the
    # entry goes to decidir, not back to the queue (M1372 was tried 5 times with the same broken patch)
    n_tent = int((re.match(r"(\d+)", tent) or ["", "0"])[1])
    if n_tent >= 2 and re.search(r"patch fragment|corrupt patch", tent):
        return "patch que o git nao le, 2 vezes seguidas"
    return "%d tentativas" % MAX_TRIES if gastas else ""


assert para_decidir({"ideia": "x", "arquivo": "veredito.py"}, "1 (a ultima: y)") == ""
assert para_decidir({"ideia": "x", "arquivo": "veredito.py", "decisao": "z"}, "1 (a ultima: y)") == ""
assert para_decidir({"ideia": "x", "arquivo": "/nao/ha", "falta": "/nao/ha is read-only"}, None) == "liberar a escrita em /nao/ha"
assert para_decidir({"ideia": "x", "arquivo": "oc.py"}, "2 (a ultima: y)") == "2 tentativas"
assert para_decidir({"ideia": "x", "arquivo": "oc.py"}, "1 (a ultima: y)") == ""
assert para_decidir({"ideia": "x", "arquivo": "oc.py"}, "2 (a ultima: o caso nao tem a forma: exit)") == ""
assert para_decidir({"ideia": "x", "arquivo": "oc.py"}, "3 (a ultima: no usable answer, the last one was refused: o caso "
                    "nao tem a forma: exit)") == "nenhum modelo gratis conseguiu fazer o caso de teste, 3 tentativas"
assert para_decidir({"ideia": "decidir: x", "arquivo": "veredito.py"}, "2 (a ultima: y)") == ""
assert para_decidir({"ideia": "x", "arquivo": "oc.py", "tentativas": "2 (a ultima: y)"}, None) == "2 tentativas"


def mark(lines, e, state, note):
    """Set the state of the entry, or its count of tries with the reason. An entry that needs Fernando gets the head
    "decidir (reason):", and arquiva moves it to MELHORIAS-DECIDIR.md (para_decidir)."""
    n = e["at"]
    if state:
        lines[n] = re.sub(r"\*\*, aberta(.*?): ", "**, %s (%s): " % (state, note), lines[n], count=1)
        return
    campo = "externa" if EXTERNA else "tentativas"   # an external try has its own count, and never goes to decidir
    k = n + 1
    while k < len(lines) and lines[k].startswith("  - "):
        if lines[k].startswith("  - %s: " % campo):
            lines[k] = "  - %s: %s" % (campo, note)
            break
        k += 1
    else:
        lines.insert(k, "  - %s: %s" % (campo, note))
    if EXTERNA:
        return
    porque = para_decidir(e, note)
    if porque:
        lines[n] = re.sub(r"\*\*, aberta: ", "**, aberta: decidir (%s): " % porque, lines[n], count=1)


def write(lines):
    # the night worktree has a link in place of the list (lib/noite-wt.sh): os.replace on the link puts a file there
    real = os.path.realpath(md)
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(real), prefix=".melhorias.")
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))
    os.replace(tmp, real)


def round_context(rodada):
    """The last lines of relatorio.md and of each .err file of the round that rodada names ("2026-11-04_005747
    (macos)"), from rodadas/, rodadas-ios/, rodadas-sim/ or rodadas-switch2/. Empty when the round is not here."""
    rid = rodada.split()[0] if rodada.split() else ""
    if not re.match(r"^\d{4}-\d\d-\d\d_\d{6}$", rid):
        return ""
    for base in ("rodadas", "rodadas-ios", "rodadas-sim", "rodadas-switch2"):
        d = os.path.join(HERE, base, rid)
        if os.path.isdir(d):
            break
    else:
        return ""
    out = "\n\nThe round of the entry, %s/%s:" % (base, rid)
    for name in ["relatorio.md", "tempo-plano.txt", "oc-chamadas.tsv"] + sorted(f for f in os.listdir(d) if f.endswith(".err")):
        try:
            tail = open(os.path.join(d, name), encoding="utf-8", errors="replace").read().split("\n")
            if name == "relatorio.md":
                tail = tail[-60:]
            elif name not in ("tempo-plano.txt", "oc-chamadas.tsv"):
                tail = tail[-15:]
        except OSError:
            continue
        if any(l.strip() for l in tail):
            out += "\n=== %s (the last lines)\n%s" % (name, "\n".join(tail))
    return out[:20000]


QUEM = [""]   # the model of the last answer of diff_of (juiz_ok, and the reviewer of a judge change)
# an entry done with an external AI (externa.sh, Fernando 2026-11-23): SNX_MELHORIA_EXTERNA_PROMPT writes the prompt
# and stops, SNX_MELHORIA_EXTERNA reads the answer, and SNX_MELHORIA_QUEM is externo/<name>. These are real tries
# (the lock, the checks, the review, the commit), with their own count, the externa: field, at most EXTERNA_MAX
EXTERNA_PROMPT = os.environ.get("SNX_MELHORIA_EXTERNA_PROMPT")
EXTERNA = os.environ.get("SNX_MELHORIA_EXTERNA")
EXTERNA_MAX = int(os.environ.get("SNX_MELHORIA_EXTERNA_MAX") or 3)   # externa.sh gives 3 more when Fernando asks
TRIES = [0]   # the tries of the entry before this one (main)


def leitura(arvore=""):
    """2026-11-23: the first try (TRIES 0) asks the online models with no read tools, for the patch and the review. With
    the tools they read files for minutes, and one entry waited more than 1 h. The second try reads the folder. A new
    probe (arvore) always reads, because it needs the ScarletNX tree. Claude on: always the tools, as before."""
    return not sem_claude() or TRIES[0] >= 1 or bool(arvore)


assert leitura() == (not sem_claude()) and leitura("tree")
TRIES[0] = 1
assert leitura()
TRIES[0] = 0


def sem_cota():
    """The reason when Claude gave no answer for its limit (oc.CLAUDE_SEM_COTA: SNX_CLAUDE_MAX or the limit of the plan),
    else "". Plan part C, item 10: then the try does not count."""
    oc = sys.modules.get("oc")
    motivo = getattr(oc, "CLAUDE_SEM_COTA", "") if oc else ""
    # 2026-12-11: "Claude desligado" is not a limit. With Claude off the free models take the step, and a failure of
    # theirs is a try of the entry, as it should be (before, the 3 entries of a night waited for tomorrow)
    return "" if motivo.startswith("Claude desligado") else motivo


def sem_modelo_com_cota():
    """M1265: oc.nenhum_com_cota() (every online provider marked out of quota, Claude off), else "". """
    oc = sys.modules.get("oc")
    return oc.nenhum_com_cota() if oc and hasattr(oc, "nenhum_com_cota") else ""


INTEIRO = 300   # lines: a file up to this goes to the model whole (M1269)
PERTO = 40      # lines of context around each place that the entry names (M1269)


def trechos(f, body, e):
    """M1269: the parts of a file of more than INTEIRO lines that the entry names, as [(first, end)] (0-based, end out),
    with PERTO lines around each. A place is file:line (file:1,2 and file:1-2 too) or name() of a function that the
    file defines. On 2026-11-21 the prompts had 14 to 52 thousand tokens: groq refused them, and the local model has
    32768. [] when the file is short or the entry names no place in it: then the file goes whole, as before."""
    if len(body) <= INTEIRO:
        return []
    texto = "\n".join(str(e.get(k, "")) for k in ("ideia", "evidencia", "mudanca", "decisao", "pista", "reaberta", "falha"))
    linhas = set()
    for nome in {f, os.path.basename(f)}:
        for m in re.finditer(r"(?<![\w/.])%s:(\d+(?:[,-]\d+)*)" % re.escape(nome), texto):
            for x in re.split(r"[,-]", m.group(1)):
                if 0 < int(x) <= len(body):
                    linhas.add(int(x) - 1)
    palavras = set(re.findall(r"[A-Za-z_][A-Za-z0-9_]{3,}", texto))
    for k, l in enumerate(body):   # a function of the file that the entry names (python def, or a shell function)
        m = re.match(r"\s*(?:def ([A-Za-z_]\w*)\(|(?:function )?([A-Za-z_]\w*)\(\) *\{)", l)
        if m and (m.group(1) or m.group(2)) in palavras:
            linhas.add(k)
    out = []
    for k in sorted(linhas):
        a, b = max(0, k - PERTO), min(len(body), k + PERTO + 1)
        if out and a <= out[-1][1]:
            out[-1] = (out[-1][0], max(out[-1][1], b))
        else:
            out.append((a, b))
    return out


assert trechos("x.sh", ["l"] * 300, {"mudanca": "x.sh:5"}) == []
assert trechos("lib/x.sh", ["l"] * 400, {"mudanca": "lib/x.sh:100,120 e x.sh:390"}) == [(59, 160), (349, 400)]
assert trechos("x.py", ["l"] * 200 + ["def fazer(a):"] + ["l"] * 200, {"ideia": "fazer() perde a linha"}) == [(160, 241)]
assert trechos("x.py", ["l"] * 400, {"ideia": "y.x.py:5 e x.py:0"}) == []
assert trechos("x.sh", ["l"] * 350 + ["need_wifi() {"] + ["l"] * 50, {"ideia": "o need_wifi sai calado"}) == [(310, 391)]

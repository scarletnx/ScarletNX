# parte 01 do aplica_melhoria.py (M1255): executada pelo aplica_melhoria.py no mesmo namespace, em ordem de nome.

def limite(tent):
    """The tries of an entry, by its tentativas field: MAX_TRIES_CASO when the last one failed on the case."""
    return MAX_TRIES_CASO if CASO_FALHOU.search(tent) else MAX_TRIES
MAX_MOVES = 3   # the places that one try follows (MOVE of the model)
WORKER = os.environ.get("SNX_MELHORIA_WORKER", "")
MAIN = os.path.abspath(os.environ.get("SNX_MELHORIA_MAIN") or HERE)
CLAIMS = {}   # worker mode: the files of the entry that this process holds, path -> its open lock file
BASE = ""     # worker mode: the HEAD of the main tree when this apply set its worktree to it
_INTEGRA = []   # worker mode: the open integration lock while this process holds it
MAX_LINES = 4000   # of each file that goes to the model
# the ScarletNX trees that the scripts build, patch and read, for the read tools of Opus (2026-11-10, Fernando: M698,
# a port of probes, was discarded because the model saw only this folder)
TREES = [d for d in (os.path.expanduser("~/Documents/ScarletNX/lab/" + n) for n in ("main", "wt-caminhos", "iphone")) if os.path.isdir(d)]
# shortcut: the same regex as melhorias.py, which runs at import and cannot be imported. Keep the two the same
ENTRY = re.compile(r"^- \*\*M(\d+)\*\*, (aberta|feita|descartada)(.*?): (.*)$")
# M837 (2026-11-11): an entry can make a new probe, probes/<dir>/<name>.patch, which does not exist yet (M824). The
# model writes it from the tree of the platform (its read tools), and the check is git apply --check in that tree
PROBE_TREES = {"switch2": "main", "switch2-ios": "main", "ios": "main"}   # 2026-12-17: one base, main
NEW_PROBE = re.compile(r"probes/([\w.-]+)/[\w.-]+\.patch")


def new_probe(rel):
    """rel is a new probe of an entry: probes/<dir>/<name>.patch, not there yet, in a dir of PROBE_TREES that exists."""
    m = NEW_PROBE.fullmatch(rel)
    return bool(m and m.group(1) in PROBE_TREES and os.path.isdir(os.path.join(HERE, "probes", m.group(1)))
                and not os.path.exists(os.path.join(HERE, rel)))


def parse(lines):
    out, cur = [], None
    for n, l in enumerate(lines):
        m = ENTRY.match(l)
        if m:
            cur = {"id": int(m.group(1)), "estado": m.group(2), "ideia": m.group(4), "at": n}
            out.append(cur)
        elif cur and (m := re.match(r"^  - decisao(?: \([^)]+\))?: (.*)$", l)):
            cur["decisao"] = m.group(1)
        elif cur and (m := re.match(r"^  - (\w+): (.*)$", l)):
            cur[m.group(1)] = m.group(2)
    return out


# the files that decide a commit (M365, Fernando 2026-11-07). Before 2026-11-15 a model changed them only for an entry
# that Fernando decided ("  - decisao:"). Since the automatic-session plan (part C, items 3 and 4, decision D3) any
# entry can name them, and only a patch of Claude can change them (juiz_ok): a decisao: line of decidir.auto opened
# them to the first model that answered, a free online one too
GATE = ("commit_patch.py", "regras.py", "review_patch.py", "veredito.py", "etapas/patch-teste.sh", "testa-pipeline.sh")
# oc.py gives the who of juiz_ok, and a free model that changed it could report claude/ for its own answer. repair_diff.py,
# arquiva_melhorias.py and seguro.py also decide what the applier keeps and what goes out to a model
JUIZ = GATE + ("aplica_melhoria.py", "oc.py", "repair_diff.py", "arquiva_melhorias.py", "seguro.py")
# the folders outside logcls that a patch of Claude can change (plan part C, item 9). The file must be writable: the
# applier keeps a copy <file>.antes-MNNN, and git does not see these files
FORA_OK = [os.path.expanduser("~/Documents/ScarletNX/lab/iphone") + os.sep]


def fora(p):
    """p (absolute) is a file of a FORA_OK folder."""
    return any(os.path.realpath(p).startswith(os.path.realpath(d) + os.sep) for d in FORA_OK)


def do_juiz(f):
    """Only a patch of Claude can change f (plan part C, item 3): a file of the judge, a .md file, a file outside logcls,
    a file of the cases of testa-pipeline.sh (an expected result that a model changes lets its own patch pass)."""
    return f in JUIZ or f.endswith(".md") or os.path.isabs(f) or f.startswith("testes-pipeline/") or f.startswith("aplica/")


def so_do_claude(f):
    """The try of f goes to Claude directly: a file of do_juiz, or a probe that the tree of its platform decides (M837,
    and the probe ports of porta_probes.py, plan part C, item 8: only Claude reads the tree, PROBE_TREES)."""
    m = NEW_PROBE.fullmatch(f)
    return do_juiz(f) or bool(m and m.group(1) in PROBE_TREES)


def juiz_ok(diff, who):
    """Plan part C, item 3: False when the diff (its file names, not the arquivo: field) changes a file of do_juiz, and
    who does not start with claude/. The files outside logcls are in BODIES, not in the diff."""
    nomes = re.findall(r"^\+\+\+ b/(\S+)", diff, re.M) + re.findall(r"^--- a/(\S+)", diff, re.M)
    nomes += [f for f in BODIES if os.path.isabs(f)]
    if str(who).startswith("claude/"):
        return True
    if sem_claude():   # Fernando, 2026-11-20: the online models take the place of Claude. 2 of them review (dupla_revisao)
        return True
    return not any(do_juiz(f) for f in nomes)


def sem_claude():
    """True when Claude is off: SNX_CLAUDE is not 1, as oc.SEM_CLAUDE (no import, for the copies of the self-test)."""
    return os.environ.get("SNX_CLAUDE") != "1"


def arvore_da_probe(e, files):
    """With Claude off: the files of the ScarletNX tree that the probes of the entry change, for the read copy of the
    online models (oc.LEITURA_EXTRA). An existing probe names them in its +++ lines. A new probe takes the src/ paths of
    the entry's text. -> the text for the prompt, or ""."""
    import oc
    oc.LEITURA_EXTRA.clear()
    for f in files:
        m = NEW_PROBE.fullmatch(f)
        if not (m and m.group(1) in PROBE_TREES):
            continue
        arv = PROBE_TREES[m.group(1)]
        p = os.path.join(HERE, f)
        texto = open(p, encoding="utf-8").read() if os.path.isfile(p) else " ".join(str(v) for v in e.values())
        for n in set(re.findall(r"^\+\+\+ b/(\S+)", texto, re.M) or re.findall(r"\bsrc/[\w/.-]+\.[ch]\b", texto)):
            oc.LEITURA_EXTRA["%s/%s" % (arv, n)] = os.path.expanduser("~/Documents/ScarletNX/lab/%s/%s" % (arv, n))
    if not oc.LEITURA_EXTRA:
        return ""
    return ("\n\nA copy of the files of the ScarletNX tree that the probe changes is in the working folder, under "
            "these names: %s. Write the probe as a unified diff against them." % ", ".join(sorted(oc.LEITURA_EXTRA)))


def files_of(e):
    """The files of the entry that exist in logcls or in FORA_OK, never the tests' expected results, git or the list."""
    return valid_files(e.get("arquivo", ""))


def too_big(e):
    """2026-11-07: M360 has 6 files and the cut to 3 failed both tries (a block for the 5th is "not a file of the entry")."""
    return len(valid_files(e.get("arquivo", ""), None)) > 3


CASOS = "testes-pipeline/casos/"


def caso_de(e):
    """Plan autonomia, step 4 (2026-11-20): with Claude off, the answer of the model brings a new case first,
    testes-pipeline/casos/MNNN.sh, which fails on the tree before the change and passes after it. An entry with
    "teste: nenhum" (only a person or a session writes it) has no case. -> the path, or None."""
    if not sem_claude() or e.get("teste", "").strip() == "nenhum":
        return None
    return CASOS + "M%03d.sh" % e["id"]


def novo(f):
    """f is a file that a try makes, so the undo removes it: a new probe (M837) or the case of an entry."""
    return bool(NEW_PROBE.fullmatch(f) or f.startswith(CASOS)) and not git("ls-files", "--", f).stdout.strip()


def forma_do_caso(body, n):
    """The fixed form of a case file (plan autonomia, Design 4). -> the rule that body breaks, or None."""
    ls = body.split("\n")
    linha = 'compara %s "$OUT/%s.txt" "$OUT/%s.esperado" || falhas=$((falhas + 1))' % (n, n, n)
    for ok, regra in (
            (ls[0].startswith("# caso %s: " % n), "a 1a linha e '# caso %s: <o que confere>'" % n),
            ("casos=$((casos + 1))" in ls, "sem a linha casos=$((casos + 1))"),
            ("unset SNX_CLAUDE" in body, "sem o unset SNX_CLAUDE no subshell"),
            ('> "$OUT/%s.txt" 2>&1' % n in body, 'sem a saida do subshell em "$OUT/%s.txt"' % n),
            ('> "$OUT/%s.esperado"' % n in body, 'sem o printf do esperado em "$OUT/%s.esperado"' % n),
            ([l.strip() for l in ls].count(linha) == 1, "sem uma linha so: " + linha),
            (not re.search(r"\bexit\b", body), "exit"),
            (body.count("falhas=") == 1, "falhas= fora da linha do compara"),
            (body.count("compara ") == 1, "mais de um compara"),
            ("testes-pipeline" not in body and not re.search(r"\$\{?T\b", body), "escreve em testes-pipeline")):
        if not ok:
            return regra
    return None


def confere_caso(caso, e):
    """Plan autonomia, step 4: the new case has the form, and it fails on a copy of HEAD with the case and no change
    (roda-caso.sh, in seconds). -> the failure as text, or None."""
    n = "M%03d" % e["id"]
    body = open(os.path.join(HERE, caso), encoding="utf-8").read()
    regra = forma_do_caso(body, n)
    if regra:
        return "o caso nao tem a forma: %s" % regra
    d = tempfile.mkdtemp(prefix="snx-caso-")
    try:
        tar = subprocess.run(["git", "-C", HERE, "archive", "HEAD"], capture_output=True).stdout
        subprocess.run(["tar", "-x", "-C", d], input=tar, check=True)
        os.makedirs(os.path.join(d, CASOS), exist_ok=True)
        open(os.path.join(d, caso), "w", encoding="utf-8").write(body)
        r = subprocess.run([os.path.join(d, "testes-pipeline", "roda-caso.sh"), n], capture_output=True, text=True,
                           timeout=300)
    except (OSError, subprocess.SubprocessError) as x:
        return "o caso novo nao roda sem a mudanca: %s" % x
    finally:
        shutil.rmtree(d, ignore_errors=True)
    if re.search(r"^OK %s$" % n, r.stdout, re.M):
        return "o caso novo passa sem a mudanca"
    if not re.search(r"^FALHOU %s:" % n, r.stdout, re.M):
        return "o caso novo nao roda sem a mudanca: %s" % " ".join((r.stdout + r.stderr).split())[-140:]
    return None


LIMPA = []   # the files of this try. They had no change before it (main checks it), so a failure sets them back


def desfaz():
    """M364: a try that ends with no commit leaves no change. A model with tools can write the files itself."""
    if LIMPA:
        for f in dict.fromkeys(LIMPA):   # M837: a new probe has no HEAD version, so the undo removes it. Also a new case
            if novo(f) and os.path.isfile(os.path.join(HERE, f)):
                os.remove(os.path.join(HERE, f))
        git("checkout", "--", *[f for f in dict.fromkeys(LIMPA) if not os.path.isabs(f) and git("ls-files", "--", f).stdout.strip()])
        git("checkout", "--", "testes-pipeline")
    devolve_fora()


def devolve_fora():
    """Plan part C, item 9: each file outside logcls that this try wrote gets its copy back."""
    for f, copia in COPIAS.items():
        if os.path.isfile(copia):
            os.replace(copia, f)
    COPIAS.clear()


COPIAS = {}   # the files outside logcls that this try wrote: path -> its copy <path>.antes-MNNN


def valid_files(text, cap=3):
    out = []
    for f in re.split(r"[,\s]+", re.sub(r"\(.*?\)", " ", text)):
        f = re.sub(r":\d+(-\d+)?$", "", f)   # "arquivo: x.sh:86-89" names x.sh (M1035 was never picked)
        p = os.path.normpath(os.path.join(HERE, os.path.expanduser(f)))
        # a file of FORA_OK goes with its absolute path, and only when it is writable (plan part C, item 9: falta:)
        if f and fora(p) and os.path.isfile(p) and os.access(p, os.W_OK):
            out.append(p)
        # .md files and this file since 2026-11-15 (plan part C, item 4): only Claude writes them (so_do_claude)
        elif (f and (os.path.isfile(p) or new_probe(os.path.relpath(p, HERE))) and p.startswith(HERE + os.sep) and "/.git/" not in p and "esperado" not in p
                and os.path.basename(p) not in ("MELHORIAS.md", "MELHORIAS-FEITAS.md", "MELHORIAS-DESCARTADAS.md", "MELHORIAS-DECIDIR.md")):
            out.append(os.path.relpath(p, HERE))
    return list(dict.fromkeys(out))[:cap]


def expande_wrappers(files):
    """Expande wrappers (ex: plan.py -> plan/parte-*.py) quando o wrapper referencia parte-."""
    out = []
    for f in files:
        out.append(f)
        if not os.path.isabs(f) and f.endswith(".py"):
            p, stem = os.path.join(HERE, f), os.path.join(HERE, f[:-3])
            if os.path.isfile(p) and os.path.isdir(stem) and "parte-" in open(p, encoding="utf-8", errors="replace").read():
                out.extend(sorted(os.path.relpath(x, HERE) for x in glob.glob(os.path.join(stem, "parte-*.py"))))
    return list(dict.fromkeys(out))


def so_leitura(e):
    """The files of FORA_OK that the entry names and that are not writable (plan part C, item 9)."""
    out = []
    for f in re.split(r"[,\s]+", re.sub(r"\(.*?\)", " ", e.get("arquivo", ""))):
        p = os.path.normpath(os.path.join(HERE, os.path.expanduser(f)))
        if f and fora(p) and os.path.isfile(p) and not os.access(p, os.W_OK):
            out.append(p)
    return out


def claim(files):
    """Worker mode: one fcntl lock in MAIN/testes/claims for each file, which this process holds until it ends. A dead
    process frees its locks, so no cleanup is necessary. -> True when this process holds all of them. When one is busy,
    the locks of this call go free, and -> False. Out of worker mode: True. A file of FORA_OK also takes the lock FORA:
    the workers have no copy of those folders, so the test of one worker reads the try of another (Fernando,
    2026-11-19: every category in the workers)."""
    if not WORKER:
        return True
    d = os.path.join(MAIN, "testes", "claims")
    os.makedirs(d, exist_ok=True)
    novos = {}
    for f in dict.fromkeys(list(files) + (["FORA"] if any(os.path.isabs(x) for x in files) else [])):
        if f in CLAIMS:
            continue
        fh = open(os.path.join(d, hashlib.sha1(f.encode()).hexdigest()[:16] + ".lock"), "w")
        try:
            fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            fh.close()
            for g in novos.values():
                g.close()
            return False
        novos[f] = fh
    CLAIMS.update(novos)
    return True


def prioridade(e):
    """0 to 10, 10 first (Fernando, 2026-11-17: the entries of the script first). An entry with no number: 7 for the
    script (categoria Script), 3 for the others. The old words count as alta 8, media 6, baixa 2."""
    p = e.get("prioridade", "").strip().lower()
    if p.isdigit():
        return min(int(p), 10)
    return {"alta": 8, "media": 6, "baixa": 2}.get(p, 7 if e.get("categoria", "Script").strip() == "Script" else 3)

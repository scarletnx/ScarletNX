def _review_first_ok(t):
    if not t.strip().split("\n")[0].strip().upper().startswith(("OK", "PROBLEM")):
        raise ValueError("no OK or PROBLEM in the first line")

# parte 04 do aplica_melhoria.py (M1255): executada pelo aplica_melhoria.py no mesmo namespace, em ordem de nome.

def _review_diff(files, *ctx):
    import difflib   # a file outside logcls (plan part C, item 9): git does not see it, its copy is the old text
    fora_d = "".join("".join(difflib.unified_diff(open(c, encoding="utf-8").readlines(), open(f, encoding="utf-8").readlines(),
                                                  f, f, n=100000 if ctx else 3)) for f, c in COPIAS.items() if f in files)
    d = [f for f in files if not os.path.isabs(f)]   # "git diff --" with no path is the diff of the whole tree
    return ((git("diff", *ctx, "--", *d).stdout if d else "") + fora_d)[:60000]

def review(e, files):
    """None when a second model finds no defect in the change, else the defect. The self-test passed two changes
    that broke the rounds (2026-11-03): M019 read a file that no round writes, and M020 stopped the planner at 120 s,
    before the Opus answers and before the memory gate lets a model run."""
    import oc
    q = ("You review a change to the scripts of a test pipeline in this folder. The self-test passed. Find a defect "
         "that the self-test does not see. Read the callers and the other files of the folder with your tools.\n"
         "Only the files of this folder count. The other checkouts of this repo (logcls-wt/w1, w2, w3 and "
         "logcls-noite-*) get the change through git, so their old text is never a defect.\n"
         "These are defects:\n- The change reads a file, a field or a format that no script writes.\n"
         "- A time limit stops a step that can take longer: an Opus call takes minutes, and memoria_mac.py waits 300 s "
         "or more before a local model of more than 9B runs.\n- The change removes or skips an older behavior.\n"
         "- The change does nothing for the entry.\nA change that does only a part of the entry is OK. A doc or a "
         "README that the change makes out of date is OK: the pipeline records it as a new entry. The first line of your answer must be OK or PROBLEM: the "
         "defect, with the file and line.\n\nThe entry:\n%s\nchange: %s\n\nThe diff:\n%s" % (
             e["ideia"], e.get("mudanca", ""), "\0DIFF\0"))
    def first_ok(t):
        return _review_first_ok(t)
    # the models with no tools get each changed file whole in the diff: with 3 lines of context, a reviewer said 3 times on
    # 2026-11-07 that WT of commit_patch.py was not defined (line 13 defines it), and undid a good M370 patch
    no_tools = q.replace(" Read the callers and the other files of the folder with your tools.",
                         " The diff has each changed file whole, and it is all that you get.")
    if any(do_juiz(f) for f in files) and sem_claude():
        # the diff goes in first: with "\0DIFF\0" in the prompt, the opencode argv raised "embedded null byte" (M1263)
        return dupla_revisao(q.replace("\0DIFF\0", _review_diff(files)), first_ok, no_tools.replace("\0DIFF\0", _review_diff(files, "-U100000")))
    if any(do_juiz(f) for f in files):
        # plan part C, item 6: a judge change gets the other Claude model as its reviewer, with the read tools. The two
        # are both Claude, so their errors can be the same: the old cases of testes_antigos are the second control
        text, who = oc.claude_em_ordem(q.replace("\0DIFF\0", _review_diff(files)), check=first_ok, timeout=1200, tools="Read,Grep,Glob",
                                       cwd=HERE, models=revisor_do_juiz(QUEM[0]))
        if not text:
            return "revisao: sem resposta do revisor"
        print("# aplica_melhoria: a revisao do juiz veio de %s" % who, file=sys.stderr)
        first = text.strip().split("\n")[0].strip()
        return None if first.upper().startswith("OK") else "revisao: " + " ".join(text.split())[:300]
    text, who = oc.em_cascata(LOCAL, "", no_tools.replace("\0DIFF\0", _review_diff(files, "-U100000")), check=first_ok,
                              claude_user=q.replace("\0DIFF\0", _review_diff(files)), tools="Read,Grep,Glob" if leitura() else "",
                              cwd=HERE if leitura() else None, timeout=1200)
    if not text:
        return "revisao: sem resposta do revisor"
    print("# aplica_melhoria: a revisao veio de %s" % who, file=sys.stderr)
    first = text.strip().split("\n")[0].strip()
    if not first.upper().startswith("OK") and not who.startswith("claude/"):
        # Opus with tools checks the PROBLEM of a model with no tools before the undo. On 2026-11-07 the free reviewers
        # undid good patches with defects that were not there: WT of commit_patch.py "not defined" (line 13 defines
        # it), and "git apply --index is not in older Git" (it is in all of them)
        again, _ = oc.ask_claude(q.replace("\0DIFF\0", _review_diff(files)) + "\n\nAnother reviewer, with no tools, found this "
                                 "defect. Read the files and check it. If the defect is not real, and you find no other "
                                 "defect, the first line is OK:\n" + " ".join(text.split())[:2000],
                                 oc.CLAUDE, timeout=1200, tools="Read,Grep,Glob", cwd=HERE)   # Sonnet, then Opus
        again_first = (again or "").strip().split("\n")[0].strip().upper()
        if again_first.startswith("OK"):
            print("# aplica_melhoria: o Claude conferiu e nao viu o defeito: %s" % first[:200], file=sys.stderr)
            return None
        if again_first.startswith("PROBLEM"):
            print("# aplica_melhoria: o Claude confirmou o defeito", file=sys.stderr)
            text = again
        # no answer from Opus: the PROBLEM of the first reviewer stands
    first = text.strip().split("\n")[0].strip()
    return None if first.upper().startswith("OK") else "revisao: " + " ".join(text.split())[:300]


# the local reviewers of an external try, one for each reviewer of the judge, of 2 families (validate_step.py has the
# same defaults)
REVISORES_LOCAIS = (os.environ.get("SNX_REVISOR_LOCAL", "devstral-small-2:24b"),
                    os.environ.get("SNX_REVISOR_LOCAL_ALT", "gpt-oss:20b").split(",")[0])

def dupla_revisao(q, first_ok, q_local=""):
    """Fernando, 2026-11-20: with Claude off, a judge change needs OK from 2 free online models of 2 providers. Neither
    is of the provider of the patch. Both read the folder with the agent so-leitura (a copy). An external try
    (Fernando, 2026-11-23): when no online model answers a reviewer, a local model of REVISORES_LOCAIS reviews q_local,
    which has the changed files whole. -> None, or the reason."""
    import oc
    pasta = oc.copia_leitura(HERE)
    try:
        usados = [QUEM[0]]
        for k in (1, 2):
            oc._ONLINE_FALHOU = False   # each reviewer asks the whole list again
            fora = fora_revisao(oc.FREE, usados)
            text, who = oc.online_primeiro("revisor %d do juiz" % k, "", q, check=first_ok, skip=fora, pasta=pasta)
            if not text and q_local:   # skip=FREE: no online model again, only the local one
                text, who = oc.em_cascata(REVISORES_LOCAIS[k - 1], "", q_local, check=first_ok, skip=oc.FREE)
            if not text:
                if k == 2 and not EXTERNA:
                    print("# aplica_melhoria: revisor 2 do juiz sem resposta; mantendo OK do revisor 1", file=sys.stderr)
                    return None
                return "revisao: sem resposta do revisor %d do juiz" % k
            first = text.strip().split("\n")[0].strip()
            print("# aplica_melhoria: revisor %d do juiz, %s: %s" % (k, who, first[:120]), file=sys.stderr)
            if not first.upper().startswith("OK"):
                return "revisao (%s): %s" % (who, " ".join(text.split())[:300])
            usados.append(who)
        return None
    finally:
        shutil.rmtree(pasta, ignore_errors=True)


def familia(m):
    """The model family of a model id: "opencode-go/glm-5.3-flash" -> "glm"."""
    return re.match(r"[a-z]*", m.split("/")[-1].lower()).group()


def fora_revisao(models, usados):
    """The models that cannot review: the provider of each used model, but OpenCode Go only for the same family
    (Fernando, 2026-11-21: a glm-5.3 patch can get a deepseek or kimi review of Go, never a glm one)."""
    provs = {u.split("/", 1)[0] for u in usados} - {"opencode-go"}
    fams = {familia(u) for u in usados if u.startswith("opencode-go/")}
    return {m for m in models if m.split("/", 1)[0] in provs or (m.startswith("opencode-go/") and familia(m) in fams)}


assert fora_revisao(["opencode-go/glm-5.3-flash", "opencode-go/kimi-k3.1-pro", "cohere/c", "agnes/a"],
                    ["opencode-go/glm-5.3", "cohere/x"]) == {"opencode-go/glm-5.3-flash", "cohere/c"}

def revisor_do_juiz(who):
    """The Claude models that can review a judge change of who: never the model that wrote it."""
    return [m for m in __import__("oc").CLAUDE if "claude/" + m != who]

DOCS = []    # the "DOC: path: what" lines of the last answer: docs that the change makes out of date
BODIES = {}   # the new text of each file of the last blocks: written directly when git apply refuses their diff

def blocks_to_diff(text, files):
    """The blocks of the answer as one unified diff of the files, for git apply (repair_diff.blocks_to_diff, which the
    generators of the rounds also use). Raises with the reason of a block whose OLD text is not in its file exactly one
    time."""
    from repair_diff import BLOCK, blocks_to_diff as to_diff
    # a file outside logcls (FORA_OK, plan part C, item 9) has an absolute path, and repair_diff takes only paths under
    # its root. Its blocks apply here, with the OLD text exactly one time, and they give a body but no diff
    fora_b = {}
    for f, old, rep in BLOCK.findall(text):
        if os.path.isabs(f) and f in files:
            cur = fora_b.get(f) if f in fora_b else open(f, encoding="utf-8").read()
            if cur.count(old) != 1:
                raise ValueError("the OLD text of a block of %s is there %d times, not 1: %s" % (f, cur.count(old), old[:80]))
            fora_b[f] = cur.replace(old, rep, 1)
    diff, bodies = to_diff(BLOCK.sub(lambda m: "" if m.group(1) in fora_b else m.group(0), text), HERE, files)
    DOCS[:] = [l[4:].strip() for l in text.split("\n") if l.startswith("DOC:") and l[4:].strip()]
    BODIES.clear()
    BODIES.update(bodies)
    BODIES.update(fora_b)
    if not BODIES:
        raise ValueError("the answer has no block")
    return diff


def need_entry(e, need):
    """A NEED of the model becomes an open entry of high priority, once for each entry. -> its id, None when it is open
    already, or the reason when need:MX was discarded (M1174, 2026-11-17: need:M1134 came and went out 3 times)."""
    chave = "need:M%03d" % e["id"]
    for p in arquiva_melhorias.caminhos(md):
        t = open(p, encoding="utf-8").read() if os.path.exists(p) else ""
        i = t.find("  - chave: %s\n" % chave)
        if i >= 0:
            head = t[t.rfind("\n- **M", 0, i) + 1:].split("\n", 1)[0]
            return re.sub(r"^- \*\*M\d+\*\*, ", "", head)[:200]
    # the files that the NEED names, else the two files of the models (M1167 needed lib/jogar.sh)
    arq = ", ".join(valid_files(re.sub(r"[`'\"()]", " ", need))) or "aplica_melhoria.py, oc.py"
    # the ID lock of melhorias.adiciona, also in a worker (md is the list of the main tree); shared across worktrees
    shared_dir = os.path.dirname(os.path.realpath(md))
    id_lock = os.path.join(shared_dir, "testes", ".melhorias-id.lock")
    md_lock = os.path.realpath(md) + ".lock"
    os.makedirs(os.path.dirname(id_lock), exist_ok=True)
    with open(id_lock, "w") as idl, open(md_lock, "w") as lock:
        fcntl.flock(idl, fcntl.LOCK_EX)
        fcntl.flock(lock, fcntl.LOCK_EX)
        t = open(md, encoding="utf-8").read()
        if chave in t:
            return None
        ids = [int(x) for p in [md] + arquiva_melhorias.caminhos(md) if os.path.exists(p)
               for x in re.findall(r"^- \*\*M(\d+)\*\*", open(p, encoding="utf-8").read(), re.M)]
        n = max(ids or [0]) + 1
        t = t.rstrip("\n") + "\n" + (
            "- **M%03d**, aberta: Ampliar o pipeline para que a M%03d possa ser feita: %s\n  - data: %s\n"
            "  - rodada: nenhuma (aplica_melhoria.py, linha NEED da M%03d)\n  - arquivo: %s\n"
            "  - evidencia: o modelo da M%03d respondeu NEED: %s\n  - mudanca: dar ao aplica_melhoria.py (ou a outra "
            "etapa) o que falta, e reabrir a M%03d depois\n  - origem: pipeline (linha NEED do modelo)\n"
            "  - chave: %s\n  - prioridade: 9\n  - categoria: Script\n" % (
                n, e["id"], need[:150], time.strftime("%Y-%m-%d"), e["id"], arq, e["id"], need, e["id"], chave))
        open(md, "w", encoding="utf-8").write(t)
    return n


def doc_entries(e, h):
    """Each DOC line of the answer becomes a new entry for a person (Fernando, 2026-11-07). -> the new ids."""
    if not DOCS:
        return []
    # shared across worktrees
    shared_dir = os.path.dirname(os.path.realpath(md))
    id_lock = os.path.join(shared_dir, "testes", ".melhorias-id.lock")
    md_lock = os.path.realpath(md) + ".lock"
    os.makedirs(os.path.dirname(id_lock), exist_ok=True)
    with open(id_lock, "w") as idl, open(md_lock, "w") as lock:
        fcntl.flock(idl, fcntl.LOCK_EX)
        fcntl.flock(lock, fcntl.LOCK_EX)
        t = open(md, encoding="utf-8").read()
        ids = [int(x) for p in [md] + arquiva_melhorias.caminhos(md) if os.path.exists(p)
               for x in re.findall(r"^- \*\*M(\d+)\*\*", open(p, encoding="utf-8").read(), re.M)]
        n, out = max(ids or [0]), []
        for d in DOCS:
            path, _, what = d.partition(":")
            n += 1
            out.append(n)
            t = t.rstrip("\n") + "\n" + (
                "- **M%03d**, aberta: a documentacao ficou desatualizada: %s\n  - data: %s\n  - rodada: nenhuma "
                "(aplica_melhoria.py, depois da M%03d)\n  - arquivo: %s\n  - evidencia: commit %s, da M%03d\n"
                "  - mudanca: %s\n  - origem: pipeline (linha DOC do modelo)\n  - chave: doc:M%03d:%s\n"
                "  - categoria: Script\n" % (n, what.strip()[:150], time.strftime("%Y-%m-%d"), e["id"], path.strip(),
                                            h, e["id"], what.strip(), e["id"], path.strip()))
        open(md, "w", encoding="utf-8").write(t)
    return out


def diff_dos_casos(saida):
    """The diff that compara printed under each FALHOU line, on one line (2026-11-23: an external AI got only "1 de 99
    caso(s) com diferenca (M1265)" two times, and its case kept the stderr of oc.ask in the output). -> "" or ": ..."."""
    partes, dentro = [], False
    for l in saida.split("\n"):
        if l.startswith("FALHOU "):
            dentro = True
        elif l.startswith(("OK ", "testa-pipeline:", "ATUALIZADO ")):
            dentro = False
        if dentro and not l.startswith(("---", "+++", "@@")):
            partes.append(TMP_OUT.sub("$OUT", l.strip()))
    # an external AI gets the whole diff in its next prompt (2026-11-23: the cut at 800 kept the expected lines, full of
    # temporary paths, and lost the error at the end). The paths are $OUT, as the case writes them
    return (": " + " | ".join(p for p in partes if p))[:4000 if EXTERNA else 800] if partes else ""


TMP_OUT = re.compile(r"(?:/private)?/var/folders/[^/\s]+/[^/\s]+/T/tmp\.[A-Za-z0-9]+")
assert TMP_OUT.sub("$OUT", "-ios|/var/folders/n4/_42wd/T/tmp.NgFmuAwZAq/home | x") == "-ios|$OUT/home | x"


assert diff_dos_casos("OK a\nFALHOU b:\n--- e\n+++ r\n@@ -1 +1,2 @@\n+# x: rc 1\n ok\nOK c\ntesta-pipeline: 1") == \
    ": FALHOU b: | +# x: rc 1 | ok"
assert diff_dos_casos("OK a\ntesta-pipeline: 0") == ""


def checks(files):
    """The syntax of each changed file, then the self-test. The first failure as text, or None."""
    for f in files:
        p = os.path.join(HERE, f)
        m = NEW_PROBE.fullmatch(f)
        if m and m.group(1) in PROBE_TREES:   # M837: a probe applies in the tree of its platform, or it is no probe
            t = os.path.expanduser("~/Documents/ScarletNX/lab/" + PROBE_TREES[m.group(1)])
            r = subprocess.run(["git", "-C", t, "apply", "--check", p], capture_output=True, text=True)
            if r.returncode:
                return "%s: nao aplica na %s: %s" % (f, t, (r.stderr.strip().split("\n") or ["?"])[0][:140])
            continue
        r = (subprocess.run(["bash", "-n", p], capture_output=True, text=True) if f.endswith(".sh") else
             subprocess.run([sys.executable, "-I", "-m", "py_compile", p], capture_output=True, text=True)
             if f.endswith(".py") else None)
        if r and r.returncode:
            return "%s: %s" % (f, (r.stderr.strip().split("\n") or ["?"])[-1][:160])
    # 2026-11-10: the M293 commit (560ac3b) left a "=======" line of a change block in etapas/auto.sh, and bash -n
    # passes on it. A new line that is only a block marker is a part of the answer, not of the change
    d = [f for f in files if not os.path.isabs(f)]   # "git diff --" with no path is the diff of the whole tree
    added = git("diff", "-U0", "--", *d).stdout if d else ""
    m = re.search(r"^\+(=======|<<<<<<< ?\w*|>>>>>>> ?\w*)\s*$", added, re.M)
    if m:
        return "o patch deixa uma linha de marcador de bloco (%s)" % m.group(1)
    r = subprocess.run([os.path.join(HERE, "testa-pipeline.sh")], capture_output=True, text=True, timeout=900)
    if r.returncode == 0:
        return testes_antigos(files)
    # the names of the cases that failed: a case that fails for each entry is a fault of the test, not of the entry
    # (2026-11-06: 6 entries failed on "1 de 34", and no line said which case)
    casos = re.findall(r"^FALHOU ([^:\s]+)", r.stdout, re.M)
    # M1070: the port of one probe failed on the other probes that still do not apply, 2 times for each of 12 ports.
    # The loop at the top of checks() applied each probe of the entry in its own tree, so that is its whole judge
    so_portes = files and all(NEW_PROBE.fullmatch(f) and f.startswith("probes/switch2") for f in files)
    if casos and set(casos) <= {"probes-switch2"} and so_portes:
        print("aplica_melhoria: o caso probes-switch2 falha por outras probes. As desta entrada aplicam", flush=True)
        return None
    # 2026-11-10: a base that moved broke the probes of probes/switch2, and that case undid M423 and M426, which do not
    # touch probes. Such a failure is not the entry's: the probes get their port (porta_probes.py), and the test runs again
    if casos and set(casos) <= {"probes-switch2"} and not any(f.startswith("probes/") for f in files):
        w = os.path.expanduser("~/Documents/ScarletNX/lab/main")
        with integra():   # main is shared by the workers
            subprocess.run([sys.executable, "-I", os.path.join(HERE, "porta_probes.py"), w,
                            os.path.join(HERE, "probes", "switch2"), "--categoria", "SW2"], timeout=900)
            r = subprocess.run([os.path.join(HERE, "testa-pipeline.sh")], capture_output=True, text=True, timeout=900)
        casos = re.findall(r"^FALHOU ([^:\s]+)", r.stdout, re.M)
        if r.returncode == 0 or set(casos) <= {"probes-switch2"}:
            print("aplica_melhoria: o caso probes-switch2 falha por uma base que mudou, nao pela entrada", flush=True)
            return testes_antigos(files)
    return "testa-pipeline: %s%s%s" % ((r.stdout.strip().split("\n") or ["?"])[-1][:160],
                                       " (%s)" % " ".join(casos) if casos else "", diff_dos_casos(r.stdout))

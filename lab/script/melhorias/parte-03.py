def same_change(c, entries):
    """The id of an entry with a file of c that asks for the same change (a question to a model), or None.
    Same model as model_ideas: SNX_MELHORIAS_MODELO, "nenhum" for no question."""
    model = os.environ.get("SNX_MELHORIAS_MODELO", "qwen3.8:27b")
    fs = files_of(c)
    near = [e for e in entries if fs & files_of(e)]
    if model == "nenhum" or not near:
        return None
    ids = {e["id"] for e in near}
    user = "The new entry:\n%s\n\nThe entries that change the same file:\n%s\n\nThe same change? Answer the ID or NONE." % (
        describe(c), "\n\n".join("M%03d (%s): %s" % (e["id"], e["estado"], describe(e)) for e in near))

    def check(t):
        m = re.match(r"\W*(M(\d+)|NONE)\b", (t or "").strip(), re.I)
        if not m or (m.group(2) and int(m.group(2)) not in ids):
            raise ValueError("no ID of the list and no NONE: %s" % (t or "")[:80])
        return int(m.group(2)) if m.group(2) else None
    import oc
    if model.startswith("claude/"):
        return check(oc.chat(model, SAME_SYSTEM, user, timeout=900))
    answer, _ = oc.em_cascata(model, SAME_SYSTEM, user, check=check, timeout=900, num_predict=64)
    return check(answer) if answer else None


def soma_evidencia(text, i, evs):
    """text with evs in the evidencia of the open entry Mi. -> the new text, or None (no open Mi in text)."""
    lines = text.split("\n")
    for k, l in enumerate(lines):
        m = ENTRY.match(l)
        if not m or int(m.group(1)) != i:
            continue
        if m.group(2) != "aberta":
            return None
        j = k + 1
        while j < len(lines) and lines[j].startswith("  ") and not lines[j].startswith("  - evidencia: "):
            j += 1
        if j < len(lines) and lines[j].startswith("  - evidencia: "):
            lines[j] += "".join(" | " + e for e in evs if e not in lines[j])
        else:
            lines.insert(k + 1, "  - evidencia: " + " | ".join(evs))
        return "\n".join(lines)
    return None


def _entradas(paths):
    return [e for p in paths if os.path.exists(p) for e in parse(open(p, encoding="utf-8").read())]


def _barrada(c, old):
    # two rules compare by their key, and an idea of the model also by its words
    return any(c["chave"] == e.get("chave") or
               ((c["chave"].startswith("modelo:") or str(e.get("chave", "")).startswith("modelo:")) and same_idea(c, e))
               for e in old)


def _novas(cands, paths):
    """The model before the locks (one question can take minutes). -> kept (the new candidates), same (the evidence
    of a candidate for the entry that asks for the same change, by the number of the entry)."""
    before, kept, same = _entradas(paths), [], {}
    for c in cands:
        if _barrada(c, before + kept):
            continue
        try:
            i = same_change(c, before)
        except Exception as ex:   # no answer: the candidate goes in
            errors.append("mesma mudanca: %s" % str(ex)[:120])
            i = None
        if i is None:
            kept.append(c)
        else:
            same.setdefault(i, []).append(c["evidencia"])
    return kept, same


def _soma_evidencias(md, text, same):
    """The evidence of same into the entry, in md or (when it waits) in MELHORIAS-DECIDIR.md. -> text, changed."""
    changed = False
    dec = os.path.join(os.path.dirname(os.path.abspath(md)), arquiva_melhorias.ARQUIVOS["decidir"])
    for i, evs in same.items():
        t2 = soma_evidencia(text, i, evs)
        if t2 is not None:
            changed = changed or t2 != text
            text = t2
        elif os.path.exists(dec):
            d = open(dec, encoding="utf-8").read()
            t2 = soma_evidencia(d, i, evs)
            if t2 is not None and t2 != d:
                arquiva_melhorias.escreve(dec, t2)
    return text, changed


def _grava(md, paths, kept, same):
    """With the locks held: the new entries (each with the next ID) and the evidence. -> the added candidates."""
    text = open(md, encoding="utf-8").read() if os.path.exists(md) else HEADER
    existing = parse(text)
    # the feita, descartada and decidir entries live in their own files (arquiva_melhorias.py): they still give the
    # next number and the ideas that must not come again
    old = _entradas(paths)
    ids = [int(x) for x in ANY_ID.findall(text)] + [int(x) for p in paths[1:] if os.path.exists(p)
                                                     for x in ANY_ID.findall(open(p, encoding="utf-8").read())]
    nxt = max(ids or [0]) + 1
    added = []
    for c in kept:
        if _barrada(c, old + added):   # an entry that came while the model answered
            continue
        block = c["render"](nxt) if "render" in c else render(nxt, c)
        text = text.rstrip("\n") + ("\n" if existing or added else "\n\n") + block
        c["id"] = nxt
        added.append(c)
        nxt += 1
    text, changed = _soma_evidencias(md, text, same)
    if added or changed:
        # the night worktree has a link in place of the list (lib/noite-wt.sh): os.replace on the link puts a file there
        real = os.path.realpath(md)
        fd, tmp = tempfile.mkstemp(dir=os.path.dirname(real), prefix=".melhorias.")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, real)
    return added


def adiciona(md, cands):
    """Write into md the candidates that are new, each with the next ID. A candidate is not new when an entry of md,
    MELHORIAS-DECIDIR.md, FEITAS or DESCARTADAS has its key, or (for an idea of the model) the same idea in other words,
    or when a model says that an entry with the same file asks for the same change: then its evidence goes into that
    entry, if it is open. A candidate with "render" (a function of the ID) gives its own text.
    -> the added candidates, each with its "id"."""
    paths = [md] + arquiva_melhorias.caminhos(md)
    kept, same = _novas(cands, paths)
    # shared across worktrees: resolve md to the main tree, so every worktree locks the same file
    shared_dir = os.path.dirname(os.path.realpath(md))
    id_lock = os.path.join(shared_dir, "testes", ".melhorias-id.lock")
    md_lock = os.path.realpath(md) + ".lock"
    os.makedirs(os.path.dirname(id_lock), exist_ok=True)
    with open(id_lock, "w") as idl, open(md_lock, "w") as lock:
        fcntl.flock(idl, fcntl.LOCK_EX)   # every writer of an entry, also of another MELHORIAS.md (shared across worktrees)
        fcntl.flock(lock, fcntl.LOCK_EX)   # two passes (iPhone and Mac) can end a round at the same time
        return _grava(md, paths, kept, same)


# Fernando, 2026-11-21: fewer entries. On 2026-11-21 the list had 421 open entries, and 318 of the 432 commits of 7
# days were entries. A candidate of this script becomes an entry only when another round saw it before (VEZES), and
# at most TETO entries come in a night (since SNX_NOITE_INICIO, else in the last 12 h). Both files live in testes/ of
# the tree of MELHORIAS.md (the night worktree has a link there). porta_probes.py and decidir_sem_jogo.py do not pass here
VEZES = int(os.environ.get("SNX_MELHORIAS_VEZES") or 2)
TETO = int(os.environ.get("SNX_MELHORIAS_TETO") or 5)   # 0: no limit


def _estado(nome):
    d = os.path.join(os.path.dirname(os.path.realpath(md)), "testes")
    os.makedirs(d, exist_ok=True)
    return os.path.join(d, nome)


def _linhas(path):
    try:
        return [l.rstrip("\n").split("\t") for l in open(path, encoding="utf-8") if l.strip()]
    except OSError:
        return []


def repetidas(cands):
    """The candidates that another round saw before (VEZES - 1 times or more). Each candidate of this round goes into
    melhorias-vistas.tsv (epoch, key, idea, round)."""
    path, rodada = _estado("melhorias-vistas.tsv"), os.path.basename(run)
    vistas = [v for v in _linhas(path) if len(v) >= 4 and v[3] != rodada]
    out = []
    for c in cands:
        n = sum(1 for v in vistas if v[1] == c["chave"] or
                ((c["chave"].startswith("modelo:") or v[1].startswith("modelo:")) and same_idea(c, {"ideia": v[2]})))
        if n + 1 >= VEZES:
            out.append(c)
    with open(path, "a", encoding="utf-8") as f:
        for c in cands:
            f.write("%d\t%s\t%s\t%s\n" % (time.time(), c["chave"], " ".join(c["ideia"].split())[:300], rodada))
    return out


def vagas():
    """The entries that this night can still get (TETO minus melhorias-novas.tsv lines of the night), or None (no limit)."""
    if TETO <= 0:
        return None
    ini = os.environ.get("SNX_NOITE_INICIO", "")
    desde = int(ini) if ini.isdigit() else time.time() - 12 * 3600
    feitas = sum(1 for v in _linhas(_estado("melhorias-novas.tsv")) if v[0].isdigit() and int(v[0]) >= desde)
    return max(0, TETO - feitas)


def main():
    rep = report(run)
    cands = []
    for name, f in (("lab", lambda: rule_lab(rep)), ("plano", rule_same_plan), ("patches", rule_patches_off_plan),
                    ("revisor", lambda: rule_reviewer(rep)), ("analista", rule_unclassified), ("lenta", rule_slow), ("repetido", rule_repeat)):
        try:
            cands += f()
        except Exception as ex:  # one rule never stops the others
            errors.append("regra %s: %s" % (name, str(ex)[:120]))
    # call the model before the lock: it can take up to 45 min (Fernando, 2026-11-07)
    text_pre = open(md, encoding="utf-8").read() if os.path.exists(md) else HEADER
    existing_pre = parse(text_pre)
    antigas_pre = [e for p in arquiva_melhorias.caminhos(md) if os.path.exists(p)
                   for e in parse(open(p, encoding="utf-8").read())]
    try:
        cands += model_ideas(existing_pre + antigas_pre + cands)
    except Exception as ex:
        errors.append("modelo: %s" % str(ex)[:160])
    vistas = len(cands)
    cands = repetidas_ok = repetidas(cands)
    livres = vagas()
    if livres is not None:
        cands = cands[:livres]
    if len(cands) < vistas:
        print("melhorias: %d candidata(s), %d entra(m): %d vista(s) antes, %s" % (
            vistas, len(cands), len(repetidas_ok), "sem teto" if livres is None else "%d vaga(s) nesta noite" % livres),
            file=sys.stderr)
    added = adiciona(md, cands)
    with open(_estado("melhorias-novas.tsv"), "a", encoding="utf-8") as f:
        for c in added:
            f.write("%d\tM%03d\n" % (time.time(), c["id"]))
    if added:
        arquiva_melhorias.arquiva(md); __import__("subprocess").run([sys.executable, os.path.join(HERE, "sync_melhorias.py"), md])   # a new "decidir" entry goes to MELHORIAS-DECIDIR.md
    for c in added:
        print("M%03d (%s): %s" % (c["id"], c["origem"], c["ideia"][:140]))
    if errors:
        print("melhorias: erro (%s), %d entrada(s) nova(s)" % ("; ".join(errors), len(added)))
        sys.exit(1)


if __name__ == "__main__":
    run, md, rodadas = (os.path.abspath(x) for x in sys.argv[1:4])
    offset = int(sys.argv[4]) if len(sys.argv) > 4 and sys.argv[4].isdigit() else None
    try:
        main()
    except Exception as ex:
        print("melhorias: erro: %s" % str(ex)[:200])
        sys.exit(1)

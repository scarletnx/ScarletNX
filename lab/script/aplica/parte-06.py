# parte 06 do aplica_melhoria.py (M1255): funcoes auxiliares da main, no mesmo namespace.

def _aplica_pf(e, files, diff, com_caso):
    """The diff in a file, with less context when git does not apply it (and one more try of the model with the error).
    -> the file, the diff and the git options (ctx)."""
    pf = os.path.join(tempfile.mkdtemp(prefix="snx-melhoria-"), "m.diff")
    open(pf, "w", encoding="utf-8").write(diff)
    # a diff of a model often has a context line that is not exact (2026-11-03, M032): less context, then one more try
    # of the model with the error of git
    ctx = []
    if git("apply", "--check", "--recount", pf).returncode:
        ctx = ["-C1"]
        err = git("apply", "--check", "--recount", *ctx, pf).stderr.strip()
        if err and not os.environ.get("SNX_MELHORIA_PATCH"):
            try:
                diff = diff_of(e, com_caso(files), err)
                open(pf, "w", encoding="utf-8").write(diff)
                ctx = [] if not git("apply", "--check", "--recount", pf).returncode else ["-C1"]
            except Exception:
                pass
    return pf, diff, ctx


def _aplica_roda(e, caso, touched, fora_t, ctx, pf):
    """The patch goes in, the checks and the review judge it, and a failure puts everything back. -> why, touched, cota."""
    cota = ""
    for f in fora_t:   # a copy first, which the undo puts back and a commit keeps (<file>.antes-MNNN)
        COPIAS[f] = "%s.antes-M%03d" % (f, e["id"])
        shutil.copy2(f, COPIAS[f])
        open(f, "w", encoding="utf-8").write(BODIES[f])
    if git("apply", "--check", "--recount", *ctx, pf).returncode:
        for f, body in BODIES.items():   # the blocks applied in memory: their text goes in, the checks decide
            if not os.path.isabs(f):
                open(os.path.join(HERE, f), "w", encoding="utf-8").write(body)
    else:
        git("apply", "--recount", *ctx, pf)
    why = (confere_caso(caso, e) if caso else None) or checks(touched)
    # an entry can name the self-test cases that it changes ("  - esperados: cruzado"), and only a person or a
    # Claude Code session writes that field: then the expected results of those cases, and of no other, follow the
    # change (2026-11-03: M055 made the case cruzado right, and the old expected result undid it)
    allowed = [c for c in re.split(r"[,\s]+", e.get("esperados", "")) if c]
    # M368 (2026-11-07): no more "new section" rule. A patch to testa-pipeline.sh alone changed its own judge
    if why and why.startswith("testa-pipeline") and allowed:
        subprocess.run([os.path.join(HERE, "testa-pipeline.sh"), "--atualiza"], capture_output=True, text=True,
                       timeout=900)
        moved = [x for x in git("diff", "--name-only", "--", "testes-pipeline").stdout.split() if x]
        if moved and all(any(c in x for c in allowed) for x in moved):
            why = checks(touched)
            touched += moved
        else:
            git("checkout", "--", "testes-pipeline")
            why = "testa-pipeline: mudou o esperado de casos fora de esperados: %s" % " ".join(moved)[:120]
    # 2026-12-11 (Fernando): a melhoria aplica, testa e, se o teste passa, e commitada sozinha. A revisao por modelo
    # (review) era a etapa mais lenta e a que mais descartava; so roda com SNX_MELHORIA_REVISAO=1
    if not why and os.environ.get("SNX_MELHORIA_REVISAO") == "1" and not os.environ.get("SNX_MELHORIA_RESPOSTA") and not os.environ.get("SNX_MELHORIA_PATCH"):
        why = review(e, touched)
        cota = why == "revisao: sem resposta do revisor" and sem_cota()
    if why:
        for t in touched:   # M837: a new probe has no HEAD version. Also a new case (step 4)
            if novo(t) and os.path.isfile(os.path.join(HERE, t)):
                os.remove(os.path.join(HERE, t))
        git("checkout", "--", *[t for t in touched if not t.startswith("testes-pipeline") and git("ls-files", "--", t).stdout.strip()])
        git("checkout", "--", "testes-pipeline")   # the files had no change before the patch (checked above)
        devolve_fora()
    return why, touched, cota


def _main_aplica_patch(e, files, diff, caso, com_caso):
    pf, diff, ctx = _aplica_pf(e, files, diff, com_caso)
    # the files outside logcls (plan part C, item 9) are in BODIES only, with their absolute path
    fora_t = [f for f in BODIES if os.path.isabs(f)]
    touched = [l[6:].strip() for l in diff.split("\n") if l.startswith("+++ b/")] + fora_t
    why, cota = None, ""
    if not touched or any(t not in com_caso(files) for t in touched):
        why = "o patch muda arquivos fora da entrada (%s)" % " ".join(touched)[:120]
    elif caso and caso not in touched:   # plan autonomia, step 4: the test first
        why = "o patch nao tem o caso novo (%s)" % caso
    elif caso and len(touched) < 2:
        why = "o patch so tem o caso novo, sem a mudanca"
    elif not juiz_ok(diff, QUEM[0]):   # also after the second answer for git apply, above
        why = "o juiz so muda pelo Claude (o patch veio de %s)" % QUEM[0]
    elif "testa-pipeline.sh" in touched and len(touched) > 1:   # M368: the patch cannot change the test that judges it
        why = "o patch muda o testa-pipeline.sh junto com outro arquivo (%s)" % " ".join(touched)[:120]
    elif git("apply", "--check", "--recount", *ctx, pf).returncode and not BODIES:
        why = "o patch nao aplica: %s" % git("apply", "--check", "--recount", *ctx, pf).stderr.strip()[:140]
    else:
        why, touched, cota = _aplica_roda(e, caso, touched, fora_t, ctx, pf)
    return why, touched, cota


def _main_commit(e, files, diff, touched, why, cota):
    dentro = [t for t in touched if not os.path.isabs(t)]   # git has only the files of logcls
    if dentro:
        git("add", "--", *dentro)
        c = git("commit", "-q", "-m", "melhorias: M%03d by %s, %s" % (e["id"], autor(), e["ideia"][:70]), "--", *dentro)
        if c.returncode:
            git("reset", "-q", "--", *dentro)
            git("checkout", "--", *dentro)
            devolve_fora()
            print("aplica_melhoria: M%03d: o commit falhou (%s), desfeito" % (e["id"], c.stderr.strip()[:120]))
            return
    copias = dict(COPIAS)
    COPIAS.clear()   # the change stays: the copies stay too, and the undo of an error below does not take them
    with integra():
        falha = no_main(dentro) if WORKER and dentro else None
        if falha:
            COPIAS.update(copias)   # the change did not reach the main tree: each file outside logcls gets its old text back
            devolve_fora()
            kind, why = falha
            if kind == "tentativa":
                save(e["id"], None, "%d (a ultima: %s)" % (TRIES[0] + 1, " ".join(why.split())), e["ideia"])
                print("aplica_melhoria: M%03d: desfeito, %s" % (e["id"], why))
            elif kind == "passada":
                print("aplica_melhoria: M%03d: %s, fica para outra passada" % (e["id"], why))
            else:
                print("aplica_melhoria: M%03d: o commit falhou (%s), desfeito" % (e["id"], why))
            return
        h = git("log", "-1", "--format=%h").stdout.strip() if dentro else "nenhum"   # worker mode: as the main tree has it
        docs = doc_entries(e, h)
        save(e["id"], "feita", "commit %s, %s%s" % (h, "por " + QUEM[0] if EXTERNA else "pelo pipeline", "".join(", fora do logcls: %s (a copia: %s)" % (f, c)
                                                                       for f, c in copias.items())), e["ideia"])
        commit_lista("melhorias: M%03d feita (%s)" % (e["id"], h))
    print("aplica_melhoria: M%03d feita %s, commit %s (%s)%s" % (e["id"], "por " + QUEM[0] if EXTERNA else "pelo pipeline", h, " ".join(touched),
          "".join(", doc desatualizada: M%03d" % i for i in docs)))




def _main_setup():
    global BASE
    os.makedirs(os.path.join(HERE, "testes"), exist_ok=True)
    # not in the test modes: testa-pipeline.sh runs inside an application (checks), and its cases call this file again
    if not (only_pick or os.environ.get("SNX_MELHORIA_RESPOSTA") or os.environ.get("SNX_MELHORIA_PATCH")):
        one = open(os.path.join(HERE, "testes", ".aplica-melhoria.lock"), "w")
        try:
            fcntl.flock(one, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            print("aplica_melhoria: outra aplicacao de melhoria roda agora, fica para depois")
            return None
        # Fernando, 2026-11-13: an entry that went to MELHORIAS-DECIDIR.md comes back with its recommended approach
        # (decidir.auto), so that no entry waits for a choice that a model can make. Not in the test modes
        if not (os.environ.get("SNX_MELHORIA_DIVISAO") or EXTERNA or EXTERNA_PROMPT):
            import decidir
            decidir.auto(md)   # it prints each entry on stderr
    with open(md + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        lines = open(md, encoding="utf-8").read().split("\n")
        # plan part C, item 9: a file outside logcls that is read-only stays, and the entry gets a falta: line, once
        faltas = [x for x in parse(lines) if x["estado"] == "aberta" and not x.get("falta") and so_leitura(x)]
        for x in reversed(faltas):
            k = x["at"] + 1
            while k < len(lines) and lines[k].startswith("  - "):
                k += 1
            lines.insert(k, "  - falta: %s is read-only" % ", ".join(so_leitura(x)))
        if faltas and not only_pick:
            write(lines)
            lines = open(md, encoding="utf-8").read().split("\n")
        # an open entry with only files that Fernando opens is never picked: it goes to decidir now (para_decidir)
        if (EXTERNA or EXTERNA_PROMPT) and only_id is not None and not any(x["id"] == only_id for x in parse(lines)):
            lines = de_volta_do_decidir(lines, only_id)
        travadas = [x for x in parse(lines) if x["estado"] == "aberta" and para_decidir(x, None)
                    and not ((EXTERNA or EXTERNA_PROMPT) and x["id"] == only_id)]
        if travadas and not only_pick:
            for x in travadas:
                lines[x["at"]] = re.sub(r"\*\*, aberta: ", "**, aberta: decidir (%s): " % para_decidir(x, None), lines[x["at"]], count=1)
                print("aplica_melhoria: M%03d vai para o Decidir melhorias (%s)" % (x["id"], para_decidir(x, None)))
            write(lines)
            arquiva_melhorias.arquiva(md, travado=True)
            lines = open(md, encoding="utf-8").read().split("\n")
        e, tries = pick(parse(lines))   # under the lock of the list: the pick and the claim of a worker are atomic
    if not e:
        print("aplica_melhoria: nenhuma entrada aberta para o pipeline")
        return
    return e, tries


def _main_valida(e, files):
    global BASE
    if only_pick:
        print("M%03d %s" % (e["id"], " ".join(valid_files(e.get("arquivo", ""), None) if e.get("dividir") else files)))
        return None
    if EXTERNA or EXTERNA_PROMPT:
        recusa = externa_recusa(e, files)
        if recusa:
            print("aplica_melhoria: M%03d: %s" % (e["id"], recusa))
            return None
        tries = int((re.match(r"(\d+)", e.get("externa", "0")) or ["", "0"])[1])
        TRIES[0] = tries
    if e.get("dividir"):
        parts, who = divide(e)
        with integra():
            novos = split_entry(e, parts, who)
            if novos:
                commit_lista("melhorias: M%03d dividida em %d partes" % (e["id"], len(novos)))
        print("aplica_melhoria: M%03d dividida em %s (mais de 3 arquivos, divisao de %s)" % (
            e["id"], ", ".join("M%03d" % n for n in novos) or "nada, ja nao estava aberta", who))
        return None
    if WORKER:   # the worktree of a worker starts each entry at the HEAD of the main tree
        BASE = git("rev-parse", "HEAD", d=MAIN).stdout.strip()
        git("reset", "-q", "--hard", BASE)
    # testes-pipeline too (M367): a failed try sets it back with checkout, and that took the work of a person
    if git("status", "--porcelain", "--", *files, "testes-pipeline").stdout.strip():
        print("aplica_melhoria: M%03d: %s tem mudancas sem commit, fica para depois" % (e["id"], " ".join(files)))
        return None
    caso = caso_de(e)
    com_caso = lambda fs: expande_wrappers(fs + ([caso] if caso else []))   # not in claim: one file for each entry, no other worker writes it
    if EXTERNA_PROMPT:
        os.makedirs(externa_dir(e["id"]), exist_ok=True)
    if EXTERNA:
        bp = os.path.join(externa_dir(e["id"]), "base.txt")
        if not os.path.exists(bp) or open(bp, encoding="utf-8").read() != externa_base(e, com_caso(files)):
            print("aplica_melhoria: M%03d: os arquivos mudaram, gere outro prompt" % e["id"])
            return None
    LIMPA[:] = com_caso(files)
    return files, caso, com_caso



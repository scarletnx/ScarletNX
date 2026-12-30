# parte 07 do aplica_melhoria.py (M1255): _main_tenta, no mesmo namespace.

class _Fim(Exception):
    """The try ends with no patch and nothing to save (the entry will be split)."""


def _tenta_diff(e, files, com_caso, tries, fl):
    """The diff of the model for the entry: the right files, a second try with the reason, the judge. fl[0] keeps the files."""
    global BASE
    try:
        # M124: the right files, then the model again with them. 2026-11-13 (Fernando): up to MAX_MOVES places in one
        # try, while each one is new. Before, the second MOVE ended the try: the cut to 3 files took etapas/medir.sh
        # out of the first MOVE of M967, and the second MOVE asked for it again
        vistos = [files]
        while True:
            try:
                diff = diff_of(e, com_caso(files))
                break
            except Move as mv:
                novos = valid_files(str(mv), None)   # a GATE file too since 2026-11-15: juiz_ok protects it
                if not novos or (novos == files and len(vistos) == 1):
                    raise RuntimeError("o modelo apontou outro lugar que nao existe aqui: %s" % str(mv)[:120])
                if novos in vistos:
                    raise Move("o modelo apontou de novo um lugar que ja veio: %s" % " ".join(novos))
                if len(vistos) > MAX_MOVES:
                    raise Move("o modelo apontou outro lugar %d vezes: %s" % (len(vistos), " ".join(novos)))
                if len(novos) > 3:   # the next pick splits the entry (divide), and this try does not count
                    desfaz()
                    save_files(e["id"], e["ideia"], novos)
                    print("aplica_melhoria: M%03d: o lugar certo tem %d arquivos (%s), a proxima vez divide a entrada"
                          % (e["id"], len(novos), " ".join(novos)))
                    raise _Fim()
                if git("status", "--porcelain", "--", *novos).stdout.strip():
                    raise RuntimeError("o lugar certo (%s) tem mudancas sem commit" % " ".join(novos))
                if not claim(novos):
                    raise Busy("o lugar certo (%s) esta com outro worker" % " ".join(novos))
                LIMPA.extend(novos)
                save_files(e["id"], e["ideia"], novos)
                e["arquivo"] = ", ".join(novos)
                print("aplica_melhoria: M%03d: o lugar certo e %s, e nao %s" % (e["id"], " ".join(novos), " ".join(files)), flush=True)
                fl[0] = files = novos
                vistos.append(novos)
    except ValueError as ex:   # a block that does not apply: one more try with the reason
        diff = diff_of(e, com_caso(files), str(ex))
    # plan part C, item 3 (decision D3): only a patch of Claude changes the judge, a .md file or a file outside
    # logcls. Another model's patch goes once more to the ladder, with Claude directly
    if not juiz_ok(diff, QUEM[0]):
        print("# aplica_melhoria: o juiz so muda pelo Claude, e o patch veio de %s: pergunta o Claude" % QUEM[0],
              file=sys.stderr)
        diff = diff_of(e, com_caso(files), claude=True)
        if not juiz_ok(diff, QUEM[0]):
            raise RuntimeError("o juiz so muda pelo Claude (o patch veio de %s)" % QUEM[0])
    return diff


def _tenta_trata_a(ex, e, tries, fl, com_caso):
    """Move, Need, Busy, Prompt and Externa: no patch. -> None (the entry stays or waits)."""
    if isinstance(ex, Move):
        why = str(ex)[:160] if str(ex).startswith("o modelo apontou") else "o modelo apontou outro lugar: %s" % str(ex)[:120]
        save(e["id"], None, "%d (a ultima: %s)" % (tries + 1, why), e["ideia"])
        desfaz()
        print("aplica_melhoria: M%03d: sem patch, %s" % (e["id"], why))
        return None
    elif isinstance(ex, Need):   # the entry stays open, and a new entry of high priority asks for what the model lacks
        desfaz()
        n = need_entry(e, str(ex))
        if isinstance(n, str):   # need:MX went out: MX waits for Fernando (para_decidir reads "decisao:")
            save(e["id"], None, "%d (a ultima: decisao: a need:M%03d saiu, %s)" % (tries + 1, e["id"], n), e["ideia"])
            print("aplica_melhoria: M%03d: vai para decidir, a need:M%03d saiu: %s" % (e["id"], e["id"], n))
            return None
        save(e["id"], None, "%d (a ultima: o modelo precisa de: %s%s)" % (tries + 1, str(ex)[:120],
                                                                       ", M%d aberta" % n if n else ""), e["ideia"])
        print("aplica_melhoria: M%03d: fica aberta, o pipeline precisa de: %s%s" % (e["id"], ex, " (M%d)" % n if n else ""))
        return None
    elif isinstance(ex, Busy):
        desfaz()
        print("aplica_melhoria: M%03d: %s, fica para outra passada" % (e["id"], ex))
        return None
    elif isinstance(ex, Prompt):
        desfaz()
        open(os.path.join(externa_dir(e["id"]), "base.txt"), "w", encoding="utf-8").write(externa_base(e, com_caso(fl[0])))
        print("aplica_melhoria: M%03d: prompt em %s" % (e["id"], ex))
        return None
    elif isinstance(ex, Externa):
        desfaz()
        print("aplica_melhoria: M%03d: a IA externa respondeu: %s" % (e["id"], ex))
        return None
    return None


def _tenta_trata_b(ex, e, tries):
    """Done, Skip and any other error: no patch. -> None."""
    if isinstance(ex, Done):   # M1041: an old entry whose change is already in the code, with the place as its proof
        desfaz()
        with integra():
            save(e["id"], "descartada", "pelo pipeline, o codigo ja faz o que ela pede: %s" % ex, e["ideia"])
            commit_lista("melhorias: M%03d descartada, o codigo ja faz" % e["id"])
        print("aplica_melhoria: M%03d: descartada, o codigo ja faz o que ela pede: %s" % (e["id"], ex))
        return None
    elif isinstance(ex, Skip):   # a person can open the entry again with a clearer change
        desfaz()
        if not QUEM[0].startswith("claude/"):   # Fernando, 2026-11-20: a SKIP counts only from Claude. With Claude off,
            # 79 entries in one night went out on "file not found" from free models that did not read the file. As a
            # try, it still went out after 2 decisions (M1194). So no try counts: the next pass asks again
            print("aplica_melhoria: M%03d: SKIP de %s, que nao e o Claude (%s), fica para outra passada" % (
                e["id"], QUEM[0] or "?", str(ex)[:120]))
            return None
        if e.get("decisao"):   # 2026-11-16: 16 entries with a good idea went out as vague. With the approach of
            # Fernando, a SKIP is one try, and the entry stays open with the reason for the next try
            save(e["id"], None, "%d (a ultima: SKIP com a abordagem do Fernando: %s)" % (tries + 1, str(ex)[:120]), e["ideia"])
            print("aplica_melhoria: M%03d: fica aberta, SKIP com a abordagem do Fernando: %s" % (e["id"], ex))
            return None
        with integra():
            save(e["id"], "descartada", "pelo pipeline, o modelo nao achou como mudar sem adivinhar: %s" % ex, e["ideia"])
            commit_lista("melhorias: M%03d descartada pelo modelo" % e["id"])
        print("aplica_melhoria: M%03d: descartada pelo modelo, %s" % (e["id"], ex))
        return None
    elif isinstance(ex, Exception):
        if sem_cota():   # plan part C, item 10: no answer for the Claude limit is not a try of the entry
            desfaz()
            print("aplica_melhoria: M%03d: o Claude esta sem cota (%s), fica para outra passada" % (e["id"], sem_cota()))
            return None
        fim = sem_modelo_com_cota()
        if fim:   # M1265: no provider has quota, so the try is not the fault of the entry; melhorias-todas.sh stops
            desfaz()
            print("aplica_melhoria: M%03d: parar a passada: %s" % (e["id"], fim))
            return None
        why = " ".join(str(ex).split())[:160]
        save(e["id"], None, "%d (a ultima: %s)" % (tries + 1, why), e["ideia"])
        desfaz()
        print("aplica_melhoria: M%03d: sem patch, %s" % (e["id"], why))
        return None
    return None


def _main_tenta(e, files, caso, com_caso, tries):
    fl = [files]
    try:
        diff = _tenta_diff(e, files, com_caso, tries, fl)
    except _Fim:
        return None
    except (Move, Need, Busy, Prompt, Externa) as ex:
        return _tenta_trata_a(ex, e, tries, fl, com_caso)
    except Exception as ex:
        return _tenta_trata_b(ex, e, tries)
    return diff, None

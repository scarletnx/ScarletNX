def _local_direto(model, depois_do_local):
    """True when the step has a local model of 9B or less, which runs before the online ones (the print says so)."""
    try:
        import memoria_mac
        _info = memoria_mac.modelo(model) if model else None
    except Exception:
        return False   # Ollama does not answer: the online models, as before
    if _info and _info[0] <= memoria_mac.MAX_B and not depois_do_local:
        print("# %s: 9B ou menos, roda o local direto" % model, file=sys.stderr)
        return True
    return False


def _online_uma(m, model, prompt, timeout, pasta, check):
    """One online model m. -> its text, or None when it gave no answer or an answer that check refuses."""
    text, _ = ask(prompt, [m], timeout=timeout, pasta=pasta)
    if not text:
        return None
    try:
        if check:
            check(text)
    except Exception as e:
        print("# %s: resposta sem uso (%s), pergunta o proximo" % (m, str(e)[:100]), file=sys.stderr)
        # M960 (2026-11-13): the first 40 lines of the answer, so that the parser can learn the form of each model
        print("\n".join("#   | " + l for l in text.split("\n")[:40]), file=sys.stderr)
        registra(m, time.time(), "sem-uso")
        return None
    print("# %s: respondeu %s (online gratis), e o local nao rodou" % (model, m), file=sys.stderr)
    return text


def online_primeiro(model, system, user, check=None, budget=None, per=ONLINE_PRIMEIRO_PER, skip=(), primeiro=None,
                    pasta=None, depois_do_local=False):
    """The free online models of opencode before a local model (Fernando, 2026-11-05: online first, the local model
    last). Since 2026-11-15 also before a model of 9B or less (decision D1: online, local, Sonnet, Opus). check(text) raises
    on an answer that the caller cannot use, and the next model answers. SNX_LOCAL_PRIMEIRO=1 keeps the old order.
    skip: the online models that already answered in this round. They wait, so that each generator of level 1 gets
    another model (Fernando, 2026-11-05: 3 patches of one OVH model are no 3 attempts). primeiro: the model that wrote
    the last answer. It goes first when a reviewer sends that answer back (SNX_REVISAO).
    budget: the seconds for all the online models. None (Fernando, 2026-11-20): every online model, before the local one.
    With 600 s, 2 timeouts of 300 s ended the step, and the local model ran with 107 online models not asked.
    -> (text, "provider/model"), or (None, None) and the caller asks the local model."""
    global _ONLINE_FALHOU
    if os.environ.get("SNX_LOCAL_PRIMEIRO") == "1":
        return None, None
    # Fernando, 2026-11-21: a step of 9B or less goes straight to its local model again (it was online first since
    # 2026-11-15, D1). With the OpenCode Go quota spent, 118 online models of 600 s each held one entry for 1.5 h.
    # depois_do_local: the local model of 9B or less failed, and the online models answer before Claude
    if _local_direto(model, depois_do_local):
        return None, None
    if _ONLINE_FALHOU:   # this step asked them all already (a retry without the schema, or with randomness)
        return None, None
    prompt = (system + "\n\n" + user) if system else user
    if os.environ.get("SNX_FILTRA_JOGO") == "1":
        prompt = sem_jogo(prompt)
    t0 = time.time()
    ordem =([primeiro] if primeiro in FREE else []) + [m for m in ordena(FREE) if m != primeiro and m not in skip]
    inicio = _TENTATIVAS[0]
    for m in ordem:
        if MAX_ONLINE_TENTATIVAS and _TENTATIVAS[0] - inicio >= MAX_ONLINE_TENTATIVAS:   # 0: no limit (externa.sh)
            print("# %s: %d modelos online sem resposta util, roda o local" % (model, MAX_ONLINE_TENTATIVAS),
                  file=sys.stderr)
            break
        p = LEITURA_PER if pasta else GO_PER if m.startswith("opencode-go/") else per
        left = p if budget is None else budget - (time.time() - t0)
        if left < 30:
            break
        text = _online_uma(m, model, prompt, int(min(p, left)), pasta, check)
        if not text:
            continue
        _ONLINE_FALHOU = False
        return text, m
    # Fernando, 2026-12-11: after the free models, the agy models in this order, then the local model
    for ag in _agy().CASCATA:
        if "agy/" + ag in skip:
            continue
        text, who = _agy().em_ordem(sys.modules[__name__], prompt, ag, check, timeout=180 if not pasta else 300)
        if text:
            _ONLINE_FALHOU = False
            return text, who
    print("# %s: nenhum modelo online respondeu, roda o local" % model, file=sys.stderr)
    _ONLINE_FALHOU = True
    return None, None


# One large local model at a time (plan melhorias-3workers 1.4, 2026-11-13). memoria_mac.espera() waits for free memory,
# but it is no mutual exclusion: two workers that see the memory free at the same time load two models.
# SNX_LLM_LOCAL_TRAVA: another lock file (testa-pipeline.sh, so that its fake calls do not wait for a real one)
TRAVA_LOCAL = os.environ.get("SNX_LLM_LOCAL_TRAVA") or os.path.expanduser("~/Documents/ScarletNX/lab/.llm-local.lock")


@contextlib.contextmanager
def um_local(model):
    """Holds TRAVA_LOCAL around the memory wait and the call of a local model above 9B. A model of 9B or less runs with
    no lock. A model that Ollama does not know, or an Ollama that does not answer, takes the lock."""
    import memoria_mac
    try:
        info = memoria_mac.modelo(model)
    except Exception:
        info = None
    if info and info[0] <= memoria_mac.MAX_B:
        yield
        return
    with open(TRAVA_LOCAL, "a") as f:
        fcntl.flock(f, fcntl.LOCK_EX)   # the process that dies frees it
        yield


def pede_local(body, timeout=900, url="http://localhost:11434/api/chat"):
    """One call of a local Ollama model, with its line in oc-chamadas.tsv (plan part A, items 10 and 11: the local
    calls go into the record too, and the steps call Ollama only here). -> the JSON of the answer. Raises as urlopen
    and json.load do (an HTTPError 501 too: the caller asks again without the schema)."""
    import json, urllib.request
    t0 = time.time()
    try:
        req = urllib.request.Request(url, json.dumps(body).encode(), {"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=timeout) as r:
            out = json.load(r)
    except Exception as e:
        registra(body.get("model", "?"), t0, "timeout" if isinstance(e, TimeoutError) else "erro")
        raise
    registra(body.get("model", "?"), t0, "ok" if str((out.get("message") or {}).get("content") or "").strip() else "erro")
    return out


def local_ou_claude(body, timeout=900, url="http://localhost:11434/api/chat"):
    """The large local model after online_primeiro() (it waits for memory), and Claude Code when the local model fails
    or gives an empty answer (Fernando, 2026-11-05). -> the text. Raises when Claude Code does not answer either."""
    import memoria_mac
    with um_local(body.get("model", "")):
        livre = memoria_mac.espera(body.get("model", ""), memoria_mac.MAX_JANELAS)
        if livre:
            try:
                text = pede_local(body, timeout, url)["message"]["content"]
                if str(text).strip():
                    return text
                err = "resposta vazia"
            except (OSError, ValueError, KeyError) as e:
                if getattr(e, "code", None) == 501:   # no schema on this runner: the caller asks again without it
                    raise
                err = str(e)[:100]
    if not livre:
        print("# %s: sem memoria em %d janelas, pergunta o Claude Code" % (body.get("model"), memoria_mac.MAX_JANELAS),
              file=sys.stderr)
        text, _ = ask_fora("\n\n".join(m["content"] for m in body["messages"]))
        if not text:
            raise RuntimeError("no answer from Claude Code")
        return text
    print("# %s: o modelo local falhou (%s), pergunta o Claude Code" % (body.get("model"), err), file=sys.stderr)
    prompt = "\n\n".join(m["content"] for m in body["messages"])
    text, _ = ask_fora(prompt)   # straight to Claude Code when online_primeiro() already asked the online models
    if not text:
        raise RuntimeError("no answer from the local model or Claude Code")
    return text


def _cascata_local(local, system, user, check, shape, format, num_ctx, num_predict, timeout, think, keep_alive,
                   temperature):
    """The local model of em_cascata, after the memory gate. -> its text when it passes check, else None."""
    import urllib.error, memoria_mac
    text = None
    # M1269: a prompt longer than the context of the local model is cut by Ollama, and the answer had no block
    _tokens = len(system + shape + user) // 3.5
    if _tokens > num_ctx - num_predict:
        print("# %s: o prompt tem uns %d tokens, mais que o num_ctx %d menos %d da resposta: pula o local" % (
            local, _tokens, num_ctx, num_predict), file=sys.stderr)
        return None
    with um_local(local):
        if not memoria_mac.espera(local, memoria_mac.MAX_JANELAS):
            print("# %s: sem memoria em %d janelas, pergunta o Claude" % (local, memoria_mac.MAX_JANELAS), file=sys.stderr)
            return None
        body = {"model": local, "stream": False, "think": think,
                "options": {"temperature": temperature, "num_ctx": num_ctx, "num_predict": num_predict},
                "messages": [{"role": "system", "content": system + ("" if format else shape)},
                             {"role": "user", "content": user}]}
        if format:
            body["format"] = format
        if keep_alive is not None:
            body["keep_alive"] = keep_alive

        def _pede():
            return pede_local(body, timeout)["message"]["content"]
        try:
            try:
                text = _pede()
            except urllib.error.HTTPError as e:
                if e.code != 501 or "format" not in body:
                    raise
                print("# %s: this model cannot take a JSON schema (HTTP 501): asking without it" % local,
                      file=sys.stderr)
                del body["format"]
                body["messages"][0]["content"] += shape
                text = _pede()
            check(text)
            print("# %s: respondeu o modelo local" % local, file=sys.stderr)
            return text
        except Exception as e:
            print("# %s: o modelo local falhou (%s), pergunta o Claude" % (local, str(e)[:100]), file=sys.stderr)
            if text:   # its first line: on 2026-11-23 the "no block" answers were a SKIP of the local model
                print("#   | " + text.strip().split("\n")[0][:200], file=sys.stderr)
    return None


def _cascata_local_ou_menor(local, system, user, check, shape, format, num_ctx, num_predict, timeout, think, keep_alive,
                            temperature):
    import memoria_mac
    text = _cascata_local(local, system, user, check, shape, format, num_ctx, num_predict, timeout, think, keep_alive,
                          temperature)
    if text:
        return text, local
    _menor = os.environ.get("SNX_LOCAL_MENOR", "huihui_ai/qwen3.5-abliterated:9b")
    try:
        _mi = memoria_mac.modelo(_menor) if _menor and local != _menor else None
    except Exception:
        _mi = None
    if _mi and _mi[0] <= memoria_mac.MAX_B:
        print("# %s: tentando fallback local menor (%s)" % (local, _menor), file=sys.stderr)
        text = _cascata_local(_menor, system, user, check, shape, format, num_ctx, num_predict, timeout, think,
                              keep_alive, temperature)
        if text:
            return text, _menor
    return None, None


def em_cascata(local, system, user, check, claude_user=None, tools="", cwd=None, num_ctx=32768, timeout=1800,
               skip=(), settings=None, so_claude=False, claude_check=None, dirs=(), think=False, format=None,
               num_predict=4096, keep_alive=None, temperature=0, shape=""):
    """so_claude: go to Claude directly, Sonnet first (the second try of aplica_melhoria.py, 2026-11-07: the patch of a
    model with no tools failed the review 31 times of 31). The order of the other steps for one question (Fernando,
    2026-11-06, for melhorias.py and aplica_melhoria.py, and decision D1 of 2026-11-15): the free online models of
    opencode, then the local model (after the memory gate), then Sonnet, then Opus (CLAUDE). check(text) raises on an
    answer that the caller cannot use, and the next one answers. Claude gets claude_user in place of user (with tools,
    it can read the folder). The answer of each Claude model goes through check too, and a failed check asks the next
    Claude model.
    skip: the online models that already answered (the goldfish reviewers of an issue, each one another model).
    settings: the --settings file of Claude Code (seguro.settings()).
    claude_check: the check of the answer of Claude, when it is not check (aplica_melhoria.py: a SKIP or a MOVE counts
    only from Claude, which has the tools. With check alone, a SKIP of Opus was "no answer" 3 times on 2026-11-07, and
    no log had its text).
    think, num_predict, keep_alive and temperature: the fields of the body of the local model (keep_alive None: no
    field). format: the JSON schema of the local model. On a 501 (the MLX runner has no xgrammar, so it refuses a
    schema), the local model is asked again without it, with shape in its system text.
    shape: the text that asks for the JSON (jsonfix.shape()). It goes after system for the online models and Opus,
    and for the local model when it gets no format.
    -> (text, "provider/model"), or (None, None) when no answer passes check."""
    import urllib.error, memoria_mac
    global _ONLINE_FALHOU
    _ONLINE_FALHOU = False   # each question tries the online models again. The calls come one after the other
    so_claude = so_claude and not SEM_CLAUDE   # Claude off: the online and local models answer this question too
    if SEM_CLAUDE and tools and cwd:   # M1175: the read tools go to the online models, with the check of Claude
        pasta = copia_leitura(cwd)
        try:
            # 120 s for each model (Fernando, 2026-11-20, was 300 s): since every online model goes before the local one,
            # a slow model costs a whole timeout. Of the 1325 answers of aplica_melhoria from 11-12 to 11-20, 95% came in
            # 120 s or less (p90 84 s), and its 518 timeouts each cost 300 s
            text, who = online_primeiro(local, system + shape, claude_user or user, check=claude_check or check, skip=skip,
                                        pasta=pasta)
        finally:
            shutil.rmtree(pasta, ignore_errors=True)
    else:
        text, who = (None, None) if so_claude else online_primeiro(local, system + shape, user, check=check, skip=skip)
    if text:
        return text, who
    if so_claude:
        print("# a tentativa antes falhou: pergunta o Claude direto (Sonnet, depois Opus)", file=sys.stderr)
    else:
        text, _loc_who = _cascata_local_ou_menor(local, system, user, check, shape, format, num_ctx, num_predict,
                                                 timeout, think, keep_alive, temperature)
        if text:
            return text, _loc_who
        if not tools:   # a local model of 9B or less went first: now the online models, then Claude (2026-11-21)
            text, who = online_primeiro(local, system + shape, user, check=check, skip=skip, depois_do_local=True)
            if text:
                return text, who
    return claude_em_ordem(system + shape + "\n\n" + (claude_user or user), claude_check or check, timeout=timeout,
                           tools=tools, cwd=cwd, settings=settings, dirs=dirs)


QUEM = None   # the model that gave the last answer of chat()



if __name__ == "__main__" and sys.argv[1:] == ["--self-test"]:
    # em_cascata: an online answer that fails check goes to the next one, and with no memory for the local model Opus
    # answers (with claude_user)
    def _no(t):
        if t != "good":
            raise ValueError(t)
    _ONLINE_FALHOU = False
    ask = lambda prompt, models, timeout=300, pasta=None: ("good" if models[0] == FREE[1] else "bad", models[0])
    assert em_cascata("big", "s", "u", _no) == ("good", FREE[1])
    _ONLINE_FALHOU = False
    ask = lambda prompt, models, timeout=300, pasta=None: (None, None)
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (27, 0), MAX_B=9, MAX_JANELAS=2,
                                                       espera=lambda m, j: False)
    ask_claude = lambda prompt, models, timeout=900, tools="", cwd=None, settings=None, dirs=(): (prompt, models[0])
    assert em_cascata("big", "s", "u", lambda t: None, claude_user="cu") == ("s\n\ncu", "claude/" + CLAUDE[0])
    # the check runs on the answer of each Claude model too
    assert em_cascata("big", "s", "u", _no, claude_user="cu") == (None, None)
    # claude_check replaces check for the answer of Claude only
    assert em_cascata("big", "s", "u", _no, claude_user="cu", claude_check=lambda t: None) == ("s\n\ncu", "claude/" + CLAUDE[0])
    # plan part A (D1): online, then local, then Sonnet, then Opus. A failed check of Sonnet asks Opus
    order = []
    ask = lambda prompt, models, timeout=300, pasta=None: (order.append(models[0]) or "bad", models[0])
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (4, 0), MAX_B=9, MAX_JANELAS=2,
                                                       espera=lambda m, j: True)
    ask_claude = lambda prompt, models, timeout=900, tools="", cwd=None, settings=None, dirs=(): (
        order.append(models[0]) or ("good" if models[0] == "claude-opus-5-5" else "bad"), models[0])
    import io, json, urllib.request
    _urlopen0 = urllib.request.urlopen
    urllib.request.urlopen = lambda req, timeout=None: (order.append(json.loads(req.data)["model"]) or
                                                        io.BytesIO(b'{"message": {"content": "bad"}}'))
    assert em_cascata("small:4b", "s", "u", _no) == ("good", "claude/claude-opus-5-5")
    urllib.request.urlopen = _urlopen0
    # the local model fails, then the 9B fallback (SNX_LOCAL_MENOR), then the free models, then Claude (2026-12-11: this
    # was missing the fallback, so it failed at HEAD since the fallback was added)
    # the free models come in the order of ordena() (the score), so the check is on the set of them
    assert order[:2] == ["small:4b", "huihui_ai/qwen3.5-abliterated:9b"] and order[-2:] == ["claude-sonnet-5-5", "claude-opus-5-5"], order
    assert sorted(order[2:-2]) == sorted(FREE) and len(order) == len(FREE) + 4, order[:2] + order[-3:]
    assert ["small:4b", "ok"] in [l.split("\t")[2:5:2] for l in open(CHAMADAS)]   # the local call is recorded
    order.clear()
    assert ask_fora("p") == ("bad", "claude/claude-sonnet-5-5") and order[-1] == "claude-sonnet-5-5"   # no check
    _ONLINE_FALHOU = False
    order.clear()
    assert em_cascata("small:4b", "s", "u", _no, so_claude=True) == ("good", "claude/claude-opus-5-5")
    assert order == ["claude-sonnet-5-5", "claude-opus-5-5"], order
    # skip goes to online_primeiro, and each call starts with _ONLINE_FALHOU reset
    ask = lambda prompt, models, timeout=300, pasta=None: ("good", models[0])
    _ONLINE_FALHOU = True
    assert em_cascata("big", "s", "u", _no, skip={FREE[0], FREE[1]}) == ("good", FREE[2])
    # settings goes to ask_claude, and ask_claude puts --settings PATH on the command line
    ask = lambda prompt, models, timeout=300, pasta=None: (None, None)
    got = {}
    ask_claude = lambda prompt, models, timeout=900, tools="", cwd=None, settings=None, dirs=(): (got.update(s=settings) or "good", models[0])
    assert em_cascata("big", "s", "u", _no, settings="/x.json") == ("good", "claude/" + CLAUDE[0]) and got["s"] == "/x.json"
    # the local body takes think, format, num_predict, keep_alive and temperature, and a 501 asks again without the
    # format, with shape in the system text
    import io, json, urllib.error, urllib.request
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (27, 0), MAX_B=9, MAX_JANELAS=2,
                                                       espera=lambda m, j: True)
    _bodies, _urlopen_real = [], urllib.request.urlopen

    def _open(req, timeout=None):
        _b = json.loads(req.data)
        _bodies.append(_b)
        if "format" in _b:
            raise urllib.error.HTTPError(req.full_url, 501, "no schema", {}, None)
        return io.BytesIO(json.dumps({"message": {"content": "good"}}).encode())
    urllib.request.urlopen = _open
    assert em_cascata("big", "s", "u", _no, think="low", format={"type": "object"}, num_predict=99, keep_alive=0,
                      temperature=0.4, shape=" SH") == ("good", "big")
    urllib.request.urlopen = _urlopen_real
    assert _bodies[0]["think"] == "low" and _bodies[0]["format"] == {"type": "object"} and _bodies[0]["keep_alive"] == 0
    assert _bodies[0]["options"]["num_predict"] == 99 and _bodies[0]["options"]["temperature"] == 0.4
    assert _bodies[0]["messages"][0]["content"] == "s", _bodies[0]
    assert "format" not in _bodies[1] and _bodies[1]["messages"][0]["content"] == "s SH", _bodies[1]
    seen = []
    _run = lambda cmd, timeout, input=None, cwd=None: (seen.append(cmd) or subprocess.CompletedProcess(cmd, 0, "ok", ""))
    ask_claude = globals()["_ask_claude_real"]
    assert ask_claude("p", ["m"], settings="/s.json") == ("ok", "m") and seen[-1][-4:-2] == ["--settings", "/s.json"]
    assert ask_claude("p", ["m"]) == ("ok", "m") and "--settings" not in seen[-1]
    # a write tool in a live tree raises before a call (plan part A, item 8). The read tools and a scratch tree are OK
    _n = len(seen)
    for _t, _cwd in (("Edit", LIVE[0]), ("Read,Write", os.path.join(LIVE[1], "testes"))):
        try:
            ask_claude("p", ["m"], tools=_t, cwd=_cwd)
            raise AssertionError("no refusal of %s in %s" % (_t, _cwd))
        except ValueError:
            pass
    assert len(seen) == _n
    assert ask_claude("p", ["m"], tools="Read,Grep,Glob", cwd=LIVE[0]) == ("ok", "m")
    assert ask_claude("p", ["m"], tools="Edit", cwd=_tmp) == ("ok", "m")
    assert open(CHAMADAS).read().split("\n")[-2].split("\t")[2:5:2] == ["claude/m", "ok"], open(CHAMADAS).read()
    # plan part C, item 10: at SNX_CLAUDE_MAX claude/ calls since SNX_NOITE_INICIO, no call and CLAUDE_SEM_COTA. An old
    # line and a line of another model do not count, and with no SNX_NOITE_INICIO there is no limit
    assert claude_na_noite() == 0
    os.environ["SNX_NOITE_INICIO"] = str(int(time.time()) - 3600)
    _k = claude_na_noite()
    with open(CHAMADAS, "a") as f:
        f.write("2000-01-01\t00:00:00\tclaude/m\t1\tok\tx\n" + "%s\tgroq/x\t1\tok\tx\n" % time.strftime("%Y-%m-%d\t%H:%M:%S"))
    os.environ["SNX_CLAUDE_MAX"] = str(_k)
    _n = len(seen)
    assert _k > 0 and claude_na_noite() == _k and ask_claude("p", ["m"]) == (None, None) and len(seen) == _n
    assert CLAUDE_SEM_COTA.startswith("SNX_CLAUDE_MAX: %d" % _k), CLAUDE_SEM_COTA
    os.environ["SNX_CLAUDE_MAX"] = str(_k + 1)
    CLAUDE_SEM_COTA = ""
    assert ask_claude("p", ["m"]) == ("ok", "m") and not CLAUDE_SEM_COTA
    del os.environ["SNX_NOITE_INICIO"], os.environ["SNX_CLAUDE_MAX"]
    # a quota message of Claude Code itself: no answer, and CLAUDE_SEM_COTA
    _run = lambda cmd, timeout, input=None, cwd=None: subprocess.CompletedProcess(cmd, 1, "", "Claude AI usage limit reached|1763200000")
    assert ask_claude("p", ["m"]) == (None, None) and CLAUDE_SEM_COTA.startswith("o limite do Claude Code"), CLAUDE_SEM_COTA
    CLAUDE_SEM_COTA = ""
    _run = lambda cmd, timeout, input=None, cwd=None: (seen.append(cmd) or subprocess.CompletedProcess(cmd, 0, "ok", ""))
    # the error texts of the providers in opencode.db, 2026-10-28 to 2026-11-06
    for err in ["Free usage limit reached. Connect a provider or subscribe to OpenCode Go",
                "Rate limit exceeded: free-models-per-day. Add 10 credits to unlock 1000 free model requests per day",
                "Daily check-in required to use free models. Please visit https://apinex.bond/overview to check in.",
                "You've used today's Free usage. It resets in 46m.",
                "Insufficient credits. Your balance is $0.00.",
                "Insufficient balance or no resource package. Please recharge.",
                "The API key used for this request only spends Quest Pollen, and there isn't enough left. Please "
                "[complete a quest](<https://enter.pollinations.ai/quests>), then try again."]:
        assert cota_do_dia(err), err
        assert cota_na_resposta(err), err
    # 2026-11-19: Kafox in Portuguese, from its docs (the daily free quota and the balance)
    for err in ["Cota gratuita do dia esgotada. Ela renova à meia-noite UTC.",
                "Saldo insuficiente. Recarregue em Créditos."]:
        assert cota_do_dia(err), err
    # real answers that name a quota (2026-11-10, the approaches of M546)
    for txt in ['{"opcoes": ["Instale o plugin opencode-quota e integre ao oc.py para ler a cota antes de chamar.", '
                '"Mantenha o cota-esgotada.tsv manual: custo zero, mas a quota daily de hoje fica sem alerta."]}',
                "Use the credit balance of the provider today."]:
        assert not cota_na_resposta(txt), txt
    for err in ["Request too large for model `openai/gpt-oss-120b` on tokens per minute (TPM): Limit 8000, Requested "
                "10794. Need more tokens? Upgrade at https://console.groq.com/settings/billing",
                "Provider returned error", "google/gemma-4-31b-it:free is temporarily rate-limited upstream",
                "Rate limit exceeded", "429 Too Many Requests",
                "Model @cf/zai-org/glm-5.3 is not available on the Workers Free plan. Upgrade",
                "maximum context length is 65536 tokens, the request has 90000 tokens (quota)",
                # 2026-11-19, real texts of that day
                "This provider ran out of credit on their side. That is on us, not you: retry and the request goes "
                "to another provider.",
                "Todos os modelos grátis estão no limite agora. Tente de novo em 45s ou use um modelo pago.",
                "O modelo grátis está temporariamente indisponível por limite do provedor. Tente novamente em 30 "
                "segundos.",
                "Limite de requisições por minuto da chave ou cota gratuita do dia esgotada.",
                "Free models are busy right now. Paid models are not affected."]:
        assert not cota_do_dia(err), err
    # remoto: claude and every provider of FREE, and no local Ollama model
    assert remoto("claude/claude-opus-5-5") and remoto("groq/openai/gpt-oss-120b") and remoto("vireonix/auto")
    assert not remoto("qwen3.8:27b") and not remoto("huihui_ai/qwen3.5-abliterated:4B") and not remoto("hf.co/x/y:Q4")
    # --ask-claude: the prompt on stdin, the answer on stdout, the read tools and --settings, Sonnet first. A write tool
    # stops before a call
    _bin = os.path.join(_tmp, "bin")
    os.makedirs(_bin)
    with open(os.path.join(_bin, "claude"), "w") as f:
        f.write('#!/bin/sh\ncat > /dev/null; echo "$@" >> %s/args; echo resposta\n' % _tmp)
    os.chmod(os.path.join(_bin, "claude"), 0o755)
    _env = dict(os.environ, PATH=_bin + os.pathsep + os.environ["PATH"], SNX_OC_CHAMADAS=os.path.join(_tmp, "ch2.tsv"),
                SNX_CLAUDE="1")
    _r = subprocess.run([sys.executable, "-I", __file__, "--ask-claude", "--tools", "Read,Grep,Glob", "--cwd", _tmp],
                        input="p", capture_output=True, text=True, env=_env)
    _args = open(os.path.join(_tmp, "args")).read()
    assert _r.returncode == 0 and _r.stdout == "resposta\n", _r
    assert "--tools Read,Grep,Glob" in _args and "--settings" in _args and _args.split()[-1] == CLAUDE[0], _args
    _r = subprocess.run([sys.executable, "-I", __file__, "--ask-claude", "--tools", "Read,Edit"], input="p",
                        capture_output=True, text=True, env=_env)
    assert _r.returncode == 1 and open(os.path.join(_tmp, "args")).read() == _args, _r
    # pede_local_com_memoria: no call without the memory, and the call with it (a temporary lock file, not the real one)
    TRAVA_LOCAL = os.path.join(tempfile.mkdtemp(), "trava.lock")
    _pede_real = pede_local
    pede_local = lambda body, timeout=900, url=None: {"message": {"content": "pedido"}}
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (27, 0), MAX_B=9, MAX_JANELAS=2,
                                                       espera=lambda m, j: False)
    try:
        pede_local_com_memoria({"model": "big", "messages": []})
        raise AssertionError("no RuntimeError without memory")
    except RuntimeError:
        pass
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (27, 0), MAX_B=9, MAX_JANELAS=2,
                                                       espera=lambda m, j: True)
    assert pede_local_com_memoria({"model": "big", "messages": []})["message"]["content"] == "pedido"
    pede_local = _pede_real
    print("self-test OK")

# oc.py --ask-claude [--tools T] [--cwd TREE] (plan part A, item 9): the prompt on stdin, the answer of Sonnet, then Opus
# (CLAUDE) on stdout, with the secret places closed (seguro.settings()). For the shell scripts that called claude -p
# (rebase_alvo of base_main.sh). Never a write tool: the script writes the file. Exit 1 with no answer
if __name__ == "__main__" and sys.argv[1:2] == ["--ask-claude"]:
    _a = dict(zip(sys.argv[2::2], sys.argv[3::2]))
    _tools = _a.get("--tools", "")
    if EDIT_TOOLS & set(_tools.split(",")):
        sys.exit("oc.py --ask-claude: no write tool (%s)" % _tools)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import seguro
    _text, _ = ask_claude(sys.stdin.read(), CLAUDE, tools=_tools, cwd=_a.get("--cwd"), settings=seguro.settings())
    if not _text:
        sys.exit(1)
    print(_text)

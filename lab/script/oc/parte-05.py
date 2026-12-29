def chat(model, system, user, timeout=900):
    """The answer of a model with a prefix (claude/ or a provider of FREE, remoto()) to a system and a user text, for the
    analyst, the planner and the investigator (Fernando, 2026-10-30: each step offers every model). Their prompts have
    game log lines and disassembly: Claude Code (the tool of this project's own sessions) gets them, and an opencode
    model gets the text of sem_jogo(). Raises when the model gives no answer."""
    global QUEM
    QUEM = None
    if model.startswith("claude/") and SEM_CLAUDE:
        # Claude off: the cascade answers, and QUEM names the model that did (2026-11-19: the plan said
        # "claude/claude-sonnet-5-5" all night, and no Claude call ran)
        text, QUEM = em_cascata("qwen3.8:27b", system, user, tem_texto, timeout=timeout)
    elif model.startswith("claude/"):
        # the named Claude model first, then the other one (plan part A, item 2), as gen_patch.py and write_test.py do
        _c = model[len("claude/"):]
        text, QUEM = ask_claude(system + "\n\n" + user, [_c] + [m for m in CLAUDE if m != _c], timeout=timeout)
    elif remoto(model):
        text, QUEM = ask(sem_jogo(system + "\n\n" + user) if os.environ.get("SNX_FILTRA_JOGO") == "1" else system + "\n\n" + user, [model], timeout=timeout)
    else:
        raise ValueError("oc.chat: no route for %s" % model)
    if not text:
        raise RuntimeError("no answer from %s" % model)
    return text


_ask_claude_real = ask_claude

if __name__ == "__main__" and sys.argv[1:] == ["--self-test"]:
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    assert orcamento_gerador() == ORCAMENTO_GERADOR
    _n0 = len(FREE)
    _carrega_opencode_models(["ollama/qwen3:8b", "a-dahl/deepseek-ai/DeepSeek-V4-Flash-0731", FREE[0]])
    assert len(FREE) == _n0 + 1 and "a-dahl" in REMOTOS and "ollama/qwen3:8b" not in FREE
    FREE.pop()
    REMOTOS.discard("a-dahl")
    os.environ["SNX_GERADOR_LIMITE"] = "450"
    assert orcamento_gerador() == 450
    del os.environ["SNX_GERADOR_LIMITE"]
    SEM_CLAUDE = False   # the self-test checks the Claude paths too (Claude is off by default, 2026-11-17)
    _p = "plan\n[   4.42] svc ok\n  e2b6164:  ldrb w9, [x0]\nend"
    assert texto_para("coarena/kimi-k3", _p) == "plan\nend" and texto_para("groq/x", _p) == _p
    # online_primeiro with skip and primeiro, with no network: ask() answers for each model, and the model is above 9B
    import types
    _tmp = tempfile.mkdtemp(prefix="oc-teste-")
    os.environ.pop("SNX_ETAPA", None)   # the step column below is the name of this script
    CHAMADAS, ESGOTADOS = os.path.join(_tmp, "ch.tsv"), os.path.join(_tmp, "esg.tsv")
    # disjuntor-provedor para erros consecutivos hoje
    _ch_bkp, _esg_bkp = CHAMADAS, ESGOTADOS
    CHAMADAS, ESGOTADOS = os.path.join(_tmp, "ch_err.tsv"), os.path.join(_tmp, "esg_err.tsv")
    _r_err = types.SimpleNamespace(returncode=1, stdout="", stderr="generic failure")
    for _i in range(ERROS_PROVEDOR_DIA):
        _ask_erro("provx/m%d" % _i, time.time(), _r_err, "sem-tools")
    assert erros_consecutivos_provedor_hoje("provx") == ERROS_PROVEDOR_DIA and _pulado("provx/m99")
    CHAMADAS, ESGOTADOS = _ch_bkp, _esg_bkp
    # ordena: 5 calls with 0 used go last, 4 calls with 0 used (under minimo) and old calls keep their place
    hoje, velho = time.strftime("%Y-%m-%d"), "2000-01-01"
    with open(CHAMADAS, "w") as f:
        f.write("".join("%s\t10:00:00\ta/1\t3\terro\n" % hoje for _ in range(5)))
        f.write("".join("%s\t10:00:00\tb/2\t3\ttimeout\n" % hoje for _ in range(4)))
        f.write("".join("%s\t10:00:00\tc/3\t3\terro\n" % velho for _ in range(9)))
        f.write("".join("%s\t10:00:00\td/4\t3\tok\n%s\t10:00:00\td/4\t3\tsem-uso\n" % (hoje, hoje) for _ in range(5)))
        f.write("".join("%s\t10:00:00\te/5\t3\tok\n" % hoje for _ in range(5)))
    # a/1 0.14, b/2 and c/3 under minimo (PRIOR), d/4 0.14 (each ok has a sem-uso), e/5 0.86, apinex/x PRIOR_APINEX
    with open(CHAMADAS, "a") as f:
        f.write("".join("%s\t10:00:00\te/5\t3\tcota\n" % hoje for _ in range(9)))   # cota is no call
    _o = ordena(["a/1", "b/2", "c/3", "d/4", "e/5", "apinex/x"])
    assert _o == ["apinex/x", "e/5", "b/2", "c/3", "a/1", "d/4"], _o
    # the same file with the sixth column (the step, 2026-11-15) gives the same order
    _l5 = open(CHAMADAS).read().splitlines()
    with open(CHAMADAS, "w") as f:
        f.write("".join(l + "\tplan\n" for l in _l5))
    assert ordena(["a/1", "b/2", "c/3", "d/4", "e/5", "apinex/x"]) == _o
    with open(CHAMADAS, "w") as f:
        f.write("".join(l + ("\tplan\n" if i % 2 else "\n") for i, l in enumerate(_l5)))
    assert ordena(["a/1", "b/2", "c/3", "d/4", "e/5", "apinex/x"]) == _o
    # a model for each step (2026-11-19): x/1 answers in the step "plan" and fails in "aplica". y/2 answers in both
    _l6 = open(CHAMADAS).read()
    with open(CHAMADAS, "w") as f:
        f.write("".join("%s\t10:00:00\tx/1\t3\tok\tplan\n" % hoje for _ in range(20)))
        f.write("".join("%s\t10:00:00\tx/1\t300\ttimeout\taplica\n" % hoje for _ in range(6)))
        f.write("".join("%s\t10:00:00\ty/2\t3\tok\t%s\n" % (hoje, p) for _ in range(6) for p in ("plan", "aplica")))
    assert ordena(["x/1", "y/2"], passo="aplica") == ["y/2", "x/1"]
    assert ordena(["e/5", "opencode-go/b", "apinex/x", "opencode-go/a"])[:2] == ["opencode-go/b", "opencode-go/a"]
    assert ordena(["x/1", "y/2"], passo="plan") == ["x/1", "y/2"]
    assert ordena(["x/1", "y/2"], passo="outro") == ["y/2", "x/1"]   # all steps: x/1 21/28, y/2 13/14
    os.environ["SNX_ORDEM_GLOBAL"] = "1"
    assert ordena(["x/1", "y/2"]) == ["y/2", "x/1"]
    del os.environ["SNX_ORDEM_GLOBAL"]
    with open(CHAMADAS, "w") as f:
        f.write(_l6)
    # the provider term (2026-12-11): bom/a and mal/c have the same model rate (6/7). bom/a's provider is bom (11/12), and
    # mal/c's is mal (6/12, its other model fails). So bom/a goes first, against the input order
    with open(CHAMADAS, "w") as f:
        f.write("".join("%s\t10:00:00\tbom/a\t3\tok\n" % hoje for _ in range(5)))
        f.write("".join("%s\t10:00:00\tbom/b\t3\tok\n" % hoje for _ in range(5)))
        f.write("".join("%s\t10:00:00\tmal/c\t3\tok\n" % hoje for _ in range(5)))
        f.write("".join("%s\t10:00:00\tmal/d\t300\ttimeout\n" % hoje for _ in range(5)))
    assert ordena(["mal/c", "bom/a"], passo="outro") == ["bom/a", "mal/c"], ordena(["mal/c", "bom/a"], passo="outro")
    with open(CHAMADAS, "w") as f:
        f.write(_l6)
    # the apinex mark lasts 1 h, the mark of another provider the whole day, and an old line of 2 fields still reads
    with open(ESGOTADOS, "w") as f:
        f.write("%s\tapinex\t%d\n%s\tgroq\t%d\n%s\tkilo-free\n" % (hoje, time.time() - 7200, hoje, time.time() - 7200, hoje))
    assert _esgotados() == {"groq", "kilo-free"}, _esgotados()
    # the circuit breaker (2026-11-21): the third timeout of today marks only that model, until tomorrow
    _ch0, _esg0 = open(CHAMADAS).read(), open(ESGOTADOS).read()
    with open(CHAMADAS, "a") as f:
        f.write("".join("%s\t10:00:00\tlento/m\t600\ttimeout\tplan\n" % hoje for _ in range(2)))
        f.write("%s\t10:00:00\tlento/m\t600\ttimeout\tplan\n" % velho)
    assert timeouts_hoje("lento/m") == 2 and not _pulado("lento/m")
    _run0 = _run

    def _run(cmd, timeout, input=None, cwd=None, env=None):
        raise subprocess.TimeoutExpired(cmd, timeout)
    assert ask("p", ["lento/m"], timeout=1) == (None, None)
    assert timeouts_hoje("lento/m") == 3 and _pulado("lento/m") and not _pulado("lento/outro")
    _run = _run0
    open(CHAMADAS, "w").write(_ch0)
    open(ESGOTADOS, "w").write(_esg0)
    assert cota_do_dia("Error: 预扣费额度失败, 用户剩余额度: ¥0.000042")
    with open(ESGOTADOS, "a") as f:
        f.write("%s\tapinex\t%d\n" % (hoje, time.time() - 60))
    assert "apinex" in _esgotados()
    # sharellm: a mark of 4 h ago, of yesterday, still counts. One of 6 h ago does not
    with open(ESGOTADOS, "w") as f:
        f.write("2000-01-01\tsharellm\t%d\n" % (time.time() - 4 * 3600))
    assert _esgotados() == {"sharellm"}, _esgotados()
    with open(ESGOTADOS, "w") as f:
        f.write("%s\tsharellm\t%d\n" % (hoje, time.time() - 6 * 3600))
    assert _esgotados() == set(), _esgotados()
    # apinex: a spent balance pauses 24 h (2026-12-05), a check-in answer 1 h. A line with an end of the past is out
    _t = 1794312000   # 2026-11-10 12:00 UTC
    assert _fim_da_marca("apinex", "Error: Insufficient balance. Top up", _t) == _t + 86400
    assert _fim_da_marca("apinex", "Daily check-in required to use free models", _t) == _t + 3600
    assert _fim_da_marca("sharellm", "x", _t) == _t + 5 * 3600 and _fim_da_marca("groq", "x", _t) is None
    _esgota("apinex/free/kimi-k3", "Error: Insufficient balance.")
    assert "apinex" in _esgotados()
    with open(ESGOTADOS, "w") as f:
        f.write("2000-01-01\tapinex\t1\t%d\n%s\tbeatapi\t1\t%d\n" % (time.time() + 60, hoje, time.time() - 60))
    assert _esgotados() == {"apinex"}, _esgotados()
    os.remove(ESGOTADOS)
    os.remove(CHAMADAS)
    # ask: the agent sem-tools always, a gone model skips only itself, a missing agent stops at once
    _calls = []
    def _fake(out, err, rc=1):
        return lambda cmd, timeout, input=None, cwd=None, env=None: (_calls.append(cmd) or subprocess.CompletedProcess(cmd, rc, out, err))
    _run_real = _run
    _envs = []
    _run = lambda cmd, timeout, input=None, cwd=None, env=None: (_calls.append(cmd) or _envs.append(env) or
        subprocess.CompletedProcess(cmd, 1, "", "Error: Model unavailable: groq/x" if cmd[-2] == "groq/x" else
                                    "Provider returned error"))
    assert ask("p", ["groq/x", "groq/y"]) == (None, None) and _calls[0][2:5] == ["--standalone", "--agent", "sem-tools"]
    # the config of the run: the folder of links, with no AGENTS.md, and no ~/.claude/CLAUDE.md
    assert _envs[0]["XDG_CONFIG_HOME"] == OC_CONFIG and _envs[0]["OPENCODE_DISABLE_CLAUDE_CODE"] == "1"
    assert not os.path.exists(os.path.join(OC_CONFIG, "opencode", "AGENTS.md"))
    assert os.path.exists(os.path.join(OC_CONFIG, "opencode", "opencode.json"))
    assert _pulado("groq/x") and not _pulado("groq/y") and len(_calls) == 2
    _calls.clear()
    _run = _fake("", "Error: Agent not found: \"sem-tools\"")
    assert ask("p", ["m/1", "m/2"]) == (None, None) and len(_calls) == 1
    _run = _fake("resposta", "", 0)
    assert ask("p", ["m/3"]) == ("resposta", "m/3")
    assert [l.split("\t")[4].strip() for l in open(CHAMADAS)] == ["sumido", "erro", "erro", "ok"]
    assert {l.rstrip("\n").split("\t")[5] for l in open(CHAMADAS)} == {"oc"}   # the step: the script, with no SNX_ETAPA
    _calls.clear()
    _run = _fake("", "see kafox.dev/dashboard#credits Error: voce ja usou os 1000000 tokens gratis do deepseek-freemium (uso unico por conta)", 1)
    assert ask("p", ["kafox/a"]) == (None, None) and _pulado("kafox/a") and not _pulado("kafox/b")   # one model only
    _calls.clear()
    _run = _fake("", "x", 1)
    assert ask("a\0DIFF\0b", ["m/9"]) == (None, None) and "\0" not in _calls[0][-1] and "aDIFFb" in _calls[0][-1]   # M1263
    _run = _run_real
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (27, 0), MAX_B=9)
    asked = []
    ask = lambda prompt, models, timeout=300, pasta=None: (asked.append(models[0]) or "ok", models[0])
    assert online_primeiro("big", "", "u") == ("ok", FREE[0])
    assert online_primeiro("big", "", "u", skip={FREE[0]}) == ("ok", FREE[1])
    assert online_primeiro("big", "", "u", skip={FREE[0]}, primeiro=FREE[0]) == ("ok", FREE[0])
    assert online_primeiro("big", "", "u", skip=set(FREE)) == (None, None) and _ONLINE_FALHOU
    # 2026-11-23: at most MAX_ONLINE_TENTATIVAS real calls when > 0, and a quota costs no try. GO_PER with no read tools,
    # LEITURA_PER with them
    def _ask_t(prompt, models, timeout=300, pasta=None):
        asked.append((models[0], timeout))
        registra(models[0], time.time(), "cota" if len(asked) <= 2 else "timeout")
        return None, None
    _max, MAX_ONLINE_TENTATIVAS = MAX_ONLINE_TENTATIVAS, 4
    ask, asked[:], _ONLINE_FALHOU = _ask_t, [], False
    assert online_primeiro("big", "", "u") == (None, None) and len(asked) == 2 + MAX_ONLINE_TENTATIVAS, asked
    assert asked[0] == (FREE[0], GO_PER) and FREE[0].startswith("opencode-go/") and GO_PER == 180, asked[0]
    asked[:], _ONLINE_FALHOU = [], False
    assert online_primeiro("big", "", "u", pasta="/x") == (None, None) and asked[0][1] == LEITURA_PER, asked[0]
    # MAX_ONLINE_TENTATIVAS 0 (padrao desde 2026-12-08): every online model is asked
    MAX_ONLINE_TENTATIVAS, asked[:], _ONLINE_FALHOU = 0, [], False
    assert online_primeiro("big", "", "u") == (None, None) and len(asked) == len(FREE), (len(asked), len(FREE))
    MAX_ONLINE_TENTATIVAS = _max
    # a model of 9B or less asks no online model (2026-11-21)
    _ONLINE_FALHOU, asked[:] = False, []
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (4, 0), MAX_B=9)
    assert online_primeiro("small", "", "u") == (None, None) and asked == [] and not _ONLINE_FALHOU
    sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (27, 0), MAX_B=9)

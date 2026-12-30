def _ask_prompt(prompt, pasta, arquivos):
    """The prompt with the rule of the tools in front (M1263: a NUL made the argv of opencode raise)."""
    regra = ("You can read and search the files of this folder with your tools (read, grep, glob, list). You cannot "
             "write. Read the callers and the helpers before you answer." if pasta else
             "Do not use any tool. Answer from the attached file and the text below only." if arquivos else
             "Do not use any tool. Answer from the text below only.")
    # M1263: a NUL in the prompt (a marker, or a file with a NUL in a diff) made the argv of opencode raise "embedded null
    # byte", and the patch was lost
    return (regra + "\n\n" + prompt).replace("@", "＠").replace("\0", "")


def _groq_passa_do_limite(model, prompt):
    """For groq models, True when the estimated token count exceeds the per-minute limit."""
    if not model.startswith("groq/"):
        return False
    est = len(prompt) / 3.5   # approximate characters per token
    if model.startswith("groq/qwen/") or model.endswith("qwen3.8-27b"):
        limit = 7000
    elif model.startswith("groq/openai/") and model.endswith("gpt-oss-120b"):
        limit = 8000
    else:
        limit = 8000  # fallback default
    if est > limit:
        print(f"# {model}: request exceeds token limit per minute ({est:.1f} > {limit}), skipping", file=sys.stderr)
        return True
    return False


def _ask_timeout(model, t0, timeout, pasta):
    print("# %s: no answer in %d s" % (model, timeout), file=sys.stderr)
    # 2026-11-23: a call with the read tools (pasta) can take minutes. Its timeouts put 22 models that answer a
    # short question in 2 to 19 s out of every step until the next day. They do not count for the breaker
    registra(model, t0, "timeout-leitura" if pasta else "timeout")
    if not pasta:
        prov = model.split("/", 1)[0] if "/" in model else None
        if prov and len(timeouts_provedor_hoje(prov)) >= 2:
            _esgota(prov, "2 modelos com timeout hoje", so_modelo=False, motivo="disjuntor-provedor")
        elif timeouts_hoje(model) >= TIMEOUTS_DIA:
            _esgota(model, "%d timeouts hoje" % timeouts_hoje(model), so_modelo=True, motivo="disjuntor")
    elif timeouts_hoje(model, "timeout-leitura") >= 2:
        _esgota(model, "2 timeouts de leitura hoje", so_modelo=True, motivo="disjuntor")


def _ask_erro(model, t0, r, agente):
    """An rc != 0 or an empty answer. -> True when there is no agent (the caller stops), False to go to the next model."""
    err = re.sub(r"\x1b\[[0-9;]*m", "", r.stderr + r.stdout).strip()
    print("# %s: rc %d, %s" % (model, r.returncode, err[-200:].replace("\n", " ")), file=sys.stderr)
    if "Agent not found" in err:
        # never fall back to the default agent: it has the read tool. The caller asks the local model or Opus
        print("# oc.py: o opencode nao tem o agente %r. Crie em ~/.config/opencode/opencode.json "
              "(permission \"*\": deny) e rode `opencode reload`" % agente, file=sys.stderr)
        registra(model, t0, "erro")
        return True
    res = "erro"
    if SUMIDO.search(err):
        _esgota(model, err.replace("\n", " "), so_modelo=True)
        res = "sumido"
    elif cota_do_dia(err):
        # a quota of one model only (kafox: "uso unico por conta", llmtr: "does not reset during this offer"):
        # on 2026-11-23 one model of kafox marked the provider, and its 5 other models answered
        _esgota(model, err.replace("\n", " "), so_modelo=bool(SO_DO_MODELO.search(err)))
        res = "cota"
    registra(model, t0, res)
    if res == "erro" and "/" in model:
        prov = model.split("/", 1)[0]
        if erros_consecutivos_provedor_hoje(prov) >= ERROS_PROVEDOR_DIA:
            _esgota(prov, "%d erros seguidos hoje" % ERROS_PROVEDOR_DIA, so_modelo=False, motivo="disjuntor-provedor")
    return False


def ask(prompt, models=None, timeout=300, pasta=None, arquivos=()):
    """pasta: a copy of a tree (copia_leitura) that the model reads with the agent so-leitura (M1175). Without it, the
    agent sem-tools in an empty folder. arquivos: files that go with the message (opencode run -f), for example the PNG
    of the image judge (referencia.py, 2026-11-19). The model reads them with no tool."""
    models = models or (os.environ["SNX_OC_MODEL"].split(",") if os.environ.get("SNX_OC_MODEL") else ordena(FREE))
    prompt = _ask_prompt(prompt, pasta, arquivos)
    work = pasta or tempfile.mkdtemp(prefix="snx-oc-")
    agente = "so-leitura" if pasta else os.environ.get("SNX_OC_AGENT", "sem-tools")
    for pos, model in enumerate(models, 1):
        if _pulado(model):
            continue
        t0 = time.time()
        if _groq_passa_do_limite(model, prompt):
            registra(model, t0, "cota")
            continue
        oc_andamento.inicio(etapa(), model, pos, len(models), timeout)   # M1272: the screen shows the model that waits
        try:
            r = _run(["opencode", "run", "--standalone", "--agent", agente, "-m", model] +
                     [a for f in arquivos for a in ("-f", os.path.abspath(f))] + [texto_para(model, prompt)], cwd=work,
                     timeout=timeout, env=oc_env())
        except subprocess.TimeoutExpired:
            _ask_timeout(model, t0, timeout, pasta)
            continue
        text = re.sub(r"\x1b\[[0-9;]*m", "", r.stdout).strip()
        if r.returncode or not text:
            if _ask_erro(model, t0, r, agente):
                return None, None
            continue
        # a provider can give its quota message as the answer, with rc 0: on 2026-11-07 pollinations answered "The API key
        # ... only spends Quest Pollen, and there isn't enough left", and a generator counted it as "no patch"
        if cota_na_resposta(text):
            _esgota(model, text.replace("\n", " "))
            registra(model, t0, "cota")
            continue
        registra(model, t0, "ok")
        return text.replace("＠", "@"), model
    return None, None


# Level 3 of the generator ladder (Fernando, 2026-10-30): Claude Code itself, in print mode, after Wally had too many
# locks (the LiteLLM key in 1Password). It runs with no tools, no MCP and no slash commands, in an empty folder, and
# the prompt goes through stdin. The same prompt rules apply as for opencode: game log lines and disassembly can go,
# a game file never (Fernando, 2026-11-05).
# --bare is not usable: it skips the OAuth login ("Not logged in").
# Sonnet first, then Opus (the automatic-session plan, decision D1 of 2026-11-15: the cheaper model first)
CLAUDE = ["claude-sonnet-5-5", "claude-opus-5-5"]
# Claude off (Fernando, 2026-11-17): only the opencode models and the local models answer. ask_claude() answers
# nothing, and the steps that started with Claude (the feature design and its reviewers) go to em_cascata().
# SNX_CLAUDE=1 turns Claude on again. Since 2026-11-21 the entry scripts unset it: only a session sets it, when
# Fernando asks for it in the chat
SEM_CLAUDE = os.environ.get("SNX_CLAUDE") != "1"
assert not SEM_CLAUDE or (nenhum_com_cota(set(REMOTOS)) and not nenhum_com_cota(REMOTOS - {"groq"}) and not nenhum_com_cota(set()))   # M1265


def tem_texto(text):
    """The check of a step that only needs some text: raises on an empty answer."""
    if not str(text or "").strip():
        raise ValueError("resposta vazia")
# the trees that a pipeline pass runs from: a model must never edit them (plan part A, item 8). Edit is for a scratch
# worktree, and each target has its own night worktree (lib/noite-wt.sh)
LIVE = [os.path.expanduser("~/Documents/ScarletNX/lab/script")] + [os.path.expanduser("~/Documents/ScarletNX/lab/script-noite-" + a) for a in ("macos", "iphone", "simulador")]
EDIT_TOOLS = {"Edit", "Write", "MultiEdit", "NotebookEdit"}


def _vivo(path):
    """True when path is a live tree of LIVE or a folder in one."""
    p = os.path.realpath(path)
    return any(p == os.path.realpath(t) or p.startswith(os.path.realpath(t) + os.sep) for t in LIVE)


# plan part C, item 10: at most SNX_CLAUDE_MAX (default 300) calls of Claude in a night, the claude/ lines of
# oc-chamadas.tsv since SNX_NOITE_INICIO (a Unix time, noite.sh). At the limit, ask_claude answers nothing, and the night
# goes on with the online and local models. CLAUDE_SEM_COTA: the reason of the last refusal, or "" (aplica_melhoria.py:
# then the try of the entry does not count). A quota message of Claude Code itself sets it too
CLAUDE_SEM_COTA = ""
COTA_CLAUDE = re.compile(r"usage limit|limit reached|rate.?limit|quota|credit balance|out of (extra )?usage", re.I)


def claude_na_noite():
    """The claude/ calls of CHAMADAS since SNX_NOITE_INICIO, or 0 with no SNX_NOITE_INICIO."""
    ini = os.environ.get("SNX_NOITE_INICIO", "")
    if not ini.isdigit():
        return 0
    n = 0
    try:
        # shortcut: reads the whole file on each call of Claude, as ordena() does. Fine up to ~100k lines
        for line in open(CHAMADAS, encoding="utf-8"):
            c = line.split("\t")
            if len(c) >= 5 and c[2].startswith("claude/"):
                try:
                    if time.mktime(time.strptime(c[0] + " " + c[1], "%Y-%m-%d %H:%M:%S")) >= int(ini):
                        n += 1
                except ValueError:
                    continue
    except OSError:
        pass
    return n


def limite_claude():
    """The reason when this night already used SNX_CLAUDE_MAX calls of Claude, else ""."""
    teto = int(os.environ.get("SNX_CLAUDE_MAX", "300") or 300)
    n = claude_na_noite()
    return "SNX_CLAUDE_MAX: %d chamadas do Claude nesta noite" % n if os.environ.get("SNX_NOITE_INICIO") and n >= teto else ""


def ask_claude(prompt, models=None, timeout=900, tools="", cwd=None, settings=None, dirs=()):
    """tools: "" for none, or a list such as "Read,Grep,Glob" with cwd the tree that they read (the reviewers of a
    feature design: the defects of the first #731 design were in files that it did not name, 2026-11-03).
    settings: a --settings file (seguro.settings(): the secret places that the read tools must not read).
    dirs: more folders that the tools can read (--add-dir), as the ScarletNX trees for aplica_melhoria.py (2026-11-10).
    Raises ValueError for a write tool with cwd in a live tree (LIVE)."""
    if cwd and EDIT_TOOLS & set(t.strip() for t in tools.split(",")) and _vivo(cwd):
        raise ValueError("oc.ask_claude: no write tool (%s) in the live tree %s" % (tools, cwd))
    prompt = prompt.replace("@", "\uff20")   # no file mention
    work = cwd or tempfile.mkdtemp(prefix="snx-claude-")
    # --setting-sources project: no user settings, so no ~/.claude/CLAUDE.md and no user plugins or hooks. With them, the
    # model of the pipeline got the rules of Fernando's own sessions (Portuguese, the ADHD rules, Ponytail: "end your
    # reply with what you skipped"), and on 2026-11-05 Opus ended a feature step with "Ainda pendente neste passo (2
    # blocos)" in place of the blocks, 3 rounds in a row. The login and the read tools still work
    flags = ["-p", "--tools", tools, "--strict-mcp-config", "--disable-slash-commands", "--no-session-persistence",
             "--setting-sources", "project"] + (["--settings", settings] if settings else [])
    for d in dirs:
        flags += ["--add-dir", d]
    global CLAUDE_SEM_COTA
    if SEM_CLAUDE:
        CLAUDE_SEM_COTA = "Claude desligado (SNX_CLAUDE=1 liga)"
        print("# claude: sem resposta, %s" % CLAUDE_SEM_COTA, file=sys.stderr)
        return None, None
    for model in models or CLAUDE:
        lim = limite_claude()
        if lim:
            CLAUDE_SEM_COTA = lim
            print("# %s: sem resposta, %s" % (model, lim), file=sys.stderr)
            break
        # each call goes in oc-chamadas.tsv as claude/<model>, so a count of the night has the Opus too (2026-11-09)
        t0 = time.time()
        try:
            r = _run(["claude"] + flags + ["--model", model], input=prompt, cwd=work, timeout=timeout)
        except (OSError, subprocess.TimeoutExpired) as e:
            registra("claude/" + model, t0, "timeout" if isinstance(e, subprocess.TimeoutExpired) else "erro")
            print("# %s: %s" % (model, e), file=sys.stderr)
            continue
        text = r.stdout.strip()
        if r.returncode or not text:
            if COTA_CLAUDE.search(r.stderr + " " + text[:400]):
                CLAUDE_SEM_COTA = "o limite do Claude Code: " + " ".join((r.stderr or text).split())[:120]
            registra("claude/" + model, t0, "cota" if COTA_CLAUDE.search(r.stderr + " " + text[:400]) else "erro")
            print("# %s: rc %d, %s" % (model, r.returncode, r.stderr.strip()[-200:].replace("\n", " ")), file=sys.stderr)
            continue
        registra("claude/" + model, t0, "ok")
        return text.replace("\uff20", "@"), model
    return None, None


def claude_em_ordem(prompt, check=None, timeout=900, tools="", cwd=None, settings=None, dirs=(), models=None):
    """Each model of CLAUDE in turn (plan part A, item 2): an answer that fails check(text) goes to the next model, as
    an error or an empty answer. models: only these models of CLAUDE (aplica_melhoria.py: the reviewer of a judge
    change is never its author, plan part C, item 6). -> (text, "claude/<model>") or (None, None)."""
    for m in [x for x in CLAUDE if x in (models or CLAUDE)]:
        text, _ = ask_claude(prompt, [m], timeout=timeout, tools=tools, cwd=cwd, settings=settings, dirs=dirs)
        if not text:
            continue
        try:
            if check:
                check(text)
        except Exception as e:
            print("# %s: resposta sem uso (%s): %s" % (m, str(e)[:100], " ".join(text.split())[:300]), file=sys.stderr)
            continue
        return text, "claude/" + m
    return None, None



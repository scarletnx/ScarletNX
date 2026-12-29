def _fim_da_marca(alvo, err, agora):
    """The epoch at which the mark of alvo ends, or None for the end of the local day. apinex (Fernando, 2026-12-05): a
    spent balance pauses it for 24 h, so he has time to add tokens. An answer that asks for the check-in waits 1 h."""
    prov = alvo.split("/", 1)[0]
    if prov == "apinex":
        if re.search(r"check.?in", err, re.I):
            return agora + 3600
        return agora + 86400
    return agora + RECARGA[prov] if prov in RECARGA else None


def _esgota(model, err, so_modelo=False, motivo=None):
    """Skip the provider of model until _fim_da_marca. so_modelo: skip only that model, until tomorrow (it is gone from
    the provider, or it gave TIMEOUTS_DIA timeouts today). motivo: the word of the message."""
    alvo = model if so_modelo else model.split("/", 1)[0]
    agora = time.time()
    fim = None if so_modelo else _fim_da_marca(alvo, err, agora)
    quando = "ate %s" % time.strftime("%d/%m %H:%M", time.localtime(fim)) if fim else "ate amanha"
    print("# %s: %s, pulado %s (%s)" % (alvo, motivo or ("sumiu" if so_modelo else "sem cota"), quando, err[-120:]),
          file=sys.stderr)
    with open(ESGOTADOS, "a", encoding="utf-8") as f:
        f.write("%s\t%s\t%d%s\n" % (time.strftime("%Y-%m-%d"), alvo, agora, "\t%d" % fim if fim else ""))


def _pulado(model):
    s = _esgotados()
    return model in s or model.split("/", 1)[0] in s


def nenhum_com_cota(esgotados=None):
    """M1265: the reason when the pass can stop, else "". Every online provider is marked as out of quota (the real
    message of its provider, see _esgota) and Claude is off, so each call of the rest of the pass ends in the local model
    or in nothing. 2026-11-21: a pass of 9 h with ~45 providers out kept trying, and the rule of 10 failures never fired."""
    s = _esgotados() if esgotados is None else esgotados
    if not SEM_CLAUDE:
        return ""
    falta = sorted(p for p in REMOTOS - {"claude", "agy"} if p not in s)
    if falta:
        return ""
    if "agy" in REMOTOS and "agy" not in s:   # agy is out too when it is off (SNX_AGY=0) or at its cap of the day
        import agy
        if not agy.disponivel(sys.modules[__name__]):
            return ""
    return "nenhum modelo com cota (os %d provedores online estao pulados), tentar amanha ou ligar SNX_CLAUDE=1" % (
        len(REMOTOS) - 1)


# a model that the provider no longer has (opencode 2.2.6: "Error: Model unavailable: groq/x"). It fails at once, but
# FREE is fixed in this file, so the mark stops the extra call for the rest of the day
SUMIDO = re.compile(r"Model unavailable: |model[^.]{0,40}not (found|exist)|no such model|unknown model", re.I)

# SNX_OC_CHAMADAS: another file (testa-pipeline.sh, so that its fake opencode calls stay out of the real one)
CHAMADAS = os.environ.get("SNX_OC_CHAMADAS") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "oc-chamadas.tsv")


# the step of a call, the sixth column (the automatic-session plan, part A, 2026-11-15: the record shows the order of
# the models for each step). SNX_ETAPA names it, else the script that runs. Not SNX_PASSO: gen_patch.py reads that one
# as the file of a feature step
def etapa():
    return os.environ.get("SNX_ETAPA") or os.path.basename(sys.argv[0] if sys.argv and sys.argv[0] else "").replace(".py", "") or "?"


# the circuit breaker (Fernando, 2026-11-21): a model with TIMEOUTS_DIA timeouts today is skipped until tomorrow. On
# 2026-11-21 the record had 2966 timeouts in 14281 calls, and each timeout costs the whole timeout of the step
TIMEOUTS_DIA = int(os.environ.get("SNX_OC_TIMEOUTS_DIA") or 3)
ERROS_PROVEDOR_DIA = int(os.environ.get("SNX_OC_ERROS_PROVEDOR") or 5)
# 2026-11-23: online_primeiro asks at most this many online models, then the local model answers. On 11-23 one entry
# waited more than 1 h while the cascade went from model to model. Only a real call counts (TENTATIVA): a model that
# _pulado, the groq TPM check, a quota or a model that is gone skips at once costs no time
MAX_ONLINE_TENTATIVAS = int(os.environ.get("SNX_OC_MAX_TENTATIVAS") or 0)
TENTATIVA = ("ok", "timeout", "timeout-leitura", "erro")
_TENTATIVAS = [0]   # the real calls of this process (registra)


def timeouts_provedor_hoje(prov):
    """The set of models of provider prov that gave a timeout today in CHAMADAS."""
    hoje, modelos = time.strftime("%Y-%m-%d"), set()
    try:
        for line in open(CHAMADAS, encoding="utf-8"):
            c = line.split("\t")
            if len(c) >= 5 and c[0] == hoje and c[4].strip() == "timeout":
                m = c[2]
                if m.split("/", 1)[0] == prov:
                    modelos.add(m)
    except OSError:
        pass
    return modelos

def timeouts_hoje(model, tipo="timeout"):
    """The timeout lines of model in CHAMADAS with the date of today."""
    hoje, n = time.strftime("%Y-%m-%d"), 0
    try:
        for line in open(CHAMADAS, encoding="utf-8"):
            c = line.split("\t")
            if len(c) >= 5 and c[0] == hoje and c[2] == model and c[4].strip() == tipo:
                n += 1
    except OSError:
        pass
    return n


def erros_consecutivos_provedor_hoje(prov):
    """Consecutive 'erro' lines of provider prov today at the tail of CHAMADAS."""
    hoje, n = time.strftime("%Y-%m-%d"), 0
    try:
        linhas = open(CHAMADAS, encoding="utf-8").read().splitlines()
    except OSError:
        return 0
    for line in reversed(linhas):
        c = line.split("\t")
        if len(c) < 5 or c[0] != hoje:
            continue
        if c[2].split("/", 1)[0] != prov:
            continue
        res = c[4].strip()
        if res == "erro":
            n += 1
        elif res in ("ok", "cota", "sumido", "sem-uso"):
            break
    return n


def registra(model, t0, res):
    """One line in oc-chamadas.tsv. res: ok, timeout, erro, cota, sumido, or sem-uso (online_primeiro: the check
    refused the text)."""
    if res in TENTATIVA:
        _TENTATIVAS[0] += 1
    oc_andamento.fim(t0, res)
    try:
        with open(CHAMADAS, "a", encoding="utf-8") as f:
            f.write("%s\t%s\t%d\t%s\t%s\n" % (time.strftime("%Y-%m-%d\t%H:%M:%S"), model, time.time() - t0, res,
                                              etapa()))
    except OSError:
        pass


def _soma_por_provedor(d_n, d_bom):
    """The calls and the used answers of each provider: the sums of its models in d_n and d_bom (ordena)."""
    pv_n, pv_bom = {}, {}
    for m_ in d_n:
        p_ = m_.split("/", 1)[0]
        pv_n[p_] = pv_n.get(p_, 0) + d_n[m_]
        pv_bom[p_] = pv_bom.get(p_, 0) + d_bom.get(m_, 0)
    return pv_n, pv_bom


def ordena(models, dias=7, minimo=5, passo=None):
    """models by the rate of used answers in the last dias days, the best first (Fernando, 2026-11-10: the models that
    answer, and answer right, go first). The rate is (used + 1) / (calls + 2). A used call is an ok with no sem-uso
    after it (sem-uso follows the ok of the same call). A cota line is no call, because a quota is not the quality of a
    model. A model with less than minimo calls has the rate PRIOR, and an apinex model PRIOR_APINEX: the 20M tokens a day
    of apinex go first until its own calls decide. Equal rates keep the order of models.
    passo: the step (the sixth column). Default: etapa(). A model with minimo calls or more in this step gets the rate
    of this step, else its rate of all steps (Fernando, 2026-11-19: a model for each step. In aplica_melhoria, with the
    read tools, Qwen3.5-397B gave a timeout in 166 of 264 calls, but its rate of all steps kept it near the top).
    SNX_ORDEM_GLOBAL=1: the rate of all steps only, as before."""
    desde = time.strftime("%Y-%m-%d", time.localtime(time.time() - dias * 86400))
    if passo is None:
        passo = "" if os.environ.get("SNX_ORDEM_GLOBAL") == "1" else etapa()
    n, bom, pn, pbom = {}, {}, {}, {}
    try:
        # shortcut: reads the whole file on each call, fine up to ~100k lines. Rotate the file when it grows past that
        for line in open(CHAMADAS, encoding="utf-8"):
            c = line.rstrip("\n").split("\t")
            if len(c) not in (5, 6) or c[0] < desde:   # 6: the step column, since 2026-11-15
                continue
            conta = c[4] not in ("sem-uso", "cota")
            soma = {"ok": 1, "sem-uso": -1}.get(c[4], 0)
            if conta:
                n[c[2]] = n.get(c[2], 0) + 1
            bom[c[2]] = bom.get(c[2], 0) + soma
            if passo and len(c) == 6 and c[5] == passo:
                if conta:
                    pn[c[2]] = pn.get(c[2], 0) + 1
                pbom[c[2]] = pbom.get(c[2], 0) + soma
    except OSError:
        return list(models)

    def taxa(m):
        if pn.get(m, 0) >= minimo:
            return (pbom.get(m, 0) + 1) / (pn[m] + 2)
        if n.get(m, 0) < minimo:
            return PRIOR_APINEX if m.startswith("apinex/") else PRIOR
        return (bom.get(m, 0) + 1) / (n[m] + 2)
    # The score of a model is the mean of its own rate and its provider's (Fernando, 2026-12-11)
    pv_pn, pv_pbom = _soma_por_provedor(pn, pbom)
    pv_n, pv_bom = _soma_por_provedor(n, bom)

    def taxa_prov(m):
        p_ = m.split("/", 1)[0]
        if pv_pn.get(p_, 0) >= minimo:
            return (pv_pbom[p_] + 1) / (pv_pn[p_] + 2)
        if pv_n.get(p_, 0) < minimo:
            return PRIOR_APINEX if p_ == "apinex" else PRIOR
        return (pv_bom[p_] + 1) / (pv_n[p_] + 2)

    def pontos(m):
        return (taxa(m) + taxa_prov(m)) / 2
    # the paid Go models first, by their score, then the free ones (Fernando, 2026-11-21). sorted is stable
    return sorted(models, key=lambda m: (not m.startswith("opencode-go/"), -pontos(m)))


# the rate of a model with less than minimo calls (ordena). 2026-11-10: the 4 best models had 0.72 to 0.86, and most
# of the others had less than 0.5
PRIOR, PRIOR_APINEX = 0.5, 0.9


def _sai_143(signum, frame):
    raise SystemExit(143)


def _log_chamada(cmd, t0, codigo, err):
    """One line per model call in logs/modelos-AAAA-MM-DD.log: the program, the model, the exit code, the seconds and the
    start of the error text. A key or a long code in the error text is hidden. The prompt is never logged."""
    import time as _tm
    modelo = next((cmd[i + 1] for i, a in enumerate(cmd[:-1]) if a in ("--model", "-m")), "")
    trecho = re.sub(r"[A-Za-z0-9_\-]{32,}", "<oculto>", (err or "").replace("\n", " "))[:160]
    pasta = os.path.join(os.path.dirname(os.path.abspath(__file__)), "logs")
    try:
        os.makedirs(pasta, exist_ok=True)
        with open(os.path.join(pasta, "modelos-%s.log" % _tm.strftime("%Y-%m-%d")), "a", encoding="utf-8") as f:
            f.write("%s %s modelo=%s codigo=%s segundos=%s erro=%s\n" % (
                _tm.strftime("%H:%M:%S"), os.path.basename(cmd[0]), modelo, codigo,
                int(_tm.time() - t0), trecho))
    except OSError:
        pass


def _run(cmd, timeout, input=None, cwd=None, env=None):
    """subprocess.run(capture_output=True, text=True) in a new session. On the timeout, or on the generator limit of
    gen_patch.py (a BaseException), SIGTERM goes to the whole process group before the exception goes on: on
    2026-11-06 a sleep of a fake opencode stayed alive after the limit, because subprocess.run kills only its child."""
    # a SIGTERM to this Python (a step that is killed) is SystemExit(143) here, so that the except below kills the
    # group: on 2026-11-09 10 opencode runs of tokenharbor/deepseek-v4.1-flash:free lived up to 3 h with PPID 1
    principal = threading.current_thread() is threading.main_thread()
    _t0 = __import__("time").time()
    antigo = signal.signal(signal.SIGTERM, _sai_143) if principal else None
    try:
        with subprocess.Popen(cmd, cwd=cwd, env=env, start_new_session=True, stdin=subprocess.PIPE if input is not None else None,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as p:
            try:
                out, err = p.communicate(input, timeout=timeout)
                _log_chamada(cmd, _t0, p.returncode, err)
            except BaseException as _ex:
                _log_chamada(cmd, _t0, type(_ex).__name__, "")
                try:
                    os.killpg(p.pid, signal.SIGTERM)
                except OSError:
                    pass
                p.kill()
                p.wait()
                raise
    finally:
        if principal:
            signal.signal(signal.SIGTERM, antigo if antigo is not None else signal.SIG_DFL)
    return subprocess.CompletedProcess(cmd, p.returncode, out, err)


# The config of opencode for the pipeline: ~/.config/opencode with no AGENTS.md (Fernando's own rules: Portuguese, the
# ADHD rules). On 2026-11-07 kimi-k3 answered a generator in Portuguese with "Proximo passo (menos de 2 minutos)" and
# no blocks. A run attaches to the background service (opencode serve --service), which reads ~/.config/opencode, so
# only --standalone with XDG_CONFIG_HOME reads this folder. OPENCODE_DISABLE_CLAUDE_CODE: no ~/.claude/CLAUDE.md
OC_CONFIG = os.path.expanduser("~/.cache/snx-oc-config")


# M1175 (2026-11-17): with Claude off, the online models read the code through this agent. It is written into the
# config folder of each run, not into ~/.config/opencode. Tested with opencode 2.2.6: a read in the work folder works, a
# read outside it gives "Permission denied: external_directory", and the agent has no write and no shell
AGENTE_LEITURA = """---
description: Read-only tools inside the working folder. For oc.py of logcls.
mode: primary
permission:
  "*": deny
  skill: deny
  read: allow
  grep: allow
  glob: allow
  list: allow
  external_directory: deny
---
You read the files of the working folder to answer. You never write.
"""


def oc_env():
    """The environment of an opencode run: a config folder with a link to each file of ~/.config/opencode except
    AGENTS.md, made again on each call (a new provider or key goes in at once), and the agent so-leitura."""
    real, d = os.path.expanduser("~/.config/opencode"), os.path.join(OC_CONFIG, "opencode")
    os.makedirs(os.path.join(d, "agent"), exist_ok=True)
    open(os.path.join(d, "agent", "so-leitura.md"), "w").write(AGENTE_LEITURA)
    names = set(os.listdir(real)) - {"AGENTS.md", "agent"} if os.path.isdir(real) else set()
    for n in set(os.listdir(d)) - names - {"agent"}:
        os.remove(os.path.join(d, n))
    for n in names:
        if not os.path.islink(os.path.join(d, n)):
            os.symlink(os.path.join(real, n), os.path.join(d, n))
    return dict(os.environ, XDG_CONFIG_HOME=OC_CONFIG, OPENCODE_DISABLE_CLAUDE_CODE="1")



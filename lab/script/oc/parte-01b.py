# oc/parte-01b.py: the rest of oc/parte-01.py (split for the 300-line rule). Runs after it, in the same namespace (oc.py).
FREE = GO + FREE + MAIS + MAIS2 + KAFOX + GAMBIARRA + CATALOGOS + OPENROUTER + POLLINATIONS + AIHUBMIX + ORCAROUTER + AGENTROUTER + SHARELLM + COARENA + VYCE + COHERE + AGNES_AION + VIREONIX + APINEX + CLOUDFLARE + CLAUDE_RELAY

# Discovered models from opencode-models-discovery plugin (M548). Fernando installs the plugin manually in
# ~/.config/opencode, runs its discovery test, and places the resulting file here. The file has one model per line.
# SNX_OC_DESCOBERTA: path to the discovered models file (default: descoberta-modelos.txt in this folder).
# Models from this file go to the front of FREE so they are tried first.
DESCOBERTA = os.environ.get("SNX_OC_DESCOBERTA") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "descoberta-modelos.txt")
_DESCOBERTA_MODELS = []
try:
    for _line in open(DESCOBERTA, encoding="utf-8"):
        _m = _line.strip()
        if _m and not _m.startswith("#"):
            _DESCOBERTA_MODELS.append(_m)
except OSError:
    pass
if _DESCOBERTA_MODELS:
    FREE = _DESCOBERTA_MODELS + FREE


def _carrega_opencode_models(linhas=None):
    """Inclui modelos de `opencode models` em FREE e REMOTOS (exceto ollama/ local)."""
    if linhas is None:
        try:
            r = subprocess.run(["opencode", "models"], capture_output=True, text=True, timeout=15)
            linhas = r.stdout.splitlines() if r.returncode == 0 else []
        except Exception:
            linhas = []
    vistos = set(FREE)
    for _l in linhas:
        _m = _l.strip()
        if "/" in _m and not _m.startswith("ollama/") and _m not in vistos:
            vistos.add(_m)
            FREE.append(_m)
            REMOTOS.add(_m.split("/", 1)[0])


# the prefixes (the text before the first "/") of the online models: Claude Code and each provider of FREE. A local
# Ollama model ("qwen3.8:27b", "huihui_ai/...", "hf.co/...") has none of them
REMOTOS = {"claude", "agy"} | {m.split("/", 1)[0] for m in FREE}
# Also include providers from discovered models (they may have new prefixes)
for _m in _DESCOBERTA_MODELS:
    if "/" in _m:
        REMOTOS.add(_m.split("/", 1)[0])
if os.environ.get("SNX_OC_SEM_OPENCODE_MODELS") != "1" and sys.argv[1:] != ["--self-test"]:
    _carrega_opencode_models()
# Step budget (in seconds) for each pipeline stage
STEP_BUDGET = 600
# Per-request timeout for online calls (Fernando, 2026-11-13: M664 budget constants)
ONLINE_BUDGET_PER = 180
ONLINE_PRIMEIRO_PER = 120
# the OpenCode Go models with no read tools (Fernando, 2026-11-21: 600 s, after 8 of 9 gave a timeout at 120 s in
# aplica_melhoria with the read tools). 2026-11-23: 180 s, and LEITURA_PER with the read tools, as the free models
GO_PER = 180
# the free models with the read tools (pasta: the patch and the review), 2026-11-23: they read files for minutes
LEITURA_PER = 300
# Per-request timeout (in seconds) of a local Ollama call (critic.py:123,241 use 600 today)
OLLAMA_TIMEOUT = 600
# The memory wait window (in seconds) and the windows that a caller with a fallback waits (memoria_mac.py:18,21 use
# 300 and 2 today)
MEMORIA_JANELA = 300
MEMORIA_MAX_JANELAS = 2
# A step that takes more seconds than this gets a slow-step warning (etapas/analista-plano.sh:152 uses 120 today)
PASSO_LENTO_AVISO = 120
# Per-request timeout (in seconds) of the online call of the tester (write_test.py used 900 before)
TESTADOR_ONLINE_TIMEOUT = 900
# Per-request timeout (in seconds) of the local Ollama reviewer (validate_step.py ask_local used 900 before)
REVISOR_LOCAL_TIMEOUT = 900
# Per-request timeout (in seconds) of the last Opus reviewer of an issue patch (review_patch.py used 1800 before)
REVISAO_OPUS_TIMEOUT = 1800
# The budget constants of the generator (in seconds), with one accessor for each (M663 to M666): the time limit of a
# generator in gen_patch.py, and the per-request timeout of its Opus and local calls
ORCAMENTO_GERADOR = 900
ORCAMENTO_OPUS = 1800


def orcamento_gerador():
    v = os.environ.get("SNX_GERADOR_LIMITE")
    if v:
        try:
            return int(v)
        except ValueError:
            pass
    return ORCAMENTO_GERADOR


def orcamento_opus():
    return ORCAMENTO_OPUS


def remoto(model):
    """True when model goes to Claude Code or to opencode (oc.chat), not to Ollama."""
    return str(model).split("/", 1)[0] in REMOTOS


# A provider that refused for its quota today (Fernando, 2026-11-05): the free limit of the day, a check-in on its site,
# no credits. ask() skips it until the next day, so that the next provider answers at once. The file has one line for
# each provider: the date and the provider. Delete the file to try them all again.
# SNX_OC_ESGOTADOS: another file (melhorias-paralelo.sh: the workers in their worktrees share the file of the main tree)
ESGOTADOS = os.environ.get("SNX_OC_ESGOTADOS") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "cota-esgotada.tsv")
# Only a limit of the day marks the provider. On 2026-11-05 and 11-06 the old pattern ("limit", "429") marked groq for
# a 413 of its tokens per minute, kilo-free for one 429 in 116 calls, and requesty-free for a 429 of one upstream model
COTA = re.compile(r"free usage|per.?day|daily|today|quota|credit|balance|insufficient|recharge|top.?up|check.?in|"
                  r"sign.?in|payment|billing|isn.?t enough left|complete a quest|quest pollen|"
                  # 2026-11-10: sharellm says "no balance" in Chinese (the pre-charge of the quota failed)
                  r"额度|"
                  # 2026-11-19: Kafox answers in Portuguese (its docs: "cota gratuita do dia esgotada", 429 until
                  # midnight UTC, and "Saldo insuficiente. Recarregue")
                  r"cota (gratuita )?(do dia|di[aá]ria)|saldo insuficiente|recarregue|meia-noite|"
                  # 2026-11-23: "OpenCode Go weekly usage limit reached". Not a quota, so each review tried the 4 Go
                  # models first, used its 4 tries on them, and no reviewer of another provider ran
                  r"(weekly|monthly) usage limit|"
                  # 2026-12-09: Cohere Trial key ("upgrade to a Production key with higher rate limits")
                  r"higher rate limits|upgrade to a production key", re.I)
# a limit for a minute, for one request or for one model: the next model answers, and the provider stays in the list
PASSAGEIRO = re.compile(r"per minute|\(I?TPM\)|request too large|upstream|temporarily|retry shortly|"
                        r"not available on the .*plan|"
                        # 2026-11-19: UnoRouter "This provider ran out of credit on their side. That is on us" (one
                        # upstream of one model). Kafox in Portuguese: "temporariamente indisponível", "no limite agora.
                        # Tente de novo em 45s", and its limits of requests "por minuto" and "por hora"
                        r"on their side|that is on us|temporariamente|no limite agora|tente (de )?novo em \d|"
                        r"por minuto|por hora|concurrency capacity|other models available now", re.I)


SO_DO_MODELO = re.compile(r"uso unico|uso único|one.?time|does not reset|this account's free allowance for", re.I)


def cota_do_dia(err):
    return bool(COTA.search(err)) and not PASSAGEIRO.search(err) and not LONGO.search(err)
# an answer with rc 0 is the quota message of its provider only with a phrase of such a message. The single words of
# COTA ("quota", "today", "credit") also come in a real answer: on 2026-11-10 the approaches of M546 (the plugin
# opencode-quota) marked inception, groq and vireonix as with no quota for the day
COTA_RESPOSTA = re.compile(r"free usage|free-models-per-day|check.?in required|insufficient (credits|balance)|"
                           r"no resource package|quest pollen|spends quest balance|allow paid balance|isn.?t enough left|额度|"
                           r"prevent abuse of free resources|not been recharged", re.I)


def cota_na_resposta(text):
    return len(text) < 800 and bool(COTA_RESPOSTA.search(text)) and cota_do_dia(text)
# a prompt too long for one model is not the quota of its provider: the next model of the same provider can take it
LONGO = re.compile(r"context|too long|max(imum)?[ _]?tokens|token limit", re.I)
# 2026-12-11: a gen_patch answer of pollinations, with rc 0, that the old pattern took as the patch
assert cota_na_resposta("This key only spends Quest balance. This request needs about $0.3825 available. [Complete a Quest](<https://enter.pollinations.ai/quests>) or [allow paid balance](<https://enter.pollinations.ai/edit-key>)")
assert cota_do_dia("Error: OpenCode Go weekly usage limit reached. Switch to a free model, or turn on Extra Usage")
assert cota_do_dia("Error: OpenCode Go monthly usage limit reached. Switch to a free model, or turn on Extra Usage")
assert cota_do_dia("upgrade to a Production key with higher rate limits at 'https://dashboard.cohere.com/api-keys'")
assert not cota_do_dia("This model is at concurrency capacity. Top up at https://inference.dahl.global/account. Other models available now: MiniMaxAI/MiniMax-M2.7")


# a provider whose quota comes back in a window shorter than the day: its mark lasts RECARGA[provider] seconds, also
# across midnight. apinex refuses with "Insufficient balance" until the daily check-in on its site, and the first call
# of the day comes at 00:00, before it (2026-11-10: 1 call a day, at 00:00, on 6 days in a row). sharellm has a window
# of 5 h and one of a week (its dashboard, 2026-11-10). A mark of 5 h covers the window of 5 h. When the weekly window
# is the one that is out, each new try after 5 h is 4 short calls, and the provider gets the mark again
RECARGA = {"apinex": 3600, "sharellm": 5 * 3600}


def _esgotados():
    """The providers and models to skip now: a line "date<TAB>name[<TAB>epoch]" of today, and for a RECARGA provider a
    line of the last RECARGA[provider] seconds, of any date."""
    hoje, agora, out = time.strftime("%Y-%m-%d"), time.time(), set()
    try:
        for line in open(ESGOTADOS, encoding="utf-8"):
            c = line.rstrip("\n").split("\t")
            if len(c) < 2:
                continue
            if len(c) > 3:   # a line with its own end: skip until that epoch
                if agora < float(c[3]):
                    out.add(c[1])
                continue
            janela = RECARGA.get(c[1].split("/", 1)[0])
            if janela is None:
                if c[0] == hoje:
                    out.add(c[1])
            elif agora - float(c[2] if len(c) > 2 else 0) <= janela:
                out.add(c[1])
    except (OSError, ValueError):
        return out
    return out



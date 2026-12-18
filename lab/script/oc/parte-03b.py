# the lines of a game log that tell a model what went wrong: the words of plan.py's "wanted" lines, the crash and probes
SINAL = re.compile(r"memory:|error|fail|warn|cannot|could not|refused|FATAL|unsupported|crash|probe:", re.I)


def linhas_do_log(path, n=40, fim=20):
    """The last n lines of a game log with an error sign (SINAL), then its last fim lines, each once and cut at 300
    characters. [] when the log is not there. For review_patch.py and write_probe.py (Fernando, 2026-11-05: the
    models get the log lines)."""
    try:
        lines = open(path, encoding="utf-8", errors="replace").read().rstrip("\n").split("\n")
    except OSError:
        return []
    out = ([l for l in lines if SINAL.search(l)][-n:] if n else []) + (lines[-fim:] if fim else [])   # [-0:] is all
    return [l[:300] for l in dict.fromkeys(out) if l.strip()]


def texto_do_env(name, limit=None, strip=False):
    """The text of the file that the variable name gives (SNX_DICAS, SNX_REVISAO), at most limit characters, with the
    spaces at both ends removed first when strip. "" when the variable is empty or the file is not there. For plan.py
    and validate_step.py."""
    path = os.environ.get(name, "")
    if not path or not os.path.exists(path):
        return ""
    t = open(path, encoding="utf-8", errors="replace").read()
    t = t.strip() if strip else t
    return t[:limit] if limit else t


def sem_jogo(text):
    """The text with no game log line and no disassembly line, for an opencode model (the rule at the top): lines
    that start with a log time ("[   4.42] ..."), lines of disassembly ("  e2b6164:  ldrb w9, [x0]"), and the log
    text inside a JSON string. Symbol names and addresses stay, as in a commit message."""
    out = []
    for line in str(text).split("\n"):
        if re.match(r"\s*\[\s*\d+\.\d+\]", line) or re.match(r"\s*[0-9a-f]{6,16}:\s", line):
            continue
        out.append(re.sub(r"\[\s*\d+\.\d+\][^\"\n]*", "[log line removed]", line))
    return "\n".join(out)


# Providers that keep and license what they get (Coarena: the prompts of its Model API go into the datasets that it
# sells, and stay there). They get sem_jogo() always, also when SNX_FILTRA_JOGO is not 1
SEM_JOGO_SEMPRE = ("coarena/",)


def texto_para(model, prompt):
    """The prompt that ask() sends to model: sem_jogo(prompt) for a provider of SEM_JOGO_SEMPRE, else the prompt."""
    return sem_jogo(prompt) if model.startswith(SEM_JOGO_SEMPRE) else prompt


def filtra_jogo(text):
    """sem_jogo(text) when SNX_FILTRA_JOGO is 1, else the text as it is. For review_patch.py and write_probe.py."""
    return sem_jogo(text) if os.environ.get("SNX_FILTRA_JOGO") == "1" else text


def ask_fora(prompt, budget=None, per=ONLINE_BUDGET_PER):
    """The answer in place of a local model that had no memory for 2 windows (Fernando, 2026-11-04): first the free
    online models of opencode, one at a time, each with per seconds, then Sonnet and Opus (CLAUDE). budget: the seconds
    for all of them, None for no total limit (Fernando, 2026-12-11: no limit but the WS models). Both get the whole text, as
    oc.chat gives it to an opencode model when SNX_FILTRA_JOGO is not 1 (Fernando, 2026-11-04: a critic with no log
    lines cannot compare the plan with the log). SNX_FILTRA_JOGO=1 sends sem_jogo() to opencode, as in oc.chat.
    -> (text, "provider/model") or (None, None)"""
    t0 = time.time()
    safe = sem_jogo(prompt) if os.environ.get("SNX_FILTRA_JOGO") == "1" else prompt
    # online_primeiro() already asked them all in this step (Fernando, 2026-11-05: online, then the large local
    # model, then Claude Code). Do not ask them again
    for m in ([] if _ONLINE_FALHOU else FREE):
        left = per if budget is None else budget - (time.time() - t0)
        if left < 30:
            break
        text, _ = ask(safe, [m], timeout=int(min(per, left)))
        if text:
            return text, m
    # Fernando, 2026-12-11: the agy models of the cascade, before Claude
    for ag in _agy().CASCATA:
        text, who = _agy().em_ordem(sys.modules[__name__], prompt, ag, None, timeout=min(per, 600))
        if text:
            return text, who
    return claude_em_ordem(prompt, timeout=1800)


# True after online_primeiro() asked every free online model and none answered: the step goes to the large local
# model, and if that fails, ask_fora() goes straight to Claude Code
_ONLINE_FALHOU = False


def copia_leitura(src):
    """A copy of the files that git tracks in src (their text of now), for the agent so-leitura. It is never the live
    tree (LIVE), and it has no .git and no file that git does not track (keys, game files, rounds). -> the folder."""
    d = tempfile.mkdtemp(prefix="snx-oc-ler-")
    nomes = subprocess.run(["git", "-C", src, "ls-files", "-z"], capture_output=True, text=True).stdout.split("\0")
    for n in filter(None, nomes):
        f = os.path.join(src, n)
        if os.path.isfile(f) and not os.path.islink(f):
            os.makedirs(os.path.dirname(os.path.join(d, n)), exist_ok=True)
            shutil.copy2(f, os.path.join(d, n))
    for n, f in LEITURA_EXTRA.items():   # files of other trees (a ScarletNX tree for a probe): the agent does not follow links
        if os.path.isfile(f):
            os.makedirs(os.path.dirname(os.path.join(d, n)), exist_ok=True)
            shutil.copy2(f, os.path.join(d, n))
    return d


# name in the copy -> the file to copy. aplica_melhoria.py fills it for a probe (Fernando, 2026-11-20: the online models
# take the place of Claude, also for the probes, so they read the files of the tree that the probe changes)
LEITURA_EXTRA = {}


def _agy():
    import agy
    return agy


def ask_agy(prompt, model=None, timeout=180, pasta=None):
    """M1282: one call of the agy (Antigravity CLI) in plan mode, in an empty folder. -> (text, "agy/model")."""
    a = _agy()
    return a.ask_agy(sys.modules[__name__], prompt, model or a.GEMINI, timeout, pasta)


def pede_local_com_memoria(body, timeout=900, url="http://localhost:11434/api/chat"):
    """pede_local() under the lock of um_local() and after the memory wait, for the callers that have no fallback of
    their own (Fernando, 2026-12-11: a large local model never loads next to another one). Raises RuntimeError when the
    memory does not come in MAX_JANELAS windows. Do not call it inside um_local(): the lock is a flock on a new file, so
    the same process would wait for itself."""
    import memoria_mac
    with um_local(body.get("model", "")):
        if not memoria_mac.espera(body.get("model", ""), memoria_mac.MAX_JANELAS):
            raise RuntimeError("sem memoria em %d janelas" % memoria_mac.MAX_JANELAS)
        return pede_local(body, timeout, url)

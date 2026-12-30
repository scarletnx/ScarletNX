"""M1282: the agy (Antigravity CLI) in the cascade of oc.py. Fernando, 2026-11-23: the OpenCode Go quota ended, and agy
uses the quota of Google AI Pro (another fixed subscription). Each call costs about 9500 input tokens of the agy system
prompt alone. The Google AI Pro account warns and blocks at its own daily, weekly and monthly limits, so there is no cap here
by default (Fernando, 2026-12-11). SNX_AGY_MAX_DIA=N gives a cap of N calls a day, counted in oc-chamadas.tsv.
The order (2026-12-11): the free models of opencode, agy SONNET, agy NEON, agy HYDROGEN, then the local model. SNX_AGY=0 turns agy off.
This is not Claude Code: the rule of 2026-11-21 (the script never calls Claude Code) stays, and SNX_CLAUDE stays off.
The functions get the module oc as a parameter (oc.py may run as __main__, and a second import would be a second copy).
"""
import json, os, re, shutil, subprocess, sys, tempfile, time

AGY_BIN = os.environ.get("SNX_AGY_BIN") or "$HOME/.local/bin/agy"
SONNET = "claude-sonnet-5-5-medium"
# Fernando, 2026-12-11: the order of the agy models in a cascade of a step above 9B, after the free online models.
# NEON is the cheaper of Neon and Carbon: Carbon uses 3x the quota of Neon per token (a third-party estimate, Wokey, 2026-12-11)
NEON = "gemini-4-neon-medium"
HYDROGEN = "gemini-4-hydrogen-medium"
CASCATA = [SONNET, NEON, HYDROGEN]
GEMINI = HYDROGEN   # the default model of ask_agy
MAX_DIA = 0   # 0: no cap (the account blocks at its own limits)
ERROS = os.environ.get("SNX_AGY_ERROS") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "agy-erros.log")
QUOTA = re.compile(r"quota|rate.?limit|exhausted|resource.?exhausted|usage limit|limit reached|credits?|429|"
                   r"too many requests|upgrade", re.I)


def ligado():
    return os.environ.get("SNX_AGY", "1") != "0"


def max_dia():
    try:
        return int(os.environ.get("SNX_AGY_MAX_DIA") or MAX_DIA)
    except ValueError:
        return MAX_DIA


def chamadas_hoje(oc):
    """The real agy calls of today in oc.CHAMADAS (the model column starts with agy/)."""
    hoje, n = time.strftime("%Y-%m-%d"), 0
    try:
        for line in open(oc.CHAMADAS, encoding="utf-8"):
            c = line.split("\t")
            if len(c) >= 5 and c[0] == hoje and c[2].startswith("agy/") and c[4].strip() in oc.TENTATIVA:
                n += 1
    except OSError:
        pass
    return n


def disponivel(oc):
    """The reason agy is not asked now, or \"\"."""
    if not ligado():
        return "SNX_AGY=0"
    if oc._pulado("agy/x"):
        return "sem cota"
    if max_dia() and chamadas_hoje(oc) >= max_dia():
        return "SNX_AGY_MAX_DIA: %d chamadas hoje" % max_dia()
    return ""


def _json(out):
    """The JSON object of the stdout of agy (it may have a line before it), or None."""
    out = out.strip()
    for i in [0] + [m.start() for m in re.finditer(r"^\{", out, re.M)]:
        try:
            d = json.loads(out[i:])
            if isinstance(d, dict):
                return d
        except ValueError:
            continue
    return None


def ask_agy(oc, prompt, model=GEMINI, timeout=180, pasta=None):
    """One call of agy in plan mode, in an empty folder (or pasta). -> (text, \"agy/model\") or (None, None). A status
    that is not SUCCESS, or a quota message, marks the provider agy with oc._esgota. Each call goes in oc-chamadas.tsv."""
    why = disponivel(oc)
    if why:
        print("# agy/%s: pulado (%s)" % (model, why), file=sys.stderr)
        return None, None
    quem = "agy/" + model
    work = pasta or tempfile.mkdtemp(prefix="snx-agy-")
    t0 = time.time()
    try:
        r = oc._run([AGY_BIN, "-p", prompt.replace("\0", ""), "--model", model, "--mode", "plan", "--output-format",
                     "json", "--print-timeout", "%ds" % timeout], cwd=work, timeout=timeout + 30)
    except subprocess.TimeoutExpired:
        print("# %s: no answer in %d s" % (quem, timeout), file=sys.stderr)
        oc.registra(quem, t0, "timeout")
        return None, None
    except OSError as e:
        print("# %s: nao roda (%s)" % (quem, e), file=sys.stderr)
        oc.registra(quem, t0, "erro")
        return None, None
    finally:
        if not pasta:
            shutil.rmtree(work, ignore_errors=True)
    d = _json(r.stdout) or {}
    text = str(d.get("response") or "").strip()
    status = str(d.get("status") or "")
    if status == "SUCCESS" and text and not oc.cota_na_resposta(text):
        oc.registra(quem, t0, "ok")
        return text, quem
    passo = oc.etapa() if hasattr(oc, "etapa") else (os.environ.get("SNX_ETAPA") or "plan")
    linha_log = "%s	%s	%s	%s	rc %d	%s	stdout: %s	stderr: %s\n" % (
        time.strftime("%Y-%m-%d"), time.strftime("%H:%M:%S"), model, passo, r.returncode, status or "NONE",
        (r.stdout or "")[:300].replace("\n", " ").replace("\t", " "),
        (r.stderr or "")[-500:].replace("\n", " ").replace("\t", " "))
    try:
        with open(ERROS, "a", encoding="utf-8") as f:
            f.write(linha_log)
    except OSError:
        pass
    err = " ".join((status + " " + (str(d.get("error") or d.get("message") or "")) + " " + r.stderr + " " +
                    (text if status != "SUCCESS" else "")).split())
    print("# %s: rc %d, %s" % (quem, r.returncode, err[-200:]), file=sys.stderr)
    if (status and status != "SUCCESS" and QUOTA.search(err)) or oc.cota_na_resposta(text):
        oc._esgota("agy/" + model, err)   # the provider agy: both models share the quota of Google AI Pro
        oc.registra(quem, t0, "cota")
    else:
        oc.registra(quem, t0, "erro")
    return None, None


def em_ordem(oc, prompt, model, check=None, timeout=180):
    """ask_agy, then check(text). -> (text, \"agy/model\") or (None, None). A text that fails check is no answer."""
    text, quem = ask_agy(oc, prompt, model, timeout)
    if not text:
        return None, None
    try:
        if check:
            check(text)
    except Exception as e:
        print("# %s: resposta sem uso (%s), pergunta o proximo" % (quem, str(e)[:100]), file=sys.stderr)
        print("\n".join("#   | " + l for l in text.split("\n")[:40]), file=sys.stderr)
        oc.registra(quem, time.time(), "sem-uso")
        return None, None
    print("# %s: respondeu" % quem, file=sys.stderr)
    return text, quem

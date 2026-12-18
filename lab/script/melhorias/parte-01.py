#!/usr/bin/env python3
# melhorias.py RUN MELHORIAS_MD RODADAS [TEMPOS_OFFSET]: the last step of each automatic round. It writes possible
# improvements of the pipeline into MELHORIAS_MD, one entry for each improvement. It never changes a script itself:
# aplica_melhoria.py implements one open entry after it (Fernando, 2026-11-02), and a Claude Code session can too.
# First the rules (no model), then one local model gives more ideas from the round report. Since 2026-11-21 a
# candidate needs a second round (VEZES), and a night gets at most TETO new entries.
# An entry that already exists (the same key, the same idea in other words, or the same change for a model) does not go
# in again: adiciona(), which porta_probes.py and decidir_sem_jogo.py call too, gives the ID of each new entry.
# TEMPOS_OFFSET: the count of lines of tempos.tsv at the start of the round, for the rule of the slow step.
# Env: SNX_MELHORIAS_MODELO (default qwen3.8:27b: the order of the other steps, oc.em_cascata, Fernando 2026-11-06.
# First the free online models of opencode, then this local model, then Opus. A "claude/" name asks only Claude Code.
# On 2026-11-04 huihui_ai/qwen3.5-abliterated:27b alone waited 49 min for memory and gave vague ideas. "nenhum" for no
# model).
# Prints one line for each new entry. On an error it prints one line that starts with "melhorias: erro" and exits 1:
# the caller writes that line into the round report and the round continues.
import fcntl, glob, json, os, re, statistics, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import arquiva_melhorias  # noqa: E402
# the arguments come in the __main__ block at the end: porta_probes.py and decidir_sem_jogo.py import adiciona()
run = md = rodadas = offset = None
errors = []

HEADER = """# Melhorias do pipeline

No fim de cada rodada automatica, o melhorias.py escreve entradas novas, e o aplica_melhoria.py implementa a entrada
aberta mais antiga: um patch do modelo, a sintaxe e o testa-pipeline.sh, e o commit so quando tudo passa. Uma entrada
que comeca com "decidir" espera o Fernando. Uma sessao do Claude Code tambem pode implementar uma entrada. Para agir numa entrada: leia a evidencia, mude o arquivo que ela da, rode
./testa-pipeline.sh, faca o commit e mude o estado para feita (com o hash) ou descartada (com o motivo).

"""


def rel(path):
    """A path in the logcls folder relative to it, another path whole."""
    path = os.path.abspath(path)
    return os.path.relpath(path, HERE) if path.startswith(HERE + os.sep) else path


def read_lines(path):
    try:
        return open(path, encoding="utf-8", errors="replace").read().split("\n")
    except OSError:
        return []


def report(r):
    """[(line number, text)] of the report of a round, the text with no "- HH:MM:SS"."""
    out = []
    for i, l in enumerate(read_lines(os.path.join(r, "relatorio.md")), 1):
        m = re.match(r"^- \d\d:\d\d:\d\d (.*)", l)
        if m:
            out.append((i, m.group(1)))
    return out


def norm(t):
    t = t.lower()
    t = re.sub(r"/users/[^ )]*|~/[^ )]*", "PATH", t)
    t = re.sub(r"\b0x[0-9a-f]+\b|\b[0-9a-f]{7,}\b", "N", t)
    t = re.sub(r"\d+(?:[.,]\d+)?", "N", t)
    return re.sub(r"\s+", " ", t).strip()


STOP = set("a o e de do da das dos em no na nos nas um uma para por com sem que se the of to and in on for is it as at "
           "by be or an this that with from each not no".split())


def words(t):
    return {w for w in re.findall(r"[a-z0-9_.]+", norm(t)) if len(w) > 2 and w not in STOP}


def same_idea(a, b):
    """True when two ideas are the same in other words: the same file and most words the same."""
    wa, wb = words(a["ideia"] + " " + a.get("mudanca", "")), words(b["ideia"] + " " + b.get("mudanca", ""))
    if not wa or not wb:
        return False
    j = len(wa & wb) / len(wa | wb)
    # the idea alone too: a long change diluted the words, and the idea of M086 came again as M097 (2026-11-04)
    ia, ib = words(a["ideia"]), words(b["ideia"])
    ji = len(ia & ib) / len(ia | ib) if ia and ib else 0
    return j >= 0.7 or ji >= 0.6 or (a.get("arquivo") == b.get("arquivo") and j >= 0.4)


def platform_of(r):
    try:
        return open(os.path.join(r, "plataforma.txt")).read().strip()
    except OSError:
        return ""


def rounds_same_platform():
    plat = platform_of(run)
    rs = sorted(d.rstrip("/") for d in glob.glob(os.path.join(rodadas, "*/")))
    return [r for r in rs if platform_of(r) == plat and r <= run]


def entry(key, ideia, arquivo, evidencia, mudanca, origem):
    return {"chave": key, "ideia": ideia, "arquivo": arquivo, "evidencia": evidencia, "mudanca": mudanca,
            "origem": origem}


# ---- the rules
LAB = [  # (pattern of a report line, file to change, change)
    (r"PAROU: o analista", "classify.py",
     "dar ao analista uma segunda tentativa com outro modelo leve antes de parar a rodada"),
    (r"PAROU: o planejador", "plan.py", "tentar o planejador com o modelo local seguinte antes de parar a rodada"),
    (r"PAROU: o jogo nao rodou|PAROU: a etapa 1 nao pegou|pre-voo", "lib/jogar.sh, etapas/auto.sh",
     "conferir o iPhone (desbloqueado, Wi-Fi, app da base) antes da rodada, e dizer no relatorio qual conferencia falhou"),
    (r"nao aplica", "lib/historico.sh",
     "refazer o contexto do patch (ajusta_contexto) contra a base desta rodada antes de aplicar, e dizer qual hunk falhou"),
    (r"nao compila|build de", "check_compile.py",
     "conferir com o check_compile.py antes do build longo, e dar a primeira linha do erro no relatorio"),
    (r"nao instalou|ficou de fora", "lib/historico.sh",
     "parar a rodada com o motivo quando uma probe ou o app da base fica de fora, em vez de seguir sem ela"),
    (r"PAROU", "etapas/auto.sh", "achar a causa da parada e mudar a etapa para que ela nao pare a rodada por isso"),
]


def rule_lab(rep):
    out = []
    for n, t in rep:
        if not re.search(r"PAROU|nao aplica|nao compila|nao instalou|ficou de fora|build de", t):
            continue
        # a patch that does not apply because the generator gave wrong lines is the generator's: 8a writes it again
        if "o gerador escreve de novo" in t:
            continue
        for pat, f, change in LAB:
            if re.search(pat, t):
                key = "lab:" + norm(re.sub(r"^[0-9a-z]+\. [^:]*: ", "", t))[:70]
                out.append(entry(key, "uma etapa falhou por causa do lab, nao do jogo: %s" % t[:160], f,
                                 "%s:%d" % (rel(os.path.join(run, "relatorio.md")), n), change, "regra lab"))
                break
    return out


def plan_files(r, n=1):
    """The files of the first n places of the plan of a round, in order."""
    try:
        pl = json.load(open(os.path.join(r, "plano.json"))).get("places") or []
        return [x.get("file") for x in pl[:n] if x.get("file")]
    except (OSError, ValueError, AttributeError):
        return []


def plan_first(r):
    f = plan_files(r)
    return f[0] if f else None


def rule_same_plan():
    rs = [r for r in rounds_same_platform() if os.path.exists(os.path.join(r, "plano.json"))][-3:]
    if len(rs) < 3 or rs[-1] != run:
        return []
    # a file in the first two places of each plan: the order of the places changes from plan to plan (2026-11-02: cmd.c
    # and surface.c in 4 rounds of the Z-A, in both orders)
    common = set(plan_files(rs[0], 2))
    for r in rs[1:]:
        common &= set(plan_files(r, 2))
    if not common:
        return []
    f = ", ".join(sorted(common))
    # one entry for the failure, with all the files: the same idea for each file is one idea
    return [entry("plano-repetido:" + norm(failure_sig(run))[:60], "tres rodadas seguidas com o mesmo lugar no inicio do plano (%s)" % f,
                  "plan.py", "%s:1 (places[0] e [1] nas rodadas %s)" % (rel(os.path.join(run, "plano.json")),
                                                                       ", ".join(os.path.basename(r) for r in rs)),
                  "dar ao planejador os planos de antes da mesma falha com o veredito de cada um, e pedir um fato novo "
                  "quando o plano volta a um lugar que o jogo ja refutou", "regra plano repetido")]


def patch_files(r):
    out = {}
    for p in glob.glob(os.path.join(r, "patch-*.diff")):
        b = os.path.basename(p)
        if b.startswith(("patch-antes-da-revisao-", "patch-nao-aplica-", "patch-reply")):
            continue
        fs = set(re.findall(r"^\+\+\+ b/(\S+)", open(p, encoding="utf-8", errors="replace").read(), re.M))
        if fs:
            out[b] = fs
    return out


def failure_sig(r):
    try:
        return re.sub(r"\+[0-9a-f]+\b", "", json.load(open(os.path.join(r, "scan.json"))).get("signature") or "")
    except (OSError, ValueError):
        return ""


def rule_patches_off_plan():
    ps = patch_files(run)
    first = plan_first(run)
    if len(ps) < 2 or not first:
        return []
    allf = set().union(*ps.values())
    if len(allf) != 1 or first in allf:
        return []
    f = next(iter(allf))
    return [entry("patches-fora-do-plano:" + f, "todos os patches da rodada mudam so %s, e o plano deu primeiro %s" % (f, first),
                  "gen_patch.py", "%s:1 (e %s)" % (rel(os.path.join(run, "plano.json")), ", ".join(sorted(ps))),
                  "mandar o gerador comecar pelo primeiro lugar do plano, ou fazer o planejador por primeiro o lugar "
                  "onde os geradores mexem", "regra patches fora do plano")]


def rule_reviewer(rep):
    revs = [(n, t) for n, t in rep if re.match(r"7v\. revisor .*, patch do ", t)]
    if len(revs) < 2 or not all(": PROBLEMA" in t for _, t in revs):
        return []
    who = sorted({m.group(1) for _, t in revs if (m := re.search(r"PROBLEMA \(([^)]+)\)", t))})
    return [entry("revisor-recusa-tudo:" + ",".join(who), "o revisor recusou todos os %d patches da rodada (%s)" % (
                  len(revs), ", ".join(who)), "validate_step.py",
                  "%s:%d" % (rel(os.path.join(run, "relatorio.md")), revs[0][0]),
                  "comparar as recusas deste revisor com os vereditos do jogo dos mesmos patches (a fila de candidatos), "
                  "e trocar o revisor ou a pergunta quando ele recusa patches que o jogo aprovou", "regra revisor")]


# UNCLASSIFIED (2026-11-15, the automatic-session plan, part B): the analyst runs the rules only, so a failure that no
# rule matches needs a new rule in classify.py. One entry for each signature

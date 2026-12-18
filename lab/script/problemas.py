#!/usr/bin/env python3
# problemas.py: one record of the problems of each game on each cell (M1302, 2026-11-25). A cell is a target and a
# Switch generation: macos, macos-sw2, ios, ios-sw2, sim, sim-sw2. Each base run of a round adds one line to
# problemas.tsv (etapas/auto.sh, step 2). The state of a problem comes from the lines, never from a hand edit.
#   problemas.py registra RUN TARGET SW2 GAME SRC    one line from RUN/scan.json, the base of SRC and RUN/fonte.txt
#   problemas.py tabela [GAME]                        Markdown: each problem with its cell, dates, count and state
#   problemas.py exige SHA ORIGIN FILE...            (M1303) the cells that a commit must run on, into verificar.tsv
#   problemas.py verifica                             (M1303) Markdown: each commit and its result on each cell
# The files stay in the main tree of logcls (the worktree of a night pass has links to it). SNX_PROBLEMAS and
# SNX_VERIFICAR replace the paths, SNX_REPO_PRINCIPAL the ScarletNX repository, for a test.
import json, os, re, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
CAMPOS = ["data", "celula", "jogo", "resultado", "assinatura", "base", "fonte"]
MATRIZ = ["macos", "macos-sw2", "ios", "ios-sw2"]
BOM = "no failure logged"


def principal():
    r = subprocess.run(["git", "-C", HERE, "worktree", "list", "--porcelain"], capture_output=True, text=True)
    m = re.match(r"worktree (.*)", r.stdout)
    return m.group(1) if m else HERE


def caminho(env, nome):
    return os.environ.get(env) or os.path.join(principal(), nome)


def repo():
    return os.environ.get("SNX_REPO_PRINCIPAL") or os.path.expanduser("~/Documents/ScarletNX")


def celula(target, sw2):
    return target + ("-sw2" if sw2 == "1" else "")


def linhas(path, campos):
    if not os.path.exists(path):
        return []
    out = []
    for l in open(path, encoding="utf-8"):
        p = l.rstrip("\n").split("\t")
        if len(p) == len(campos) and p[0] != campos[0]:
            out.append(dict(zip(campos, p)))
    return out


def acrescenta(path, campos, valores):
    novo = not os.path.exists(path)
    with open(path, "a", encoding="utf-8") as f:
        if novo:
            f.write("\t".join(campos) + "\n")
        f.write("\t".join(v.replace("\t", " ").replace("\n", " ") for v in valores) + "\n")


def registra(run, target, sw2, jogo, src):
    scan = json.load(open(os.path.join(run, "scan.json"), encoding="utf-8"))
    fonte = open(os.path.join(run, "fonte.txt"), encoding="utf-8").read().strip() \
        if os.path.exists(os.path.join(run, "fonte.txt")) else run
    path = caminho("SNX_PROBLEMAS", "problemas.tsv")
    if any(o["fonte"] == fonte for o in linhas(path, CAMPOS)):
        return  # a later round of the same pass reads the same base log
    base = subprocess.run(["git", "-C", src, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    acrescenta(path, CAMPOS, [time.strftime("%Y-%m-%d %H:%M"), celula(target, sw2), jogo, scan.get("outcome") or "?",
                              scan.get("signature") or "", base, fonte])


def chave(o):
    return o["assinatura"] or o["resultado"]


def tabela(jogo=None):
    obs = [o for o in linhas(caminho("SNX_PROBLEMAS", "problemas.tsv"), CAMPOS) if not jogo or o["jogo"] == jogo]
    estados = {}
    for o in obs:   # in the order of the file, so the last line of a cell is its state now
        for k, e in estados.items():
            if k[:2] == (o["celula"], o["jogo"]) and k[2] != chave(o) and e["estado"] in ("aberto", "regrediu"):
                e["estado"] = "corrigido"
        if o["resultado"] == BOM:
            continue
        e = estados.setdefault((o["celula"], o["jogo"], chave(o)), {"primeira": o["data"], "vezes": 0, "estado": "aberto"})
        if e["estado"] == "corrigido":
            e["estado"] = "regrediu"
        e["ultima"], e["vezes"] = o["data"], e["vezes"] + 1
    print("| Jogo | Celula | Problema | Primeira | Ultima | Vezes | Estado |\n|---|---|---|---|---|---|---|")
    for (c, j, k), e in sorted(estados.items(), key=lambda x: (x[0][1], x[0][0], x[1]["primeira"])):
        print("| %s | %s | %s | %s | %s | %d | %s |" % (j, c, k[:120].replace("|", "/"), e["primeira"], e["ultima"],
                                                      e["vezes"], e["estado"]))


V_CAMPOS = ["data", "sha", "origem", "celulas"]


def so_ios(f):
    return re.search(r"(^|[/_.-])ios([/_.-]|$)", f, re.I) is not None


def exige(sha, origem, arquivos):
    alvos = [c for c in MATRIZ if c != origem and (c.startswith("ios") or not all(so_ios(f) for f in arquivos))]
    if alvos:
        acrescenta(caminho("SNX_VERIFICAR", "verificar.tsv"), V_CAMPOS,
                   [time.strftime("%Y-%m-%d %H:%M"), sha, origem, ",".join(alvos)])
    print(" ".join(alvos))


def contem(sha, base):
    if not base:
        return None
    r = subprocess.run(["git", "-C", repo(), "merge-base", "--is-ancestor", sha, base], capture_output=True)
    return {0: True, 1: False}.get(r.returncode)


def compara(antes, depois):
    if antes is None:
        return "sem base"
    a, d = antes["resultado"] == BOM, depois["resultado"] == BOM
    if a and not d:
        return "piorou"
    if d and not a:
        return "melhorou"
    return "igual" if chave(antes) == chave(depois) else "mudou"


def verifica():
    obs = linhas(caminho("SNX_PROBLEMAS", "problemas.tsv"), CAMPOS)
    print("| Commit | Origem | Celula | Resultado |\n|---|---|---|---|")
    for v in linhas(caminho("SNX_VERIFICAR", "verificar.tsv"), V_CAMPOS):
        for c in v["celulas"].split(","):
            res, ultimo = [], {}
            for o in (o for o in obs if o["celula"] == c):
                dentro = contem(v["sha"], o["base"])
                if dentro is False:
                    ultimo[o["jogo"]] = o
                elif dentro and o["jogo"] not in [r[0] for r in res]:
                    res.append((o["jogo"], compara(ultimo.get(o["jogo"]), o)))
            txt = ", ".join("%s %s" % r for r in res) or "pendente"
            if any(r[1] == "piorou" for r in res):
                txt = "PIOROU: " + txt
            print("| %s | %s | %s | %s |" % (v["sha"][:9], v["origem"], c, txt))


if __name__ == "__main__":
    a = sys.argv[1:]
    if a[:1] == ["registra"] and len(a) == 6:
        registra(*a[1:])
    elif a[:1] == ["tabela"] and len(a) <= 2:
        tabela(*a[1:])
    elif a[:1] == ["exige"] and len(a) >= 4:
        exige(a[1], a[2], a[3:])
    elif a == ["verifica"]:
        verifica()
    else:
        sys.exit(__doc__ or "uso: problemas.py registra|tabela|exige|verifica ...")

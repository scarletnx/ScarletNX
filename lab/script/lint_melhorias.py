#!/usr/bin/env python3
# lint_melhorias.py [--seco] [MELHORIAS_MD] | --teste (M1248): limpa o MELHORIAS.md sem chamar modelo.
# (1) Uma entrada aberta sem campo "arquivo" com um caminho que existe (ou que comeca com "novo"), ou sem campo
# "mudanca", vira "decidir (lint: falta arquivo)" ou "decidir (lint: falta mudanca)" e vai para o MELHORIAS-DECIDIR.md.
# (2) Duas entradas abertas de modelo com o mesmo arquivo e ideia parecida (difflib >= 0.8) ficam numa so: a mais
# antiga recebe a evidencia da outra, e a outra vira descartada ("repetida de MNNN").
# --seco mostra o que mudaria, sem gravar.
import difflib
import fcntl
import os
import re
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
ENTRY = re.compile(r"^- \*\*(M\d+)\*\*, aberta(?:[^:]*)?: (.*)$")
RAIZES = [HERE, os.path.expanduser("~/Documents/ScarletNX/lab/main"), os.path.expanduser("~")]
LIMITE = 0.8


def entradas(texto):
    """-> (cabecalho, [bloco]): each block is the list of lines of one entry, of any state."""
    linhas = texto.split("\n")
    blocos, cab = [], []
    for l in linhas:
        if re.match(r"^- \*\*M\d+\*\*", l):
            blocos.append([l])
        elif blocos and (l.startswith("  ") or not l.strip()):
            blocos[-1].append(l)
        elif blocos:
            blocos.append([l])   # a line out of an entry stays where it is
        else:
            cab.append(l)
    return cab, blocos


def campo(bloco, nome):
    for l in bloco[1:]:
        m = re.match(r"^  - %s: (.*)$" % nome, l)
        if m:
            return m.group(1)
    return ""


def aberta(bloco):
    m = ENTRY.match(bloco[0])
    return m if m and not m.group(2).startswith("decidir") else None


def de_modelo(bloco):
    return campo(bloco, "origem").startswith("modelo")


def caminho_existe(texto):
    if re.match(r"^\s*novo\b", texto, re.I):
        return True
    for tok in re.findall(r"[\w./~+-]+\.[a-z]{1,4}\b|[\w~./-]+/[\w./-]+", texto):
        for r in RAIZES:
            if os.path.exists(os.path.join(r, os.path.expanduser(tok))):
                return True
    return False


def motivo_falta(bloco):
    if not caminho_existe(campo(bloco, "arquivo")):
        return "lint: falta arquivo"
    if not campo(bloco, "mudanca").strip():
        return "lint: falta mudanca"
    return ""


def parecida(a, b):
    return difflib.SequenceMatcher(None, a, b).ratio() >= LIMITE


def lint(texto):
    """-> (novo_texto, [(numero, o_que)])."""
    cab, blocos = entradas(texto)
    feito = []
    vistos = []   # (bloco, numero, arquivo, ideia) of the kept model entries
    for b in blocos:
        m = aberta(b)
        if not m:
            continue
        num, ideia = re.match(r"^- \*\*(M\d+)\*\*", b[0]).group(1), m.group(2)
        falta = motivo_falta(b)
        if falta:
            b[0] = "- **%s**, aberta: decidir (falta: %s): %s" % (num, falta, ideia)
            feito.append((num, falta))
            continue
        if not de_modelo(b):
            continue
        arq = campo(b, "arquivo")
        orig = next((v for v in vistos if v[2] == arq and parecida(v[3], ideia)), None)
        if orig:
            ev = campo(b, "evidencia")
            if ev:
                i = next((i for i, l in enumerate(orig[0]) if l.startswith("  - evidencia: ")), None)
                if i is None:
                    orig[0].insert(1, "  - evidencia: " + num + ": " + ev)
                else:
                    orig[0][i] += " | " + num + ": " + ev
            b[0] = "- **%s**, descartada (lint: repetida de %s): %s" % (num, orig[1], ideia)
            feito.append((num, "repetida de " + orig[1]))
        else:
            vistos.append((b, num, arq, ideia))
    saida = "\n".join(cab + [l for b in blocos for l in b])
    return saida, feito


def detalhe_arquivo(texto, num):
    for b in entradas(texto)[1]:
        if b[0].startswith("- **%s**" % num):
            arq = campo(b, "arquivo").strip()
            return " (nao existe: %s)" % arq[:80] if arq else " (campo 'arquivo' vazio)"
    return ""


def main(md, seco):
    lock = None
    if not seco:
        lock = open(os.path.realpath(md) + ".lock", "w")
        fcntl.flock(lock, fcntl.LOCK_EX)
    try:
        velho = open(md, encoding="utf-8").read()
        novo, feito = lint(velho)
        for num, o in feito:
            extra = detalhe_arquivo(velho, num) if o == "lint: falta arquivo" else ""
            print("%s: %s%s" % (num, o, extra))
        print("lint_melhorias: %d entrada(s)%s" % (len(feito), " (seco, nada gravado)" if seco else ""))
        if seco or not feito:
            return
        fd, tmp = tempfile.mkstemp(dir=os.path.dirname(os.path.realpath(md)), prefix=".lint.")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(novo)
        os.replace(tmp, os.path.realpath(md))
    finally:
        if lock:
            lock.close()
    import arquiva_melhorias
    arquiva_melhorias.arquiva(md)


def teste():
    t = ("# x\n\n"
         "- **M001**, aberta: boa\n  - arquivo: lint_melhorias.py\n  - mudanca: x\n  - origem: modelo a\n"
         "- **M002**, aberta: sem arquivo\n  - arquivo: nao/existe/aqui.zz\n  - mudanca: x\n  - origem: modelo a\n"
         "- **M003**, aberta: sem mudanca\n  - arquivo: lint_melhorias.py\n  - origem: sessao\n"
         "- **M004**, aberta: boa de novo\n  - arquivo: lint_melhorias.py\n  - evidencia: ev4\n  - mudanca: y\n  - origem: modelo b\n"
         "- **M005**, aberta: novo arquivo\n  - arquivo: novo tas.py\n  - mudanca: z\n  - origem: sessao\n"
         "- **M006**, aberta: decidir (falta: x): fica\n  - arquivo: nada\n")
    novo, feito = lint(t)
    assert feito == [("M002", "lint: falta arquivo"), ("M003", "lint: falta mudanca")], feito
    assert "- **M002**, aberta: decidir (falta: lint: falta arquivo): sem arquivo" in novo
    t2 = t.replace("boa de novo", "boa").replace("M002", "M902").replace("M003", "M903")
    novo, feito = lint(t2)
    assert ("M004", "repetida de M001") in feito, feito
    assert "- **M004**, descartada (lint: repetida de M001): boa" in novo
    assert "ev4" in novo.split("**M004**")[0], novo   # the evidence went to M001
    assert "- **M005**, aberta: novo arquivo" in novo and "- **M006**, aberta: decidir (falta: x): fica" in novo
    d = tempfile.mkdtemp()
    md = os.path.join(d, "MELHORIAS.md")
    open(md, "w").write(t)
    import contextlib, io
    with contextlib.redirect_stdout(io.StringIO()):
        main(md, False)
    assert "M002" in open(os.path.join(d, "MELHORIAS-DECIDIR.md")).read()
    assert "M002" not in open(md).read()
    print("lint_melhorias.py: teste OK")


if __name__ == "__main__":
    a = sys.argv[1:]
    if a == ["--teste"]:
        teste()
    else:
        seco = "--seco" in a
        a = [x for x in a if x != "--seco"]
        main(a[0] if a else os.path.join(HERE, "MELHORIAS.md"), seco)

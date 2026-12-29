#!/usr/bin/env python3
# arquiva_melhorias.py MELHORIAS_MD | --teste: move each entry that is feita to MELHORIAS-FEITAS.md and each entry that
# is descartada to MELHORIAS-DESCARTADAS.md, beside MELHORIAS_MD (Fernando, 2026-11-06: the open entries alone in
# MELHORIAS.md, so that a reader gets less text). The entries keep their text and their order. aplica_melhoria.py calls
# arquiva() after it marks an entry. melhorias.py reads the files too, for the next number and for the duplicates.
# An open entry whose idea starts with "decidir" goes to MELHORIAS-DECIDIR.md (Fernando, 2026-11-06): it waits for his
# choice in option 8 of the menu (decidir.py), and decidir.py moves it back to MELHORIAS.md with the chosen approach.
import fcntl
import os
import re
import sys
import tempfile

ENTRY = re.compile(r"^- \*\*M\d+\*\*, (aberta|feita|descartada)\b(?:[^:]*: (decidir))?", re.I)
ARQUIVOS = {"feita": "MELHORIAS-FEITAS.md", "descartada": "MELHORIAS-DESCARTADAS.md", "decidir": "MELHORIAS-DECIDIR.md"}
TITULOS = {"feita": "# Melhorias feitas\n\nAs entradas feitas do MELHORIAS.md, que o arquiva_melhorias.py move para aqui.\n\n",
           "descartada": "# Melhorias descartadas\n\nAs entradas descartadas do MELHORIAS.md, que o arquiva_melhorias.py move "
                         "para aqui. Para abrir uma de novo, mova o bloco para o MELHORIAS.md com o estado aberta.\n\n",
           "decidir": "# Melhorias a decidir\n\nAs entradas abertas que comecam com \"decidir\". Elas esperam o Fernando: a "
                      "opcao 8 do menu, \"Decidir melhorias\" (decidir.py), da as abordagens e volta a escolhida para o "
                      "MELHORIAS.md.\n\n"}


def caminhos(md):
    """The two archive files beside md."""
    d = os.path.dirname(os.path.realpath(md))
    return [os.path.join(d, f) for f in ARQUIVOS.values()]


def escreve(path, text):
    # the night worktree has a link in place of the list (lib/noite-wt.sh): os.replace on the link puts a file there
    path = os.path.realpath(path)
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(path), prefix=".arquiva.")
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(tmp, path)


def arquiva(md, travado=False):
    """Move the feita and descartada entries of md. travado: the caller holds md.lock. -> the number of moved entries."""
    lock = None
    if not travado:
        lock = open(os.path.realpath(md) + ".lock", "w")
        fcntl.flock(lock, fcntl.LOCK_EX)
    try:
        fica, sai, estado = [], {k: [] for k in ARQUIVOS}, None
        for l in open(md, encoding="utf-8").read().split("\n"):
            m = ENTRY.match(l)
            if m:
                estado = "decidir" if m.group(1) == "aberta" and m.group(2) else m.group(1)
            elif not l.startswith("  "):
                estado = None   # a line out of an entry (the header, a blank line) stays
            (sai[estado] if estado in sai else fica).append(l)
        n = sum(1 for k in sai for l in sai[k] if ENTRY.match(l))
        if not n:
            return 0
        d = os.path.dirname(os.path.realpath(md))
        for k, linhas in sai.items():
            if not linhas:
                continue
            p = os.path.join(d, ARQUIVOS[k])
            velho = open(p, encoding="utf-8").read() if os.path.exists(p) else TITULOS[k]
            escreve(p, velho.rstrip("\n") + "\n" + "\n".join(linhas).strip("\n") + "\n")
        escreve(md, "\n".join(fica).rstrip("\n") + "\n")
        # Fernando, 2026-11-25: the board of Parallel Code is out of use, so KANBAN.md is not rebuilt here.
        return n
    finally:
        if lock:
            lock.close()


def teste():
    d = tempfile.mkdtemp()
    md = os.path.join(d, "MELHORIAS.md")
    open(md, "w").write("# x\n\ntexto\n\n- **M001**, feita (commit a): um\n  - arquivo: a.sh\n"
                        "- **M002**, aberta: dois\n  - arquivo: b.sh\n- **M003**, descartada: tres\n  - motivo: c\n"
                        "- **M004**, aberta: quatro\n")
    assert arquiva(md) == 2
    t = open(md).read()
    assert t == "# x\n\ntexto\n\n- **M002**, aberta: dois\n  - arquivo: b.sh\n- **M004**, aberta: quatro\n", t
    f = open(os.path.join(d, ARQUIVOS["feita"])).read()
    assert f.endswith("- **M001**, feita (commit a): um\n  - arquivo: a.sh\n"), f
    assert "- **M003**, descartada: tres\n  - motivo: c\n" in open(os.path.join(d, ARQUIVOS["descartada"])).read()
    open(md, "a").write("- **M005**, feita: cinco\n")
    assert arquiva(md) == 1 and arquiva(md) == 0
    assert open(os.path.join(d, ARQUIVOS["feita"])).read().endswith("  - arquivo: a.sh\n- **M005**, feita: cinco\n")
    open(md, "a").write("- **M006**, aberta: decidir: seis\n  - arquivo: c.sh\n- **M007**, aberta: sete, decidir depois\n")
    assert arquiva(md) == 1
    assert "- **M006**, aberta: decidir: seis\n  - arquivo: c.sh\n" in open(os.path.join(d, ARQUIVOS["decidir"])).read()
    assert "M006" not in open(md).read() and "M007" in open(md).read()
    print("arquiva_melhorias: ok")


if __name__ == "__main__":
    if sys.argv[1:] == ["--teste"]:
        teste()
    elif len(sys.argv) == 2:
        print("arquiva_melhorias: %d entrada(s) movida(s)" % arquiva(sys.argv[1]))
    else:
        sys.exit("uso: arquiva_melhorias.py MELHORIAS_MD | --teste")

#!/usr/bin/env python3
# teste_main.py MELHORIAS_MD CASO...: one MELHORIAS.md entry for a testa-pipeline.sh that fails on the clean main tree
# (plan autonomia, step 1, 2026-11-20). melhorias-paralelo.sh calls it before it stops the pass. No model merges the
# entry (SNX_MELHORIAS_MODELO=nenhum). The key has the date, so the same case on another day gets a new entry.
# The file of the entry is the files of the last commit, the most likely cause. A person or a session fixes it.
# Prints the id of the new entry, or nothing when an entry of today has the key.
import os, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
os.environ["SNX_MELHORIAS_MODELO"] = "nenhum"
sys.path.insert(0, HERE)
import melhorias  # noqa: E402


def main(md, casos):
    hoje = time.strftime("%Y-%m-%d")
    chave = "teste-main:%s:%s" % (",".join(casos), hoje)
    last = subprocess.run(["git", "-C", HERE, "log", "-1", "--format=%h %s", "--name-only"], capture_output=True,
                          text=True).stdout.strip().split("\n")
    head, files = (last[0] if last else "?"), [f for f in last[1:] if f.strip()]
    rel = ", ".join(files[:3]) or "testa-pipeline.sh"
    ideia = "o testa-pipeline.sh falha no main limpo (%s), e a passada nao comeca" % ", ".join(casos)
    ev = "testa-pipeline.sh no main %s: FALHOU %s" % (head, ", ".join(casos))
    mud = ("achar o commit que quebrou o caso (o ultimo commit e %s) e corrigir o codigo ou o caso. Rodar "
           "testa-pipeline.sh antes do commit" % head)

    def block(n):
        return ("- **M%d**, aberta: %s\n  - data: %s\n  - rodada: nenhuma (teste_main.py, melhorias-paralelo.sh)\n"
                "  - arquivo: %s\n  - evidencia: %s\n  - mudanca: %s\n  - origem: pipeline (teste_main.py)\n"
                "  - chave: %s\n  - prioridade: 10\n  - categoria: Script\n" % (n, ideia, hoje, rel, ev, mud, chave))
    added = melhorias.adiciona(md, [{"chave": chave, "ideia": ideia, "arquivo": rel, "evidencia": ev,
                                     "mudanca": mud, "origem": "pipeline (teste_main.py)", "render": block}])
    if added:
        print("M%s" % added[0]["id"])


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit("uso: teste_main.py MELHORIAS_MD CASO...")
    main(os.path.abspath(sys.argv[1]), sys.argv[2:])

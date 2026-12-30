#!/usr/bin/env python3
"""Compara os modelos que o opencode lista agora com a lista FREE do oc.py.

Não muda oc.py. Escreve novos-modelos.md ao lado deste arquivo, com:
- modelos que o opencode lista e a lista não tem (você decide se entram);
- modelos da lista que o opencode não lista mais (podem ter sumido).

O opencode não informa o plano. Confira o preço de cada provedor novo antes de adicionar.

Uso:
    python3 atualizar_lista.py
"""

import collections
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SAIDA = os.path.join(HERE, "novos-modelos.md")


def modelos_opencode():
    r = subprocess.run(["opencode", "models"], capture_output=True, text=True, timeout=120)
    if r.returncode:
        raise SystemExit("opencode models falhou: " + r.stderr.strip()[-200:])
    return [l.strip() for l in r.stdout.splitlines() if "/" in l.strip()]


def provedor(modelo):
    return modelo.split("/", 1)[0]


def main():
    sys.path.insert(0, HERE)
    import oc  # carrega FREE, GO e APINEX; o self-test só roda com --self-test

    listados = modelos_opencode()
    listados_set = set(listados)
    conhecidos = set(oc.FREE)
    provedores_listados = {provedor(m) for m in listados}

    novos = [m for m in listados if m not in conhecidos]
    claude = [m for m in novos if "claude" in m.lower()]  # Claude fica desligado (CLAUDE.md, 2026-11-17)
    sem_claude = [m for m in novos if m not in claude]
    conhecidos_prov = {provedor(m) for m in oc.FREE}
    provedores_fora = collections.Counter(provedor(m) for m in sem_claude if provedor(m) not in conhecidos_prov)
    de_casa = [m for m in sem_claude if provedor(m) in conhecidos_prov]
    com_free = sorted(m for m in de_casa if "free" in m.lower())
    outros = sorted(m for m in de_casa if "free" not in m.lower())
    sumiram = [m for m in oc.FREE if provedor(m) in provedores_listados and m not in listados_set]

    data = time.strftime("%Y-%m-%d %H:%M")
    linhas = [
        f"# Modelos novos e sumidos ({data})",
        "",
        f"O opencode lista {len(listados)} modelos. A lista FREE tem {len(oc.FREE)}.",
        "O opencode não informa o plano. Confira o preço antes de adicionar um modelo novo.",
        "",
        f"## Provedores novos, sem nenhum modelo na lista ({len(provedores_fora)})",
        "",
    ]
    linhas += [f"- {p} ({n} modelos)" for p, n in sorted(provedores_fora.items())]
    linhas += ["", f"## Modelos novos de provedores já usados, com 'free' no nome ({len(com_free)})", ""]
    linhas += [f"- {m}" for m in com_free]
    linhas += ["", f"<details><summary>Outros modelos novos de provedores já usados ({len(outros)})</summary>", ""]
    linhas += [f"- {m}" for m in outros]
    linhas += ["", "</details>", "", f"## Claude, fora por política ({len(claude)})", ""]
    linhas += [f"- {m}" for m in claude]
    linhas += ["", f"## Sumiram do opencode ({len(sumiram)})", ""]
    linhas += [f"- {m}" for m in sumiram]

    tmp = SAIDA + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write("\n".join(linhas) + "\n")
    os.replace(tmp, SAIDA)

    print(f"Listados: {len(listados)}. Novos: {len(novos)}. Com 'free': {len(com_free)}. Sumiram: {len(sumiram)}.")
    print(f"Relatório: {SAIDA}")


if __name__ == "__main__":
    main()

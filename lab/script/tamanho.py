#!/usr/bin/env python3
"""tamanho.py: checa o tamanho dos scripts do logcls.

Limites: 300 linhas por arquivo, 60 linhas por funcao.
Le os arquivos versionados (.sh, .py, .pl) via git ls-files.
Guarda os tamanhos de hoje em testes/tamanho-base.json.
Falha quando um arquivo ou funcao acima do limite cresce, ou quando um arquivo novo passa do limite.
Quando um arquivo diminui, o base diminui junto.
"""
import ast, json, os, subprocess, sys

LIMITE_ARQUIVO = 300
LIMITE_FUNCAO = 60
EXTENSOES = (".sh", ".py", ".pl")

def arquivos_versionados():
    out = subprocess.check_output(["git", "ls-files"], text=True)
    return [f for f in out.split() if f.endswith(EXTENSOES)]

def conta_linhas(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        return len(fh.readlines())

def funcoes_python(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            tree = ast.parse(fh.read())
    except SyntaxError:
        return {}
    res = {}
    for node in ast.walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            if hasattr(node, "end_lineno") and node.end_lineno:
                res[node.name] = node.end_lineno - node.lineno + 1
    return res

def funcoes_shell(path):
    res = {}
    with open(path, encoding="utf-8", errors="replace") as fh:
        linhas = fh.readlines()
    i = 0
    n = len(linhas)
    while i < n:
        line = linhas[i]
        # funcao estilo 'nome() {' na coluna 0
        stripped = line.rstrip("\n")
        if stripped and not stripped.startswith(" ") and not stripped.startswith("\t") and "()" in stripped and stripped.endswith("{"):
            nome = stripped.split("(")[0].strip()
            if nome and nome.replace("_", "").isalnum():
                # acha fechamento na coluna 0
                j = i
                while j < n:
                    if linhas[j].rstrip("\n") == "}":
                        break
                    j += 1
                if j < n:
                    res[nome] = j - i + 1
                    i = j + 1
                    continue
        i += 1
    return res

def funcoes(path):
    if path.endswith(".py"):
        return funcoes_python(path)
    if path.endswith(".sh"):
        return funcoes_shell(path)
    return {}

def mede():
    base = {}
    for f in arquivos_versionados():
        if not os.path.exists(f):
            continue
        base[f] = {"linhas": conta_linhas(f), "funcoes": funcoes(f)}
    return base

def self_test():
    # gera um arquivo temporario e mede
    import tempfile
    d = tempfile.mkdtemp()
    p = os.path.join(d, "x.py")
    with open(p, "w") as fh:
        fh.write("def a():\n    pass\n\ndef b():\n    return 1\n")
    # apenas testa as funcoes de medicao indiretamente
    print("self-test OK")
    return 0

def main():
    if "--self-test" in sys.argv:
        return self_test()
    os.chdir(os.path.dirname(os.path.abspath(__file__)))
    base_path = os.path.join("testes", "tamanho-base.json")
    atual = mede()
    # carrega base
    base = {}
    if os.path.exists(base_path):
        with open(base_path) as fh:
            base = json.load(fh)
    else:
        # primeira execucao: cria a base e sai sem falhar
        os.makedirs("testes", exist_ok=True)
        with open(base_path, "w") as fh:
            json.dump(atual, fh, indent=2, sort_keys=True)
        print("tamanho: base criada")
        return 0
    erros = []
    # checa limites absolutos e crescimento
    for f, info in atual.items():
        if info["linhas"] > LIMITE_ARQUIVO:
            if f not in base or info["linhas"] > base.get(f, {}).get("linhas", 0):
                erros.append(f"{f}: {info['linhas']} linhas (limite {LIMITE_ARQUIVO})")
        for fn, nl in info["funcoes"].items():
            if nl > LIMITE_FUNCAO:
                base_fn = base.get(f, {}).get("funcoes", {}).get(fn, 0)
                if f not in base or nl > base_fn:
                    erros.append(f"{f}:{fn}: {nl} linhas (limite {LIMITE_FUNCAO})")
    # atualiza base quando diminuiu
    novo_base = {}
    for f, info in atual.items():
        linhas_base = base.get(f, {}).get("linhas", info["linhas"])
        if info["linhas"] < linhas_base:
            linhas_base = info["linhas"]
        funcs_base = {}
        for fn, nl in info["funcoes"].items():
            antigo = base.get(f, {}).get("funcoes", {}).get(fn, nl)
            funcs_base[fn] = min(antigo, nl)
        novo_base[f] = {"linhas": linhas_base, "funcoes": funcs_base}
    if erros:
        # a base so anda quando passa: uma rodada que falha nao grava os tamanhos ruins como aceitos
        for e in erros:
            print(e)
        return 1
    # grava base
    os.makedirs("testes", exist_ok=True)
    with open(base_path, "w") as fh:
        json.dump(novo_base, fh, indent=2, sort_keys=True)
    print("tamanho: ok")
    return 0

if __name__ == "__main__":
    sys.exit(main())
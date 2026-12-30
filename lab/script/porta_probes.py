#!/usr/bin/env python3
# porta_probes.py TREE DIR [--categoria X] [--main MAIN]: the probes of DIR (probes/switch2, probes/ios...) that no longer apply on the
# ScarletNX worktree TREE get a port to its HEAD. A git apply -3 in a scratch worktree with no conflict writes the new
# patch into DIR. A probe with a conflict becomes an open MELHORIAS.md entry of high priority, with the conflicted files,
# for aplica_melhoria.py (which reads the ScarletNX trees). 2026-11-10 (Fernando, M700): the sw2-macos moved to main and
# 7 probes of probes/switch2 broke at once. The case probes-switch2 of testa-pipeline.sh then undid each entry.
# Prints one line for each probe that it touched. porta_probes.py --self-test checks it on a small repository.
# --main MAIN: also the probes of MAIN (probes/, no auto-*) with no copy in DIR that do not apply on TREE even with -C1.
# probe_patch gives them to TREE, and one broken probe made the case probes-switch2 fail for every patch. The port goes
# into DIR with the same name. The probe in MAIN does not change
import os, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)   # python3 -I does not put the folder of the script in sys.path
import melhorias  # noqa: E402


def git(cwd, *a):
    return subprocess.run(["git", "-C", cwd] + list(a), capture_output=True, text=True)


def applies(tree, patch, *extra):
    return git(tree, "apply", "--check", "--recount", *extra, patch).returncode == 0


def check_apply(tree, patch, *extra):
    """-> (ok: bool, output: str)"""
    r = git(tree, "apply", "--check", "--recount", *extra, patch)
    out = (r.stdout + r.stderr).strip()
    return r.returncode == 0, out


def port(tree, patch):
    """-> (new patch text, None), or (None, the conflicted files)."""
    head = git(tree, "rev-parse", "HEAD").stdout.strip()
    tmp = tempfile.mkdtemp(prefix="snx-porta-")
    w = os.path.join(tmp, "w")
    try:
        if git(tree, "worktree", "add", "-q", "--detach", w, head).returncode:
            return None, ["(a worktree temporaria nao foi criada)"]
        git(w, "apply", "-3", "--recount", patch)
        bad = [f for f in git(w, "diff", "--name-only", "--diff-filter=U").stdout.split() if f]
        if bad:
            return None, bad
        text = git(w, "diff", "HEAD").stdout
        return (text, None) if text.strip() else (None, ["(o merge de 3 vias nao deu nada)"])
    finally:
        git(tree, "worktree", "remove", "--force", w)
        try:
            os.rmdir(tmp)
        except OSError:
            pass


def entry(md, tree, d, name, bad, categoria):
    """An open entry for one probe with a conflict, once for each probe (its chave). -> its id, or None."""
    head = git(tree, "rev-parse", "--short=9", "HEAD").stdout.strip()
    chave = "porta:%s:%s" % (os.path.basename(d), name)   # no HEAD: HEAD moves with each pipeline commit, and a key with it added an entry each pass
    rel = os.path.relpath(os.path.join(d, name + ".patch"), os.path.dirname(md))
    ideia = ("Portar a probe %s para a %s (%s), porque ela nao aplica mais e o merge de 3 vias deu conflito." % (
        name, os.path.basename(tree), head))
    ev = "git apply -3 da probe em %s (%s) deixa conflito em: %s" % (tree, head, ", ".join(bad))
    mud = ("ler as funcoes desses arquivos em %s (a arvore do ScarletNX, so leitura), escrever o patch da probe para "
           "esse codigo, com o mesmo texto de log, e gravar em %s. git apply --check --recount na %s deve passar." % (
               tree, rel, os.path.basename(tree)))

    def block(n):
        return ("- **M%d**, aberta: %s\n  - data: %s\n  - rodada: nenhuma (porta_probes.py)\n  - arquivo: %s\n"
                "  - evidencia: %s\n  - mudanca: %s\n  - origem: pipeline (porta_probes.py)\n  - chave: %s\n"
                "  - prioridade: 5\n  - categoria: %s\n" % (n, ideia, time.strftime("%Y-%m-%d"), rel, ev, mud, chave,
                                                             categoria))
    # one function for the ID of every entry (melhorias.adiciona): its lock, the four files and the same change
    added = melhorias.adiciona(md, [{"chave": chave, "ideia": ideia, "arquivo": rel, "evidencia": ev, "mudanca": mud,
                                     "origem": "pipeline (porta_probes.py)", "render": block}])
    return added[0]["id"] if added else None


def entry_probe_falha(md, tree, d, name, patch_file, err_out, categoria):
    """An open entry of priority 9 for a probe that does not apply against the base."""
    head = git(tree, "rev-parse", "--short=9", "HEAD").stdout.strip()
    chave = "probe-falha:%s:%s:%s" % (os.path.basename(d), name, head)
    rel = os.path.relpath(patch_file, os.path.dirname(md))
    ideia = "Corrigir a probe %s para a %s (%s), porque ela nao aplica." % (
        name, os.path.basename(tree), head)
    ev = "git apply --check da probe %s em %s (%s) falhou:\n%s" % (
        name, os.path.basename(tree), head, err_out)
    mud = ("ler as funcoes afetadas em %s (so leitura), atualizar a probe %s para essa base "
           "e gravar em %s. git apply --check --recount na %s deve passar." % (
               tree, name, rel, os.path.basename(tree)))

    def block(n):
        return ("- **M%d**, aberta: %s\n  - data: %s\n  - rodada: nenhuma (porta_probes.py)\n  - arquivo: %s\n"
                "  - evidencia: %s\n  - mudanca: %s\n  - origem: pipeline (porta_probes.py)\n  - chave: %s\n"
                "  - prioridade: 9\n  - categoria: %s\n" % (
                    n, ideia, time.strftime("%Y-%m-%d"), rel, ev.replace("\n", "\n    "), mud, chave, categoria))

    added = melhorias.adiciona(md, [{"chave": chave, "ideia": ideia, "arquivo": rel, "evidencia": ev, "mudanca": mud,
                                     "origem": "pipeline (porta_probes.py)", "prioridade": 9, "categoria": categoria,
                                     "render": block}])
    return added[0]["id"] if added else None


def checa_probes(tree, d, categoria, md):
    """Check git apply --check on all probes in d.

    Opens priority 9 entry for any probe that fails.
    """
    todo = [(os.path.join(d, f), f) for f in sorted(os.listdir(d))
            if f.endswith(".patch") and not f.startswith("auto-")]
    for p, f in todo:
        name = f[:-6]
        ok, err = check_apply(tree, p)
        if not ok:
            n = entry_probe_falha(md, tree, d, name, p, err, categoria)
            print("checa_probes: %s falhou em %s%s" % (f, os.path.basename(tree), ", M%d aberta" % n if n else ""))


def main(tree, d, categoria, md, main_dir=None, so_checa=False):
    if so_checa:
        checa_probes(tree, d, categoria, md)
        return
    todo = [(os.path.join(d, f), f) for f in sorted(os.listdir(d)) if f.endswith(".patch")]
    if main_dir:
        # the same -C1 fallback as the case probes-switch2 and aplica_lab (etapas/medir.sh)
        for f in sorted(os.listdir(main_dir)):
            if f.endswith(".patch") and not f.startswith("auto-") and not os.path.exists(os.path.join(d, f)):
                if not applies(tree, os.path.join(main_dir, f), "-C1"):
                    todo.append((os.path.join(main_dir, f), f))
    for p, f in todo:
        name = f[:-6]
        if applies(tree, p):
            continue
        text, bad = port(tree, p)
        if text:
            p = os.path.join(d, f)   # only the port goes into DIR, never a probe of MAIN that did not port
            open(p, "w", encoding="utf-8").write(text)
            if not applies(tree, p):   # a patch that git made must apply where it made it
                raise SystemExit("porta_probes: %s portada, mas nao aplica na %s" % (f, tree))
            print("porta_probes: %s portada para a %s" % (f, os.path.basename(tree)))
        else:
            n = entry(md, tree, d, name, bad, categoria)
            print("porta_probes: %s com conflito em %s%s" % (f, ", ".join(bad), ", M%d aberta" % n if n else ""))


def self_test():
    tmp = tempfile.mkdtemp(prefix="snx-porta-test-")
    repo, d, md = os.path.join(tmp, "r"), os.path.join(tmp, "probes"), os.path.join(tmp, "MELHORIAS.md")
    os.makedirs(d)
    open(md, "w").write("# x\n- **M7**, aberta: y\n")
    for a in (["init", "-q", repo],):
        subprocess.run(["git"] + a, check=True)
    git(repo, "config", "user.email", "t@t"), git(repo, "config", "user.name", "t")
    # a throwaway repo of the test: its commits must not go through the global signing (1Password). With 1Password
    # locked, the commit "moved" failed with no message, and the case aplica-need said "ok aplica: False" (2026-11-11)
    git(repo, "config", "commit.gpgsign", "false")
    src = os.path.join(repo, "a.c")
    open(src, "w").write("".join("line %d\n" % i for i in range(1, 21)))
    git(repo, "add", "a.c"), git(repo, "commit", "-qm", "base")
    # a probe that adds a log after line 10
    open(src, "w").write("".join("line %d\n" % i + ("LOG probe\n" if i == 10 else "") for i in range(1, 21)))
    open(os.path.join(d, "ok.patch"), "w").write(git(repo, "diff").stdout)
    # a probe that changes line 3, which the base changes too: a conflict
    git(repo, "checkout", "-q", "--", "a.c")
    body = open(src).read()
    open(src, "w").write(body.replace("line 3\n", "line 3 probe\n"))
    open(os.path.join(d, "conflito.patch"), "w").write(git(repo, "diff").stdout)
    git(repo, "checkout", "-q", "--", "a.c")
    # the base moves: line 13 changes inside the context of the first probe, 2 lines after its log, so a plain
    # apply fails and a 3-way merge does not conflict. Line 3 changes under the second probe: a conflict
    body = open(src).read()
    open(src, "w").write("new 1\nnew 2\n" + body.replace("line 3\n", "line 3 changed\n")
                         .replace("line 13\n", "line 13 changed\n"))
    git(repo, "commit", "-qam", "moved")
    main(repo, d, "Script", md)
    ok = applies(repo, os.path.join(d, "ok.patch"))
    t = open(md).read()
    marca = "  - chave: porta:probes:conflito\n"   # the chave is porta:<dir>:<probe>, with no HEAD (see entry)
    print("porta_probes self-test: ok aplica: %s, entrada do conflito: %s, uma vez so: %s" % (
        ok, marca in t, (main(repo, d, "Script", md), open(md).read().count(marca))[1] == 1))


if __name__ == "__main__":
    if sys.argv[1:2] == ["--self-test"]:
        self_test()
    else:
        a = sys.argv[1:]
        cat = a[a.index("--categoria") + 1] if "--categoria" in a else "Script"
        mdf = a[a.index("--md") + 1] if "--md" in a else os.path.join(HERE, "MELHORIAS.md")
        so_checa = "--checa-probes" in a
        if so_checa:
            a.remove("--checa-probes")
        mdir = os.path.abspath(a[a.index("--main") + 1]) if "--main" in a else None
        main(os.path.abspath(a[0]), os.path.abspath(a[1]), cat, mdf, mdir, so_checa)

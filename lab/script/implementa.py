#!/usr/bin/env python3
# implementa.py PEDIDO ARVORE ARQUIVO... [--pula M1,M2] [--haiku] [--saida X.diff]: one round of a plan item, written by a
# free online model (Fernando, 2026-11-20). A Claude Code session validates each round, with no code of its own.
# PEDIDO is a text file with the item, the rules and the errors of the rounds before. ARVORE is the tree (a ScarletNX
# checkout). ARQUIVO is a path under ARVORE that the patch can change. A path that does not exist is a new file.
# "path:A-B" sends only the lines A to B to the model, and the blocks still apply on the whole file.
# --pula: the models whose patches failed this item. They do not answer again (each round is another model).
# --haiku: Claude Haiku answers, with read tools in ARVORE (the step after 10 rounds of free models).
# Writes the patch to --saida (default: implementa.diff in the current folder) and prints "modelo: provider/model".
# Exit 1: no model gave blocks that apply.
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

SYSTEM = ("You write C and Python code for ScarletNX, a static recompiler of Switch games with its own runtime. Make "
          "exactly the change that the task asks, and nothing more. Keep the style, the names and the comments of each "
          "file. C rules: strict ISO C99, no -fwrapv tricks (do wrapping math in unsigned types), no type punning "
          "(memcpy or a union), declare a local where it gets its value, zero a struct with = {0}, every function used "
          "by one file only is static, a new option is a setting in settings.txt and never getenv. Answer only with "
          "blocks in this form, one for each change:\nFILE: path\n<<<<<<< OLD\n(lines copied exactly from the file, "
          "enough of them to be found one time)\n=======\n(the new lines)\n>>>>>>> NEW\nA new file has one block with "
          "an empty OLD text. Change only the files that the task names. No text before or after the blocks.")


def arquivos(arvore, specs):
    """-> (the paths, the text of the files for the prompt)."""
    paths, code = [], ""
    for s in specs:
        m = re.fullmatch(r"(.+?):(\d+)-(\d+)", s)
        f, a, b = (m.group(1), int(m.group(2)), int(m.group(3))) if m else (s, None, None)
        paths.append(f)
        p = os.path.join(arvore, f)
        if not os.path.isfile(p):
            code += "\n=== %s (a new file)\n" % f
            continue
        lines = open(p, encoding="utf-8", errors="replace").read().split("\n")
        part = lines[a - 1:b] if a else lines
        code += "\n=== %s (%s of %d lines)\n%s\n" % (f, "lines %d-%d" % (a, b) if a else "all", len(lines),
                                                   "\n".join(part))
    return list(dict.fromkeys(paths)), code


def checa(text, arvore, paths):
    """The blocks must apply on the whole files. -> the diff, or raises with the reason (the next model answers)."""
    from repair_diff import blocks_to_diff
    diff, bodies = blocks_to_diff(text, arvore, paths)
    if not bodies:
        raise ValueError("the answer has no block")
    return diff


def main(a):
    pula = next((x.split("=", 1)[1] for x in a if x.startswith("--pula=")), "")
    saida = next((x.split("=", 1)[1] for x in a if x.startswith("--saida=")), "implementa.diff")
    haiku = "--haiku" in a
    pos = [x for x in a if not x.startswith("--")]
    if len(pos) < 3:
        sys.exit("uso: implementa.py PEDIDO ARVORE ARQUIVO... [--pula=M1,M2] [--haiku] [--saida=X.diff]")
    pedido, arvore = open(pos[0], encoding="utf-8").read(), os.path.abspath(pos[1])
    paths, code = arquivos(arvore, pos[2:])
    user = "The task:\n%s\n\nThe files:%s" % (pedido, code)
    if haiku:
        os.environ["SNX_CLAUDE"] = "1"   # oc.py reads it at import: Claude is off by default since 2026-11-17
    import oc
    if haiku:
        text = oc.ask_claude(SYSTEM + "\n\n" + user + "\n\nYou can read the other files of the tree with your tools.",
                             ["claude-haiku-5-5"], tools="Read,Grep,Glob", cwd=arvore)[0]
        who = "claude/claude-haiku-5-5" if text else None
        if text:
            try:
                diff = checa(text, arvore, paths)
            except Exception as x:
                sys.exit("implementa: os blocos do Haiku nao aplicam: %s" % x)
    else:
        box = {}

        def check(t):
            box["diff"] = checa(t, arvore, paths)
        text, who = oc.online_primeiro("", SYSTEM, user, check=check, skip=tuple(m for m in pula.split(",") if m))
        diff = box.get("diff")
    if not text or not diff:
        sys.exit("implementa: nenhum modelo deu blocos que aplicam")
    open(saida, "w", encoding="utf-8").write(diff)
    print("modelo: %s" % who)
    print("patch: %s" % os.path.abspath(saida))


if __name__ == "__main__" and sys.argv[1:] == ["--self-test"]:
    import tempfile
    d = tempfile.mkdtemp(prefix="implementa-")
    open(os.path.join(d, "a.c"), "w").write("int x;\nint y;\n")
    ps, c = arquivos(d, ["a.c:2-2", "novo.py"])
    assert ps == ["a.c", "novo.py"] and "int y;" in c and "int x;" not in c and "(a new file)" in c, c
    ok = "FILE: a.c\n<<<<<<< OLD\nint y;\n=======\nint z;\n>>>>>>> NEW\n"
    assert "+int z;" in checa(ok, d, ps)
    for ruim in ("sem blocos", ok.replace("int y;\n=", "int w;\n=")):
        try:
            checa(ruim, d, ps)
            raise AssertionError("aceitou: %r" % ruim)
        except ValueError:
            pass
    print("implementa: self-test ok")
elif __name__ == "__main__":
    main(sys.argv[1:])

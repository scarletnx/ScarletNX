#!/usr/bin/env python3
# decidir.py: the entries of MELHORIAS-DECIDIR.md, for option 8 of the menu, "Decidir melhorias" (Fernando, 2026-11-06).
# Each entry there waits for his choice. A model gives 2 to 4 approaches. The chosen approach goes into the entry, and
# the entry goes back to MELHORIAS.md as open, so that aplica_melhoria.py takes it.
#   decidir.py lista MD                  one line for each entry: MNNN<tab>idea
#   decidir.py opcoes MD MNNN            the approaches, one for each line. The first call asks the model (opencode, the
#                                        local model, then Opus: oc.em_cascata) and keeps them in the entry ("  - opcao:")
#   decidir.py escolhe MD MNNN K         approach K: the entry goes back to MELHORIAS.md
#   decidir.py escolhe MD MNNN descartar the entry goes to MELHORIAS-DESCARTADAS.md
#   decidir.py sugeridas MD              each entry that already has approaches gets the first (recommended) one
#   decidir.py auto MD                   each entry gets the first approach, and the model writes them first (auto)
#   decidir.py --teste
# MD is MELHORIAS.md. The lock is MD.lock, as in melhorias.py and arquiva_melhorias.py.
import fcntl, os, re, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import arquiva_melhorias  # noqa: E402

HEAD = re.compile(r"^- \*\*(M\d+)\*\*, aberta: (?:decidir(?: \([^)]*\))?:\s*)?(.*)$", re.I)   # also "decidir (toca um portao ...):"
SYSTEM = """You help a person decide an open improvement of a lab pipeline. The pipeline runs a game runtime on a Mac
or a phone, reads the log, plans a fix, asks models for patches and tests them. The entry below waits for a decision.
Give 2 to 4 different approaches. Each approach is one sentence in Portuguese of at most 30 words: what to do, and its
cost or risk. Put the approach that you recommend first. One approach can be to do it by hand in a Claude Code
session, when a script cannot do it. When the entry has a "falha:" line, the approach of its "decisao:" line was tried
and failed for that reason: give other approaches, which do not fail the same way.
Answer with one JSON object and nothing else: {"opcoes": ["...", "..."]}"""


def arquivo(md):
    return os.path.join(os.path.dirname(os.path.abspath(md)), arquiva_melhorias.ARQUIVOS["decidir"])


def blocos(text):
    """-> (the lines before the first entry, [(id, [lines])])."""
    head, out = [], []
    for l in text.split("\n"):
        m = re.match(r"^- \*\*(M\d+)\*\*, ", l)
        if m:
            out.append((m.group(1), [l]))
        elif out and l.startswith("  "):
            out[-1][1].append(l)
        elif not out:
            head.append(l)
    return head, out


def junta(head, bl):
    return "\n".join(head).rstrip("\n") + "\n\n" + "".join("\n".join(b) + "\n" for _, b in bl)


def escreve(path, text):
    # the night worktree has a link in place of the list (lib/noite-wt.sh): os.replace on the link puts a file there
    path = os.path.realpath(path)
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(path), prefix=".decidir.")
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(tmp, path)


def le(md):
    p = arquivo(md)
    return blocos(open(p, encoding="utf-8").read()) if os.path.exists(p) else ([], [])


def lista(md):
    for i, b in le(md)[1]:
        m = HEAD.match(b[0])
        # the whole title: the menu of the decisions shows it in full (2026-12-11, Fernando)
        print("%s\t%s" % (i, m.group(2) if m else b[0]))


def opcoes(md, mid, ask=None):
    """The approaches of mid. The first time, the model gives them and the entry keeps them."""
    lock = open(os.path.realpath(md) + ".lock", "w")
    fcntl.flock(lock, fcntl.LOCK_EX)
    try:
        head, bl = le(md)
        b = next((b for i, b in bl if i == mid), None)
        if b is None:
            sys.exit("decidir: %s nao esta em %s" % (mid, arquivo(md)))
        ops = [l[len("  - opcao: "):] for l in b if l.startswith("  - opcao: ")]
        falta = campo(b, "falta")
        if "is read-only" in falta:
            ro_ops = ["liberar a escrita (Fernando faz o chmod)", "descartar"]
            if not ops:
                b += ["  - opcao: " + o for o in ro_ops]
                escreve(arquivo(md), junta(head, bl))
            return ro_ops
        if not ops:
            if ask is None:
                import oc, jsonfix

                def ask(user):
                    text, _ = oc.em_cascata(os.environ.get("SNX_MELHORIA_LOCAL", "qwen3.8:27b"), SYSTEM, user,
                                            check=lambda t: jsonfix.loads(t)["opcoes"][1], timeout=900)
                    return jsonfix.loads(text)["opcoes"] if text else []
            ops = [" ".join(str(o).split()) for o in ask("\n".join(b))[:4] if str(o).strip()]
            b += ["  - opcao: " + o for o in ops]
            escreve(arquivo(md), junta(head, bl))
        return ops
    finally:
        lock.close()


def escolhe(md, mid, k, porque=None, quem="Fernando"):
    """Approach k (1, 2, ...) or "descartar". porque: the reason of a discard of the pipeline (auto), in place of the
    menu. -> the line for the menu."""
    lock = open(os.path.realpath(md) + ".lock", "w")
    fcntl.flock(lock, fcntl.LOCK_EX)
    try:
        head, bl = le(md)
        b = next((b for i, b in bl if i == mid), None)
        if b is None:
            sys.exit("decidir: %s nao esta em %s" % (mid, arquivo(md)))
        ops = [l[len("  - opcao: "):] for l in b if l.startswith("  - opcao: ")]
        # a decision starts the tries again (Fernando, 2026-11-13): the old count stays as history, out of "tentativas:"
        resto = [l.replace("  - tentativas: ", "  - tentativas antes da decisao: ", 1) for l in b[1:] if not l.startswith("  - opcao: ")]
        if k != "descartar":   # a new decision (auto, plan part C, item 7): the old one stays as history
            resto = [re.sub(r"^  - decisao(?: \(([^)]+)\))?: ", r"  - decisao antes (\1): " if re.search(r"^  - decisao \(([^)]+)\): ", l) else "  - decisao antes: ", l) for l in resto]
        m = HEAD.match(b[0])
        ideia = m.group(2) if m else b[0]
        if k == "descartar":
            novo = ["- **%s**, descartada (%s): %s" % (mid, porque or "pelo Fernando, no menu Decidir melhorias", ideia)] + resto
            destino, msg = arquiva_melhorias.ARQUIVOS["descartada"], "%s descartada" % mid
        else:
            falta = campo(b, "falta")
            if "is read-only" in falta:
                arqs = [x.strip() for x in falta.split(" is read-only")[0].split(",")]
                ainda_ro = [p for p in arqs if os.path.exists(p) and not os.access(p, os.W_OK)]
                if ainda_ro:
                    return "%s continua no Decidir melhorias: %s continua somente leitura" % (mid, ", ".join(ainda_ro))
            if not (1 <= int(k) <= len(ops)):
                return "%s nao tem a opcao %s: rode decidir.py opcoes MD %s antes" % (mid, k, mid)
            op = ops[int(k) - 1]
            tag = "  - decisao (%s): " % quem if quem else "  - decisao: "
            novo = ["- **%s**, aberta: %s" % (mid, ideia)] + resto + [tag + op]
            destino, msg = "MELHORIAS.md", "%s volta para o MELHORIAS.md com a abordagem: %s" % (mid, op)
        d = os.path.dirname(os.path.abspath(md))
        p = os.path.join(d, destino) if destino != "MELHORIAS.md" else md
        velho = open(p, encoding="utf-8").read() if os.path.exists(p) else ""
        escreve(p, velho.rstrip("\n") + "\n" + "\n".join(novo) + "\n")
        escreve(arquivo(md), junta(head, [x for x in bl if x[0] != mid]))
        return msg
    finally:
        lock.close()


def sugeridas(md):
    """Fernando, 2026-11-09: an entry with approaches already gets the first one, with no question. -> the lines."""
    return [escolhe(md, i, 1, quem="auto") for i, b in le(md)[1] if any(l.startswith("  - opcao: ") for l in b)]


def campo(b, nome):
    """The text of the field "  - nome: " of the block b, or ""."""
    if nome == "decisao":
        return next((l.split(": ", 1)[1] for l in b if re.match(r"^  - decisao(?: \([^)]+\))?: ", l)), "")
    return next((l[len("  - %s: " % nome):] for l in b if l.startswith("  - %s: " % nome)), "")


def falha_de(b):
    """The reason of the last failure of the entry: "a ultima:" of its tentativas, else the reason of its head."""
    t = campo(b, "tentativas")
    if "a ultima:" in t:
        return t.split("a ultima:", 1)[1].strip().rstrip(")")
    m = re.match(r"^- \*\*M\d+\*\*, aberta: decidir \(([^)]*)\)", b[0])
    return m.group(1) if m else "?"


def auto(md, ask=None):
    """Fernando, 2026-11-13: no entry waits in MELHORIAS-DECIDIR.md for a choice that a model can make. Each entry gets its
    first (recommended) approach and goes back to MELHORIAS.md. The model gives the approaches when the entry has none.
    This includes the entries that touch a GATE file: since 2026-11-15 juiz_ok of aplica_melhoria.py lets only Claude
    change them.
    Plan part C, item 7 (2026-11-15): an entry with a decisao: line failed after a decision. It gets the fields
    "decisoes: N" and "falha: <the reason>", and the model gives new approaches with that text. An entry that comes
    back at "decisoes: 2" goes to MELHORIAS-DESCARTADAS.md with its reasons. Before, it waited for Fernando.
    An entry with no approach from any model gets "sem abordagem:". It gets one more question on the next run, and then
    goes to MELHORIAS-DESCARTADAS.md. An entry with a falta: line waits for Fernando (aplica_melhoria.py, item 9).
    aplica_melhoria.py calls this at the start of each run. -> the lines."""
    out = []
    fila = [(i, b) for i, b in le(md)[1] if not campo(b, "falta") and "liberar a escrita" not in b[0]]
    for k, (i, b) in enumerate(fila, 1):
        # each entry on stderr as it ends (Fernando, 2026-11-13: the lines of the model did not name the entry)
        print("# decidir [%d de %d] %s: decidindo..." % (k, len(fila), i), file=sys.stderr, flush=True)
        n = int(campo(b, "decisoes") or 1) if campo(b, "decisao") else 0
        if n >= 2:
            porque = "pelo pipeline, %d decisoes falharam: %s, antes: %s" % (n, falha_de(b), campo(b, "falha"))
            out.append(escolhe(md, i, "descartar", porque))
            print("# decidir [%d de %d] %s: descartada (%s)" % (k, len(fila), i, porque[:110]), file=sys.stderr, flush=True)
            continue
        if n:   # a new decision: the reason of the failure goes into the entry, and into the question of the model
            with open(os.path.realpath(md) + ".lock", "w") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                head, bl = le(md)
                x = next((x for j, x in bl if j == i), None)
                if x is not None:
                    x[:] = [l for l in x if not l.startswith(("  - decisoes: ", "  - falha: "))] + [
                        "  - decisoes: %d" % (n + 1), "  - falha: %s" % falha_de(x)]
                    escreve(arquivo(md), junta(head, bl))
        if opcoes(md, i, ask):
            out.append(escolhe(md, i, 1, quem="auto"))
            print("# decidir [%d de %d] %s: decidida, volta para a fila: %s" % (k, len(fila), i, out[-1].split(": ", 1)[-1][:110]),
                  file=sys.stderr, flush=True)
            continue
        if campo(b, "sem abordagem"):   # the second question with no approach
            out.append(escolhe(md, i, "descartar", "pelo pipeline, nenhum modelo deu abordagens, duas vezes"))
            continue
        with open(os.path.realpath(md) + ".lock", "w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            head, bl = le(md)
            x = next((x for j, x in bl if j == i), None)
            if x is not None:
                x.append("  - sem abordagem: %s, nenhum modelo deu abordagens (decidir.py auto)" % time.strftime("%Y-%m-%d"))
                escreve(arquivo(md), junta(head, bl))
        out.append("%s fica no Decidir melhorias: nenhum modelo deu abordagens" % i)
    return out


def teste():
    d = tempfile.mkdtemp()
    md = os.path.join(d, "MELHORIAS.md")
    open(md, "w").write("# x\n\n- **M001**, aberta: um\n- **M002**, aberta: decidir: dois\n  - arquivo: a.sh\n"
                        "- **M003**, aberta: decidir: tres\n")
    assert arquiva_melhorias.arquiva(md) == 2
    assert escolhe(md, "M002", "1") == "M002 nao tem a opcao 1: rode decidir.py opcoes MD M002 antes"
    asked = []
    ops = opcoes(md, "M002", ask=lambda u: asked.append(u) or ["fazer A", "fazer B"])
    assert ops == ["fazer A", "fazer B"] and opcoes(md, "M002", ask=lambda u: 1 / 0) == ops and len(asked) == 1
    assert escolhe(md, "M002", "2").startswith("M002 volta")
    t = open(md).read()
    assert "- **M002**, aberta: dois\n  - arquivo: a.sh\n  - decisao (Fernando): fazer B\n" in t, t
    assert arquiva_melhorias.arquiva(md) == 0   # the chosen entry stays open in MELHORIAS.md
    opcoes(md, "M003", ask=lambda u: ["x", "y"])
    assert sugeridas(md) == ["M003 volta para o MELHORIAS.md com a abordagem: x"] and sugeridas(md) == []
    assert "- **M003**, aberta: tres\n  - decisao (auto): x\n" in open(md).read()
    open(arquivo(md), "a").write("- **M003**, aberta: decidir: tres\n")
    opcoes(md, "M003", ask=lambda u: ["x", "y"])
    assert escolhe(md, "M003", "descartar") == "M003 descartada"
    assert "M003**, descartada" in open(os.path.join(d, "MELHORIAS-DESCARTADAS.md")).read()
    assert "M00" not in open(arquivo(md)).read().split("\n\n", 2)[-1]
    # auto: the first approach, no question. A decided entry and one with no approach stay
    open(arquivo(md), "a").write("- **M004**, aberta: decidir (toca veredito.py): quatro\n  - arquivo: veredito.py\n"
                                 "- **M005**, aberta: decidir (2 tentativas): cinco\n  - decisao (Fernando): z\n"
                                 "- **M006**, aberta: seis\n")
    # plan part C, item 7 (2026-11-15): M005 (decided once) gets a second decision with its falha:
    asked = []
    assert auto(md, ask=lambda u: asked.append(u) or ([] if "seis" in u else ["p", "q"])) == [
        "M004 volta para o MELHORIAS.md com a abordagem: p", "M005 volta para o MELHORIAS.md com a abordagem: p",
        "M006 fica no Decidir melhorias: nenhum modelo deu abordagens"]
    assert "  - decisoes: 2" in asked[1] and "  - falha: 2 tentativas" in asked[1], asked
    t = open(md).read()
    assert "- **M004**, aberta: quatro\n  - arquivo: veredito.py\n  - decisao (auto): p\n" in t
    assert "- **M005**, aberta: cinco\n  - decisao antes (Fernando): z\n  - decisoes: 2\n  - falha: 2 tentativas\n  - decisao (auto): p\n" in t, t
    # M006 (sem abordagem) gets one more question, and with no approach again it goes to MELHORIAS-DESCARTADAS.md.
    # M007 comes back at decisoes: 2, and goes there too
    open(arquivo(md), "a").write("- **M007**, aberta: decidir (2 tentativas): sete\n  - decisao: a\n  - decisoes: 2\n"
                                 "  - falha: x\n  - tentativas: 2 (a ultima: y)\n")
    assert auto(md, ask=lambda u: []) == ["M006 descartada", "M007 descartada"]
    t = open(os.path.join(d, "MELHORIAS-DESCARTADAS.md")).read()
    assert "M006**, descartada (pelo pipeline, nenhum modelo deu abordagens, duas vezes): seis" in t
    assert "M007**, descartada (pelo pipeline, 2 decisoes falharam: y, antes: x): sete" in t, t
        # M1284: read-only file entry in decidir
    ro_f = os.path.join(d, "readonly.sh")
    open(ro_f, "w").write("echo hi\n")
    os.chmod(ro_f, 0o444)
    open(arquivo(md), "a").write("- **M008**, aberta: decidir (liberar a escrita em %s): oito\n  - falta: %s is read-only\n" % (ro_f, ro_f))
    assert opcoes(md, "M008") == ["liberar a escrita (Fernando faz o chmod)", "descartar"]
    assert "M008" not in " ".join(auto(md, ask=lambda u: []))
    assert "continua somente leitura" in escolhe(md, "M008", 1)
    os.chmod(ro_f, 0o644)
    assert "volta para o MELHORIAS.md" in escolhe(md, "M008", 1)
    print("decidir: ok")



if __name__ == "__main__":
    a = sys.argv[1:]
    if a == ["--teste"]:
        teste()
    elif len(a) == 2 and a[0] == "lista":
        lista(a[1])
    elif len(a) == 3 and a[0] == "opcoes":
        print("\n".join(opcoes(a[1], a[2])))
    elif len(a) == 2 and a[0] == "auto":
        print("\n".join(auto(a[1])))
    elif len(a) == 2 and a[0] == "sugeridas":
        print("\n".join(sugeridas(a[1])))
    elif len(a) == 4 and a[0] == "escolhe":
        print(escolhe(a[1], a[2], a[3]))
    else:
        sys.exit("uso: decidir.py lista MD | opcoes MD MNNN | escolhe MD MNNN K|descartar | sugeridas MD | auto MD | --teste")

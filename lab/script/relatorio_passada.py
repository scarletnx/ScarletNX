#!/usr/bin/env python3
# relatorio_passada.py INICIO WT_DIR [MAIN]: the report of one pass of the applier (plan autonomia, step 2, 2026-11-20).
# INICIO is the start of the pass (seconds since 1970). WT_DIR holds the worktrees w1, w2... of melhorias-paralelo.sh.
# MAIN is the main tree (default: the folder of this script). The report goes to MAIN/testes/passadas/<date>_<HHMM>.md,
# and its first 6 lines go to stdout. It writes no MELHORIAS.md entry: a free model that works on an entry about the
# free models can loop. It reads:
# - the try logs, WT_DIR/w*/testes/melhorias/<YYYY-MM-DD_HHMMSS>-MNNN.log, with a name after INICIO. The last line that
#   starts with "aplica_melhoria: M" is the result of the try (melhorias-todas.sh reads the same line);
# - the origem: of each entry in MAIN/MELHORIAS*.md;
# - MAIN/oc-chamadas.tsv (date, time, model, seconds, result, step) of the pass, step aplica_melhoria. A used answer is
#   an ok with no sem-uso after it, as in oc.ordena: ok counts +1 and sem-uso -1.
import collections, glob, os, re, sys, time

RESULT = re.compile(r"^aplica_melhoria: M(\d+)(:?) ?(.*)$")


def classe(resto):
    """The class of a failed try: its text up to the first ':' or '(', with no numbers. The model name stays in it."""
    return re.sub(r"\d+", "N", re.split(r"[:(]", resto, maxsplit=1)[0]).strip() or "?"


def origem(main):
    o = {}
    for p in glob.glob(os.path.join(main, "MELHORIAS*.md")):
        cur = None
        for line in open(p, encoding="utf-8"):
            m = re.match(r"^- \*\*M(\d+)\*\*", line)
            if m:
                cur = m.group(1)
            elif cur and line.startswith("  - origem:"):
                o[cur] = (line.split(":", 1)[1].strip().split() or ["?"])[0]
    return o


def tentativas(inicio, wt):
    out = []
    for p in sorted(glob.glob(os.path.join(wt, "w*", "testes", "melhorias", "*-M*.log"))):
        m = re.match(r"(\d{4}-\d{2}-\d{2}_\d{6})-M(\d+)\.log$", os.path.basename(p))
        if not m or time.mktime(time.strptime(m.group(1), "%Y-%m-%d_%H%M%S")) < inicio:
            continue
        last = [l.rstrip("\n") for l in open(p, encoding="utf-8", errors="replace") if l.startswith("aplica_melhoria: M")]
        r = RESULT.match(last[-1]) if last else None
        out.append((m.group(2), r.group(3) if r else "sem resultado"))
    return out


def modelos(inicio, main):
    n = collections.Counter()
    p = os.path.join(main, "oc-chamadas.tsv")
    if not os.path.exists(p):
        return n
    desde = time.strftime("%Y-%m-%d\t%H:%M:%S", time.localtime(inicio))
    for line in open(p, encoding="utf-8"):
        c = line.rstrip("\n").split("\t")
        if len(c) == 6 and c[5] == "aplica_melhoria" and c[0] + "\t" + c[1] >= desde:
            n[c[2]] += {"ok": 1, "sem-uso": -1}.get(c[4], 0)
            if c[4] not in ("ok", "cota"):
                n["~" + c[2]] += 1   # an answer with no use: sem-uso, timeout, erro, sumido
    return n


def main(inicio, wt, main_dir):
    tries = tentativas(inicio, wt)
    feitas = [(i, r) for i, r in tries if r.startswith("feita pelo pipeline")]
    falhas = collections.Counter(classe(r) for i, r in tries if not r.startswith("feita pelo pipeline"))
    org, por_org = origem(main_dir), collections.defaultdict(lambda: [0, 0])
    for i, r in tries:
        k = org.get(i, "?")
        por_org[k][0] += 1
        por_org[k][1] += r.startswith("feita pelo pipeline")
    horas = max((time.time() - inicio) / 3600, 1 / 60)
    mods = modelos(inicio, main_dir)
    bons = sorted(((v, m) for m, v in mods.items() if not m.startswith("~") and v > 0), reverse=True)[:3]
    ruins = sorted(((v, m[1:]) for m, v in mods.items() if m.startswith("~")), reverse=True)[:3]
    linhas = [
        "# Passada de %s (%.1f h)" % (time.strftime("%Y-%m-%d %H:%M", time.localtime(inicio)), horas),
        "- commits: %d, tentativas: %d (%.1f por hora)" % (len(feitas), len(tries), len(tries) / horas),
        "- falhas mais comuns: %s" % ("; ".join("%s (%d)" % (k, v) for k, v in falhas.most_common(3)) or "nenhuma"),
        "- por origem (commits/tentativas): %s" % (", ".join("%s %d/%d" % (k, v[1], v[0]) for k, v in sorted(por_org.items())) or "nenhuma"),
        "- modelos com mais respostas usadas: %s" % (", ".join("%s (%d)" % (m, v) for v, m in bons) or "nenhum"),
        "- modelos com mais respostas sem uso: %s" % (", ".join("%s (%d)" % (m, v) for v, m in ruins) or "nenhum"),
        "",
        "## Commits",
    ] + ["- M%s: %s" % (i, r) for i, r in feitas] + ["", "## Tentativas que falharam, por classe"] + [
        "- %s: %d" % (k, v) for k, v in falhas.most_common()]
    d = os.path.join(main_dir, "testes", "passadas")
    os.makedirs(d, exist_ok=True)
    p = os.path.join(d, time.strftime("%Y-%m-%d_%H%M", time.localtime(inicio)) + ".md")
    open(p, "w", encoding="utf-8").write("\n".join(linhas) + "\n")
    print("\n".join(linhas[:6]))
    print("(o relatorio: %s)" % p)


assert classe("desfeito, testa-pipeline: 1 de 91 caso(s)") == "desfeito, testa-pipeline"
assert classe("SKIP de cohere/x, que nao e o Claude (file not found), fica") == "SKIP de cohere/x, que nao e o Claude"

if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit("uso: relatorio_passada.py INICIO WT_DIR [MAIN]")
    main(int(sys.argv[1]), sys.argv[2], os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else
         os.path.dirname(os.path.abspath(__file__)))

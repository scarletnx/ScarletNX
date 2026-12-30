#!/usr/bin/env python3
# pr_relatorio.py RUN TARGET: the report of one pull request test (snx-etapas.sh --pr), from the files of RUN: pr.json,
# scan.json (the base, main), teste.txt and build.txt (step 8), jogo.txt and jogo-com-patch.scan.json (step 10),
# fps-antes.txt and fps-depois.txt, pulado.txt. Writes RUN/RELATORIO.md (Portuguese, for Fernando) and
# RUN/comentario.md (English, a draft for the PR). Nothing goes to GitHub: Fernando reads the draft and posts it.
# pr_relatorio.py --issue N RUN_ISSUE: the report of one issue (the option "Issues abertas", plan issues-option.md
# revision 4), from RUN_ISSUE/issue.md and each RUN_ISSUE/<platform>/. Writes RUN_ISSUE/RELATORIO.md (Portuguese, with
# the review of the design) and RUN_ISSUE/rascunho-pr.md (English, from a template, with no game title). No draft
# when seguro.sensivel() finds a reason in it.
import json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
PLAT = {"ios": "an iPhone", "sim": "the iOS simulator", "macos": "macOS", "mini": "Linux", "sw2": "macOS (a Switch 2 game)"}


def txt(run, name):
    p = os.path.join(run, name)
    return open(p, errors="replace").read().strip() if os.path.exists(p) else ""


def js(run, name):
    p = os.path.join(run, name)
    try:
        return json.load(open(p))
    except Exception:
        return {}


def result(s):
    return (s.get("signature") or s.get("outcome") or "?") if s else "?"


def cap(word):
    return word[:1].upper() + word[1:]


def build_en(run, target, word):
    """Step 8 in English. The first line of teste.txt is "PASSOU (...)" or "FALHOU (motivo)". word: "the PR" or
    "the change"."""
    teste, pulado = txt(run, "teste.txt"), txt(run, "pulado.txt")
    base = re.search(r"base ([0-9a-f]{8})", teste)
    base = base.group(1) if base else txt(run, "base-sha.txt")
    first = teste.split("\n")[0] if teste else ""
    if not first:
        return "Not tested: %s." % (pulado or "step 8 did not run")
    if first.startswith("PASSOU"):
        out = "The build and the tests pass."
        if "so falhas que ja existem no main" in first:
            out += " Some tests fail, but they also fail on main."
        return out
    if "nao aplicou" in first:
        om = re.search(r"origin/main ([0-9a-f]{8})", teste)
        if om:
            return "%s does not apply on main %s or on origin/main %s. It needs a rebase." % (cap(word), base or "?", om.group(1))
        return "%s does not apply on main %s. It needs a rebase." % (cap(word), base or "?")
    if "build falhou" in first or "build da main falhou" in first:
        err = re.search(r"^.*error:.*$", txt(run, "build.txt"), re.M)
        return "The %s build fails%s" % ({"mini": "Linux"}.get(target, "macOS"), ": `%s`" % err.group(0).strip()[:200] if err else ".")
    if "quebrou" in first:
        return "These tests fail with %s and pass on main:%s" % (word, first.split("quebrou:", 1)[1].rstrip(")"))
    return "The test did not finish on this machine. Do not post this comment: see RELATORIO.md."


def game_en(run, word):
    """The verdict of the game in English, and the counts of 3 runs on each side (M102)."""
    jogo = txt(run, "jogo.txt")
    verdict = jogo.split("\n")[0] if jogo else ""
    w = verdict.split(":")[0]
    out = {
        "MELHOROU": "The game does better with %s." % word,
        "PIOROU": "The game does worse with %s." % word,
        "IGUAL": "No change in the game.",
        "MUDOU": "The game changed with %s, but not clearly for the better." % word,
        "REJEITADO": "The verdict script rejected the run.",
        "ESCONDE": "The warning line is gone, but its cause seems to stay.",
    }.get(w, "")
    n = re.search(r"main (\d+)/(\d+), PR (\d+)/(\d+) runs", verdict)
    if w == "INCERTO":
        out = "Not clear. The failure is intermittent on this machine (%s)." % (
            "it shows in %s of %s runs on main and %s of %s with %s" % (n.groups() + (word,)) if n else "the runs do not agree")
    elif n and out:
        out += " (The failure shows in %s of %s runs on main and %s of %s with %s.)" % (n.groups() + (word,))
    return out


def pr_report(run, target):
    pr, a, b = js(run, "pr.json"), js(run, "scan.json"), js(run, "jogo-com-patch.scan.json")
    teste, jogo, pulado = txt(run, "teste.txt"), txt(run, "jogo.txt"), txt(run, "pulado.txt")
    fa, fb = txt(run, "fps-antes.txt"), txt(run, "fps-depois.txt")
    base = re.search(r"base ([0-9a-f]{8})", teste)
    base = base.group(1) if base else txt(run, "base-sha.txt")
    head = (pr.get("headRefOid") or "")[:8]
    plat = PLAT.get(target, target)
    hw = ", ".join(x for x in (a.get("system"), a.get("gpu")) if x)
    title = a.get("title") or "the game"
    first = teste.split("\n")[0] if teste else ""
    verdict = jogo.split("\n")[0] if jogo else ""
    game = game_en(run, "the PR")
    n = re.search(r"main (\d+)/(\d+), PR (\d+)/(\d+) runs", verdict)
    en = ["Tested on %s%s with %s, PR head `%s` on main `%s`, from the start of the game." % (
        plat, " (%s)" % hw if hw else "", title, head or "?", base or "?"), "", "- Build and ctest: %s" % build_en(run, target, "the PR")]
    if pulado and first.startswith("PASSOU") and not pulado.startswith("o PR nao muda codigo"):
        en.append("- Game: not run (%s)." % {"o PR muda o SNX_ABI": "the PR changes SNX_ABI, so the game code needs a recompile"}.get(
            pulado.split(",")[0], pulado))
    if b:
        # veredito.py says "o fps nao compara" when one run has less than half the seconds of game of the other
        nofps = "o fps nao compara" in verdict
        # with 3 runs on each side (M102) the scan and the fps are of the first run only: say so, or a clean first run
        # reads as the result when 2 of 3 runs failed (pr1141, 2026-11-04)
        first_of = ", run 1 of %s" % n.group(2) if n else ""
        en += ["- Before (main)%s: %s%s." % (first_of, result(a), ", %s fps" % fa if fa and not nofps else ""),
               "- With the PR%s: %s%s." % (", run 1 of %s" % n.group(4) if n else "", result(b),
                                           ", %s fps" % fb if fb and not nofps else "")]
        if game:
            en.append("- Result: %s" % game)
    # mini-pr.sh: the patch fails on the wt-main but applies on origin/main, so the PR has no fault and gets no comment
    atras = "a main do Mac esta atras" in pulado
    if not atras:
        open(os.path.join(run, "comentario.md"), "w").write("\n".join(en) + "\n")
    pt = ["# PR #%s: %s" % (pr.get("number", "?"), pr.get("title", "?")), "",
          "- autor: %s, %s" % ((pr.get("author") or {}).get("login", "?"), pr.get("url", "")),
          "- plataforma: %s (%s), jogo: %s" % (target, hw or "?", title),
          "- PR `%s` sobre a main `%s`" % (head or "?", base or "?"),
          "- etapa 8 (build e ctest): %s" % (first or "nao rodou")]
    if pulado:
        pt.append("- ficou de fora: %s" % pulado)
    regras = txt(run, "regras.txt")
    if regras and regras != "OK":
        pt.append("- regras.py (so aviso num PR): %s" % regras.replace("\n", "; ")[:300])
    if b:
        pt += ["- antes (main): %s, %s fps" % (result(a), fa or "?"),
               "- com o PR: %s, %s fps" % (result(b), fb or "?"),
               "- veredito: %s" % verdict]
    if atras:
        pt += ["", "Sem comentario: a main esta atras da origin/main, e o PR nao conta como testado."]
    else:
        pt += ["", "Rascunho do comentario (comentario.md). Leia antes de postar:", "", "```", *en, "```"]
    open(os.path.join(run, "RELATORIO.md"), "w").write("\n".join(pt) + "\n")
    print(verdict or first or pulado)


ORDEM = ("macos", "sw2", "sim", "ios")
NOME = {"macos": "macOS", "sw2": "macOS, a Switch 2 game", "sim": "The iOS Simulator", "ios": "iOS"}


def scene_en(path):
    if not os.path.exists(path):
        return ""
    sys.path.insert(0, HERE)
    import memoria  # noqa: E402
    s = memoria.scene(path)
    return ", the scene starts at %.0f s and the run ends at %.0f s" % (s[0], s[1]) if s else ""


def issue_report(n, ri):
    issue = txt(ri, "issue.md")
    pedido = re.sub(r"^# #\d+: ", "", issue.split("\n", 1)[0]) if issue else "?"
    estado = os.path.join(HERE, "features", "estado")
    est, rev = txt(estado, "i%s.md" % n), txt(estado, "i%s-revisao.md" % n)
    change = re.sub(r"^# Issue #\d+: ", "", est.split("\n", 1)[0]) if est else ""
    passos = re.findall(r"^STEP \d+.*$", est, re.M)
    files = sorted(set(re.findall(r"^file:\s*`?(\S+?)`?\s*$", est, re.M)))
    plats = [p for p in ORDEM if os.path.isdir(os.path.join(ri, p))]
    pt = ["# Issue #%s: %s" % (n, pedido), "", "- a mudanca: %s" % (change or "nenhuma (sem desenho)"),
          "- passos: %d, arquivos: %s" % (len(passos), ", ".join(files) or "nenhum")]
    en = ["The issue #%s asked: %s" % (n, pedido), "", "The change: %s" % (change or "?"), "", "The steps:"]
    aceito = any(txt(os.path.join(ri, p), "resultado.txt").startswith("ACEITO") for p in plats)
    en += ["- %s" % s for s in passos] + ["", "The files: %s" % (", ".join(files) or "none"), "",
                                           "No regression, and the check of each step passed." if aceito else
                                           "No platform accepted the change.", "", "What ran on each platform:"]
    for p in plats:
        r = os.path.join(ri, p)
        res = txt(r, "resultado.txt").split("\n")[0] or "sem resultado"
        a, b = js(r, "scan.json"), js(r, "jogo-com-patch.scan.json")
        pt += ["", "## %s: %s" % (p, res), "- etapa 8 (build e ctest): %s" % (txt(r, "teste.txt").split("\n")[0] or "nao rodou")]
        if b:
            pt += ["- antes: %s, com a mudanca: %s" % (result(a), result(b)),
                   "- veredito: %s" % txt(r, "jogo.txt").split("\n")[0]]
        en.append("- %s: %s" % (NOME.get(p, p), build_en(r, p, "the change")))
        if b:
            en.append("  - Without the change: %s%s." % (result(a), scene_en(os.path.join(r, "jogo.log"))))
            en.append("  - With the change: %s%s." % (result(b), scene_en(os.path.join(r, "jogo-com-patch.log"))))
            g = game_en(r, "the change")
            if g:
                en.append("  - Result: %s" % g)
    # no game title and no title ID in the draft (CLAUDE.md, Git): the template has no title, and the filter takes IDs
    draft = re.sub(r"\b0[14][0-9A-Fa-f]{14}\b", "the game", "\n".join(en) + "\n")
    sys.path.insert(0, HERE)
    import seguro
    why = seguro.sensivel(draft)
    if why:
        pt += ["", "Sem rascunho: seguro.py achou %s." % "; ".join(why)]
        if os.path.exists(os.path.join(ri, "rascunho-pr.md")):
            os.remove(os.path.join(ri, "rascunho-pr.md"))
    else:
        open(os.path.join(ri, "rascunho-pr.md"), "w").write(draft)
        pt += ["", "Rascunho do PR em ingles: rascunho-pr.md. Nada foi ao GitHub."]
    commit = txt(ri, "commit.txt")
    if commit:
        pt += ["", "Commit: %s" % commit]
    pt += ["", "## A revisao do desenho", "", rev or "(sem revisao)"]
    open(os.path.join(ri, "RELATORIO.md"), "w").write("\n".join(pt) + "\n")
    print(", ".join("%s %s" % (p, txt(os.path.join(ri, p), "resultado.txt").split(" ")[0] or "?") for p in plats)
          or "nenhuma plataforma")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--issue"] and len(sys.argv) == 4:
        issue_report(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 3:
        pr_report(sys.argv[1], sys.argv[2])
    else:
        sys.exit("pr_relatorio.py RUN TARGET | --issue N RUN_ISSUE")

#!/usr/bin/env python3
# decidir_sem_jogo.py MELHORIAS_MD RUN...: M497 (Fernando, 2026-11-07). After 5 rounds in a row of one failure with no
# patch that reached the game, the pass of the game ends, and this writes an "aberta: decidir" entry for Fernando with
# the failure, the places of the plans and what the generators asked for (their SEM_CORRECAO and NONE answers).
# On 2026-11-11/12 the Z-A on the Mac made 13 such rounds in one night, rounds 5 to 11 with no patch in the game.
# --tipo fps|imagem (plan explora-60fps, 2026-11-13): SNX_FPS_RODADAS rounds of the fps goal, or 3 rounds of the image
# goal, with no accepted patch. The entry gives the findings: the drops of the base (fps-quedas-resumo.txt) or the scene
# that differs from the reference video (the failure of scan.json).
# --tipo igual (2026-11-21): SNX_SEM_IGUAL rounds of one failure, each with a patch in the game and the verdict IGUAL.
# --teste: a self-test in a temporary folder.
import glob, json, os, re, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)   # python3 -I does not put the folder of the script in sys.path
import melhorias  # noqa: E402


def _text(path, n):
    try:
        return " | ".join(l.strip() for l in open(path, errors="replace").read().split("\n") if l.strip())[:n]
    except OSError:
        return ""


def entry(runs, tipo=""):
    last = runs[-1]
    scan = json.load(open(os.path.join(last, "scan.json"))) if os.path.exists(os.path.join(last, "scan.json")) else {}
    sig = scan.get("signature") or "?"
    if tipo in ("fps", "imagem"):
        return entry_goal(runs, tipo, scan)
    places, asks = [], []
    for r in runs:
        try:
            plan = json.load(open(os.path.join(r, "plano.json")))
        except (OSError, ValueError):
            plan = {}
        for p in plan.get("places") or []:
            if isinstance(p, dict) and p.get("file"):
                k = "%s:%s" % (p["file"], p.get("first", "?"))
                if k not in places:
                    places.append(k)
        for f in sorted(glob.glob(os.path.join(r, "patch-reply-*.md"))):
            t = " ".join(open(f, errors="replace").read().split())
            if re.match(r"(SEM_CORRECAO|NONE)\b", t) and t[:200] not in asks:
                asks.append(t[:200])
    names = ", ".join(os.path.basename(r.rstrip("/")) for r in runs)
    if tipo == "igual":
        return entry_igual(runs, sig, names, places)
    return ("aberta: decidir: %d rodadas seguidas da mesma falha sem patch testado no jogo (%s). A passada deste jogo "
            "acabou (M497)" % (len(runs), sig),
            ["  - data: %s" % os.path.basename(last)[:10],
             "  - rodada: %s" % names,
             "  - arquivo: nenhum (decisao do Fernando)",
             "  - evidencia: os relatorio.md dessas rodadas. Lugares dos planos: %s" % (", ".join(places[:8]) or "nenhum"),
             "  - pedidos dos geradores: %s" % (" | ".join(asks[:4]) or "nenhum SEM_CORRECAO nem NONE"),
             "  - mudanca: decidir se a falha e do runtime (sdk-scout, uma sessao Claude Code), da medida ou do "
             "comparador, e se a passada deste jogo volta",
             "  - origem: regra M497",
             "  - chave: sem-jogo:%s" % sig[:80],
             "  - categoria: Script"])


def entry_igual(runs, sig, names, places):
    """Fernando, 2026-11-21: SNX_SEM_IGUAL rounds in a row of one failure, each with a patch in the game and the verdict
    IGUAL. The ladder only spent more rounds there: 83 of 116 verdicts of November were IGUAL. The entry parks the
    failure for a session, with the files of the patches that the game refuted."""
    tried = []
    for r in runs:
        try:
            for l in open(os.path.join(r, "patch.diff"), errors="replace"):
                if l.startswith("+++ b/") and l[6:].strip() not in tried:
                    tried.append(l[6:].strip())
        except OSError:
            pass
    return ("aberta: decidir: %d rodadas seguidas da mesma falha com patch no jogo e veredito IGUAL (%s). A passada "
            "deste jogo acabou" % (len(runs), sig),
            ["  - data: %s" % os.path.basename(runs[-1])[:10],
             "  - rodada: %s" % names,
             "  - arquivo: nenhum (decisao do Fernando)",
             "  - evidencia: os relatorio.md e jogo.txt dessas rodadas. Lugares dos planos: %s" % (", ".join(places[:8]) or "nenhum"),
             "  - patches refutados pelo jogo: %s" % (", ".join(tried[:8]) or "nenhum patch.diff"),
             "  - mudanca: decidir numa sessao (sdk-scout, crash-triage) qual mecanismo os patches nao tocaram, e se a "
             "passada deste jogo volta",
             "  - origem: regra sem-igual",
             "  - chave: igual:%s" % sig[:80],
             "  - categoria: Script"])


def entry_goal(runs, tipo, scan):
    last = runs[-1]
    gid = scan.get("title_id") or "?"
    names = ", ".join(os.path.basename(r.rstrip("/")) for r in runs)
    if tipo == "fps":
        title = ("aberta: decidir: %d rodadas seguidas do objetivo fps sem patch aceito (%s). O fps desta passada acabou, "
                 "e a passada seguiu para a imagem" % (len(runs), gid))
        found = _text(os.path.join(last, "fps-quedas-resumo.txt"), 900) or "sem fps-quedas-resumo.txt"
        change = ("decidir o que fazer com as quedas que ficaram: uma feature de features/FPS.txt, um estudo numa sessao "
                  "Claude Code, ou outro piso em fps-alvo/")
    else:
        title = ("aberta: decidir: %d rodadas seguidas do objetivo imagem sem patch aceito (%s). A passada deste jogo "
                 "acabou" % (len(runs), gid))
        f = scan.get("failure") or {}
        found = (f.get("fatal") if isinstance(f, dict) else str(f)) or "sem a falha da imagem no scan.json"
        change = "decidir se a cena e um erro do runtime, da referencia (referencias/<id>/) ou do comparador (referencia.py)"
    return title, ["  - data: %s" % os.path.basename(last)[:10],
                   "  - rodada: %s" % names,
                   "  - arquivo: nenhum (decisao do Fernando)",
                   "  - evidencia: %s" % found,
                   "  - mudanca: %s" % change,
                   "  - origem: plano explora-60fps",
                   "  - chave: %s:%s" % (tipo, gid),
                   "  - categoria: Script"]


def write(md, runs, tipo=""):
    title, lines = entry(runs, tipo)
    field = {m.group(1): m.group(2) for l in lines if (m := re.match(r"^  - (\w+): (.*)$", l))}
    cand = {"chave": field["chave"], "ideia": title.split(": ", 1)[1], "arquivo": field["arquivo"],
            "evidencia": field["evidencia"], "mudanca": field["mudanca"], "origem": field["origem"],
            "render": lambda n: "- **M%03d**, %s\n%s\n" % (n, title, "\n".join(lines))}
    # one function for the ID of every entry (melhorias.adiciona): its lock, the four files and the same change.
    # No entry: the same failure (or goal of the game) already waits for Fernando
    added = melhorias.adiciona(md, [cand])
    return "M%03d" % added[0]["id"] if added else None


def self_test():
    d = tempfile.mkdtemp(prefix="snx-m497-")
    md = os.path.join(d, "MELHORIAS.md")
    open(md, "w").write("- **M010**, aberta: x\n")
    runs = []
    for i in range(5):
        r = os.path.join(d, "2026-11-12_00000%d" % i)
        os.makedirs(r)
        json.dump({"signature": "image differs"}, open(os.path.join(r, "scan.json"), "w"))
        json.dump({"places": [{"file": "src/a.c", "first": 10 + i % 2}]}, open(os.path.join(r, "plano.json"), "w"))
        open(os.path.join(r, "patch-reply-x.md"), "w").write("SEM_CORRECAO: the files do not show it")
        runs.append(r)
    first = write(md, runs)
    again = write(md, runs)
    t = open(md).read()
    ok = (first == "M011" and again is None and "aberta: decidir:" in t and "src/a.c:10, src/a.c:11" in t
          and t.count("SEM_CORRECAO") == 1)
    # the goals of plan explora-60fps: fps with the drops of the base, and imagem with the scene
    for r in runs[-3:]:
        json.dump({"title_id": "0100A00000000000", "failure": {"fatal": "image differs from the reference: 12 capturas"}},
                  open(os.path.join(r, "scan.json"), "w"))
    open(os.path.join(runs[-1], "fps-quedas-resumo.txt"), "w").write("The base has a median of 7 drops\nat 71 s: 3 s under 45 fps\n")
    fps, img, fps2 = write(md, runs[-3:], "fps"), write(md, runs[-3:], "imagem"), write(md, runs[-3:], "fps")
    t = open(md).read()
    ok = ok and fps == "M012" and img == "M013" and fps2 is None and "median of 7 drops | at 71 s" in t \
        and "chave: imagem:0100A00000000000" in t and "12 capturas" in t
    # IGUAL with a patch in the game (2026-11-21): the files of the patches go into the entry, once
    for r in runs[:3]:
        json.dump({"signature": "guest crash at 0x10"}, open(os.path.join(r, "scan.json"), "w"))
        open(os.path.join(r, "patch.diff"), "w").write("--- a/src/b.c\n+++ b/src/b.c\n@@ -1 +1 @@\n-x\n+y\n")
    ig, ig2 = write(md, runs[:3], "igual"), write(md, runs[:3], "igual")
    t = open(md).read()
    ok = ok and ig == "M014" and ig2 is None and "veredito IGUAL (guest crash at 0x10)" in t \
        and "patches refutados pelo jogo: src/b.c\n" in t and "chave: igual:guest crash at 0x10" in t
    print("decidir_sem_jogo self-test: %s" % ("ok" if ok else "FALHOU"))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--teste"]:
        self_test()
    a = sys.argv[1:]
    kind = ""
    if a[1:2] == ["--tipo"]:
        kind, a = a[2], a[:1] + a[3:]
    print(write(a[0], a[1:], kind) or "ja existe")

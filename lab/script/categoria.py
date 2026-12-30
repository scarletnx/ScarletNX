#!/usr/bin/env python3
# categoria.py: the category of an entry of MELHORIAS.md (Fernando, 2026-11-06: "categorias, como iOS, MacOS, SW2, se
# forem melhorias especificas para uma plataforma; se for pro script em si, Script"). melhorias.py writes it in each
# new entry (the field "  - categoria: X"), aplica_melhoria.py --categoria X and option 8 of the menu filter by it.
#   categoria.py ENTRY_TEXT...      prints the category of the text
#   categoria.py --preenche MD      gives a category to each entry of MD that has none, and prints the counts
#   categoria.py teste              the self-test (asserts), silent when it passes
# The category comes from words of the idea, the files and the change, not from the round: a round of the iPhone also
# finds defects of the script itself. Two platforms in one entry make it Script (the change is for all of them).
import fcntl, os, re, sys

CATEGORIAS = ("iOS", "MacOS", "SW2", "Simulador", "Mini", "Script")
# the order matters: SW2 first (a Switch 2 entry also says "Mac"), then the iPhone, the simulator, the mini-server
PALAVRAS = (
    ("SW2", r"switch ?2|\bsw2\b|wt-switch2|home-sw2|ounce|rodadas-switch2|\.lock-sw2"),
    ("iOS", r"iphone|\bios\b|ios_|-ios\b|jetsam|afcclient|stikdebug|livecontainer|testar-iphone|memorystatus|"
            r"devicectl|xcuitest|runner de ui|\.app-ios|rodadas-ios"),
    ("Simulador", r"simulador|testar-simulador|simctl|rodadas-sim\b"),
    ("Mini", r"mini-server|mini\.sh|mini-pr\.sh|\.lock-mini"),
    ("MacOS", r"\bmacos\b|no mac\b|do mac\b|moltenvk|kosmickrisp|jogar_mac|testar-macos|recompila-mac"),
)


def de(texto):
    t = texto.lower()
    achou = [c for c, rx in PALAVRAS if re.search(rx, t)]
    if "SW2" in achou:   # a Switch 2 game runs on the Mac: the Mac words do not make it two platforms
        achou = [c for c in achou if c != "MacOS"]
    return achou[0] if len(achou) == 1 else "Script"


ENTRY = re.compile(r"^- \*\*M(\d+)\*\*, ")


def preenche(md):
    with open(os.path.realpath(md) + ".lock", "w") as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        lines = open(md, encoding="utf-8").read().split("\n")
        out, i, conta = [], 0, {}
        while i < len(lines):
            if not ENTRY.match(lines[i]):
                out.append(lines[i]); i += 1
                continue
            j = i + 1
            while j < len(lines) and lines[j].startswith("  - "):
                j += 1
            bloco = lines[i:j]
            tem = next((l for l in bloco if l.startswith("  - categoria: ")), None)
            if tem:
                cat = tem.split(": ", 1)[1].strip()
            else:
                # the idea, the files and the change, not the evidence or the round: those name where it was seen
                campos = [bloco[0]] + [l for l in bloco if l.startswith(("  - arquivo: ", "  - mudanca: "))]
                cat = de("\n".join(campos))
                bloco = bloco + ["  - categoria: %s" % cat]
            conta[cat] = conta.get(cat, 0) + 1
            out += bloco
            i = j
        real = os.path.realpath(md)   # the night worktree has a link in place of the list: os.replace on it puts a file there
        tmp = real + ".categoria"
        open(tmp, "w", encoding="utf-8").write("\n".join(out))
        os.replace(tmp, real)
    print(" ".join("%s %d" % (c, conta.get(c, 0)) for c in CATEGORIAS))


def teste():
    assert de("o ios_fps do lib/jogar.sh grava o ini") == "iOS"
    assert de("as probes do Switch 2 nao aplicam no Mac") == "SW2"
    assert de("o check_compile.py le os headers da wt-main") == "Script"
    assert de("o jogo no iPhone e no macOS") == "Script"
    assert de("o app do simulador abre sem o jogo") == "Simulador"
    assert de("o MoltenVK do Mac") == "MacOS"
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        md = os.path.join(d, "M.md")
        open(md, "w").write("# x\n\n- **M001**, aberta: o iPhone\n  - arquivo: lib/jogar.sh\n"
                            "- **M002**, feita: a ideia\n  - arquivo: plan.py\n  - categoria: MacOS\n")
        import contextlib, io
        with contextlib.redirect_stdout(io.StringIO()):
            preenche(md)
            preenche(md)   # a second run changes nothing
        t = open(md).read()
        assert t.count("categoria:") == 2 and "  - arquivo: lib/jogar.sh\n  - categoria: iOS\n" in t, t
        assert "  - categoria: MacOS\n" in t, t


if __name__ == "__main__":
    a = sys.argv[1:]
    if a == ["teste"]:
        teste()
    elif a[:1] == ["--preenche"] and len(a) == 2:
        preenche(a[1])
    elif a:
        print(de(" ".join(a)))
    else:
        print(open(__file__).read().split("\nimport")[0], file=sys.stderr)
        sys.exit(2)

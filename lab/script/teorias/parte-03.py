def _avisos_app(linhas):
    out = []
    for campo, texto in (("build", "builds diferentes: a diferenca pode ser do build, nao do modo"),
                         ("ini_sha", "inis diferentes (o ini do jogo ou o settings.ini): a diferenca pode ser do ini, nao do modo")):
        vals = {m[campo] for l in linhas for m in l[6] if m.get(campo)}
        if len(vals) > 1:
            out += ["", "**Aviso:** %s (%d valores: %s)." % (texto, len(vals), ", ".join(sorted(vals)))]
    return out


def relatorio(d):
    t = le(os.path.join(d, "teoria.txt"))
    linhas, base = [], None
    for i, v in enumerate(t["variantes"]):
        pv = os.path.join(d, pasta(i, v))
        runs = sorted(r for r in os.listdir(pv) if re.fullmatch(r"r\d+", r)) if os.path.isdir(pv) else []
        ms = []
        for r in runs:
            try:
                ms.append(json.load(open(os.path.join(pv, r, "medidas.json"))))
            except (OSError, ValueError):
                ms.append({})
        try:
            meta = json.load(open(os.path.join(pv, "variante.json")))
        except (OSError, ValueError):
            meta = {}
        fps = [m["fps"] for m in ms if m.get("fps") is not None]
        fp = [m["footprint_pico_mib"] for m in ms if m.get("footprint_pico_mib") is not None]
        fal = [m["falha"] for m in ms if m.get("falha")]
        linhas.append((v, len(ms), fps, fp, fal, meta, ms))
        if base is None:
            base = (fps, fp, [m["sinal"] for m in ms if m.get("sinal") is not None])
    out = ["# Teoria: %s" % t["titulo"], "",
           "- tipo: %s, desempenho: %s, corridas por variante: %d" % (t["tipo"], t["desempenho"], t["corridas"]),
           "- a base e a primeira variante. Uma celula so ganha marca com %d corridas boas nos dois lados, faixas que "
           "nao se cruzam e uma diferenca de %d%% no fps ou %d MiB no footprint" % (MIN_BOAS, FPS_PCT, FP_MIB), "",
           "| variante | corridas | fps | vs base | footprint pico (MiB) | vs base | falhas | recompile (s) | codigo (MiB) | carga |",
           "|---|---|---|---|---|---|---|---|---|---|"]
    app = t["tipo"] == "app"
    if app:
        out[-2] += " build | memoria no inicio (MiB) |"
        out[-1] += "---|---|"
    sinal = bool(t.get("sinal"))
    if sinal:
        out.insert(-2, "- sinal: as linhas do game.log que casam com `%s`, por corrida (a marca pede uma diferenca de 1 "
                       "linha ou mais)" % t["sinal"])
        out.insert(-2, "")
        out[-2] += " sinal | vs base |"
        out[-1] += "---|---|"
    for i, (v, n, fps, fp, fal, meta, ms) in enumerate(linhas):
        vf = "base" if i == 0 else marca(base[0], fps, limiar_pct=FPS_PCT)
        vm = "base" if i == 0 else marca(base[1], fp, limiar_abs=FP_MIB)
        if fal:
            ts = sorted({f["t"] for f in fal if f.get("t") is not None})
            falhas = "%d/%d (%s%s)" % (len(fal), n, fal[0]["outcome"], ", aos " + ", ".join("%d s" % x for x in ts) if ts else "")
        else:
            falhas = "0/%d" % n
        cg = [m["carga"] for m in ms if m.get("carga") is not None]
        out.append("| `%s` | %d (fps em %d) | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            v, n, len(fps), faixa(fps), vf, faixa(fp) if fp else "sem valor", vm, falhas,
            meta.get("recompile_s", "-"), meta.get("tamanho_mib", "-"), (faixa(cg) if cg else "-") + (" (GPU %s%%)" % faixa(gp) if (gp := [m["gpu_pct"] for m in ms if m.get("gpu_pct") is not None]) else "")) + (
            " %s | %s |" % (", ".join(sorted({m["build"] for m in ms if m.get("build")})) or "-",
                            faixa([m["memoria_inicio_mib"] for m in ms if m.get("memoria_inicio_mib") is not None]))
            if app else "") + (
            " %s | %s |" % (faixa(sv), "base" if i == 0 else marca(base[2], sv, limiar_abs=1))
            if sinal and (sv := [m["sinal"] for m in ms if m.get("sinal") is not None]) is not None else ""))
    out += _avisos_app(linhas) if app else []
    p = os.path.join(d, "RELATORIO.md")
    open(p, "w").write("\n".join(out) + "\n")
    print(p)


def _teste_app(d):
    def teo(texto):
        p = os.path.join(d, "t.txt")
        open(p, "w").write("titulo: t\ntipo: app\n" + texto)
        return le(p)
    t = teo("variantes: modo=jit | modo=estatico | modo=livecontainer\ncorridas: 4\n")
    assert t["variantes"] == ["modo=jit", "modo=estatico", "modo=livecontainer"] and t["corridas"] == 4
    for ruim in ("variantes: modo=jit | modo=nce\ncorridas: 4\n", "variantes: modo=jit | modo=jit opt=3\ncorridas: 4\n",
                 "variantes: modo=jit | fps_limit=0\ncorridas: 4\n", "variantes: modo=jit | modo=estatico\ncorridas: 3\n"):
        try:
            teo(ruim)
        except ValueError:
            continue
        raise AssertionError("aceitou: %r" % ruim)
    os.makedirs(os.path.join(d, "r"))
    open(os.path.join(d, "r", "game.log"), "w").write(
        "[   0.10] available memory before the first allocation: 4088 MiB\n[  40.00] perf: 30.0 frames a second\n")
    json.dump({"outcome": "no failure logged", "build": "ScarletNX x (clang 21)"}, open(os.path.join(d, "r", "game.scan.json"), "w"))
    open(os.path.join(d, "r", "game.ini"), "w").write("fps_limit=0\n")
    m = medidas(os.path.join(d, "r"), "1")
    assert m["memoria_inicio_mib"] == 4088 and m["build"] == "ScarletNX x (clang 21)" and len(m["ini_sha"]) == 12, m

def _teste_relatorio_app(d):
    res = os.path.join(d, "res")
    os.makedirs(res)
    open(os.path.join(res, "teoria.txt"), "w").write("titulo: t\ntipo: app\nvariantes: modo=jit | modo=estatico\ncorridas: 4\n")
    for i, v, b in ((0, "modo=jit", "A"), (1, "modo=estatico", "B")):
        os.makedirs(os.path.join(res, pasta(i, v), "r1"))
        json.dump({"fps": 30.0, "build": b, "memoria_inicio_mib": 4088, "ini_sha": "x"},
                  open(os.path.join(res, pasta(i, v), "r1", "medidas.json"), "w"))
    import contextlib
    import io
    with contextlib.redirect_stdout(io.StringIO()):
        relatorio(res)
    r = open(os.path.join(res, "RELATORIO.md")).read()
    assert "memoria no inicio (MiB) |" in r and "builds diferentes" in r and "inis diferentes" not in r, r
    assert "| `modo=jit` | 1 (fps em 1) | 30.0 (30.0-30.0) | base |" in r and "| A | 4088.0 (4088.0-4088.0) |" in r, r
    tab = [l for l in r.splitlines() if l.startswith("|")]
    assert len({l.count("|") for l in tab}) == 1, tab   # the header, the line under it and the rows: one width

def _teo_rt(d, texto):
    p = os.path.join(d, "t.txt")
    open(p, "w").write("titulo: t\ntipo: runtime\n" + texto)
    return le(p)


def _teste_runtime(d):
    global PATCHES
    PATCHES = os.path.join(d, "patches")
    os.makedirs(PATCHES)
    open(os.path.join(PATCHES, "p1.patch"), "w").write("")
    t = _teo_rt(d, "variantes: base | patch:p1 env:SDL_AUDIO_DRIVER=dummy\nsegundos: 180\nsinal: texture of format\n")
    assert t["variantes"] == ["base", "patch:p1 env:SDL_AUDIO_DRIVER=dummy"] and t["segundos"] == "180", t
    # base: (2026-11-06): a commit of the wt-main repo, only in the tipo runtime
    t = _teo_rt(d, "variantes: base | patch:p1\nbase: HEAD\n")
    assert t["base"] == "HEAD", t
    for ruim in ("variantes: base | patch:p1\nbase: nao-e-um-commit\n", "variantes: base | patch:p1\nbase: HEAD;ls\n"):
        try:
            _teo_rt(d, ruim)
            raise AssertionError("aceitou " + ruim)
        except ValueError:
            pass
    assert _teo_rt(d, "variantes: base | pcs:9f0e2a4,87f97f0\n")["variantes"][1] == "pcs:9f0e2a4,87f97f0"
    for ruim in ("variantes: base | patch:nada\n", "variantes: base | pcs:0x9f0e2a4\n", "variantes: base | env:x\n", "variantes: base | env:A=1\nsegundos: 5\n",
                 "variantes: base | env:A=1\nsinal: (\n"):
        try:
            _teo_rt(d, ruim)
        except ValueError:
            continue
        raise AssertionError("aceitou: %r" % ruim)
    open(os.path.join(d, "r", "game.log"), "a").write("[  50.00] nvn: the first texture of format 3\n[  51.00] nvn: the first texture of format 9\n")
    assert medidas(os.path.join(d, "r"), "0", "texture of format")["sinal"] == 2
    assert "sinal" not in medidas(os.path.join(d, "r"), "0")

def _teste_relatorio_sinal(d):
    import contextlib
    import io
    res2 = os.path.join(d, "res2")
    os.makedirs(res2)
    open(os.path.join(res2, "teoria.txt"), "w").write("titulo: t\ntipo: runtime\nvariantes: base | env:A=1\nsinal: x\n")
    for i, v, ns in ((0, "base", (3, 3, 4)), (1, "env:A=1", (9, 10, 9))):
        for k, n in enumerate(ns):
            os.makedirs(os.path.join(res2, pasta(i, v), "r%d" % k))
            json.dump({"sinal": n}, open(os.path.join(res2, pasta(i, v), "r%d" % k, "medidas.json"), "w"))
    with contextlib.redirect_stdout(io.StringIO()):
        relatorio(res2)
    r = open(os.path.join(res2, "RELATORIO.md")).read()
    assert "| codigo (MiB) | carga | sinal | vs base |" in r and "**MAIS ALTO +6.0** |" in r, r

def _teste_roteiro_carga(d):
    # roteiro, save and carga (2026-11-06, worcester)
    rot = [f[:-4] for f in os.listdir(os.path.join(HERE, "roteiros")) if f.endswith(".ini")]
    if rot:
        t = _teo_rt(d, "variantes: base | env:A=1\nroteiro: %s\nsave: novo\n" % rot[0])
        assert t.get("roteiro") == rot[0] and t.get("save") == "novo", t
    for ruim in ("variantes: base | env:A=1\nroteiro: nao-existe\n", "variantes: base | env:A=1\nsave: velho\n"):
        try:
            _teo_rt(d, ruim)
            raise AssertionError("aceitou: %r" % ruim)
        except ValueError:
            pass
    os.makedirs(os.path.join(d, "rc"), exist_ok=True)
    open(os.path.join(d, "rc", "carga.txt"), "w").write("1 4.0 50\n2 6.0 70\n")
    mc = medidas(os.path.join(d, "rc"), "0")
    assert mc.get("carga") == 5.0 and mc.get("gpu_pct") == 60, mc

def teste():
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        _teste_app(d)
        _teste_relatorio_app(d)
        _teste_runtime(d)
        _teste_relatorio_sinal(d)
        _teste_roteiro_carga(d)


def plano(nome, base=None):
    """The dry run of a theory (2026-11-06, worcester): what each variant would do, with no build and no game. It checks
    that each variant's patches apply in order on the base tree (git apply --check on a scratch copy of the index), that
    its settings keys exist, and that its roteiro fits the runtime's 4095 bytes of script. Returns the number of problems."""
    import subprocess, tempfile
    t = le(os.path.join(DIR, nome + ".txt"))
    base = base or os.path.expanduser("~/Documents/ScarletNX/lab/main")
    ref = t.get("base") or "HEAD"   # the base: field, or the tree's HEAD
    head = subprocess.run(["git", "-C", base, "log", "-1", "--format=%h %cs", ref], capture_output=True, text=True).stdout.strip()
    print("# %s (%s): %s, %d corridas por variante, %s s" % (nome, t["tipo"], t["titulo"], t["corridas"],
                                                             t.get("segundos") or ("90" if t["desempenho"] == "1" else "60")))
    print("- base do build: %s%s (%s)" % (base, " em " + ref if ref != "HEAD" else "", head or "nao e um repo git"))
    erros = 0
    if t.get("roteiro"):
        rot = os.path.join(HERE, "roteiros", t["roteiro"] + ".ini")
        sc = next((l.split("=", 1)[1].strip() for l in open(rot, encoding="utf-8") if l.startswith("script=")), "")
        ok = 0 < len(sc) <= 4095
        erros += not ok
        print("- roteiro: %s, script de %d bytes (%s)" % (rot, len(sc), "cabe" if ok else "PASSA DE 4095: o runtime ignora"))
    else:
        print("- roteiro: o do jogo (roteiros/<title ID>.ini)")
    print("- save: %s" % ("novo em cada corrida (o save do lab fica de lado na passada)" if t.get("save") else "o do lab"))
    if t.get("sinal"):
        print("- sinal: %s" % t["sinal"])
    for i, v in enumerate(t["variantes"]):
        items = v.split()
        pats = [x[6:] for x in items if x.startswith("patch:")]
        envs = [x[4:] for x in items if x.startswith("env:")]
        sets = ["--" + x for x in items if "=" in x and not x.startswith(("env:", "patch:", "pcs:"))]
        print("\n## v%d: `%s`%s" % (i, v, " (base)" if i == 0 else ""))
        print("- runtime: %s" % ("build da wt-test com %s" % ", ".join(pats) if pats else "o da base"))
        print("- settings: %s" % (" ".join(sets) or "nenhum"))
        print("- ambiente: %s" % (" ".join(envs) or "nenhum"))
        if pats:
            with tempfile.TemporaryDirectory() as td:
                idx = os.path.join(td, "index")
                env = dict(os.environ, GIT_INDEX_FILE=idx)
                subprocess.run(["git", "-C", base, "read-tree", ref], env=env, capture_output=True)
                for pn in pats:
                    pf = os.path.join(PATCHES, pn + ".patch")
                    r = subprocess.run(["git", "-C", base, "apply", "--cached", pf], env=env, capture_output=True, text=True)
                    if r.returncode:
                        erros += 1
                        why = (r.stderr.strip().splitlines() or ["?"])[0]
                        print("- patch %s: NAO APLICA na base (%s)" % (pn, why))
                        break
                    print("- patch %s: aplica" % pn)
    print("\n%s" % ("Pronta para rodar." if not erros else "%d problema(s): a passada para nisso." % erros))
    return erros


def main(a):
    try:
        if a[:1] == ["lista"]:
            lista()
        elif a[:1] == ["le"] and len(a) == 2:
            le_cmd(a[1])
        elif a[:1] == ["medidas"] and len(a) in (3, 4):
            medidas(*a[1:])
        elif a[:1] == ["relatorio"] and len(a) == 2:
            relatorio(a[1])
        elif a[:1] == ["plano"] and len(a) in (2, 3):
            return 1 if plano(*a[1:]) else 0
        elif a == ["teste"]:
            teste()
        else:
            print(__doc__ or open(__file__).read().split("\nimport")[0], file=sys.stderr)
            return 2
    except (ValueError, OSError) as e:
        print("teorias: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

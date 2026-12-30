def lista():
    for f in sorted(os.listdir(DIR)) if os.path.isdir(DIR) else []:
        if not f.endswith(".txt"):
            continue
        try:
            t = le(os.path.join(DIR, f))
            if (n := script_longo(t)):
                print("teorias: %s: roteiro com script de %d bytes, o runtime ignora acima de 4095" % (f, n), file=sys.stderr)
                continue
            print("%s\t%s" % (f[:-4], t["titulo"]))
        except (ValueError, OSError) as e:
            print("teorias: %s: %s" % (f, e), file=sys.stderr)


def le_cmd(nome):
    t = le(os.path.join(DIR, nome + ".txt"))
    if (n := script_longo(t)):
        print("teorias: %s.txt: roteiro com script de %d bytes, o runtime ignora acima de 4095" % (nome, n), file=sys.stderr)
        sys.exit(1)
    q = shlex.quote
    print("TEO_TITULO=%s TEO_TIPO=%s TEO_DESEMPENHO=%s TEO_CORRIDAS=%d TEO_SEGUNDOS=%s TEO_SINAL=%s" % (
        q(t["titulo"]), t["tipo"], t["desempenho"], t["corridas"], t.get("segundos", ""), q(t.get("sinal", ""))))
    print("TEO_ROTEIRO=%s TEO_SAVE=%s TEO_BASE=%s" % (q(t.get("roteiro", "")), q(t.get("save", "")), q(t.get("base", ""))))
    if t.get("screenshots"):
        print("TEO_SCREENSHOTS=%s" % t["screenshots"])
    print("TEO_VARIANTES=(%s)" % " ".join(q(v) for v in t["variantes"]))
    print("TEO_PASTAS=(%s)" % " ".join(q(pasta(i, v)) for i, v in enumerate(t["variantes"])))
    if t["tipo"] == "app":
        print("TEO_MODOS=(%s)" % " ".join(v.partition("=")[2] for v in t["variantes"]))


def medidas(rundir, desemp, sinal=""):
    fps, fp, t_fail, mem0, nsinal = [], [], None, None, 0
    rs = re.compile(sinal) if sinal else None
    log = os.path.join(rundir, "game.log")
    for m in map(TS.match, open(log, encoding="utf-8", errors="replace")) if os.path.exists(log) else []:
        if not m:
            continue
        t, text = float(m.group(1)), m.group(2)
        if (p := PERF.search(text)) and (desemp != "1" or t >= WARMUP_S):
            fps.append(float(p.group(1)))
        if (f := FP.search(text)):
            fp.append(int(f.group(1)))
        if t_fail is None and FAIL.search(text):
            t_fail = int(t)
        if mem0 is None and (m0 := MEM0.search(text)):
            mem0 = int(m0.group(1))
        if rs and rs.search(text):
            nsinal += 1
    fps, fp, mem0 = _soma_console(rundir, desemp, fps, fp, mem0)
    falha, scan = _falha_e_scan(rundir, t_fail)
    d = {"fps": round(sum(fps) / len(fps), 1) if fps else None,
         "footprint_pico_mib": max(fp) if fp else None,
         "falha": falha, "sem_log": not os.path.exists(log)}
    if rs:
        d["sinal"] = nsinal
    _carga(rundir, d)
    _builds(rundir, d, scan, mem0)
    json.dump(d, open(os.path.join(rundir, "medidas.json"), "w"), indent=1)
    return d


def _soma_console(rundir, desemp, fps, fp, mem0):
    # the iPhone: the game.log read from the container stops after about 50 s, and the whole run is in the day's
    # console log (2026-11-05). console-run.log is its part from the last "ScarletNX starts". Its lines have no time,
    # so a speed theory skips the perf: lines of the loading screens by their frame count (1 shown or fewer)
    con = os.path.join(rundir, "console-run.log")
    if os.path.exists(con):
        cfps, cfp = [], []
        for text in open(con, encoding="utf-8", errors="replace"):
            if (p := PERF.search(text)) and ((s := re.search(r"\((\d+) shown in all\)", text)) is None or desemp != "1" or int(s.group(1)) > 1):
                cfps.append(float(p.group(1)))
            if (f := FP.search(text)):
                cfp.append(int(f.group(1)))
            if mem0 is None and (m0 := MEM0.search(text)):
                mem0 = int(m0.group(1))
        if len(cfps) >= len(fps):
            fps = cfps
        fp += cfp
    return fps, fp, mem0


def _falha_e_scan(rundir, t_fail):
    con = os.path.join(rundir, "console-run.log")
    scan = {}
    try:
        scan = json.load(open(os.path.join(rundir, "game.scan.json")))
    except (OSError, ValueError):
        pass
    out = scan.get("outcome")
    # the iPhone: a kill by iOS for memory is in the syslog of the run (morte.txt), and the scan of a cut log says hang
    try:
        morte = open(os.path.join(rundir, "morte.txt"), encoding="utf-8", errors="replace").read().strip()
    except OSError:
        morte = ""
    if morte:
        out = "killed by iOS for memory"
        scan["signature"] = morte[:160]
    elif os.path.exists(con) and out == "killed by system":
        out = None   # the iPhone: the lab ends each run, and the scan of the cut log takes that for a kill
    # as t_falha of lib/historico.sh: an app that the system killed failed at the end of its log
    if t_fail is None and out == "killed by system" and scan.get("seconds") is not None and not os.path.exists(con):
        t_fail = int(scan["seconds"])
    falha = None
    if out and out != "no failure logged":
        falha = {"outcome": out, "signature": scan.get("signature") or out, "t": t_fail}
    return falha, scan


def _carga(rundir, d):
    try:
        ls = [l.split() for l in open(os.path.join(rundir, "carga.txt"))]
        cs = [float(x[1]) for x in ls if len(x) >= 2]
        gs = [float(x[2]) for x in ls if len(x) >= 3]
        if cs:
            d["carga"] = round(sum(cs) / len(cs), 1)
        if gs:
            d["gpu_pct"] = round(sum(gs) / len(gs))
    except (OSError, ValueError):
        pass


def _builds(rundir, d, scan, mem0):
    # tipo app (2026-11-06): the build and the inis of the run, so that the report can warn about two builds or two inis
    inis = [os.path.join(rundir, n) for n in ("game.ini", "settings.ini") if os.path.exists(os.path.join(rundir, n))]
    if mem0 is not None or scan.get("build") or inis:
        d["memoria_inicio_mib"] = mem0
        d["build"] = scan.get("build")
        d["ini_sha"] = hashlib.sha1(b"".join(open(f, "rb").read() for f in inis)).hexdigest()[:12] if inis else None


def faixa(vals):
    return "%.1f (%.1f-%.1f)" % (sum(vals) / len(vals), min(vals), max(vals)) if vals else "sem valor"


def marca(base, var, limiar_pct=None, limiar_abs=None):
    """The cell of a variant against the base: a mark only with 3 good runs on each side, ranges that do not overlap,
    and a difference past the limit of the measure."""
    if not base and not var:
        return "-"
    if len(base) < MIN_BOAS or len(var) < MIN_BOAS:
        return "poucas corridas"
    mb, mv = sum(base) / len(base), sum(var) / len(var)
    if min(var) <= max(base) and min(base) <= max(var):
        return "dentro do ruido"
    d = mv - mb
    if limiar_pct is not None and (mb == 0 or abs(d) * 100 / mb < limiar_pct):
        return "dentro do ruido"
    if limiar_abs is not None and abs(d) < limiar_abs:
        return "dentro do ruido"
    return "**%s %+.1f**" % ("MAIS ALTO" if d > 0 else "MAIS BAIXO", d)



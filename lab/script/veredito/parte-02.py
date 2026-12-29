if obj == "aviso":
    # "area kind what" and the message of each item: the goal of a short "what" is in that form (2026-10-30)
    texts = "\n".join("%s %s %s %s" % (x.get("area", ""), x.get("kind", ""), x.get("what", ""), x.get("message", ""))
                      for x in b.get("missed", []) + b.get("warnings", []))
    if b.get("outcome") != "no failure logged":
        say("PIOROU: o patch fez o jogo falhar (%s)" % sb)
    elif (sil := subprocess.run([sys.executable, "-I", os.path.join(os.environ["HERE"], "silences.py"), r],
                                capture_output=True, text=True)).returncode:
        say("REJEITADO: %s" % sil.stdout.strip() if "rejected patch" in sil.stdout else
              "ESCONDE: o patch so tira a linha do aviso, o que o aviso descreve continua")
    elif alvo and alvo not in texts:
        # o aviso sumiu, mas um aviso novo e sinal de estrago: em 2026-10-30 um patch fez um cabecalho do pushbuffer
        # comer a palavra seguinte, e "gpu class 0" apareceu duas vezes. O juiz tinha dito MELHOROU
        # a host pointer ("image 0x10fa38500") changes from run to run: on 2026-10-30 the same warning of the
        # simulator, 4 times in each run before the patch, counted as new. Guest values (no 0x, "handle 00000130") stay
        import re
        def key(x):
            return (x.get("area"), x.get("kind"),
                    re.sub(r"\b0x[0-9a-f]{6,}\b", "0xADDR", str(x.get("what") or x.get("message") or "")))
        antes = {key(x) for x in a.get("missed", []) + a.get("warnings", [])}
        novos = [k for k in {key(x) for x in b.get("missed", []) + b.get("warnings", [])} - antes if alvo not in k[2]]
        if novos:
            say("PIOROU: o aviso \"%s\" sumiu, mas apareceu %s" % (alvo, "; ".join("%s %s %s" % k for k in novos[:3])))
        else:
            say("MELHOROU: o aviso \"%s\" sumiu" % alvo)
    else:
        say("IGUAL: o aviso \"%s\" continua" % alvo)
elif obj == "fps":
    if b.get("outcome") != "no failure logged":
        say("PIOROU: o patch fez o jogo falhar (%s)" % sb)
    elif fa and fb and not curto and float(fb) > float(fa) * 1.05:
        say("MELHOROU: %s fps para %s fps" % (fa, fb))
    elif curto:
        say("IGUAL: %s fps para %s fps" % (fa or "?", fb or "?"))
    elif qa.isdigit() and qb.isdigit() and fa and fb:
        # fewer drops is the goal, and the mean may fall by 2% at most. More drops is worse whatever the mean does
        na, nb, ma, mb = int(qa), int(qb), float(fa), float(fb)
        txt = "%d para %d quedas (a mediana de 3 runs), media de %s para %s fps" % (na, nb, fa, fb)
        if nb < na and mb >= ma * 0.98:
            say("MELHOROU: " + txt)
        elif nb > na:
            say("PIOROU: " + txt)
        elif nb == na and abs(mb - ma) <= ma * 0.02:
            say("IGUAL: " + txt)
        else:
            say("MUDOU: " + txt)
    else:
        say("IGUAL: %s fps para %s fps (menos de 5%%)" % (fa or "?", fb or "?"))
elif img_down:
    say("MUDOU: a faixa de capturas ruins caiu de %d para %d (antes %s, com o patch %s, %s s)" % (
        ra, rb, sa, sb, b.get("seconds")))
elif sb == sa and fatal_moved and not mem and not img:
    say("MUDOU: o fatal esta em outro endereco ou lr (base %s lr %s, com o patch %s lr %s): %s" % (
        "%x" % _fa[0], "%x" % _fa[1] if _fa[1] is not None else "?",
        "%x" % _fb[0], "%x" % _fb[1] if _fb[1] is not None else "?", sb))
elif sb == sa or mem or img:
    # the measure first: the peak footprint in the 10 s before the death of the base. One run gives a verdict "numa run",
    # and the caller runs the game 2 more times (M032): then 2 of the 3 runs must agree
    lim = float(os.environ.get("SNX_PICO_MIB", "100"))
    base_logs = [os.path.join(r, "jogo.log")] + [p for p in os.environ.get("SNX_BASE_EXTRA", "").split() if os.path.isfile(p)]
    pa, end = peak_footprint(base_logs[0])
    logs = [os.path.join(r, "jogo-com-patch.log")] + os.environ.get("SNX_LOGS_EXTRA", "").split()
    peaks = [peak_footprint(p, end)[0] if os.path.isfile(p) else None for p in logs]
    # the peak in the burst of the scene when the base has one: a run with no burst did not reach the scene and does
    # not count ("?"), and a window by time no longer takes the peak before a burst that came later
    ba, _ = burst_peak(base_logs[0])
    if ba is not None:
        base_peaks = [v for v in (burst_peak(p)[0] for p in base_logs) if v is not None]
        peaks = [burst_peak(p)[0] if os.path.isfile(p) else None for p in logs]
    else:
        base_peaks = [v for v in (peak_footprint(p, end)[0] for p in base_logs) if v is not None]
    if base_peaks:
        import statistics
        pa = int(round(statistics.median(base_peaks)))
    base_tag = "%d base runs (median %d MiB)" % (len(base_peaks), pa) if len(base_peaks) > 1 and pa is not None else "the base run"
    base_contra = ("mediana de %d MiB (%d runs da base)" % (pa, len(base_peaks)) if len(base_peaks) > 1 else "%d MiB" % pa) if pa is not None else "?"
    medida = ""
    if pa is not None and peaks[0] is not None:
        lista = ", ".join("%d MiB" % p if p is not None else "?" for p in peaks)
        PICOS.append("the peak footprint in the 10 s before the death of the base (%.2f to %.2f s): %d MiB in %s, "
                     "%s in the run%s with the change" % (max(0.0, end - 10), end, pa, base_tag, lista, "s" if len(peaks) > 1 else ""))
        down = [p for p in peaks if p is not None and p <= pa - lim]
        up = [p for p in peaks if p is not None and p >= pa + lim]
        if os.environ.get("SNX_TEMPOS_EXTRA") is None:
            if os.environ.get("SNX_REPETE") != "1":
                down = up = []
            if down:
                medida = "MELHOROU: o pico do footprint caiu de %d para %d MiB (%+d MiB) nos 10 s antes da morte da base, numa run: %s" % (
                    pa, peaks[0], peaks[0] - pa, sb)
            elif up:
                medida = "PIOROU: o pico do footprint subiu de %d para %d MiB (%+d MiB) nos 10 s antes da morte da base, numa run: %s" % (
                    pa, peaks[0], peaks[0] - pa, sb)
        elif len(down) >= 2:
            medida = "MELHOROU: o pico do footprint caiu %d MiB ou mais em %d de %d runs (%s, contra %s): %s" % (
                lim, len(down), len(peaks), lista, base_contra, sb)
        elif len(up) >= 2:
            medida = "PIOROU: o pico do footprint subiu %d MiB ou mais em %d de %d runs (%s, contra %s): %s" % (
                lim, len(up), len(peaks), lista, base_contra, sb)
    # the scene measure of a death by memory: the seconds that each run lives after its footprint reaches 3000 MiB, and
    # its footprint at the moment after the start where the base died. The peak sits at the kill in each run, and a run
    # that lived 30 s more in the scene was only 1.14 times the base in total, so IGUAL took it (2026-11-04)
    if not medida and mem:
        sa_ = scene(os.path.join(r, "jogo.log"))
        if sa_:
            base_live = sa_[1] - sa_[0]
            base_fp = footprint_at(sa_[2], sa_[1])
            runs = [scene(p) if os.path.isfile(p) else None for p in logs]
            lives = [x[1] - x[0] if x else None for x in runs]
            fps = [footprint_at(x[2], x[0] + base_live) if x else None for x in runs]
            longer = sum(1 for v in lives if v is not None and v >= base_live + 10)
            lower = sum(1 for f in fps if f is not None and base_fp is not None and f <= base_fp - 150)
            shorter = sum(1 for v in lives if v is not None and v <= base_live - 10)
            lista = ", ".join("%.1f s" % v if v is not None else "?" for v in lives)
            PICOS.append("the scene (footprint from %d MiB): the base lived %.1f s in it, the run%s with the change %s"
                         % (3000, base_live, "s" if len(lives) > 1 else "", lista))
            three = os.environ.get("SNX_TEMPOS_EXTRA") is not None
            if not three and os.environ.get("SNX_REPETE") == "1" and (longer or lower):
                # one run: snx-etapas.sh sees "numa run" (uma_run) and runs the game 2 more times
                medida = "MUDOU: na cena, %s contra %.1f s da base, numa run: %s" % (lista, base_live, sb)
            elif three and longer >= 2:
                medida = "MELHOROU: o jogo viveu na cena 10 s ou mais alem da base em %d de %d runs (%s, contra %.1f s): %s" % (
                    longer, len(lives), lista, base_live, sb)
            elif three and lower >= 2:
                medida = "MELHOROU: o footprint caiu 150 MiB ou mais no mesmo ponto da cena em %d de %d runs (contra %d MiB): %s" % (
                    lower, len(fps), base_fp, sb)
            elif three and shorter >= 2 and base_live >= 12:
                medida = "PIOROU: o jogo viveu na cena 10 s ou menos que a base em %d de %d runs (%s, contra %.1f s): %s" % (
                    shorter, len(lives), lista, base_live, sb)
    # the same failure much later is a change (2026-11-02: a patch moved a death by memory from 72 s to 181 s, and the
    # verdict IGUAL dropped it). MUDOU sends it to the review, and the next round starts from it
    ta, tb = a.get("seconds"), b.get("seconds")
    if medida:
        say(medida)
    # a death before 2 s has no 1.5 times rule: a difference of tenths of a second is noise
    elif isinstance(ta, (int, float)) and isinstance(tb, (int, float)) and ta >= 2 and tb >= ta * 1.5:
        # one run is not enough (2026-11-03: the same key lived 141 s in one run and 78 s in another, and the base died
        # between 70 and 84 s). SNX_TEMPOS_EXTRA has the "seconds" of 2 more runs with the same patch or key ("?" for a
        # run with no log). MUDOU only when at least 2 of the 3 runs pass 1.5 times the base
        extra = os.environ.get("SNX_TEMPOS_EXTRA")
        if extra is None:
            say("MUDOU: a mesma falha bem mais tarde (%s s contra %s s): %s" % (tb, ta, sb))
        else:
            def num(x):
                try:
                    return float(x)
                except ValueError:
                    return None
            ts = [tb] + [num(x) for x in extra.split()]
            n = sum(1 for t in ts if t is not None and t >= ta * 1.5)
            lista = ", ".join("%g s" % t if t is not None else "? s" for t in ts)
            if n >= 2:
                say("MUDOU: a mesma falha bem mais tarde em %d de %d runs (%s, contra %s s): %s" % (n, len(ts), lista, ta, sb))
            else:
                say("IGUAL: a mesma falha, so %d de %d runs passou de 1,5 vezes o tempo da base (%s, contra %s s): %s"
                    % (n, len(ts), lista, ta, sb))
    else:
        say("IGUAL: a mesma falha com o patch (%s, %s s)" % (sb, tb))
elif b.get("outcome") == "no failure logged" and a.get("outcome") in ("image wrong", "image differs"):
    # 2026-11-11 (white scene): the base of an image failure runs to the end of the run, so its time is the length of the
    # run, not a death. The rule below said "IGUAL: lived only 207 s and the base failed at 207 s" to each Z-A patch,
    # also to one that made the image right. With most of the time of the base and no image failure, it is MELHOROU
    if isinstance(sec_a, (int, float)) and isinstance(sec_b, (int, float)) and sec_b < 0.9 * sec_a:
        # PIOROU, not IGUAL: an early stop does not test the image, so it must not count as a refuted place
        say("PIOROU: o jogo com o patch parou aos %s s, antes do fim da base (%s s): a imagem nao foi vista" % (sec_b, sec_a))
    else:
        say("MELHOROU: a imagem ficou certa com o patch (antes: %s, %s s de jogo)" % (sa, b.get("seconds")))
elif b.get("outcome") == "no failure logged":
    if isinstance(sec_a, (int, float)) and isinstance(sec_b, (int, float)) and sec_b < 1.2 * sec_a:
        say("IGUAL: o jogo com o patch viveu so %s s e a base falhou aos %s s" % (sec_b, sec_a))
    else:
        say("MELHOROU: sem falha no log com o patch (%s s de jogo)" % b.get("seconds"))
else:
    say("MUDOU: antes %s, com o patch %s (%s s)" % (sa, sb, b.get("seconds")))


# ---- the screen and the shaders (2026-11-02): an improvement that draws nothing is a change, not an improvement
def pipeline_failures(log):
    """(console "Shader library compile failed" lines, log "vkCreateGraphicsPipelines(...) failed" lines)."""
    sl = gp = 0
    if os.path.exists(log):
        for line in open(log, encoding="utf-8", errors="replace"):
            if line.startswith("[console]") and "Shader library compile failed" in line:
                sl += 1
            elif "vkCreateGraphicsPipelines(" in line and "failed" in line:
                gp += 1
    return sl, gp


def last_shot(d):
    import glob
    if not d:
        return None
    shots = sorted(p for p in glob.glob(os.path.join(d, "shots", "*.png")) if not os.path.basename(p).startswith("menu-"))
    # the Mac writes one picture, shot.ppm (--shot)
    shots = shots or sorted(glob.glob(os.path.join(d, "shot*.png")) + glob.glob(os.path.join(d, "shot*.ppm")),
                            key=os.path.getmtime)
    return shots[-1] if shots else None


def brightness(png):
    """The mean luma (0 to 255) of the picture, from a 32x32 BMP that sips makes (macOS has no PIL). A binary PPM (P6,
    8 bits) is read directly, with one pixel of each 64."""
    import tempfile
    if png.endswith(".ppm"):
        import re
        data = open(png, "rb").read()
        m = re.match(rb"P6\s+(?:#[^\n]*\s+)*(\d+)\s+(\d+)\s+(\d+)\s", data)
        if not m or int(m.group(3)) > 255:
            return None
        px = data[m.end():]
        tot = n = 0
        for i in range(0, len(px) - 2, 3 * 64):
            tot += 0.2126 * px[i] + 0.7152 * px[i + 1] + 0.0722 * px[i + 2]
            n += 1
        return tot / n if n else None
    with tempfile.TemporaryDirectory() as t:
        out = os.path.join(t, "s.bmp")
        if subprocess.run(["sips", "-z", "32", "32", "-s", "format", "bmp", png, "--out", out],
                          capture_output=True).returncode or not os.path.exists(out):
            return None
        b = open(out, "rb").read()
    off = int.from_bytes(b[10:14], "little")
    w = int.from_bytes(b[18:22], "little", signed=True)
    h = abs(int.from_bytes(b[22:26], "little", signed=True))
    step = int.from_bytes(b[28:30], "little") // 8
    if step < 3 or w <= 0:
        return None
    row = (w * step + 3) & ~3
    tot = n = 0
    for y in range(h):
        px = b[off + y * row: off + y * row + w * step]
        for x in range(0, len(px) - 2, step):
            tot += 0.0722 * px[x] + 0.7152 * px[x + 1] + 0.2126 * px[x + 2]
            n += 1
    return tot / n if n else None


# a black game screen with the touch controls of the iPhone gives 12 to 13, a scene of the Z-A 27 to 47 (2026-11-02)
DARK = float(os.environ.get("SNX_TELA_PRETA", "20"))
MANY = int(os.environ.get("SNX_PIPELINES_FALHAS", "5"))
verdict = OUT[0] if OUT else ""
sl, gp = pipeline_failures(os.path.join(r, "jogo-com-patch.log"))
sl0, gp0 = pipeline_failures(os.path.join(r, "jogo.log"))
shot = last_shot(game_dir)
lum = brightness(shot) if shot and os.environ.get("TARGET") != "sim" else None   # the simulator draws black (Metal)
extra = list(PICOS)
if sl or gp:
    extra.append("%d shader libraries and %d graphics pipelines failed with the patch (%d and %d without it)" % (sl, gp, sl0, gp0))
if lum is not None:
    extra.append("the last screenshot (%s) has a mean brightness of %.0f of 255" % (os.path.basename(shot), lum))
if verdict.startswith("MELHOROU"):
    why = []
    if lum is not None and lum < DARK:
        why.append("a tela esta preta (brilho %.0f, abaixo de %.0f)" % (lum, DARK))
    if sl + gp >= MANY:
        why.append("%d bibliotecas de shader e %d pipelines graficos falharam (%d e %d sem o patch)" % (sl, gp, sl0, gp0))
    if why:
        verdict = "MUDOU: o jogo passou da falha de antes, mas %s. Antes: %s" % ("; ".join(why), verdict.split(": ", 1)[-1])
if verdict and curto and (fa or fb):
    verdict += " (o fps nao compara: %g s de jogo sem o patch e %g s com ele, um lado tem menos da metade do outro)" % (
        sec_a, sec_b)
# one line on stdout: the callers keep it as the verdict (jogo.txt, the diary, the commit). The counts go to tela.txt
print(verdict)
with open(os.path.join(r, "tela.txt"), "w") as f:
    f.write("".join("- %s\n" % e for e in extra))

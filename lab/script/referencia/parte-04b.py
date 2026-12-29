# referencia.py, self-test (split out of parte-04.py): the state of a run is a dict E (t, ref, shots, s).
def _st_ppm(E, i, img):
    open(os.path.join(E["shots"], "shot_%04d.ppm" % i), "wb").write(
        b"P6\n%d %d\n255\n" % (W, H) + b"".join(bytes(p) for p in img))


def _st_branco(E, i0, i1):
    for i in range(i0, i1):
        _st_ppm(E, i, [(252, 252, 252)] * (W * H))


def _st_limpa(E):
    for f in os.listdir(E["shots"]):
        os.remove(os.path.join(E["shots"], f))


def _st_roda(E, pasta=None, **kw):
    """A scan with no failure, compara on the captures of pasta, and the scan after it."""
    json.dump({"outcome": "no failure logged"}, open(E["s"], "w"))
    compara(E["s"], pasta or E["shots"], E["t"], **kw)
    return json.load(open(E["s"]))


def _st_novo():
    t = tempfile.mkdtemp(prefix="snx-ref-")
    ref = []
    for k in range(40):   # a video of 40 s: a bar that moves to the right, one column a second
        ref.append([(200, 200, 200) if (x // 4) == k % 16 else (30, 60, 90) for y in range(H) for x in range(W)])
    open(os.path.join(t, "frames.raw"), "wb").write(b"".join(bytes(c) for f in ref for p in f for c in [p]))
    json.dump({"frames": len(ref)}, open(os.path.join(t, "index.json"), "w"))
    shots = os.path.join(t, "s")
    os.makedirs(shots)
    return {"t": t, "ref": ref, "shots": shots, "s": os.path.join(t, "scan.json")}


def _st_exposicao(E):
    """-> (white run is a wrong image, the darker exposure of the right scene)."""
    ref = E["ref"]
    for i in range(12):            # the run follows the video at half speed, right for 12 captures
        _st_ppm(E, i, ref[i // 2])
    _st_branco(E, 12, 24)          # then 12 captures all white: no shape
    r = _st_roda(E)
    ok = r["outcome"] == "image differs" and r["referencia"]["casadas"] == 12 and r["referencia"]["brilho_medio_diferenca"] > 40
    for i in range(12, 24):        # a darker exposure of the right scene: it matches, and the brightness is off
        _st_ppm(E, i, [tuple(max(0, c - 60) for c in p) for p in ref[6 + (i - 12) // 2]])
    return ok, _st_roda(E)


def _st_texto():
    # the dialog lines: a line of a capture finds its second in the video (the watermark out), in order
    rt = [""] * 30 + ["Rise and shine!"] * 2 + [""] * 14 + ["Oho! A Pokédex-and this model comes with a camera!"] * 2
    an = anchors(["", clean("Rise and shine! SHIRRAKO"), "", "Oho! A Pokéde"], rt, [])
    txt = [(c, k) for c, k, _ in an] == [(1, 30), (3, 46)] and expected(an, 2, 1.0) == 38
    # 2026-11-18: a frame with only the name of the speaker does not anchor a longer line, and a jump far ahead of the
    # pace with a likeness under JUMP is no anchor
    rt2 = [""] * 10 + ["Tangrowth"] * 5 + [""] * 5 + ["Tangrowth Hohoho! I'm sure you and your Trainer"] * 3 + [""] * 200
    rt2[150] = "Tangrowth Hohoho! I'm sure we will be fine"
    an2 = anchors(["Tangrowth Hohoho! I'm sure you", "Tangrowth Hohoho! I'm sure your"], rt2, [])
    txt = txt and [(c, k) for c, k, _ in an2] == [(0, 20), (1, 20)]
    rt3 = [""] * 5 + ["Rise and shine, my friend"] + [""] * 200
    caps3 = ["Rise and shine, my friend", "Good morning to all of you"]
    rt3[150] = "Good evening to all of them"   # 0.77 alike, 145 s ahead: no anchor
    txt = txt and [(c, k) for c, k, _ in anchors(caps3, rt3, [])] == [(0, 5)]
    rt3[150] = "Good morning to all of you"    # the same line: the jump is real
    return txt and [(c, k) for c, k, _ in anchors(caps3, rt3, [])] == [(0, 5), (1, 150)]


def _st_png(E):
    # plan explora-60fps 1.5: the iPhone names (NNNs.png, 1 s apart), a capture past the end of the reference is "not
    # found", and the failure lists each scene of BAD bad captures in a row
    ref, shots, t = E["ref"], E["shots"], E["t"]
    p2 = os.path.join(t, "p")
    os.makedirs(p2)
    _st_limpa(E)
    for i in range(12):
        _st_ppm(E, i, ref[i])
    _st_branco(E, 12, 24)          # 12 white captures
    for i in range(24, 30):        # 6 good ones
        _st_ppm(E, i, ref[i])
    _st_branco(E, 30, 40)          # 10 white captures again
    for i in range(40, 70):        # the run goes on past the end of the video of 40 s
        _st_ppm(E, i, ref[i % 40])
    for f in sorted(os.listdir(shots)):
        n = int(f[5:9])
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", os.path.join(shots, f), os.path.join(p2, "%03d-%ds.png" % (n, n))],
                       capture_output=True)
    r3 = _st_roda(E, p2)
    f3 = r3.get("referencia", {})
    return (r3["outcome"] == "image differs" and len(f3.get("cenas", [])) >= 2 and f3.get("nao_encontradas", 0) >= 1
            and MAX_PACE == 3)


def _st_juiz_inicio(E):
    """The pairs, the parse, and a fake judge (SNX_JUIZ_CMD). -> (ok, the state of the judge E2)."""
    t, shots = E["t"], E["shots"]
    an4 = [(0, 5, "texto: a"), (1, 5, "texto: ab"), (2, 7, "forma"), (3, 8, "texto: c"), (4, 12, "texto: d"),
           (5, 14, "texto: e"), (6, 31, "texto: f")]
    jz = pares(an4) == [(3, 8), (5, 14), (6, 31)] and len(pares([(i, i * 10, "texto") for i in range(50)])) == JUIZ_MAX
    jz = jz and pares([(i, i * 10, "texto") for i in range(50)])[-1] == (49, 490)
    jz = jz and sim_de("Yes, the hat floats") and not sim_de("**NO**") and not sim_de("I cannot tell") and sim_de("**YES**\nx")
    vid = os.path.join(t, "v.mp4")
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc=size=640x360:rate=1", "-t", "40", vid],
                   capture_output=True)
    resp, calls = os.path.join(t, "respostas.txt"), os.path.join(t, "chamadas.txt")
    fake = os.path.join(t, "juiz_fake.py")
    open(fake, "w").write("import sys\nr = open(%r).read().split('\\n')\nopen(%r, 'a').write('x')\n"
                          "open(%r, 'w').write('\\n'.join(r[1:]))\nif r[0] == 'ERRO':\n    sys.exit(1)\n"
                          "print(r[0] + '\\nThe hat floats.')\n" % (resp, calls, resp))
    os.environ["SNX_JUIZ_CMD"] = "%s -I %s" % (sys.executable, fake)
    nm = [(i, "shot_%04d.ppm" % i, os.path.join(shots, "shot_%04d.ppm" % i)) for i in range(5)]
    return jz, {"vid": vid, "resp": resp, "calls": calls, "nm": nm, "out_png": os.path.join(t, "ref.png"),
                "an5": [(i, 3 + i * 10, "texto: x") for i in range(4)]}


def _st_juiz_pares(E, J):
    t = E["t"]

    def judge(answers):
        open(J["resp"], "w").write("\n".join(answers))
        return juiz(J["nm"], J["an5"], J["vid"], t, J["out_png"])
    j1, p1 = judge(["NO", "YES", "YES", "YES"])
    jz = j1["rodou"] and j1["sim"] == 2 and p1 and p1["captura"] == "shot_0001.ppm" and len(j1["pares"]) == 3
    jz = jz and os.path.exists(p1["png"]) and os.path.dirname(p1["png"]) == os.path.join(t, "ref-juiz")
    j2, p2 = judge(["YES", "NO", "YES", "NO"])
    jz = jz and j2["rodou"] and j2["sim"] == 2 and p2 is None
    j3, p3 = judge(["NO", "ERRO"])
    jz = jz and not j3["rodou"] and j3["causa"].startswith("erro na chamada 2") and p3 is None and len(j3["pares"]) == 1
    j4, _ = juiz(J["nm"], [(0, 3, "forma")], J["vid"], t, J["out_png"])
    jz = jz and j4["causa"] == "sem ancoras de texto"
    j5, _ = juiz(J["nm"], J["an5"], os.path.join(t, "nada.mp4"), t, J["out_png"])
    return jz and j5["causa"] == "sem video"


def _st_juiz_compara(E, J):
    # compara: a failure of the thumbnails asks the judge nothing, and a scan with no text anchors says why
    ref, out_png = E["ref"], J["out_png"]
    open(J["calls"], "w").write("")
    _st_limpa(E)
    for i in range(12):
        _st_ppm(E, i, ref[i // 2])
    _st_branco(E, 12, 24)
    r6 = _st_roda(E, png=out_png, com_juiz=True)
    jz = r6["outcome"] == "image differs" and "juiz" not in r6["referencia"] and open(J["calls"]).read() == ""
    for i in range(12, 24):
        _st_ppm(E, i, ref[i // 2])
    r7 = _st_roda(E, png=out_png, com_juiz=True)
    jz = jz and r7["outcome"] == "no failure logged" and r7["referencia"]["juiz"]["causa"] == "sem ancoras de texto"
    return jz and "juiz" not in _st_roda(E, png=out_png)["referencia"]


def _st_juiz(E):
    old_cmd = os.environ.get("SNX_JUIZ_CMD")
    try:
        jz, J = _st_juiz_inicio(E)
        jz = jz and _st_juiz_pares(E, J)
        return jz and _st_juiz_compara(E, J)
    finally:
        if old_cmd is None:
            os.environ.pop("SNX_JUIZ_CMD", None)
        else:
            os.environ["SNX_JUIZ_CMD"] = old_cmd


def _st_pct(E):
    # the % rule (IGUAIS_MIN, 2026-11-19): 40 captures that follow the video, and 8 of them white, never 10 in a row
    ref = E["ref"]
    _st_limpa(E)
    for i in range(40):
        _st_ppm(E, i, [(252, 252, 252)] * (W * H) if i % 5 == 4 else ref[i // 2])
    r8 = _st_roda(E)
    pct = (r8["outcome"] == "image differs" and "capturas comparadas iguais" in r8["failure"]["fatal"]
           and r8["referencia"]["iguais_pct"] < IGUAIS_MIN and r8["referencia"]["julgadas"] >= JULGADAS_MIN)
    for i in range(40):
        _st_ppm(E, i, ref[i // 2])
    return pct and _st_roda(E)["outcome"] == "no failure logged"


def _st_cor(E):
    # M1166: the right shape and brightness in gray (the same luma, no color) is a wrong image. The right colors pass
    ref = E["ref"]
    for i in range(40):
        _st_ppm(E, i, ref[i // 2] if i < 12 else [(int(gray([p])[0]),) * 3 for p in ref[i // 2]])
    r9 = _st_roda(E)
    return (r9["outcome"] == "image differs" and "saturacao" in r9["failure"]["fatal"]
            and r9["referencia"]["saturacao_media_diferenca"] < -SAT and r9["referencia"]["brilho_medio_diferenca"] > -LUMA
            and sat([(10, 0, 0)]) is None and sat([(200, 100, 100)]) == 127 and not sat_off(None, 200))


def self_test():
    E = _st_novo()
    ok, r2 = _st_exposicao(E)
    txt = _st_texto()
    png = _st_png(E)
    jz = _st_juiz(E)
    pct = _st_pct(E)
    cor = _st_cor(E)
    print("referencia self-test: branco: %s, escuro casa: %s, escuro falha: %s, texto: %s, png e cenas: %s, juiz: %s, porcentagem: %s, saturacao: %s" % (
        ok, r2["referencia"]["casadas"] == 24, r2["outcome"] == "image differs", txt, png, jz, pct, cor))


if __name__ == "__main__":
    a = sys.argv[1:]
    if a[:1] == ["--self-test"]:
        self_test()
    elif a[:1] == ["prepara"] and len(a) > 2 and not os.path.exists(a[1]):
        v = prepara_fonte(a[2])   # prepara ID DIR: the video of DIR/fonte.txt
        if v:
            prepara(v, a[2])
    elif a[:1] == ["prepara"]:
        prepara(a[1], a[2])
    elif a[:1] == ["compara"]:
        est = "--estaveis" in a   # the watcher: without the captures that the game can still write
        jz = "--juiz" in a        # the image judge: the image goal and its patch runs
        a = [x for x in a if x not in ("--estaveis", "--juiz")]
        compara(a[1], a[2], a[3], a[4] if len(a) > 4 else None, est, jz)
    else:
        sys.exit("uso: referencia.py prepara VIDEO DIR | compara SCAN_JSON SHOT_DIR DIR [OUT_PNG] [--estaveis] [--juiz] | --self-test")

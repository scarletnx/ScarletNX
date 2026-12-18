def _descarrega(model):
    """The 19 GB of the judge go before the next game."""
    try:
        import urllib.request
        urllib.request.urlopen(urllib.request.Request(
            "http://localhost:11434/api/generate", json.dumps({"model": model, "keep_alive": 0}).encode(),
            {"Content-Type": "application/json"}), timeout=30).read()
    except Exception:
        pass


def _juiz_local(model, out, roda):
    """roda() with the local model of the judge, after the memory gate. out["causa"] says why it did not run."""
    sys.path.insert(0, HERE)   # python3 -I leaves this folder out
    import memoria_mac, oc
    try:
        info = memoria_mac.modelo(model)
    except Exception:
        info, out["causa"] = None, "sem ollama"
    if out["causa"] is None and info is None:
        out["causa"] = "sem o modelo"
    if out["causa"] is not None:
        return
    with oc.um_local(model):
        if not memoria_mac.espera(model, memoria_mac.MAX_JANELAS):
            out["causa"] = "sem memoria em %d janelas" % memoria_mac.MAX_JANELAS
            return
        try:
            roda()
        finally:
            _descarrega(model)


def juiz(named, anc, video, d, png):
    """The image judge (plan juiz-imagem v2, 2026-11-18): a local vision model gets each pair (the capture and the video
    at the second of its text anchor, side by side) and tells if the capture draws a character or an object wrong.
    -> (the facts of referencia.juiz, the first pair of 2 YES in a row or None). The pair PNGs go to OUT_PNG less .png,
    plus -juiz/."""
    model = os.environ.get("SNX_JUIZ_MODELO", "gemma4:31b")
    out = {"rodou": False, "causa": None, "modelo": model, "sim": 0, "pares": [], "s_total": 0.0}
    t0 = time.time()
    ps = pares(anc)
    if not ps:
        out["causa"] = "sem ancoras de texto"
        return out, None
    if not video or not os.path.exists(video):
        out["causa"] = "sem video"
        return out, None
    pasta = (png[:-4] if png.endswith(".png") else png) + "-juiz"
    os.makedirs(pasta, exist_ok=True)
    prompt = JUIZ_PROMPT
    extra = os.path.join(d, "juiz.txt")   # what the game allows: another look of the player than in the video
    if os.path.exists(extra):
        prompt += " " + open(extra, encoding="utf-8").read().strip()
    falha = [None]

    def roda():
        for i, (c, k) in enumerate(ps):
            p = os.path.join(pasta, "%s-%ds.png" % (named[c][1].rsplit(".", 1)[0], k))
            side_by_side(named[c][2], video, k, p, (640, 360), 16)
            t = time.time()
            try:
                if not os.path.exists(p):
                    raise RuntimeError("ffmpeg nao fez o par")
                resp, quem = pergunta(p, model, prompt)
            except Exception as e:
                out["causa"] = "erro na chamada %d: %s" % (i + 1, str(e)[:120])
                return
            sim = sim_de(resp)
            out["pares"].append({"captura": named[c][1], "video_s": k, "png": p, "resposta": resp.strip()[:300],
                                 "sim": sim, "s": round(time.time() - t, 1), "modelo": quem})
            print("juiz: %s contra o video em %d s: %s (%s)" % (named[c][1], k, "SIM" if sim else "NAO", quem), file=sys.stderr)
            if sim:
                out["sim"] += 1
                if len(out["pares"]) >= 2 and out["pares"][-2]["sim"]:
                    falha[0] = out["pares"][-2]
                    break
        out["rodou"] = True

    if os.environ.get("SNX_JUIZ_CMD"):
        roda()
    else:
        _juiz_local(model, out, roda)
    out["s_total"] = round(time.time() - t0, 1)
    return out, falha[0]


def caps_text(shot_dir, names):
    """The dialog line of each capture (ocr.swift), '' where there is none or no OCR."""
    return caps_text_paths([os.path.join(shot_dir, f) for f in names])


def caps_text_paths(paths):
    if not os.path.exists(OCR):
        return [""] * len(paths)
    t = tempfile.mkdtemp(prefix="snx-ref-cap-")
    pngs = []
    for i, f in enumerate(paths):
        out = os.path.join(t, "%05d.png" % i)
        subprocess.run(["sips", "-s", "format", "png", f, "--out", out], capture_output=True)
        pngs.append(out)
    texts = ocr([p for p in pngs if os.path.exists(p)])
    shutil.rmtree(t)
    return [texts.get(p, "") for p in pngs]


CAP = re.compile(r"^(?:.*_(\d+)\.ppm|(?:.*-)?(\d+)s\.(?:png|jpg))$")


def captures(shot_dir, estaveis=False):
    """-> the captures of the run in order, as (number, name, path of the file), and the seconds between two of them
    (None when the names do not give seconds). estaveis (the watcher, while the game runs): without the newest capture
    and the ones younger than 2 s, which the game can still write."""
    named = []
    for f in os.listdir(shot_dir):
        m = CAP.match(f)
        if m:
            named.append((int(m.group(1) or m.group(2)), f, os.path.join(shot_dir, f)))
    named.sort()
    if estaveis and named:
        agora = time.time()
        named = [c for c in named[:-1] if agora - os.path.getmtime(c[2]) >= 2]
    secs = [n for n, f, _ in named if not f.endswith(".ppm")]
    steps = sorted(b - a for a, b in zip(secs, secs[1:]) if b > a)
    return named, (steps[len(steps) // 2] if steps else None)


# The cache of compara (plan vigia-fps-imagem, 2026-11-18): the watcher of mode "Ate o erro" runs compara every 30 s on
# the captures so far. 202 captures took 31 s, 80% of it the OCR and 11% the alignment. SHOT_DIR/.referencia-cache.json
# keeps, for each capture file (by name, size and mtime), its thumbnail and its OCR line, and the alignment of the
# captures in order. A new version (W, H, the mtime of bin/ocr) empties it
CACHE = ".referencia-cache.json"


def cache_versao():
    return [3, W, H, int(os.path.getmtime(OCR)) if os.path.exists(OCR) else 0]


def cache_le(shot_dir):
    try:
        c = json.load(open(os.path.join(shot_dir, CACHE)))
        if c.get("v") == cache_versao():
            return c
    except (OSError, ValueError):
        pass
    return {"v": cache_versao(), "caps": {}, "al": {}}


def cache_grava(shot_dir, c):
    """A new file and a rename: a watcher and etapa 2 can read it at the same time."""
    tmp = os.path.join(shot_dir, CACHE + ".%d" % os.getpid())
    try:
        json.dump(c, open(tmp, "w"))
        os.replace(tmp, os.path.join(shot_dir, CACHE))
    except OSError:
        pass


def chave(path):
    st = os.stat(path)
    return [st.st_size, st.st_mtime_ns]


def thumb_de(path, conv):
    """The thumbnail of a capture file. A .png or .jpg goes to a PPM in the folder conv first (ffmpeg). None for a file
    that is not an image yet (the game still writes it)."""
    if not path.endswith(".ppm"):
        out = os.path.join(conv, os.path.basename(path).rsplit(".", 1)[0] + ".ppm")
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", path, out], capture_output=True)
        path = out
    try:
        return thumb_ppm(path)
    except (OSError, IndexError):
        return None



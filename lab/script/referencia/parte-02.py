def align(caps, ref, rs=None, prefix=()):
    """-> one (capture index, frame index or None, correlation, gray of the capture, gray of the frame) per capture.
    rs: the shapes of ref, when the caller has them. prefix: the (frame index or None, correlation) of the first captures
    from an earlier call on the same captures. The search goes in order and only forward, so the result of a capture
    depends only on the captures before it: the prefix stays valid when new captures come after it (the cache)."""
    rs = rs if rs is not None else [shape(f) for f in ref]
    out, at = [], 0
    for ci, (bk, best) in enumerate(prefix):
        mc = shape(caps[ci])[1]
        if bk is not None:
            at = bk
            out.append((ci, bk, best, mc, rs[bk][1]))
        else:
            out.append((ci, None, best, mc, None))
    for ci in range(len(prefix), len(caps)):
        c = caps[ci]
        sc, mc, _ = shape(c)
        best, bk = -2.0, None
        for k in range(at, min(len(ref), at + WINDOW)):
            if sc is None or rs[k][0] is None:
                continue
            v = corr(sc, rs[k][0])
            if v > best:
                best, bk = v, k
        if bk is not None and best >= MATCH:
            at = bk
            out.append((ci, bk, best, mc, rs[bk][1]))
        else:
            out.append((ci, None, best, mc, None))
    return out


def alike(x, y):
    """The likeness of two dialog lines. A dialog box shows its line a letter at a time, so a capture and a frame can
    hold two lengths of one line: the start of the longer one counts too."""
    x, y = x.lower(), y.lower()
    n = min(len(x), len(y))
    whole = difflib.SequenceMatcher(None, x, y).ratio()
    # the start counts only with 2 words or more: a frame that shows only the name of the speaker ("Tangrowth", before
    # its text comes) matched the start of each of its lines, and 8 lines anchored to one second (2026-11-18)
    short = x if len(x) <= len(y) else y
    return max(whole, difflib.SequenceMatcher(None, x[:n], y[:n]).ratio()) if n >= 6 and len(short.split()) >= 2 else whole


def anchors(caps_text, ref_text, shape_matches, state=None):
    """The pairs (capture, second of the video) that sync the run: a dialog line of a capture and the second of the
    video with the most alike line, after the anchor before (the text comes first). Then the shape matches that keep the
    order. -> a sorted list of (capture, second, how: "texto: ..." or "forma").
    state (the cache of compara): [n, text anchors, at] of the first n captures goes in, and the same of all comes out.
    The text anchors of a capture depend only on the captures before it, so a new call starts at capture n."""
    n0, out, at = state[:3] if state and state[0] <= len(caps_text) else (0, [], 0)
    out = [tuple(a) for a in out]
    for ci in range(n0, len(caps_text)):
        txt = caps_text[ci]
        if len(txt) < 6:
            continue
        best, bk = 0.0, None
        for k in range(at, min(len(ref_text), at + WINDOW * 2)):
            if ref_text[k]:
                v = alike(txt, ref_text[k])
                if v > best:
                    best, bk = v, k
        if bk is None or best < TEXT:
            continue
        # a jump ahead of the pace needs a line that is almost the same: after one wrong anchor far ahead, the search
        # starts there and loses each line behind it (2026-11-18, captures 75 to 95 of a 600 s run). The rule of the
        # shape anchors (M880)
        if out and bk - out[-1][1] > MAX_PACE * (ci - out[-1][0]) + 10 and best < JUMP:
            continue
        out.append((ci, bk, "texto: " + txt[:60]))
        at = bk
    if state is not None:
        state[:] = [len(caps_text), list(out), at]
    for ci, k, _, _, _ in shape_matches:
        i = bisect.bisect_left([a[0] for a in out], ci)   # out stays sorted by capture. No key=: /usr/bin/python3 is 3.9
        if k is None or (i < len(out) and out[i][0] == ci):
            continue
        before, after = out[i - 1:i], out[i:i + 1]
        # a shape match far ahead of the anchor before is a scene that looks alike, not the run catching up: on
        # 2026-11-12 capture 209 matched the video at 373 s, 28 captures after the anchor at 77 s, and the line between
        # them put capture 191 at 182 s (M880). The game at 15 fps shows about 0.5 s of video a capture
        if before and k - before[-1][1] > MAX_PACE * (ci - before[-1][0]) + 10:
            continue
        if (not before or before[-1][1] <= k) and (not after or k <= after[0][1]):
            out.insert(i, (ci, k, "forma"))
    return out


def expected(anc, ci, pace):
    """The second of the video that capture ci should show: between two anchors, the line between them."""
    if not anc:
        return None
    cs = [a[0] for a in anc]   # no key= of bisect: the pass can run /usr/bin/python3, 3.9 (2026-11-19)
    i, j = bisect.bisect_right(cs, ci), bisect.bisect_left(cs, ci)
    before, after = anc[i - 1:i], anc[j:j + 1]   # anc is sorted by capture: the last at or before ci, the first at or after
    if before and after:
        a, b = before[-1], after[0]
        return a[1] if b[0] == a[0] else a[1] + (b[1] - a[1]) * (ci - a[0]) / (b[0] - a[0])
    if before:
        return before[-1][1] + (ci - before[-1][0]) * pace
    return max(0.0, after[0][1] - (after[0][0] - ci) * pace)


def side_by_side(shot, video, t, png, size=(480, 270), bar=0):
    """The capture and the frame of the video at t seconds, each of size, side by side as a PNG (ffmpeg). bar: a white
    bar of that many pixels between them (the image judge: one image, because Ollama can join two images of one size)."""
    w, h = size
    f = "[0:v]scale=%d:%d[a];[1:v]scale=%d:%d[b];" % (w, h, w, h)
    f += ("[a]pad=iw+%d:ih:0:0:white[c];[c][b]hstack" % bar) if bar else "[a][b]hstack"
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", shot, "-ss", "%.1f" % t, "-i", video, "-filter_complex", f,
                    "-frames:v", "1", png], capture_output=True)


def pares(anc, limite=JUIZ_MAX):
    """The pairs (capture index, second of the video) of the image judge, from the text anchors: the last capture of
    each second of the video (a line of dialog grows a letter at a time), the last pair of each JUIZ_BUCKET s, and at most
    limite pairs, spread evenly over the run."""
    last = {}
    for c, k, how in anc:
        if how.startswith("texto"):
            last[k] = c
    buckets = {}
    for k in sorted(last):
        buckets[k // JUIZ_BUCKET] = (last[k], k)
    out = sorted(buckets.values())
    if len(out) > limite:
        out = [out[round(i * (len(out) - 1) / (limite - 1))] for i in range(limite)]
    return out


def sim_de(resposta):
    """True when the first word of the answer is YES (any case, with no symbols). Any other answer is NO."""
    w = re.findall(r"[A-Za-z]+", resposta or "")
    return bool(w) and w[0].upper() == "YES"


# The free online vision models before the local one (Fernando, 2026-11-19: the local gemma4:31b takes about 19 GB).
# Test of 2026-11-19 with referencia-hm-are-you.png: the 4 saw the image, 7 to 13 s. Regolo (the same gemma-4-31b as the
# local judge) is out since 2026-12-04 (HTTP 403). SNX_JUIZ_SO_LOCAL=1: only the local model, as before
# Fernando, 2026-12-11: every free online model, in the order of oc.ordena(). SNX_JUIZ_ONLINE=a,b keeps a short list
JUIZ_ONLINE = os.environ["SNX_JUIZ_ONLINE"].split(",") if os.environ.get("SNX_JUIZ_ONLINE") else None


def _sim_ou_nao(resposta):
    w = re.findall(r"[A-Za-z]+", resposta or "")
    return bool(w) and w[0].upper() in ("YES", "NO")


def pergunta(png, model, prompt):
    """The answer of the judge for one pair PNG, and the model that gave it. SNX_JUIZ_CMD (the tests): a command that
    gets the PNG path and prints the answer. Else the online vision models (JUIZ_ONLINE), then one call of the local
    model through oc.pede_local. Raises on a failure."""
    cmd = os.environ.get("SNX_JUIZ_CMD")
    if cmd:
        r = subprocess.run(shlex.split(cmd) + [png], capture_output=True, text=True, timeout=300)
        if r.returncode:
            raise RuntimeError("exit %d: %s" % (r.returncode, r.stderr.strip()[:120]))
        return r.stdout, "cmd"
    import base64, oc
    # a local model of 9B or less goes first, as in oc.online_primeiro (the rule of 2026-11-21)
    if os.environ.get("SNX_JUIZ_SO_LOCAL") != "1" and not oc._local_direto(model, False):
        for m in oc.ordena(JUIZ_ONLINE or oc.FREE):
            text, _ = oc.ask(prompt, [m], timeout=90, arquivos=[png])
            if _sim_ou_nao(text):
                return text, m
            if text:
                oc.registra(m, time.time(), "sem-uso")
    body = {"model": model, "stream": False, "think": False, "options": {"temperature": 0},
            "messages": [{"role": "user", "content": prompt, "images": [base64.b64encode(open(png, "rb").read()).decode()]}]}
    return oc.pede_local(body, timeout=300)["message"]["content"], model



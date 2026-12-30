def _cmp_caps(found, cache, conv):
    """The thumbnail of each capture, from the cache or from the file. -> named, caps, keys, novo (the cache changed)."""
    named, caps, keys, novo = [], [], [], False
    for n, f, p in found:
        k, e = chave(p), cache["caps"].get(f)
        if e and e.get("k") == k:
            b = bytes.fromhex(e["t"])   # hex: json reads and writes a string much faster than a list of 3000 numbers
            t = [tuple(b[i:i + 3]) for i in range(0, len(b), 3)]
        else:
            t = thumb_de(p, conv)
            if t is None:   # not cached: the next call reads the file again
                continue
            cache["caps"][f] = e = {"k": k, "t": bytes(v for px in t for v in px).hex()}
            novo = True
        named.append((n, f, p)); caps.append(t); keys.append([f] + k)
    return named, caps, keys, novo


def _cmp_julga(anc, caps, ref, rs, ss, hs, pace):
    """Each capture from the first anchor on against the frame of the video that it should show (the anchors and the
    line between them), the best of 2 s around it: a capture with no shape where the video has one, a shape that does
    not match, or a brightness more than LUMA off is bad. -> bad, near, gaps, sat_gaps, hue_gaps, lost."""
    first = anc[0][0] if anc else None
    bad, near, gaps, sat_gaps, hue_gaps = [False] * len(caps), [None] * len(caps), [], [], []
    last = None   # the video frame of the last good capture
    lost = [False] * len(caps)   # "scene not found": too few anchors near, or past the end of the reference
    for ci in range(first if first is not None else len(caps), len(caps)):
        e = expected(anc, ci, pace)
        if e >= len(ref) or sum(1 for _, k2, _ in anc if abs(k2 - e) <= NEAR) < ALIGN:
            lost[ci] = True
            continue
        k = int(round(e))
        sc, mc, _ = shape(caps[ci])
        sat_c = sat(caps[ci])
        hue_c = hue(caps[ci])
        best = None
        for kk in range(max(0, k - 2), min(len(ref), k + 3)):
            sr, mr, _ = rs[kk]
            ok_shape = (sc is None) == (sr is None) and (sc is None or corr(sc, sr) >= 0.3)
            score = (ok_shape, -abs(mc - mr))
            if best is None or score > best[0]:
                best = (score, kk, mr, ok_shape)
        if best is None:
            continue
        near[ci] = best[1]
        good = (best[3] and abs(mc - best[2]) <= LUMA and not sat_off(sat_c, ss[best[1]])
                and not hue_off(hue_c, hs[best[1]]))
        # M880: between two anchors the estimate drifts. On 2026-11-12 the Z-A's captures 188 to 199 showed the
        # video's black cut and the next scene 5 s after the estimate, out of the 2 s above. A frame from the last good
        # one on, up to WIDE s past the estimate, with the same shape (or the same flat image) and brightness, is good
        if not good:
            lo = last if last is not None else max(0, k - WIDE)
            for kk in range(lo, min(len(ref), k + WIDE)):
                sr, mr, _ = rs[kk]
                if ((sc is None) == (sr is None) and abs(mc - mr) <= LUMA and (sc is None or corr(sc, sr) >= MATCH)
                        and not sat_off(sat_c, ss[kk]) and not hue_off(hue_c, hs[kk])):
                    near[ci], best, good = kk, (best[0], kk, mr, True), True
                    break
        if good:
            last = near[ci]
        gaps.append(mc - best[2])
        if sat_c is not None and ss[best[1]] is not None:
            sat_gaps.append(sat_c - ss[best[1]])
        if hue_c is not None and hs[best[1]] is not None:
            hue_gaps.append(hue_c - hs[best[1]])
        bad[ci] = not good
    return bad, near, gaps, sat_gaps, hue_gaps, lost


def _cmp_falha_imagem(d_scan, what, cap, t, idx, png):
    """The scan fails with "image differs": cap is the (n, name, path) of the capture, t the second of the video."""
    d_scan["outcome"] = "image differs"
    d_scan["failure"] = {"kind": "image", "frames": [], "fatal": "image differs from the reference: " + what}
    d_scan["signature"] = "image differs from the reference video"
    d_scan["referencia"].update({"captura_comparada": cap[1], "tempo_esperado_s": round(t, 1)})
    video = idx.get("video")
    if png and video and os.path.exists(video):
        side_by_side(cap[2], video, t, png)
        d_scan["referencia"]["lado_a_lado"] = png
    print(d_scan["failure"]["fatal"])


def _cmp_juiz(d_scan, named, anc, idx, d, png):
    # the image judge (--juiz, the image goal and its patch runs): a character or an object that the game draws wrong is
    # a few pixels of a thumbnail (2026-11-18: a player with no hair and a hat that floats, in a scene that matched)
    if png:
        j, par = juiz(named, anc, idx.get("video"), d, png)
    else:
        j, par = {"rodou": False, "causa": "sem OUT_PNG"}, None
    d_scan["referencia"]["juiz"] = j
    if par:
        ans = par["resposta"].split("\n", 1)
        why = (ans[1] if len(ans) > 1 else re.sub(r"^\W*yes\W*", "", ans[0], flags=re.I)).strip()
        k = par["video_s"]
        d_scan["outcome"] = "image differs"
        d_scan["failure"] = {"kind": "image", "frames": [], "fatal": (
            "image differs from the reference: the image judge (%s) saw a wrong drawing in 2 pairs in a row. Capture "
            "%s against the video at %d:%02d: %s" % (j["modelo"], par["captura"], k // 60, k % 60, why))}
        d_scan["signature"] = "image differs from the reference video"
        shutil.copy(par["png"], png)
        d_scan["referencia"]["lado_a_lado"] = png
        print(d_scan["failure"]["fatal"])


def _cmp_alinha(d, shot_dir, cache, named, caps, keys, novo, ref, rs):
    """Align the captures with the video, with the cache of the last call, and find the text anchors. -> res, anc, ctext."""
    al = cache["al"] if cache["al"].get("ref") == os.path.abspath(d) else {}
    pre = 0
    while pre < min(len(keys), len(al.get("keys", []))) and al["keys"][pre] == keys[pre]:
        pre += 1
    res = align(caps, ref, rs, [tuple(x) for x in al.get("res", [])[:pre]])
    novo = novo or pre != len(keys) or len(al.get("keys", [])) != len(keys)
    st = al.get("anc") if al.get("anc") and al["anc"][0] <= pre else None
    tp = os.path.join(d, "texto.json")
    ref_text = json.load(open(tp)) if os.path.exists(tp) else []
    ctext = [""] * len(caps)
    if ref_text and os.path.exists(OCR):
        falta = [i for i, (_, f, _) in enumerate(named) if "o" not in cache["caps"][f]]
        for i, t in zip(falta, caps_text_paths([named[i][2] for i in falta])):
            cache["caps"][named[i][1]]["o"] = t
            novo = True
        ctext = [cache["caps"][f]["o"] for _, f, _ in named]
    st = list(st) if st else None
    anc = anchors(ctext, ref_text, res, st if st is not None else (st := []))
    if novo:
        cache["al"] = {"ref": os.path.abspath(d), "keys": keys, "res": [[r[1], r[2]] for r in res], "anc": st}
        cache_grava(shot_dir, cache)
    return res, anc, ctext


def _cmp_fatos(named, caps, res, anc, pace, bad, near, gaps, sat_gaps, hue_gaps, lost):
    """The facts of the scan ("referencia"). -> facts, the longest run of bad captures, the scenes, the mean gap, the
    judged captures and the percent of equal ones."""
    matched = [r for r in res if r[1] is not None]
    runs, a = [], None   # each run of bad captures, in order
    for i in range(len(caps) + 1):
        if i < len(caps) and bad[i]:
            a = i if a is None else a
        else:
            if a is not None:
                runs.append((a, i))
            a = None
    scenes = [r for r in runs if r[1] - r[0] >= BAD]
    best_run = max(runs, key=lambda r: r[1] - r[0]) if runs else (0, 0)
    gap = sum(gaps) / len(gaps) if gaps else 0.0
    julgadas = sum(1 for x in near if x is not None)
    iguais_pct = round(100.0 * (julgadas - sum(bad)) / max(1, julgadas), 1)
    facts = {"capturas": len(caps), "casadas": len(matched), "brilho_medio_diferenca": round(gap, 1),
             "saturacao_media_diferenca": round(sum(sat_gaps) / len(sat_gaps), 1) if sat_gaps else None,
             "matiz_media_diferenca": round(sum(hue_gaps) / len(hue_gaps), 1) if hue_gaps else None,
             "ultimo_tempo_casado_s": matched[-1][1] if matched else None, "segundos_de_video_por_captura": round(pace, 2),
             "ancoras": [{"captura": named[c][1], "video_s": k, "por": how} for c, k, how in anc[:12]],
             "nao_encontradas": sum(lost),
             "julgadas": julgadas, "diferentes": sum(bad), "iguais_pct": iguais_pct,
             "cenas": [{"de": named[x][1], "ate": named[y - 1][1], "capturas": y - x,
                        "video_s": round(expected(anc, min(y - 1, x + 3), pace) or 0.0, 1),
                        "ancoras_perto": sum(1 for _, k2, _ in anc
                                             if abs(k2 - (expected(anc, min(y - 1, x + 3), pace) or 0.0)) <= NEAR)}
                       for x, y in scenes]}
    return facts, best_run, scenes, gap, julgadas, iguais_pct


def _cmp_pace(anc):
    """The seconds of video for each capture, from the first and the last anchor."""
    if len(anc) >= 2 and anc[-1][0] > anc[0][0]:
        return max(0.2, (anc[-1][1] - anc[0][1]) / (anc[-1][0] - anc[0][0]))
    return 1.0


def compara(scan_path, shot_dir, d, png=None, estaveis=False, com_juiz=False):
    global MAX_PACE
    # M1187: when the reference directory does not exist, the image goal is indeterminate, not done
    try:
        _scan = json.load(open(scan_path))
    except (OSError, ValueError):
        _scan = {"outcome": "no failure logged"}
    if not os.path.isdir(d):
        _scan["outcome"] = "indeterminado"
        _scan["referencia"] = {"motivo": "sem referencias em %s" % d}
        json.dump(_scan, open(scan_path, "w"), ensure_ascii=False)
        print("indeterminado: sem referencias em %s" % d)
        return
    found, interval = captures(shot_dir, estaveis)
    if interval:
        MAX_PACE = 3 * interval
    cache, conv = cache_le(shot_dir), tempfile.mkdtemp(prefix="snx-ref-ppm-")
    named, caps, keys, novo = _cmp_caps(found, cache, conv)
    shutil.rmtree(conv, ignore_errors=True)
    idx, ref = load_ref(d)
    rs = [shape(f) for f in ref]
    ss = [sat(f) for f in ref]
    hs = [hue(f) for f in ref]
    res, anc, ctext = _cmp_alinha(d, shot_dir, cache, named, caps, keys, novo, ref, rs)
    pace = _cmp_pace(anc)
    bad, near, gaps, sat_gaps, hue_gaps, lost = _cmp_julga(anc, caps, ref, rs, ss, hs, pace)
    facts, best_run, scenes, gap, julgadas, iguais_pct = _cmp_fatos(named, caps, res, anc, pace, bad, near, gaps, sat_gaps, hue_gaps, lost)
    d_scan = json.load(open(scan_path))
    d_scan["referencia"] = facts
    a, b = best_run
    if b - a >= BAD and d_scan.get("outcome") == "no failure logged":
        i = min(b - 1, a + 3)
        t = expected(anc, i, pace) or 0.0
        talk = next((how[7:] for c, k, how in reversed(anc) if c <= i and how.startswith("texto")), "")
        what = ("%d capturas seguidas diferentes do video no tempo esperado (%s a %s): sem a forma do video, ou com o "
                "brilho mais de %d fora, ou com a saturacao mais de %d fora, ou com o matiz mais de %d fora. A captura %s deveria mostrar o video em "
                "%d:%02d%s. Brilho medio do jogo menos o do video: %+.0f" % (
                    b - a, named[a][1], named[b - 1][1], LUMA, SAT, HUE, named[i][1], int(t) // 60, int(t) % 60,
                    (' (a fala de antes: "%s")' % talk) if talk else "", gap))
        if facts["saturacao_media_diferenca"] is not None:
            what += ". Saturacao media do jogo menos a do video: %+.0f" % facts["saturacao_media_diferenca"]
        if facts["matiz_media_diferenca"] is not None:
            what += ". Matiz media do jogo menos a do video: %+.0f" % facts["matiz_media_diferenca"]
        if len(scenes) > 1:
            what += ". %d cenas diferentes ao todo: %s" % (len(scenes), "; ".join(
                "%s a %s (%d capturas, video %d:%02d)" % (c["de"], c["ate"], c["capturas"], int(c["video_s"]) // 60,
                                                          int(c["video_s"]) % 60) for c in facts["cenas"]))
        _cmp_falha_imagem(d_scan, what, named[i], t, idx, png)
    elif julgadas >= JULGADAS_MIN and iguais_pct < IGUAIS_MIN and d_scan.get("outcome") == "no failure logged":
        # the bad captures do not come BAD in a row, but too many of them differ (2026-11-19: a dark scene was 64% equal)
        first_bad = next(i for i in range(len(caps)) if bad[i])
        t = expected(anc, first_bad, pace) or 0.0
        what = ("%.1f%% das %d capturas comparadas iguais ao video, e o minimo e %d%% (%d diferentes, a primeira %s, que "
                "deveria mostrar o video em %d:%02d)" % (iguais_pct, julgadas, IGUAIS_MIN, sum(bad), named[first_bad][1],
                                                        int(t) // 60, int(t) % 60))
        _cmp_falha_imagem(d_scan, what, named[first_bad], t, idx, png)
    if com_juiz and d_scan.get("outcome") == "no failure logged":
        _cmp_juiz(d_scan, named, anc, idx, d, png)
    json.dump(d_scan, open(scan_path, "w"), ensure_ascii=False)

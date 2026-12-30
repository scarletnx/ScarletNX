#!/usr/bin/env python3
# referencia.py: a gameplay video as the reference of how a game looks (Fernando, 2026-11-10: the first 30 min of a
# video of the Switch 2 game, in place of a guess from a screenshot).
#   referencia.py prepara VIDEO DIR   one frame each second, as a 64x36 RGB thumbnail, into DIR/frames.raw and
#                                     DIR/index.json (one ffmpeg call). DIR stays out of git: frames of a game.
#   referencia.py compara SCAN_JSON SHOT_DIR DIR [OUT_PNG] [--estaveis] [--juiz]
#                                     each capture of the run (NAME_NNNN.ppm) against the video, in order: the frame
#                                     of the video with the most alike shape (gray, less its mean, over its spread, so
#                                     that a wrong exposure still finds its scene), not before the frame of the capture
#                                     before. The brightness goes apart. With no failure in SCAN_JSON, BAD captures in a
#                                     row that do not match (or match with a brightness more than LUMA off) make the
#                                     outcome "image differs", with the times of the video. OUT_PNG: the capture and its
#                                     frame side by side, for the worst one. Prints the failure, or nothing.
#   The dialog lines sync the captures with the video (Fernando, 2026-11-10): the OCR of macOS (ocr.swift, build it
#   with swiftc -O ocr.swift -o bin/ocr) reads the bottom third of each second of the video (DIR/texto.json) and of
#   each capture. A line of a capture finds its second, and the captures between two such anchors get the line
#   between them. Without bin/ocr, only the shape makes anchors.
#   referencia.py prepara ID DIR     the same, from the video that DIR/fonte.txt names (plan explora-60fps 1.5,
#                                     2026-11-13): one line "URL START END" in seconds. When DIR has no frames of that
#                                     source, yt-dlp downloads that part (720p at most, the cookies of the browser of
#                                     this Mac, SNX_REF_BROWSER, brave by default) into DIR/video.mp4.
#   The captures can be NAME_NNNN.ppm (the Mac, --shot_every), or .png and .jpg named NNNs or NAME-NNNs (the 1 s
#   devicectl loop of the iPhone): a .png or .jpg goes to PPM through ffmpeg first. The interval between captures sets
#   MAX_PACE (3 s of video for each second between two captures).
#   A scene is judged only inside an aligned part (plan explora-60fps 1.5, Fernando: "many captures for each scene"):
#   at least ALIGN anchors within NEAR s of video of the second the capture should show. A capture with fewer, or past
#   the end of the reference, is "scene not found", not a difference. The failure lists each scene of BAD bad captures
#   in a row, not only the longest.
#   --juiz (the image goal and its patch runs, plan juiz-imagem v2, 2026-11-18): with no failure after the thumbnails, a
#   local vision model (SNX_JUIZ_MODELO, gemma4:31b) gets pairs of a capture and its second of the video (the text
#   anchors), side by side in one PNG. Two YES in a row make "image differs". DIR/juiz.txt adds text to the question.
#   referencia.juiz in SCAN_JSON has each answer, and "rodou" false with the cause when the judge did not run.
#   referencia.py --self-test
import bisect, difflib, json, math, os, re, shlex, shutil, subprocess, sys, tempfile, time

W, H = 64, 36
WINDOW = 180   # frames of the video (s) that a capture can move on: the game is slower or faster than the video
MATCH = 0.55   # the correlation of shape of a match
LUMA = 40      # the brightness gap (of 255) that counts as wrong
SAT = 60       # the saturation gap (HSV, of 255) that counts as wrong (M1166: a red scene drawn dark red and gray)
SAT_LUMA = 48  # a pixel darker than this (its brightest channel) has no saturation that counts: noise
HUE = 40       # the hue gap (HSV, of 255, circular) that counts as wrong (M1166: wrong color)
BAD = 10       # bad captures in a row that make the failure
FLAT = 4.0     # the spread of gray under which an image has no shape (all white or all black)
MAX_PACE = 3   # s of video a capture, at most, between a shape anchor and the anchor before (M880)
WIDE = 30      # s past the expected frame that a capture can match when the 2 s around it miss (M880)
TEXT = 0.6     # the likeness of two lines of dialog that makes an anchor (difflib)
JUMP = 0.9     # the likeness of a text anchor that jumps ahead of the pace (MAX_PACE)
IGUAIS_MIN = 95   # % of the judged captures that must match the video (Fernando, 2026-11-19: 24 Pokopia runs gave 98.8 to
                  # 100 for a right image, and 63.6 to 91.7 for a wrong one)
JULGADAS_MIN = 30 # judged captures, at least, for the % to count
JUIZ_MAX = 20  # pairs of the image judge, at most (9 s a pair with gemma4:31b)
JUIZ_BUCKET = 10   # s of video for each pair, at most one
JUIZ_PROMPT = ("This image has two halves. The LEFT half comes from an emulator. The RIGHT half is the same moment of "
               "the game on real hardware. The camera zoom and the pose can differ a little. Ignore those. Is a character "
               "or an object in the LEFT half drawn wrong compared to the RIGHT half: a missing body, a part that floats "
               "apart, a wrong shape? Answer on the first line with only YES or NO. Then give one sentence.")
ALIGN = 3      # anchors near the second a capture should show, for the capture to be judged
NEAR = 30      # s of video around that second where its anchors must be
HERE = os.path.dirname(os.path.abspath(__file__))
OCR = os.path.join(HERE, "bin", "ocr")   # ocr.swift, the OCR of macOS on the bottom third of an image


def thumb_ppm(path):
    """A capture as a W x H RGB list (box mean), or None."""
    d = open(path, "rb").read()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+(\d+)\s", d)
    if not m:
        return None
    w, h, px = int(m.group(1)), int(m.group(2)), d[m.end():]
    out = []
    for ty in range(H):
        y0, y1 = ty * h // H, max(ty * h // H + 1, (ty + 1) * h // H)
        for tx in range(W):
            x0, x1 = tx * w // W, max(tx * w // W + 1, (tx + 1) * w // W)
            r = g = b = n = 0
            for y in range(y0, y1, max(1, (y1 - y0) // 3)):
                row = y * w * 3
                for x in range(x0, x1, max(1, (x1 - x0) // 3)):
                    i = row + x * 3
                    r += px[i]; g += px[i + 1]; b += px[i + 2]; n += 1
            out.append((r // n, g // n, b // n))
    return out


def gray(t):
    return [(r * 3 + g * 6 + b) / 10 for r, g, b in t]


def shape(t):
    """-> (normalized gray, mean, spread)."""
    g = gray(t)
    m = sum(g) / len(g)
    s = math.sqrt(sum((v - m) ** 2 for v in g) / len(g))
    return ([(v - m) / s for v in g] if s >= FLAT else None), m, s


def sat(t):
    """The mean HSV saturation (0 to 255) of the pixels of a thumbnail that are not dark, or None when all are dark."""
    v = [(max(p) - min(p)) * 255 // max(p) for p in t if max(p) >= SAT_LUMA]
    return sum(v) / len(v) if v else None


def sat_off(a, b):
    """True when two saturations (sat()) are more than SAT apart. A dark image (None) has no saturation to compare."""
    return a is not None and b is not None and abs(a - b) > SAT

def hue(t):
    """The circular mean HSV hue (0 to 255) of the pixels of a thumbnail that are not dark, or None when all are dark."""
    import math
    cx = cy = 0.0
    n = 0
    for p in t:
        mx = max(p)
        if mx < SAT_LUMA:
            continue
        mn = min(p)
        if mx == mn:
            continue
        # HSV hue, 0..360, then to 0..255
        if mx == p[0]:
            h = (p[1] - p[2]) / (mx - mn)
        elif mx == p[1]:
            h = 2 + (p[2] - p[0]) / (mx - mn)
        else:
            h = 4 + (p[0] - p[1]) / (mx - mn)
        h = (h / 6.0) % 1.0 * 255.0
        ang = h * 2.0 * math.pi / 255.0
        cx += math.cos(ang)
        cy += math.sin(ang)
        n += 1
    if n == 0:
        return None
    ang = math.atan2(cy / n, cx / n)
    if ang < 0:
        ang += 2.0 * math.pi
    return int(round(ang * 255.0 / (2.0 * math.pi))) % 256


def hue_off(a, b):
    """True when two hues (hue()) are more than HUE apart (circular). A dark image (None) has no hue to compare."""
    if a is None or b is None:
        return False
    d = abs(a - b)
    d = min(d, 256 - d)
    return d > HUE


def corr(a, b):
    return sum(x * y for x, y in zip(a, b)) / len(a)


def load_ref(d):
    idx = json.load(open(os.path.join(d, "index.json")))
    raw = open(os.path.join(d, "frames.raw"), "rb").read()
    size, frames = W * H * 3, []
    for k in range(len(raw) // size):
        b = raw[k * size:(k + 1) * size]
        frames.append([(b[i], b[i + 1], b[i + 2]) for i in range(0, size, 3)])
    return idx, frames


def clean(t):
    """The words of a dialog line: no watermark of the video (a word of 5 or more capitals) and no symbol."""
    return " ".join(w for w in re.sub(r"[^\w!?.,'’-]+", " ", t).split() if not (len(w) >= 5 and w.isupper())).strip()


def ocr(paths):
    """-> {path: clean text}. Empty when bin/ocr is missing (build it: swiftc -O ocr.swift -o bin/ocr)."""
    if not paths or not os.path.exists(OCR):
        return {}
    out = {}
    for k in range(0, len(paths), 200):
        r = subprocess.run([OCR] + paths[k:k + 200], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            d = json.loads(line)
            out[d["path"]] = clean(d["text"])
    return out


def fonte(d):
    """DIR/fonte.txt as (url, start, end), or None."""
    try:
        url, a, b = open(os.path.join(d, "fonte.txt")).read().split()[:3]
        return url, int(a), int(b)
    except (OSError, ValueError):
        return None


def prepara_fonte(d):
    """prepara ID DIR: the frames of the part of the video that DIR/fonte.txt names, downloaded when DIR has no frames
    of that source. -> the path of the video."""
    src = fonte(d)
    if not src:
        sys.exit("referencia: %s/fonte.txt falta (uma linha: URL INICIO FIM, em segundos)" % d)
    url, a, b = src
    video = os.path.join(d, "video.mp4")
    try:
        idx = json.load(open(os.path.join(d, "index.json")))
    except (OSError, ValueError):
        idx = {}
    if idx.get("fonte") == "%s %d %d" % src and os.path.exists(os.path.join(d, "frames.raw")):
        print("referencia: %s ja tem os frames de %s" % (d, url))
        return None
    if not os.path.exists(video) or idx.get("fonte") != "%s %d %d" % src:
        os.makedirs(d, exist_ok=True)
        r = subprocess.run(["yt-dlp", "--no-warnings", "--cookies-from-browser", os.environ.get("SNX_REF_BROWSER", "brave"),
                            "-f", "bv*[height<=720]+ba/b[height<=720]", "--merge-output-format", "mp4",
                            "--download-sections", "*%d-%d" % (a, b), "--force-keyframes-at-cuts", "-o", video, url],
                           capture_output=True, text=True)
        if r.returncode or not os.path.exists(video):
            sys.exit("referencia: o yt-dlp nao baixou %s: %s" % (url, (r.stderr.strip().split("\n") or ["?"])[-1][:200]))
    return video


def prepara(video, d):
    os.makedirs(d, exist_ok=True)
    raw = os.path.join(d, "frames.raw")
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", video, "-vf", "fps=1,scale=%d:%d:flags=area" % (W, H),
                    "-f", "rawvideo", "-pix_fmt", "rgb24", raw], check=True)
    n = os.path.getsize(raw) // (W * H * 3)
    # the dialog lines of each second (Fernando, 2026-11-10: "sync the frames by the subtitles"): the OCR of a frame of
    # 960 px a second, then the frames go
    t = tempfile.mkdtemp(prefix="snx-ref-txt-")
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", video, "-vf", "fps=1,scale=960:-1", "-start_number", "0",
                    os.path.join(t, "t_%05d.png")], check=True)
    names = sorted(os.listdir(t))
    texts = ocr([os.path.join(t, f) for f in names])
    lines = [texts.get(os.path.join(t, f), "") for f in names]
    shutil.rmtree(t)
    json.dump(lines, open(os.path.join(d, "texto.json"), "w"), ensure_ascii=False)
    src = fonte(d)
    json.dump({"video": os.path.abspath(video), "fps": 1, "w": W, "h": H, "frames": n,
               "fonte": ("%s %d %d" % src) if src else None}, open(os.path.join(d, "index.json"), "w"))
    print("referencia: %d frames (1 por segundo) em %s, %d com texto" % (n, d, sum(1 for x in lines if x)))



#!/usr/bin/env python3
# veredito.py RUN OBJ ALVO FPS_BEFORE FPS_AFTER [GAME_RUN_DIR [DROPS_BEFORE DROPS_AFTER]]: the verdict of step 10 (MELHOROU, MUDOU, PIOROU, IGUAL),
# from RUN/scan.json (the run without the patch) and RUN/jogo-com-patch.scan.json and .log (the run with it).
# GAME_RUN_DIR is the folder of the run with the patch (~/Documents/ScarletNX/lab/iphone/runs/<data>-<id>), for its screenshots.
# Prints the verdict on one line. Writes the shader counts and the brightness to RUN/tela.txt.
# Env: HERE (the logcls folder, for silences.py), TARGET (ios, macos, sim).
# A run can pass the old failure because the game draws nothing: shaders that MoltenVK does not compile ("Shader
# library compile failed" in the app console), failed pipelines, a black screen. A game that draws nothing allocates
# less, so a GPU out-of-memory goes away, and the verdict from the log alone said MELHOROU. Now such a run is MUDOU
# with the reason (2026-11-02).
# The same failure is also judged by a measure (2026-11-03): the peak footprint of the probe lines in the 10 s before the
# death of the base, in the same window of each run. 100 MiB less is MELHOROU and 100 MiB more is PIOROU, even if the
# game still dies. A night of rounds died near the iOS limit of about 4 GiB, and the time of the death was noise.
# SNX_LOGS_EXTRA has the logs of the 2 more runs ("?" for a run with no log), as SNX_TEMPOS_EXTRA has their times.
# SNX_REPETE=1: the caller runs the game 2 more times for a verdict "numa run". Without it, the measure of one run only
# goes to tela.txt (a caller of before 2026-11-03 took a verdict of one run as final)
import json, os, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from memoria import burst_peak, footprint_at, peak_footprint, scene  # noqa: E402
OUT = []
PICOS = []   # the peaks, for tela.txt and from it the diary


def say(s):
    OUT.append(s)


r, obj, alvo, fa, fb = sys.argv[1:6]
game_dir = sys.argv[6] if len(sys.argv) > 6 else ""
# the fps goal (plan explora-60fps 1.4, 2026-11-13): the median drops of 3 runs on each side, the seconds under the floor
qa, qb = (sys.argv[7:9] + ["", ""])[:2]
a = json.load(open(os.path.join(r, "scan.json"))); b = json.load(open(os.path.join(r, "jogo-com-patch.scan.json")))
sa, sb = a.get("signature") or a.get("outcome"), b.get("signature") or b.get("outcome")
# the offset of a crash changes from run to run (three offsets in one function of the Mac's Z-A, 2026-10-29): a crash
# compares by its kind and module, always. An unstable signature (instavel.txt) does the same for any failure
if os.path.exists(os.path.join(r, "instavel.txt")) or (a.get("outcome") or "").startswith("crash"):
    import re
    sa, sb = (re.sub(r"\+[0-9a-f]+\b", "", x or "") for x in (sa, sb))
# a death by memory has more than one signature (2026-11-03: the base died with "host abort() ... out of memory", the
# patch with "killed by system", and the verdict said MUDOU with no 2 more runs). Two failures of this family compare
# by their time, as one signature
import re
MEM = re.compile(r"host abort\(\).*out of memory|killed by system|GPU device was lost|VK_ERROR_OUT_OF_(DEVICE|HOST)_MEMORY",
                 re.I)
mem = bool(sa and sb and MEM.search(sa) and MEM.search(sb))
# an image failure has two signatures (2026-11-13, rodada 010501: the base "image wrong: almost all white", the patch
# "image differs from the reference video", and the verdict said MUDOU to a patch of 3 LOG_LIMIT lines). The outcomes
# "image wrong" and "image differs" are one family, as IMAGE_WRONG of classify.py. MUDOU only when the range of bad
# captures falls under half the range of the base: image.count of imagem.py, the longest scene of referencia.py
IMG = ("image wrong", "image differs")


def bad_range(s):
    if s.get("outcome") == "image wrong":
        return (s.get("image") or {}).get("count")
    j = (s.get("referencia") or {}).get("juiz") or {}
    if j.get("rodou") and "image judge" in ((s.get("failure") or {}).get("fatal") or ""):
        return j.get("sim")   # the YES pairs of the image judge (referencia.py --juiz)
    ref = s.get("referencia") or {}
    if "capturas comparadas iguais" in ((s.get("failure") or {}).get("fatal") or ""):
        return ref.get("diferentes")   # the % rule (IGUAIS_MIN): the bad captures of the whole run
    return max((c.get("capturas") or 0 for c in ref.get("cenas") or []), default=None)


img = a.get("outcome") in IMG and b.get("outcome") in IMG
ra, rb = (bad_range(a), bad_range(b)) if img else (None, None)
img_down = bool(img and ra and rb is not None and rb < ra / 2)


# the address and the lr of a code fatal, before the numbers become N (2026-11-16: the text with N hid a patch that moved
# the fatal to another address). Two fatals of the same text are MUDOU when the address or the lr differ. The lr is
# compared only when both fatals have it
def fatal_at(s):
    txt = (s.get("failure") or {}).get("fatal") or ""
    m = re.search(r"reached code at (?:0x)?([0-9a-f]+)", txt, re.I)
    if not m:
        return None
    lr = re.search(r"\(lr (?:0x)?([0-9a-f]+)\)", txt, re.I)
    return int(m.group(1), 16), int(lr.group(1), 16) if lr else None


_fa, _fb = fatal_at(a), fatal_at(b)
fatal_moved = bool(_fa and _fb and (_fa[0] != _fb[0] or (_fa[1] is not None and _fb[1] is not None and _fa[1] != _fb[1])))


# the scan.json of the mini has "seconds": null (2026-11-04, the 7 verdicts said "None s de jogo"). The seconds of game
# are then the sum of the "over 5.0 s" of the "perf: N frames a second over 5.0 s" lines of the game log
def perf_seconds(log):
    if not os.path.isfile(log):
        return None
    tot = None
    for line in open(log, encoding="utf-8", errors="replace"):
        m = re.search(r"perf: [0-9.]+ frames a second over ([0-9.]+) s", line)
        if m:
            tot = (tot or 0.0) + float(m.group(1))
    return round(tot, 1) if tot is not None else None


for s_, log_ in ((a, "jogo.log"), (b, "jogo-com-patch.log")):
    if s_.get("seconds") is None:
        s_["seconds"] = perf_seconds(os.path.join(r, log_))
# the fps of a run with less than half the seconds of the other does not compare: the verdict says so
sec_a, sec_b = a.get("seconds"), b.get("seconds")
curto = (isinstance(sec_a, (int, float)) and isinstance(sec_b, (int, float))
         and min(sec_a, sec_b) < max(sec_a, sec_b) / 2)
# INVALIDA (2026-11-11): a run that does not test the patch. It does not count as a refuted attempt, and the round
# stops with the reason. That night the game with the patch got 6011 MiB (the base 10240) and exited at 5.7 s, and the
# probe build failed, and each run said IGUAL
def told_mib(log):
    if not os.path.isfile(log):
        return None
    for line in open(log, encoding="utf-8", errors="replace"):
        m = re.search(r"the game is told (\d+) MiB", line)
        if m:
            return int(m.group(1))
    return None


# the fps goal runs at one resolution (SNX_RESOLUCAO, 1: plan explora-60fps 1.2, 2026-11-13). The "settings:" line of the
# log gives the values that differ from the default, so a log with no resolution there ran at 1. On the iPhone the
# global settings.ini wins over the game ini, and its resolution=0.25 of 2026-11-12 measured another load
def run_resolution(log):
    if not os.path.isfile(log):
        return None
    for line in open(log, encoding="utf-8", errors="replace"):
        if "] settings: " in line:
            m = re.search(r"(?<![\w])resolution=([0-9.]+)", line)
            return float(m.group(1)) if m else 1.0
    return 1.0


def invalid_reasons(r):
    out = []
    want = os.environ.get("SNX_RESOLUCAO")
    if want:
        import glob
        for lg in [os.path.join(r, "jogo-com-patch.log")] + [p for p in os.environ.get("SNX_LOGS_EXTRA", "").split() if p != "?"] + \
                sorted(glob.glob(os.path.join(r, "fps-base-[0-9].log"))):
            got = run_resolution(lg)
            if got is not None and abs(got - float(want)) > 1e-6:
                out.append("a run %s rodou com resolution=%g, e o objetivo fps pede %s (o settings.ini global do iPhone "
                           "vence o ini do jogo)" % (os.path.basename(lg), got, want))
    ma, mb = told_mib(os.path.join(r, "jogo.log")), told_mib(os.path.join(r, "jogo-com-patch.log"))
    if ma and mb and ma != mb:
        out.append("o jogo com o patch recebeu %d MiB, e a base %d MiB" % (mb, ma))
    # the image judge (plan juiz-imagem v2, 2026-11-18): a base that the judge failed, and a patch run that it did not
    # judge, do not test the patch. With no judge, the patch run has no image failure to lose
    ja = (a.get("referencia") or {}).get("juiz") or {}
    jb = (b.get("referencia") or {}).get("juiz")
    if ja.get("rodou") and (ja.get("sim") or 0) >= 2 and (jb is None or not jb.get("rodou")):
        out.append("o juiz de imagem nao julgou a run com o patch: %s" % ((jb or {}).get("causa") or "sem --juiz"))
    if os.path.exists(os.path.join(r, "probes-jogo-falhou.txt")):
        out.append("o build com as probes falhou (build-jogo.txt)")
    pj, lg = os.path.join(r, "probes-jogo.txt"), os.path.join(r, "jogo-com-patch.log")
    if os.path.isfile(pj) and open(pj).read().split() and os.path.isfile(lg) and \
            not any("probe:" in l for l in open(lg, encoding="utf-8", errors="replace")):
        out.append("as probes (%s) estavam no build, e o log nao tem nenhuma linha probe:" % " ".join(open(pj).read().split()))
    return out


_inv = invalid_reasons(r)
if _inv:
    print("INVALIDA: " + "; ".join(_inv))
    sys.exit(0)

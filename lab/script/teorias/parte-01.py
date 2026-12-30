#!/usr/bin/env python3
# teorias.py: the theories of option 7 of the Etapas menu (Fernando, 2026-11-05). A theory is teorias/<name>.txt:
#   titulo: the menu line            tipo: ini | recompile | app | runtime
#   variantes: k=v [k=v] | k=v ...   desempenho: 0 | 1 (default 0)     corridas: N (default 5, at least 3)
# The first variant is the base. A variant of tipo app is one modo=jit|estatico|livecontainer (2026-11-06), and its
# corridas must be even (the serpentine order of etapas/teoria.sh is balanced only then). An item of a variant of tipo
# runtime (2026-11-06) is base, a setting k=v, env:NAME=VALUE (the environment of the run) or patch:NAME
# (teorias/patches/NAME.patch, on the runtime source, a build for each variant) or pcs:ADDR[,ADDR] (the hook of
# step 6d: a build with pcs-at.patch and a recompile with SNX_PROBE_PCS, the registers logged before each address).
# Optional fields:
#   segundos: N (the length of a run, 60 or 90 by default)   sinal: REGEX (the lines of game.log that match, for each
#   run: a progress count, such as the new textures of a scene after a loading screen)
#   screenshots: N (2026-11-14, the Mac only): --shot_every=N in each run, the captures in the run folder. Commands:
#   teorias.py lista                    name<TAB>titulo of each valid theory, an error on stderr for each bad one
#   teorias.py le NAME                  the fields as shell assignments (TEO_*), for eval
#   teorias.py medidas RUNDIR DESEMP [SINAL]  RUNDIR/medidas.json from RUNDIR/game.log and RUNDIR/game.scan.json
#   teorias.py relatorio DIR            DIR/RELATORIO.md from DIR/teoria.txt, DIR/<variant>/variante.json, r*/medidas.json
#   teorias.py teste                    the self-test (asserts), silent when it passes
# SNX_TEORIAS is the folder of the theories (teorias/ beside this file). SNX_SETTINGS is the settings.txt whose keys a
# variant may use (those of ~/Documents/ScarletNX/lab/main and wt-switch2, separated by ':').
import hashlib
import json
import os
import re
import shlex
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DIR = os.environ.get("SNX_TEORIAS") or os.path.join(HERE, "teorias")
# the Switch 2 base (wt-switch2) has its own settings (memory_fit_mode), so a key of either file is valid
SETTINGS = os.environ.get("SNX_SETTINGS") or os.pathsep.join(
    os.path.expanduser("~/Documents/ScarletNX/lab/%s/src/nx/runtime/settings.txt" % w) for w in ("main",))
CAMPOS = {"titulo", "tipo", "variantes", "desempenho", "corridas", "segundos", "sinal", "roteiro", "save", "base",
          "screenshots"}
PATCHES = os.path.join(DIR, "patches")
ENV = re.compile(r"[A-Z_][A-Z0-9_]*=\S+")
WARMUP_S = 30          # a speed theory skips the perf: lines of the loading screens
FPS_PCT = 5.0          # the noise rule: the smallest difference that the report marks
FP_MIB = 100
MIN_BOAS = 3
TS = re.compile(r"^\[\s*([0-9.]+)\]\s?(.*)")
PERF = re.compile(r"perf: ([0-9.]+) frames a second")
FP = re.compile(r"resources: footprint (\d+) MiB")
FAIL = re.compile(r"FATAL|Crash \(signal|Shutdown: abort")
MEM0 = re.compile(r"available memory before the first allocation: (\d+) MiB")
MODOS = ("jit", "estatico", "livecontainer")


def chaves_validas():
    ks = None
    for f in SETTINGS.split(os.pathsep):
        try:
            ks = (ks or set()) | {m.group(1) for m in re.finditer(r"^\s*key\s+(\S+)", open(f, encoding="utf-8").read(), re.M)}
        except OSError:
            pass
    return ks    # None with no settings.txt: no check of the keys


def chaves_dos_patches(variante):
    """The settings keys that the patch: items of a variant add (lines '+    key NAME' of their settings.txt hunks)."""
    ks = set()
    for kv in variante.split():
        if kv.startswith("patch:"):
            try:
                ks |= set(re.findall(r"^\+\s+key\s+(\S+)", open(os.path.join(PATCHES, kv[6:] + ".patch"), encoding="utf-8").read(), re.M))
            except OSError:
                pass
    return ks


def pasta(i, variante):
    return "v%d-%s" % (i, re.sub(r"[^A-Za-z0-9.]+", "_", variante).strip("_")[:40])


def le(path):
    chaves = chaves_validas()
    t = _le_linhas(path)
    _checa_basicos(t)
    vs = [v.strip() for v in t["variantes"].split("|")]
    if len(vs) < 2 or not all(vs):
        raise ValueError("variantes: pelo menos 2, separadas por ' | '")
    if t["tipo"] == "app":
        _checa_app(t, vs)
        t["variantes"] = vs
        return t
    _checa_variantes(t, vs, chaves)
    t["variantes"] = vs
    return t


def _le_linhas(path):
    t = {}
    for n, linha in enumerate(open(path, encoding="utf-8"), 1):
        linha = linha.strip()
        if not linha or linha.startswith("#"):
            continue
        k, sep, v = linha.partition(":")
        k, v = k.strip(), v.strip()
        if not sep or k not in CAMPOS:
            raise ValueError("linha %d: campo desconhecido %r" % (n, k))
        t[k] = v
    return t


def _checa_basicos(t):
    for k in ("titulo", "tipo", "variantes"):
        if not t.get(k):
            raise ValueError("falta o campo %s" % k)
    if t["tipo"] not in ("ini", "recompile", "app", "runtime"):
        raise ValueError("tipo %r: so ini, recompile, app ou runtime" % t["tipo"])
    s = t.get("segundos", "")
    if s and (not s.isdigit() or not 20 <= int(s) <= 1800):
        raise ValueError("segundos %r: de 20 a 1800" % s)
    # screenshots: N (2026-11-14): a capture every N presents. The report does not see a broken model (#1306), the
    # captures do
    s = t.get("screenshots", "")
    if s and (not s.isdigit() or int(s) < 1):
        raise ValueError("screenshots %r: um numero de presents, 1 ou mais" % s)
    if t.get("sinal"):
        try:
            re.compile(t["sinal"])
        except re.error as e:
            raise ValueError("sinal %r: %s" % (t["sinal"], e))
    # roteiro: NAME (2026-11-06, worcester): roteiros/NAME.ini in place of the game's own roteiro, for a theory that
    # needs its own input (a cutscene from a new game, a walk through a scene). save: novo: every run starts with no save
    r = t.get("roteiro", "")
    if r and (not re.fullmatch(r"[A-Za-z0-9._-]+", r) or not os.path.isfile(os.path.join(HERE, "roteiros", r + ".ini"))):
        raise ValueError("roteiro %r: nao ha roteiros/%s.ini" % (r, r))
    # base: REF (2026-11-06, singapore): the commit that the variants build on, in place of the wt-main HEAD. Only the
    # tipo runtime, which builds each variant. The ref must name a commit of the wt-main repo (a fetch gives origin/main)
    if t.get("base"):
        import subprocess
        if t["tipo"] != "runtime":
            raise ValueError("base %r: so no tipo runtime" % t["base"])
        r = subprocess.run(["git", "-C", os.path.expanduser("~/Documents/ScarletNX/lab/main"), "rev-parse", "--verify", "--quiet",
                            t["base"] + "^{commit}"], capture_output=True, text=True)
        if r.returncode or not re.fullmatch(r"[A-Za-z0-9._/-]+", t["base"]):
            raise ValueError("base %r: nao e um commit do repo da main" % t["base"])
    if t.get("save", "novo") != "novo":
        raise ValueError("save %r: so novo" % t["save"])
    t["desempenho"] = t.get("desempenho", "0")
    if t["desempenho"] not in ("0", "1"):
        raise ValueError("desempenho %r: so 0 ou 1" % t["desempenho"])
    c = t.get("corridas", "5")
    if not c.isdigit() or int(c) < MIN_BOAS:
        raise ValueError("corridas %r: pelo menos %d" % (c, MIN_BOAS))
    t["corridas"] = int(c)


def _checa_app(t, vs):
    if t["corridas"] % 2:
        raise ValueError("corridas %d: o tipo app pede um numero par" % t["corridas"])
    for v in vs:
        k, _, val = v.partition("=")
        if len(v.split()) != 1 or k != "modo" or val not in MODOS:
            raise ValueError("variante %r: o tipo app tem so modo=%s (o NCE nao roda no iOS)" % (v, "|".join(MODOS)))


def _checa_variantes(t, vs, chaves):
    for v in vs:
        for kv in v.split():
            if t["tipo"] == "runtime":
                if kv == "base":
                    continue
                if kv.startswith("env:"):
                    if not ENV.fullmatch(kv[4:]):
                        raise ValueError("variante %r: %s nao e env:NOME=VALOR" % (v, kv))
                    continue
                if kv.startswith("pcs:"):
                    if not re.fullmatch(r"[0-9a-f]+(,[0-9a-f]+)*", kv[4:]):
                        raise ValueError("variante %r: %s nao e pcs:ENDERECO[,ENDERECO] em hex" % (v, kv))
                    continue
                if kv.startswith("patch:"):
                    if not os.path.isfile(os.path.join(PATCHES, kv[6:] + ".patch")):
                        raise ValueError("variante %r: sem o arquivo patches/%s.patch" % (v, kv[6:]))
                    continue
            k, sep, val = kv.partition("=")
            if not sep or not k or not val:
                raise ValueError("variante %r: cada item e chave=valor" % v)
            # a key that one of this variant's own patches adds to settings.txt counts too (2026-11-06, worcester)
            if chaves is not None and k not in chaves and k not in chaves_dos_patches(v):
                raise ValueError("variante %r: a chave %s nao esta no settings.txt" % (v, k))


def script_longo(t):
    """The bytes of the script= of the theory's roteiro when they pass the runtime's 4095, else 0. Not in le(): plano()
    must still print its report for such a theory."""
    if not t.get("roteiro"):
        return 0
    rot = os.path.join(HERE, "roteiros", t["roteiro"] + ".ini")
    sc = next((l.split("=", 1)[1].strip() for l in open(rot, encoding="utf-8") if l.startswith("script=")), "")
    n = len(sc.encode("utf-8"))
    return n if n > 4095 else 0



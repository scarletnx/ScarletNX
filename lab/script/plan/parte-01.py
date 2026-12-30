#!/usr/bin/env python3
# plan.py MODEL RUN_DIR SRC
# The planner, between the analyst and the patch generator. Two parts:
#   1. locate (no model): each runtime line of the log is matched to the source line that prints it (git grep of
#      the message's fixed text), plus the files that the category suggests. Writes RUN_DIR/locais.json.
#   2. plan (model): the model reads the scan, the analysis and the code around each place, and writes
#      RUN_DIR/plano.json: a hypothesis, the evidence, the places to change (file and lines) and the steps.
# The model may cite only the places that it received.
import json, os, re, subprocess, sys, time, urllib.error, urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from classify import compact  # noqa: E402
from hang_scan import handlers  # noqa: E402
import oc  # noqa: E402


def hang_places(scan, src):
    """The places of a hang (hang_scan.py): the handlers of the SVCs that its waits name, the rarest wait that another
    SVC must end first, and for each wait the SVC that ends it before the SVC that waits. On 2026-10-30 the plan of a
    hang had 17 places from the JIT lines of the exit and the startup lines, and none in sync.c"""
    waits = sorted((w for w in (scan.get("hang") or {}).get("waits", []) if w.get("wakes")), key=lambda w: w["count"])
    why = {}
    for w in waits:
        why.setdefault(w["wakes"], "a hang fact: %d thread(s) wait on the %s (%s), and %s ends that wait. This is the "
                       "handler of %s" % (w["count"], w["kind"], w["svc"], w["wakes"], w["wakes"]))
        why.setdefault(w["svc"], "a hang fact: %d thread(s) wait on the %s here. This is the handler of %s" % (
            w["count"], w["kind"], w["svc"]))
    return [{"file": path, "line": at, "keep": True, "why": why[name]}
            for name, path, at in handlers(src, list(why))]


def iface_handlers(src, iface, most=120):
    """(file, first, last) of the C handlers of a service interface: the "static int nn_x_IFoo_Command(" definitions
    (the C code of a .swipc interface), from the first to the end of the last one, at most `most` lines. None when
    no C file defines one."""
    prefix = iface.replace("::", "_") + "_"
    r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^static [A-Za-z].*[ *]%s[A-Za-z0-9_]+\(" % re.escape(prefix),
                        "--", "src/*.c", "src/**/*.c"], capture_output=True, text=True)
    hits = [h.split(":", 2) for h in r.stdout.splitlines()]
    if not hits:
        return None
    path = hits[0][0]
    nums = [int(n) for f, n, _ in hits if f == path]
    return path, nums[0], min(nums[-1] + 15, nums[0] + most - 1)


def refuted_lines(tried):
    """The lines that a patch with the verdict IGUAL removed (tentativas.txt), without spaces. A line of 5 characters
    or less ("}", "break;") or a comment is in too many places to rule one out."""
    out = set()
    for block in re.split(r"(?m)^(?=## )", tried or ""):
        if not re.match(r"## [^\n]*: IGUAL", block):
            continue
        for l in block.split("\n")[1:]:
            k = re.sub(r"\s+", "", l[1:]) if l.startswith("-") and not l.startswith("---") else ""
            if len(k) > 5 and not k.startswith(("/*", "*", "//")):
                out.add(k)
    return out


def igual_files(tried):
    """M703/M807 (2026-11-11): the files of the "where:" lines of the IGUAL patches (tentativas.txt), with how many
    patches touched each. The Switch 2 game's am and hid places came back to the top of the plan after 5 IGUAL."""
    out = {}
    for block in re.split(r"(?m)^(?=## )", tried or ""):
        if re.match(r"## [^\n]*: IGUAL", block):
            for f in set(re.findall(r"(?m)^where: ([^:\s]+):\d+", block)):
                out[f] = out.get(f, 0) + 1
    return out


_file_cache = {}

def read_src(src, relpath):
    """M738: cache file reads within plan.py run to avoid redundant disk I/O on identical files."""
    key = (src, relpath)
    if key not in _file_cache:
        try:
            _file_cache[key] = open(os.path.join(src, relpath), encoding="utf-8", errors="replace").read().split("\n")
        except OSError:
            _file_cache[key] = None
    return _file_cache[key]


def parse_sm53_manual(opcode, word):
    """M1296: parse sm53/<OPCODE>.html from local manual copy to extract field values from the instruction word."""
    base_dir = os.environ.get("SNX_MANUAL_DIR", "$HOME/Downloads/02-Pessoal/AI-Outputs/scarletnx-manual/manual")
    path = os.path.join(base_dir, "sm53", "%s.html" % opcode)
    if not os.path.isfile(path):
        return ""
    try:
        content = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return ""
    m = re.search(r"<table class=\"fields\">(.*?)</table>", content, re.S)
    if not m:
        return ""
    rows = re.findall(r"<tr>\s*<td>(.*?)</td>\s*<td>(.*?)</td>\s*<td>(.*?)</td>\s*</tr>", m.group(1))
    extracted = []
    for fld, bits, from_src in rows:
        m_range = re.match(r"^(\d+):(\d+)$", bits.strip())
        m_single = re.match(r"^(\d+)$", bits.strip())
        if m_range:
            hi, lo = int(m_range.group(1)), int(m_range.group(2))
            val = (word >> lo) & ((1 << (hi - lo + 1)) - 1)
            extracted.append("[%d:%d] = %d" % (hi, lo, val))
        elif m_single:
            b = int(m_single.group(1))
            val = (word >> b) & 1
            extracted.append("[%d] = %d" % (b, val))
    return ", ".join(extracted)


def holds_refuted(x, src, refuted):
    """The first line of place x (file, first, last) that an IGUAL patch removed, or None."""
    try:
        lines = read_src(src, x["file"]) or []
        a, b = int(x["first"]), int(x["last"])
    except (OSError, KeyError, TypeError, ValueError):
        return None
    return next((l.strip() for l in lines[max(0, a - 1):b] if re.sub(r"\s+", "", l) in refuted), None)


def fact_places(places, src, refuted, n=2):
    """The first n places of proven facts (keep), in their order, that the model received and that hold no refuted line."""
    # M1344: inclusão do aviso de memória do crash nos fatos do plano
    return [p for p in places if p.get("keep") and "first" in p and not holds_refuted(p, src, refuted)][:n]


def category_places(src, category, table=None):
    """The bodies of the functions that lugares-categoria.txt gives for category, as kept places (first line to the
    closing brace), in the order of the table."""
    table = table or os.path.join(os.path.dirname(os.path.abspath(__file__)), "lugares-categoria.txt")
    rows = []
    if category and os.path.exists(table):
        for l in open(table, encoding="utf-8"):
            p = [x.strip() for x in l.split("|")]
            if len(p) == 3 and not l.startswith("#") and p[0] == category:
                rows.append((p[1], p[2]))
    out = []
    for fn, why in rows:
        r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^[A-Za-z].*[ *]%s\(" % re.escape(fn), "--", "src/*.c",
                            "src/**/*.c"], capture_output=True, text=True)
        hit = next((h for h in r.stdout.splitlines() if not h.rstrip().endswith(";")), None)
        if not hit:
            continue
        path, num, _ = hit.split(":", 2)
        body = read_src(src, path) or []
        last = next((k for k in range(int(num), len(body) + 1) if body[k - 1].startswith("}")), int(num))
        # M1344: apenas arquivos que contêm o texto fixo do printf da linha
        # Adiciona o aviso de memória do crash nos fatos do plano
        out.append({"file": path, "line": int(num), "first": int(num), "last": min(last, int(num) + 119), "span": True,
                    "keep": True, "why": "%s(): %s" % (fn, why), "memoria_gb": 6})
    return out


def inside_any(x, places):
    """x (a place of a plan) is inside one of places, in the same file ("mem.c" for "src/nx/memory/mem.c" counts)."""
    try:
        f, a, b = str(x["file"]).lstrip("/"), int(x["first"]), int(x["last"])
    except (KeyError, TypeError, ValueError):
        return None
    return next((p for p in places if (p["file"] == f or p["file"].endswith("/" + f)) and p["first"] <= a <= b <= p["last"]), None)


if sys.argv[1:] == ["--self-test"]:
    _fb = [{"file": "src/nx/hle/kernel/sync.c", "first": 283, "last": 343}]
    assert inside_any({"file": "sync.c", "first": 300, "last": 320}, _fb) is _fb[0]
    assert inside_any({"file": "sync.c", "first": 260, "last": 290}, _fb) is None
    assert inside_any({"file": "svc.c", "first": 300, "last": 310}, _fb) is None
    assert inside_any({"file": "sync.c", "first": "x", "last": 3}, _fb) is None
    _t = ("## 10:01, qwen3.8: IGUAL: a mesma falha\nwhere: src/a.c:3, in f()\n-    if (count > 0) list_del(w);\n-}\n"
          "+    x = 1;\n\n## 10:02, gpt-oss: MUDOU: outra falha\n-    keep_this_line();\n")
    _r = refuted_lines(_t)
    assert _r == {"if(count>0)list_del(w);"}, _r
    import tempfile
    with tempfile.TemporaryDirectory() as _d:
        os.makedirs(os.path.join(_d, "src"))
        open(os.path.join(_d, "src/a.c"), "w").write("int f(void) {\n    int x;\n    if (count > 0)  list_del(w);\n}\n")
        assert holds_refuted({"file": "src/a.c", "first": 1, "last": 4}, _d, _r) == "if (count > 0)  list_del(w);"
        assert holds_refuted({"file": "src/a.c", "first": 1, "last": 2}, _d, _r) is None
        assert holds_refuted({"file": "src/none.c", "first": 1, "last": 2}, _d, _r) is None
        _pl = [{"file": "src/a.c", "first": 1, "last": 4, "keep": True}, {"file": "src/a.c", "first": 1, "last": 2},
               {"file": "src/a.c", "first": 2, "last": 2, "keep": True}, {"file": "src/b.c", "line": 0, "keep": True},
               {"file": "src/a.c", "first": 1, "last": 1, "keep": True}, {"file": "src/a.c", "first": 2, "last": 3, "keep": True}]
        assert fact_places(_pl, _d, _r) == [_pl[2], _pl[4]], fact_places(_pl, _d, _r)
    _src = os.path.expanduser(os.environ.get("SNX_TEST_SRC", "~/Documents/ScarletNX/lab/main"))
    _hp = hang_places({"hang": {"waits": [
        {"kind": "condition variable", "count": 32, "svc": "svcWaitProcessWideKeyAtomic", "wakes": "svcSignalProcessWideKey"},
        {"kind": "address", "count": 7, "svc": "svcWaitForAddress", "wakes": "svcSignalToAddress"},
        {"kind": "objects", "count": 2, "svc": "svcWaitSynchronization", "wakes": None}]}}, _src)
    assert [p["file"] for p in _hp] == ["src/nx/hle/kernel/sync.c"] * 4, _hp
    assert "svcSignalToAddress" in _hp[0]["why"] and "svcWaitForAddress" in _hp[1]["why"], _hp
    assert all(open(os.path.join(_src, p["file"])).read().split("\n")[p["line"] - 1].startswith("u32 svc_") for p in _hp)
    assert hang_places({}, _src) == []
    _ih = iface_handlers(_src, "nn::am::service::ISelfController")
    _ihl = open(os.path.join(_src, _ih[0])).read().split("\n")
    assert _ih[0] == "src/nx/hle/services/am.c" and "nn_am_service_ISelfController_" in _ihl[_ih[1] - 1], _ih
    assert _ih[1] < _ih[2] <= _ih[1] + 119, _ih
    assert iface_handlers(_src, "nn::none::INothing") is None
    _pp = category_places(_src, "IMAGE_WRONG")
    assert [p["why"].split("(")[0] for p in _pp][:2] == ["vkr_present_buffer", "vk_rt_for_cpu"], _pp
    assert category_places(_src, "NO_SUCH_CATEGORY") == []
    for p in _pp:
        _b = open(os.path.join(_src, p["file"])).read().split("\n")
        assert p["first"] < p["last"] and _b[p["last"] - 1].startswith("}") and p["keep"], p
    _ig = igual_files("## 1, a: IGUAL: x\nwhere: src/a.c:3, in f()\nwhere: src/a.c:9, in g()\n## 2, b: MUDOU: y\n"
                      "where: src/a.c:3, in f()\n## 3, c: IGUAL: z\nwhere: src/a.c:4, in f()\nwhere: src/b.c:1, in h()\n")
    assert _ig == {"src/a.c": 2, "src/b.c": 1}, _ig
    print("self-test OK")
    sys.exit(0)

model, run, src = sys.argv[1], sys.argv[2], sys.argv[3]
# the inputs of this step: a file that is missing stops the step with 2 and its name, before any work
for _need in ("scan.json", "analysis.json", "jogo.log"):
    if not os.path.isfile(os.path.join(run, _need)):
        print("plan.py: the input file is missing: %s" % os.path.join(run, _need), file=sys.stderr)
        sys.exit(2)

CTX = 30            # lines of code before and after each place
MAX_PLACES = 14     # places sent to the model
MAX_LINES = 1400    # code lines sent to the model, in total
# the local models of this host, in order. When the planner does not answer (a timeout or a refused connection), the
# round asks the next model of this list one time before it stops. On 2026-11-02 the iPhone round 202808 stopped with
# "PAROU: o planejador nao respondeu", and the game had no part in it
LOCAL = ["qwen3.8:27b", "qwen3.6:35b-a3b-coding", "devstral-small-2:24b", "huihui_ai/qwen3.5-abliterated:4B", "hermes3:8b",
         "huihui_ai/qwen3.5-abliterated:9b",
         "hf.co/HauhauCS/Gemma4-26B-A4B-QAT-Uncensored-HauhauCS-Balanced-MTP:Q4_K_M",
         "huihui_ai/qwen3.5-abliterated:27b", "qwen3-coder:30b", "gpt-oss:20b"]

scan = json.load(open(os.path.join(run, "scan.json")))
analysis = json.load(open(os.path.join(run, "analysis.json")))
log = open(os.path.join(run, "jogo.log"), encoding="utf-8", errors="replace").read().split("\n")


def fragment(line):
    """The longest piece of a log line without numbers or addresses: the fixed text of its format string."""
    text = re.sub(r"^\[\s*[\d.]+\]\s*", "", line).strip()
    pieces = re.split(r"0x[0-9a-fA-F]+|\b[0-9a-fA-F]{8,}\b|\d+(?:\.\d+)?|%|\"|\(in [^)]*\)", text)
    best = max((p.strip(" :,=-") for p in pieces), key=len, default="")
    return best if len(best) >= 18 else ""



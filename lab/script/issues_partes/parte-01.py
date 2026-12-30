#!/usr/bin/env python3
# issues.py RUN OUT [TARGET]: the GitHub issues of ScarletNX that look like the failure or the warning of RUN (scan.json,
# analysis.json, alvo.txt), with their last comments, into OUT. Each issue in OUT has a "Cited code:" line with its files
# and functions. OUT is prior art (hints, not facts): plan.py and gen_patch.py read it through SNX_DICAS. Fernando,
# 2026-11-04: "ver se ja tem uma issue relacionada a esse problema e ver se tem dicas de como corrigir".
# The list comes from `gh issue list` (issues only, no pull requests) into issues/cache.json, again after 6 h. The match
# is local, by the words of the failure weighted by how rare they are in the issues: no part of the log leaves the
# machine. The comments of the 3 best issues come from `gh issue view`, also into the cache. Before the sort, fora()
# drops an issue of another platform than TARGET and a [game] issue of another game than the one in scan.json.
# An issue goes to OUT only with a score of SNX_ISSUES_NOTA (8) or more and with at least one rare word of the query, a
# word in at most 5% of the issues (idf SNX_ISSUES_RARA, 3.0). 2026-11-05: three hints of score 10 to 13 shared only
# "gpu" and "texture" with the warning "gpu texture format 0". With no issue left, OUT is empty.
# Prints one line, the issues taken ("#12 title (score)"), or nothing. Exit 0 also without gh or network: the round goes on.
# 2026-11-06 (M310): 31 rounds of one warning got the same 3 weak hints. issues/achadas.json keeps OUT and the line by
# the key target + game + the query words + the last updatedAt of the list. The query holds the failure or the warning,
# so another failure has another key. With the same key, OUT and the line say that the hints are repeated.
# The commands of the option "Issues abertas" (2026-11-06, plan issues-option.md revision 4). They exit 1 on an error:
#   abertas          N<tab>updatedAt<tab>labels<tab>title of each open issue, newest first
#   texto N OUT      issue.md of one issue: the title, the labels, the body and the last 10 comments
#   prs-abertos      each issue number that the title or the body of an open PR names as #N
#   --teste          the self-test, with fake caches in a temporary SNX_ISSUES_DIR
# SNX_ISSUES_DIR is the cache folder (default issues/ beside this file).
import json, math, os, re, subprocess, sys, time, unicodedata

REPO = "scarletnx/ScarletNX"
HERE = os.path.dirname(os.path.abspath(__file__))
CACHE = os.environ.get("SNX_ISSUES_DIR") or os.path.join(HERE, "issues")
ENV = dict(os.environ, GH_CONFIG_DIR=os.path.expanduser("~/.config/gh-odntht"))
STOP = set("""the and for with that this from into when then than have has was were are not but you your its it's
only also more less some each what which there their them they will would could should about after before over under
game games run runs runtime log logs line lines failure failed fails fail error errors warning warnings issue issues
scarletnx switch none null true false file files code value values does done make made like just still work works
working stops stop start starts time first last end may take kind measured about""".split())


def gh(*args):
    r = subprocess.run(["gh", *args], capture_output=True, text=True, env=ENV, timeout=120)
    if r.returncode:
        raise RuntimeError(r.stderr.strip()[:200])
    return json.loads(r.stdout)


def words(s):
    s = re.sub(r"\b0x[0-9a-fA-F]+\b|\b[0-9a-fA-F]{8,}\b", " ", s or "")
    return [w for w in (x.lower() for x in re.findall(r"[A-Za-z_][A-Za-z0-9_]{2,}", s)) if w not in STOP]


def issue_list():
    path = os.path.join(CACHE, "cache.json")
    if os.path.exists(path) and time.time() - os.path.getmtime(path) < 6 * 3600:
        return json.load(open(path))
    try:
        data = gh("issue", "list", "-R", REPO, "--state", "all", "--limit", "2000",
                  "--json", "number,title,body,state,labels,updatedAt")
    except Exception as e:  # no network or no gh: an old cache is better than none
        print("issues.py: gh issue list: %s" % e, file=sys.stderr)
        return json.load(open(path)) if os.path.exists(path) else []
    os.makedirs(CACHE, exist_ok=True)
    json.dump(data, open(path + ".tmp", "w"))
    os.replace(path + ".tmp", path)
    return data


def comments(n, updated):
    path = os.path.join(CACHE, "c%d.json" % n)
    if os.path.exists(path):
        c = json.load(open(path))
        if c.get("updatedAt") == updated:
            return c["comments"]
    try:
        got = gh("issue", "view", str(n), "-R", REPO, "--json", "comments")["comments"]
    except Exception as e:
        print("issues.py: gh issue view %d: %s" % (n, e), file=sys.stderr)
        return []
    out = [{"author": (x.get("author") or {}).get("login", "?"), "body": x.get("body", "")} for x in got]
    json.dump({"updatedAt": updated, "comments": out}, open(path, "w"))
    return out


def query(run, target):
    q = []
    # a warning goal (objetivo.txt "aviso", etapas/auto.sh): only the words of the warning (alvo.txt, words() drops the
    # shader hash), not the summary "no failure logged". The match needs 2 of these words, so each hint has some
    # an fps goal: the game id, the platform and performance terms, not the failure summary ("no failure logged")
    p = os.path.join(run, "alvo.txt")
    o = os.path.join(run, "objetivo.txt")
    if os.path.exists(o):
        goal = open(o, errors="replace").read().strip()
        if goal == "aviso" and os.path.exists(p):
            q = words(open(p, errors="replace").read())
            if q:
                return set(q)
        if goal == "fps":
            scan = os.path.join(run, "scan.json")
            if os.path.exists(scan):
                q.append(str(json.load(open(scan)).get("title_id") or ""))
            q += words(target) + ["fps", "lento", "stutter", "performance"]
            if q:
                return set(q)
    scan = os.path.join(run, "scan.json")
    if os.path.exists(scan):
        d = json.load(open(scan))
        # not the game title (it found another game's issues), and not the other warnings: alvo.txt has the goal
        for k in ("signature", "failure"):
            q += words(str(d.get(k) or ""))
    p = os.path.join(run, "alvo.txt")
    if os.path.exists(p):
        q += words(open(p, errors="replace").read())
    p = os.path.join(run, "analysis.json")
    if os.path.exists(p):
        a = json.load(open(p))
        q += words(str(a.get("category") or "").replace("_", " ") + " " + " ".join(map(str, a.get("evidence") or [])))
    return set(q)


def cited(i, cs):
    """The files and the functions that the body and the comments cs of issue i name ("src/nx/gpu/vk/cmd.c",
    "stage_alloc()"), at most 4 of each. plan.py asks the planner why its plan uses or does not use them."""
    text = (i.get("body") or "") + "\n" + "\n".join(c["body"] for c in cs)
    files = re.findall(r"\b(?:src/)?[\w/-]+\.(?:c|h|swipc)\b", text)
    fns = re.findall(r"\b([A-Za-z_]\w{2,})\(\)", text)
    return list(dict.fromkeys(files))[:4], list(dict.fromkeys(fns))[:4]


# the platform only adds to a match of the failure: alone, "moltenvk" matched each issue of the Mac
PLAT = {"ios": {"ios", "iphone"}, "sim": {"ios", "simulator"}, "macos": {"macos", "moltenvk"}}
# the platform words of an issue title and of its "platform: x" labels. An issue that names only other platforms is out
# (2026-11-05: a Mac round got #963, a RADV issue). "apple" is both Apple platforms
PLATW = {"android": "android", "3ds": "3ds", "windows": "windows", "linux": "linux", "radv": "linux", "ios": "ios",
         "iphone": "ios", "macos": "macos", "moltenvk": "macos", "apple": "apple"}
MINE = {"ios": {"ios", "apple"}, "sim": {"ios", "apple"}, "macos": {"macos", "apple"}}


def norm(s):
    s = unicodedata.normalize("NFKD", s or "")
    return re.sub(r"[^a-z0-9]", "", "".join(c for c in s if not unicodedata.combining(c)).lower())


def fora(i, target, jogo):
    """True for an issue of another platform than target, or for a [game] issue whose title and body do not name the
    game (jogo: the title and the title id of scan.json). With no known target, or no game, that test keeps the issue."""
    mine = MINE.get(target)
    if mine:
        ps = {PLATW[w] for w in re.findall(r"[a-z0-9]+", i["title"].lower()) if w in PLATW}
        for l in i.get("labels") or []:
            name = l.get("name", "").lower()
            if name.startswith("platform:"):
                ps.add(PLATW.get(name[9:].strip(), name[9:].strip()))
        if ps and not ps & mine:
            return True
    names = [x for x in map(norm, jogo) if x]
    if names and i["title"].lower().startswith("[game]"):
        text = norm(i["title"] + " " + (i.get("body") or ""))
        return not any(x in text for x in names)
    return False


def usadas_no_plano(run):
    """Which issues of issues.md the plan of plano.json uses (after 4/4c): the cited files of an issue (the "Cited code:"
    line) with the same basename as the file of a place of the plan. Prints one line "#N (file), ...", or nothing. The
    plan's places carry only files (and first lines), not functions, so the match is by file name. Called by etapas/
    auto.sh after the plan (issues.py usadas RUN)."""
    out = os.path.join(run, "issues.md")
    plano = os.path.join(run, "plano.json")
    if not (os.path.exists(out) and os.path.exists(plano)):
        return None
    try:
        d = json.load(open(plano))
    except Exception:
        return None
    pf = {p.get("file", "").split("/")[-1] for p in d.get("places") or [] if p.get("file")}
    pf.discard("")
    if not pf:
        return None
    usado = []
    cur = None
    for l in open(out, errors="replace"):
        m = re.match(r"^## #(\d+)\b", l)
        if m:
            cur = m.group(1)
            continue
        if cur and l.startswith("Cited code: files"):
            files = {f.split("/")[-1] for f in re.findall(r"\b[\w/-]+\.(?:c|h|swipc)\b", l)}
            hit = files & pf
            if hit:
                usado.append("#%s (%s)" % (cur, ", ".join(sorted(hit))))
    return ", ".join(usado)


def ranking(issues, q, plat, target, jogo):
    docs = [(i, set(words(i["title"])), set(words(i.get("body") or ""))) for i in issues]
    df = {}
    for _, t, b in docs:
        for w in t | b:
            df[w] = df.get(w, 0) + 1
    n = len(docs)
    idf = {w: math.log(n / df[w]) for w in q | plat if w in df}
    nota = float(os.environ.get("SNX_ISSUES_NOTA") or 8.0)
    rara = {w for w in q if idf.get(w, 0) >= float(os.environ.get("SNX_ISSUES_RARA") or 3.0)}
    scored = []
    for i, t, b in docs:
        if fora(i, target, jogo):
            continue
        s = sum(2 * idf[w] for w in q & t if w in idf) + sum(idf[w] for w in q & b if w in idf)
        if len(q & (t | b)) >= 2 and s >= nota and rara & (t | b):   # one common word is no match
            scored.append((s + sum(idf[w] for w in plat & (t | b) if w in idf), i))
    scored.sort(key=lambda x: -x[0])
    best = scored[:3]
    return best

def briefing(best):
    parts = ["GitHub issues of ScarletNX that share words with this failure. A person wrote them. They can be old, wrong "
             "or about another game. Use them only as hints: check each claim against the code and the log.\n"]
    for s, i in best:
        body = re.sub(r"```.*?```", "[code block]", i.get("body") or "", flags=re.S).strip()
        cs = comments(i["number"], i.get("updatedAt"))
        files, fns = cited(i, cs)
        where = ("Cited code: files %s. Functions: %s.\n" % (", ".join(files) or "none", ", ".join("%s()" % f for f in fns) or "none")
                 if files or fns else "")
        parts.append("## #%d (%s): %s\n%s%s\n" % (i["number"], i["state"].lower(), i["title"], where, body[:900]))
        for c in cs[-3:]:
            cb = re.sub(r"```.*?```", "[code block]", c["body"], flags=re.S).strip()
            parts.append("- comment by %s: %s\n" % (c["author"], cb[:400]))
    return parts

def main():
    run, out = sys.argv[1], sys.argv[2]
    target = sys.argv[3] if len(sys.argv) > 3 else os.environ.get("TARGET", "")
    q = query(run, target)
    plat = PLAT.get(target, set()) - q
    if not q:
        return
    issues = issue_list()
    if not issues:
        return
    jogo = []
    p = os.path.join(run, "scan.json")
    if os.path.exists(p):
        d = json.load(open(p))
        jogo = [str(d.get(k) or "") for k in ("title", "title_id")]
    achadas = os.path.join(CACHE, "achadas.json")
    key = json.dumps([target, jogo, sorted(q), max(i.get("updatedAt") or "" for i in issues)])
    seen = json.load(open(achadas)) if os.path.exists(achadas) else {}
    if key in seen:
        open(out, "w").write("These hints are repeated: earlier rounds of the same goal got them and did not fix it.\n\n"
                             + seen[key]["out"])
        print("repetidas, de rodadas anteriores: " + seen[key]["line"])
        return
    best = ranking(issues, q, plat, target, jogo)
    if not best:
        open(out, "w").write("")
        return
    parts = briefing(best)
    open(out, "w").write("\n".join(parts)[:3500])
    line = ", ".join("#%d %s (%.0f)" % (i["number"], i["title"], s) for s, i in best)
    seen[key] = {"out": "\n".join(parts)[:3500], "line": line}
    os.makedirs(CACHE, exist_ok=True)
    json.dump(seen, open(achadas + ".tmp", "w"))
    os.replace(achadas + ".tmp", achadas)
    print(line)


def abertas():
    out = [i for i in issue_list() if i.get("state", "").upper() == "OPEN"]
    out.sort(key=lambda i: i.get("updatedAt") or "", reverse=True)
    return out


def labels(i):
    return ",".join(l.get("name", "") for l in i.get("labels") or [])


def texto(n, out):
    """issue.md of issue n (R1 of the plan): the title, the labels, the body with its code blocks, and the last 10
    comments with their authors."""
    i = next((x for x in issue_list() if x["number"] == n), None)
    if not i:
        raise RuntimeError("no issue #%d in the list" % n)
    parts = ["# #%d: %s" % (n, i["title"]), "", "Labels: %s" % (labels(i) or "none"), "", (i.get("body") or "").strip()]
    cs = comments(n, i.get("updatedAt"))[-10:]
    if cs:
        parts += ["", "## The last %d comments" % len(cs)]
        for c in cs:
            parts += ["", "### %s" % c["author"], "", c["body"].strip()]
    open(out, "w", encoding="utf-8").write("\n".join(parts).rstrip() + "\n")

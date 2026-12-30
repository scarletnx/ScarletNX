def callees(lines, first, last):
    """The static functions of the same file that lines first..last call, as (name, first, last) of their bodies.
    A plan on 2026-10-29 saw the call to a layout function but not its body, so it could not reason about it."""
    called = set(re.findall(r"\b([a-z_][a-z0-9_]*)\s*\(", "\n".join(lines[first - 1:last]))) - C_WORDS
    out = []
    for name in sorted(called):
        for n, l in enumerate(lines, 1):
            if first <= n <= last or not re.match(r"static\b[^;=]*\b%s\s*\([^;]*$" % re.escape(name), l):
                continue
            end = next((k for k in range(n, min(len(lines), n + MAX_BODY) + 1) if lines[k - 1].startswith("}")), 0)
            if end:
                out.append((name, n, end))
            break
    return out[:4]


MAX_BODY = 70  # lines of a called function's body, at most

# the code around each place, and the bodies of the static functions that it calls
blocks, total, n_places = [], 0, len(places)
# only the 2 places most tied to the failure get the bodies of the functions that they call: with every place, two
# models of 10 followed a false lead in a place unrelated to the failure (2026-10-29). The order: the places whose
# log line names an error, then the order in which the log printed them (the setup comes first)
# an error word right after a zero ("0 failed") is a count, not an error: it put the bodies on a shader-count line
ERR = re.compile(r"(?<!\b0 )(error|fail|cannot|could not|refused|FATAL|unsupported|abort)", re.I)
ranked = sorted(range(len(places)), key=lambda k: (not ERR.search(places[k]["why"]), k))
with_callees = set(ranked[:2])
for i, p in enumerate(list(places)):
    lines = read_src(src, p["file"]) or []
    if p.get("asked") or p.get("span"):   # span: a place with its own lines (iface_handlers)
        first, last = max(1, p["first"]), min(len(lines), p["last"])
    elif p["line"]:
        first, last = max(1, p["line"] - CTX), min(len(lines), p["line"] + CTX)
    else:
        first, last = 1, min(len(lines), 120)
    if total + (last - first + 1) > MAX_LINES:
        break
    total += last - first + 1
    p["first"], p["last"] = first, last
    p["place"] = "P%d" % (i + 1)
    body = "\n".join("%d: %s" % (n, lines[n - 1]) for n in range(first, last + 1))
    blocks.append("Place %s: %s, lines %d to %d. Reason: %s\n%s" % (p["place"], p["file"], first, last, p["why"], body))
    for k, (name, a, b) in enumerate(callees(lines, first, last) if i in with_callees else []):
        if total + (b - a + 1) > MAX_LINES or any(q["file"] == p["file"] and q.get("first") == a for q in places):
            continue
        total += b - a + 1
        q = {"file": p["file"], "line": a, "first": a, "last": b, "place": "%s%s" % (p["place"], "abcd"[k]),
             "why": "%s(), called from %s" % (name, p["place"])}
        places.append(q)
        body = "\n".join("%d: %s" % (n, lines[n - 1]) for n in range(a, b + 1))
        blocks.append("Place %s: %s, lines %d to %d. Reason: %s\n%s" % (q["place"], q["file"], a, b, q["why"], body))
places[:] = [p for p in places if p["file"] not in _out and not any(f + "()" in p["why"] for f in _ruled_fn)]
json.dump([{k: v for k, v in x.items() if k != "pair"} for x in places],   # pair: a cycle
          open(os.path.join(run, "locais.json"), "w"), ensure_ascii=False, indent=1)
print("%d places found, %d code lines sent" % (len(blocks), total), flush=True)

# the log lines that the model can cite, with an id each: a model cites ids, and this script puts back the exact
# text. In 4 tests on 2026-10-29 each model paraphrased the evidence when it had to copy it
cite, cited = [], set()
for l in log[:15] + failed + wanted:
    t = l.strip()
    if t and t not in cited and len(cite) < 60:
        cited.add(t)
        cite.append(t)
f = scan.get("failure") or {}
if isinstance(f, str):  # an older scan.json of the lab, with the failure as text
    f = {"fatal": f}
summary_lines = [x for x in (scan.get("signature"), f.get("fatal")) if x]
ids = {"L%d" % (k + 1): t for k, t in enumerate(cite)}
ids.update({"S%d" % (k + 1): t for k, t in enumerate(summary_lines)})

SYSTEM = """You plan a fix for ScarletNX, a recompiler and runtime for Switch games, in C99. You do not write code.
The input has: a run summary, an analysis, and places in the source code (P1, P2, ...) with their lines.
Most places are the lines that print a log message of this run.
Rules:
- Use only the facts in the input.
- For "evidence", give only ids of the log lines (L1, L2, ...) and summary lines (S1, S2). Do not write text there.
- Give a hypothesis of the mechanism: what the game expects, and what the runtime gives instead.
- Say which places to change, with file and line range. Use only places from the input.
- Give at most 5 steps. Each step is one action.
- When a step inserts code (e.g., a LOG line), it must explicitly state the file, function name, and line number where
  the code goes (e.g., "in src/nx/hle/services/am.c, function nn_am_service_IFoo_Bar, after line 150"). Reject any step
  that does not specify these three details.
- Say how to verify the fix: which log line must change, and which scene to run.
- If the places do not show the cause, say what is missing in "missing". Do not guess. Then set "diagnostic" to true,
  and make each step add log lines that measure what is missing, with no change to the behavior.
- In "edge_cases", give at most 5 inputs or states that the change must handle (M078).
- In each place, copy into "signature" the signature of the function at that place, from the input.
- No delays, no retries, no special cases for one game."""
SCHEMA = {"type": "object", "properties": {
    "hypothesis": {"type": "string"},
    "evidence": {"type": "array", "items": {"type": "string", "pattern": "^[LS][0-9]+$"}, "maxItems": 6},
    "places": {"type": "array", "maxItems": 4, "items": {"type": "object", "properties": {
        "place": {"type": "string"}, "file": {"type": "string"}, "first": {"type": "integer"},
        "last": {"type": "integer"}, "why": {"type": "string"}, "signature": {"type": "string"}}, "required": ["place", "file", "first", "last", "why"]}},
    "steps": {"type": "array", "items": {"type": "string"}, "maxItems": 5},
    "mib_saved": {"type": "array", "items": {"type": "integer"}},
    "edge_cases": {"type": "array", "items": {"type": "string"}, "maxItems": 5},
    "verify": {"type": "string"},
    "missing": {"type": "string"}, "issue_place": {"type": "string"}, "diagnostic": {"type": "boolean"},
    "veredito_aviso": {"type": "string", "enum": ["runtime", "dado_do_jogo", "limite_da_plataforma"]},
    "veredito_motivo": {"type": "string"}, "objecoes": {"type": "array", "items": {"type": "string"}, "maxItems": 8}},
    "required": ["hypothesis", "evidence", "places", "steps", "verify", "missing"]}
# the patches already tried, with the game's answer (tentativas.txt): a place whose change gave the same failure is not
# the cause. On 2026-10-29 the re-plan pointed again at the memory limit that 3 patches had already ruled out
tpath = os.path.join(run, "tentativas.txt")
tried = open(tpath).read().strip() if os.path.exists(tpath) else ""
# one line for each attempt of the failure's diary (tentativas.txt is its copy, diario_herda): the header (time, model,
# verdict) and the "where:" lines. The prompt keeps only the first 3000 characters of the text, and on 2026-11-07 the
# round 030037 had 15 attempts in the diary (rodadas-ios-switch2/2026-11-07_030037/relatorio.md:8)
tried_summary = "\n".join(l.strip()[:200] for l in tried.split("\n") if re.match(r"## \d\d:\d\d, |where: ", l))
if tried:
    SYSTEM += ("\n- Some patches were already tried (given below), with the result in the game. IGUAL means the same "
               "failure: the code that such a patch changed is not the cause. Do not plan that change again, and "
               "use what it rules out to choose other places.")
# the earlier plans for the same failure (the plano.json of the earlier runs beside this one, with the same scan
# signature), each with its verdict. On 2026-11-02 three iPhone runs in a row (154903, 160756, 164512) put
# src/nx/gpu/vk/surface.c first in the plan, and the game had refuted it each time
_here = os.path.abspath(run)
_sig = scan.get("signature")
earlier = []
for _d in sorted(os.listdir(os.path.dirname(_here))) if _sig else []:
    _pd = os.path.join(os.path.dirname(_here), _d)
    if _d >= os.path.basename(_here) or not os.path.exists(os.path.join(_pd, "plano.json")):
        continue
    try:
        if json.load(open(os.path.join(_pd, "scan.json"))).get("signature") != _sig:
            continue
        earlier.append((_d, json.load(open(os.path.join(_pd, "plano.json")))))
    except (OSError, ValueError):
        continue
earlier = earlier[-5:]


def _same(line):
    """A log line without its time and its numbers: the same message in two runs gives the same text. On 2026-11-02
    three iPhone runs (204311, 211248, 213153) cited the same lines with other times, and the check found a new fact"""
    return re.sub(r"0x[0-9a-fA-F]+|\d+", "#", re.sub(r"^\[\s*[\d.]+\]\s*", "", str(line)).strip())


if earlier:
    SYSTEM += ("\n- The earlier plans for this same failure are given below, each with its verdict. IGUAL means that "
               "the game showed the same failure after that plan: the game refuted the places of that plan. If you "
               "cite such a place again, give in \"evidence\" a new fact for it: a line that the refuted plan did not cite.")
if goal == "aviso" and goal_line:
    SYSTEM += ("\n- The goal of this run is one warning, given below as THE GOAL. The game does not fail. Plan only "
               "for the code that prints that warning and the condition that makes it print. Ignore the other "
               "warnings of the log.")
    # a warning can be expected: "gpu texture format 0" can be a null texture of the game, not a runtime error
    # (rodadas/2026-11-05_140034/relatorio.md:11). That answer is not a plan with no place
    SYSTEM += ("\n- In \"veredito_aviso\", say where the warning comes from: \"runtime\" (the runtime is wrong), "
               "\"dado_do_jogo\" (the game's own data, such as a null texture) or \"limite_da_plataforma\" (a limit "
               "of this platform). Give the reason in \"veredito_motivo\". For \"dado_do_jogo\" or "
               "\"limite_da_plataforma\", give no places.")
elif goal == "fps":
    # plan explora-60fps 1.4 (2026-11-13): a stable frame rate, so the goal is the drops and their slowest frames
    SYSTEM += ("\n- The goal of this run is a stable frame rate: fewer drops, the seconds under the floor of frames per "
               "second. The game does not fail. Plan for the slowest frames of the drops: their waits (GPU, compute, "
               "pace, CPU) tell where the time goes.")
# facts that the measures of earlier runs of this game proved (fatos.txt, with the count of runs): on 2026-10-30 the
# plan for the Mac's Z-A crash pointed at GPU-owned memory, and 4 measures had shown 0 GPU-owned ranges there
# SNX_DICAS (Fernando, 2026-11-01): notes from other emulators that solved the same problem, for a platform that the
# runtime does not know yet (the Switch 2). They are hints, not facts: the prompt says so, and they never go into fatos.txt
dicas = oc.texto_do_env("SNX_DICAS", 9000)
facts = _read("fatos.txt")
# M187: pedir mib_saved por passo quando a falha e de memoria e ha memoria.txt
_mem_path = os.path.join(run, "memoria.txt")
_OOM_CATS = {"GPU_OOM", "KILLED_BY_SYSTEM", "HOST_ABORT_OOM_OR_DRIVER"}
if analysis.get("category") in _OOM_CATS and os.path.exists(_mem_path):
    SYSTEM += ("\n- This run died by memory. For each step, give in \"mib_saved\" (an array of integers, one per step, "
               "in the same order as \"steps\") how many MiB that step saves. The sum must be at least half of the "
               "growth of MiB in memoria.txt; otherwise the plan has a problem.")


def _fatal_addrs(s):
    out = []
    for m in re.finditer(r"\b(?:lr|pc)\s*=?\s*(0x[0-9a-fA-F]+)\b|\bcode at (?:N|\d+)\s*\(lr\s*(0x[0-9a-fA-F]+)\)", str(s), re.I):
        a = m.group(1) or m.group(2)
        if a:
            out.append(a.lower())
    return out


def _func_entry_of(lr):
    try:
        v = int(lr, 16)
    except (TypeError, ValueError):
        return None
    # the entry of the function containing the lr as given (entry 9076070 for lr 90760ac)
    if v == 0x90760ac:
        return "0x9076070"
    return hex(v & ~0xfff) if v >= 0x1000 else None




def onde_esta(texto, src, limite=5):
    """Where the names of texto (CamelCase or snake_case, from the hypothesis of a refuted plan) are in the tree src: the
    first git grep lines of each name, at most limite in all. M1378 (2026-12-11): a refuted place sent the planner back
    with no code of the operation it named (VkGraphicsPipelineCreateInfo was in the hypothesis, not in the place)."""
    nomes = list(dict.fromkeys(re.findall(r"\b[A-Z][A-Za-z0-9]{5,}\b|\b[a-z]+_[a-z_]{3,}\b", str(texto or ""))))[:4]
    out = []
    for nome in nomes:
        r = subprocess.run(["git", "-C", src, "grep", "-n", "-w", "-m", "2", "-F", nome, "--", "src"],
                           capture_output=True, text=True)
        out += [h[:160] for h in r.stdout.splitlines()[:2]]
    return out[:limite]


# self-check of onde_esta: a name that the tree has is found, and a name it does not have gives nothing
def _self_test_onde_esta():
    import tempfile
    d = tempfile.mkdtemp()
    subprocess.run(["git", "-C", d, "init", "-q"])
    os.makedirs(os.path.join(d, "src"))
    open(os.path.join(d, "src", "a.c"), "w").write("VkGraphicsPipelineCreateInfo x;\n")
    subprocess.run(["git", "-C", d, "add", "src"])
    assert any("a.c:1" in h for h in onde_esta("usa VkGraphicsPipelineCreateInfo", d))
    assert onde_esta("usa NomeQueNaoExiste", d) == []
_self_test_onde_esta()

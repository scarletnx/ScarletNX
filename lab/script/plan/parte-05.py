def _kept(p, old):
    """The places of p, when each one overlaps a place of old (the 4b plan) in the same file. [] when p has a new place."""
    out = []
    for x in p.get("places") if isinstance(p.get("places"), list) else []:
        try:
            f, a, b = str(x["file"]).lstrip("/"), int(x["first"]), int(x["last"])
        except (TypeError, KeyError, ValueError):
            continue
        if not any(isinstance(y, dict) and (str(y.get("file", "")) == f or str(y.get("file", "")).endswith("/" + f))
                   and y.get("first", 0) <= b and a <= y.get("last", 0) for y in old):
            return []
        out.append("%s:%d-%d" % (f, a, b))
    return out


_kept4b = _kept(plan, PREV4B) if isinstance(plan, dict) and OBJ4V and PREV4B else []
if _kept4b:
    print("the revised plan keeps only the places of the 4b plan: asking one more time", flush=True)
    user += ("\n\nYour last answer kept only the places of the plan that the reviewer objected to: %s. Give at least "
             "one new place, or give in \"objecoes\" an explicit reason why these places are correct in spite of "
             "each objection." % ", ".join(_kept4b))
    _first = plan
    try:
        plan = ask(0)
    except Exception as e:  # no second answer: the first plan stays
        print("no second answer (%s): the first plan stays" % str(e)[:80], flush=True)
        plan = _first
for k in list(plan):  # {"type": "text"} where a string belongs: take the string
    if isinstance(plan[k], dict) and len(plan[k]) == 1 and isinstance(next(iter(plan[k].values())), str):
        plan[k] = next(iter(plan[k].values()))
for k, v in (("hypothesis", ""), ("evidence", []), ("places", []), ("steps", []), ("edge_cases", []), ("verify", ""), ("missing", "")):
    plan.setdefault(k, v)  # without the schema, a model can leave out a key
plan["places"] = [x for x in plan["places"] if isinstance(x, dict) and {"file", "first", "last"} <= x.keys()]
for x in plan["places"]:
    x.setdefault("place", ""), x.setdefault("why", "")
plan["model"] = getattr(oc, "QUEM", None) or model   # the model that answered, not the one that the menu named

# the check (no model): each evidence must be text of the log, and each place must be inside a block that the
# model received. A run on 2026-10-29 gave "P1".."P5" as evidence and put the whole plan inside "hypothesis"
problems, expanded = [], []
for e in plan.get("evidence", []):
    e = str(e).strip()
    if e in ids:
        expanded.append(ids[e])
    else:
        problems.append("evidence that is not an id of the list: %s" % e[:80])
plan["evidence_ids"], plan["evidence"] = plan.get("evidence", []), expanded
sent = [(p["file"], p["first"], p["last"]) for p in places if "first" in p]
for x in plan.get("places", []):
    # a model can write "mem.c" for "src/nx/memory/mem.c" (2026-10-29): take the full path of the file sent
    full = [f for f, _, _ in sent if f == x["file"] or f.endswith("/" + x["file"].lstrip("/"))]
    if full:
        x["file"] = full[0]
    if not any(f == x["file"] and a <= x["first"] and x["last"] <= b for f, a, b in sent):
        problems.append("place outside the code that the model received: %s:%d-%d" % (x["file"], x["first"], x["last"]))
        x["outside"] = True
# a place outside the code sent leaves the plan: on 2026-10-30 the Z-A plan kept layout_for (mem.c:578), which a fact
# had removed from the places. The model took the lines from the history of attempts
plan["fora"] = [x for x in plan.get("places", []) if x.get("outside")]
plan["places"] = [x for x in plan.get("places", []) if not x.get("outside")]
# a place that holds a line that a refuted patch (IGUAL) removed leaves the plan: on 2026-10-30 the plan went back to
# sync.c:265, the line that the refuted qwen3.8 patch had removed, and the prompt had said not to plan it again
REFUTED = refuted_lines(tried)
for x in [x for x in plan["places"] if holds_refuted(x, src, REFUTED)]:
    problems.append("%s:%d-%d holds a line that a refuted patch (IGUAL) removed: %s" % (
        x["file"], x["first"], x["last"], holds_refuted(x, src, REFUTED)[:100]))
    plan["places"].remove(x)
# no place from the model: the first 2 places of proven facts (2026-10-30, loop mode: a plan with a hypothesis and no
# place, and the round counted as a failed attempt)
# a warning that the model calls expected (veredito_aviso dado_do_jogo or limite_da_plataforma), with no place: no fact
# places, no kept places and no second question. The round records the warning as expected (etapas/auto.sh)
EXPECTED = goal == "aviso" and not plan["places"] and \
    str(plan.get("veredito_aviso") or "").strip() in ("dado_do_jogo", "limite_da_plataforma")
if EXPECTED:
    print("the planner says the warning is expected (%s): no place" % plan["veredito_aviso"], flush=True)
FALLBACK = [] if plan["places"] or EXPECTED else fact_places(places, src, REFUTED)
if FALLBACK:
    plan["places"] = [{"place": p["place"], "file": p["file"], "first": p["first"], "last": p["last"], "why": p["why"]}
                      for p in FALLBACK]
    problems.append("the model gave no place: the plan takes the first %d place(s) of proven facts: %s" % (
        len(FALLBACK), ", ".join("%s:%d-%d" % (p["file"], p["first"], p["last"]) for p in FALLBACK)))
    # the hypothesis is still about other code (2026-10-30: the fact place was svc_signal_addr, and gpt-oss put the
    # condition variable idea into it). One more question, inside the fact places only
    print("no place from the model: asking one more time, inside the fact places only", flush=True)
    user += ("\n\nYour last answer gave no place inside the code that you received. Plan again, inside these places "
             "only: %s. Each place of your answer must be inside one of them, and the hypothesis must be about their "
             "code." % ", ".join("%s (%s, lines %d to %d)" % (p["place"], p["file"], p["first"], p["last"]) for p in FALLBACK))
    try:
        _again = ask(0)
    except Exception as e:  # no answer: the fact places stay, with the first hypothesis
        print("no answer inside the fact places (%s)" % str(e)[:80], flush=True)
        _again = {}
    _in = [x for x in (_again.get("places") if isinstance(_again, dict) and isinstance(_again.get("places"), list) else [])
           if isinstance(x, dict) and inside_any(x, FALLBACK)]
    if _in:
        for x in _in:
            x["file"] = inside_any(x, FALLBACK)["file"]
            x.setdefault("place", ""), x.setdefault("why", "")
        plan.update({k: _again[k] for k in ("hypothesis", "steps", "edge_cases", "verify", "missing", "diagnostic") if k in _again})
        plan["places"] = _in
        _ev = [str(e).strip() for e in _again.get("evidence") or []]
        plan["evidence_ids"], plan["evidence"] = _ev, [ids[e] for e in _ev if e in ids]
        problems.append("the second plan, inside the fact places, gave %d place(s)" % len(_in))
    else:
        plan["hypothesis"] = "(A hypothesis about other code than the places of this plan.) " + str(plan.get("hypothesis", ""))
        problems.append("the second plan gave no place inside the fact places: the hypothesis is about other code")
# no special cases for one game (the project's rule): a plan on 2026-10-29 had a step "for the specific game".
# Only the steps are checked: they are the changes. A verification that quotes the log's signature ("svcBreak in
# 0100F43008C44000 sdk+9ab48") names the title ID and is no special case (a false alarm on 2026-10-29)
SPECIAL = re.compile(r"specific game|this game|this title|for the game only|\b0[14][0-9A-Fa-f]{14}\b", re.I)
for k, text in [("step %d" % (j + 1), t) for j, t in enumerate(plan.get("steps", []))]:
    m = SPECIAL.search(str(text))
    if m:
        problems.append("special case for one game in %s: \"%s\"" % (k, m.group(0)))
# a step that asks for code that the cited line already has: on 2026-11-05 step 4 of the iOS plan changed cmd.c:430 to
# "f->outgrown += r->cap;", which the line already does (the 4v found it). The check marks the step, before the 4v
for j, text in enumerate(plan.get("steps", [])):
    text = str(text)
    # the code of a step is between backticks: the last one is the code that the step asks for ("replace X with Y")
    snips = [re.sub(r"\s+", "", s).rstrip(";") for s in re.findall(r"`([^`\n]+)`", text)]
    snips = [s for s in snips if len(s) > 5 and not re.match(r"^[\w./-]+:\d+(-\d+)?$", s)
             and not re.match(r"^[\w./-]+\.(?:c|h|cc|cpp|swipc)$", s)]
    if not snips:
        continue
    snip = snips[-1]
    for m in re.finditer(r"([\w./-]+\.(?:c|h|cc|cpp|swipc)):(\d+)(?:-(\d+))?", text):
        ref, a, b = m.group(1), int(m.group(2)), int(m.group(3) or m.group(2))
        if a < 1:
            continue
        # a model can write "cmd.c" for "src/nx/gpu/vk/cmd.c"
        full = [f for f, _, _ in sent if f == ref or f.endswith("/" + ref.lstrip("/"))]
        if not full and os.path.isfile(os.path.join(src, ref)):
            full = [ref]
        if not full:
            continue
        try:
            lines = read_src(src, full[0]) or []
        except OSError:
            continue
        hit = next((l.strip() for l in lines[max(0, a - 1):min(len(lines), b)]
                    if re.sub(r"\s+", "", l).rstrip(";") == snip), None)
        if hit:
            problems.append("step %d asks for code that the line already has: %s:%d is already \"%s\"" % (
                j + 1, full[0], a, hit[:100]))
            break
if len(plan.get("hypothesis", "")) > 1200:
    problems.append("the hypothesis has %d characters: the model put the whole plan in it" % len(plan["hypothesis"]))
    # 2026-11-10 (round 133304, 4r): the hypothesis had 2031 characters and the check failed again. When this is the only
    # problem, ask one more time for a short hypothesis. Only the hypothesis changes
    if len(problems) == 1:
        user += "\n\nYour hypothesis has %d characters: give it in at most 500 characters, without the steps or the places" % len(plan["hypothesis"])
        try:
            _again = ask(0)
        except Exception as e:  # no second answer: the plan stays, with the problem
            print("no answer for a short hypothesis (%s)" % str(e)[:80], flush=True)
            _again = {}
        _hyp = _again.get("hypothesis") if isinstance(_again, dict) else None
        if isinstance(_hyp, str) and 0 < len(_hyp) <= 1200:
            plan["hypothesis"] = _hyp
            problems.pop()
# a place of a refuted plan, again, with no new fact: the evidence must have a line that the refuted plan did not cite
for _d, _o in earlier:
    _old_ev = {_same(e) for e in _o.get("evidence", [])}
    for x in plan.get("places", []):
        if {_same(e) for e in plan["evidence"]} <= _old_ev and any(
                y.get("file") == x["file"] and y.get("first", 0) <= x["last"] and x["first"] <= y.get("last", 0)
                for y in _o.get("places", [])):
            problems.append("%s:%d-%d goes back to a place that the game refuted (run %s), with no new fact: give a "
                            "log line that that plan did not cite" % (x["file"], x["first"], x["last"], _d))
            break
# a plan with only measures (each step logs, prints or measures, and no step changes code) goes to etapa 6 (medir),
# not to the generators. With the probes already measured, it is a problem: the plan must change a behavior
MEASURE = re.compile(r"\b(log|logs|logging|LOG|print|prints|printf|measure|measures|probe|probes|trace|instrument|dump|count|counts|counter|counters)\b", re.I)
CHANGE = re.compile(r"\b(change|set|return|replace|remove|allocate|double|fix|handle|implement|use|map|grow|resize|"
                    r"skip|call|add support|declare|answer)\b", re.I)
# M889: "with no change to tc" is a measure, not a change, and a step that only builds and runs the scene or compares
# its log lines changes nothing either. On 2026-11-12 a plan of 5 such steps reached the generators as a fix
NO_CHANGE = re.compile(r"\b(with no change|without (any )?chang\w*|no change|changes? nothing)\b[^.;,]*", re.I)
RUN_ONLY = re.compile(r"^\s*(build|rebuild|run|compare)\b", re.I)


def measure_step(step):
    t = NO_CHANGE.sub("", str(step))
    return bool(RUN_ONLY.search(t)) or (bool(MEASURE.search(t)) and not CHANGE.search(t))


if plan.get("steps") and all(measure_step(s) for s in plan["steps"]):
    plan["so_medicoes"] = True
    plan["diagnostic"] = True   # step 7 then lets only a patch that adds lines go to the test (etapas/auto.sh, 7d)
    print("the plan has only measures: it goes to etapa 6 (medir), not to the generators", flush=True)
    if measured:
        problems.append("the plan has only measures, and this run already measured the probes: give at least one "
                        "step that changes the behavior")
plan["lines"] = ids  # the lines that the planner saw, for the critic (and to test a critic later)
# the critics read only the final plan, in gen_patch.py: on 2026-11-07 they ran in each plan.py (4, 4b, 4c), became
# only text in the check, and repeated the 4v
# M187: se a falha e de memoria e ha memoria.txt, a soma dos mib_saved dos passos deve ser >= metade do crescimento de MiB
if analysis.get("category") in _OOM_CATS and os.path.exists(_mem_path):
    _mem_text = open(_mem_path, encoding="utf-8", errors="replace").read()
    _growths = [int(m) for m in re.findall(r"process footprint[^)]*\(\+(\d+) MiB\)", _mem_text)]
    _growth = max(_growths) if _growths else 0
    _saved = plan.get("mib_saved") or []
    _total = sum(x for x in _saved if isinstance(x, (int, float)))
    if _growth > 0 and _total < _growth / 2:
        problems.append("mib_saved sum %d is less than half of the memory growth %d MiB" % (_total, _growth))
# M917: separar notas informativas e strings vazias dos problemas de verdade na checagem
real_problems = [p.strip() for p in problems if p and p.strip() and not p.strip().startswith("the second plan, inside the fact places, gave") and not p.strip().startswith("the model gave no place: the plan takes the first")]
plan["check"] = real_problems
plan["check_notes"] = [p.strip() for p in problems if p and p.strip() and p.strip() not in real_problems]
# a .swipc place of an undeclared command takes its C handlers with it, and the C handlers take the .swipc place: on
# 2026-11-07 a second plan kept only am.swipc:95-122, and another only am.c:675-704. A declaration with no handler
# answers zeros the same as no declaration, and a handler with no declaration never runs
for _p in places:
    _c = _p.get("pair")
    if _c and "first" in _c and "first" in _p and any(q.get("file") == _p["file"] and inside_any(q, [_p]) for q in plan.get("places", [])) and \
            not any(q.get("file") == _c["file"] for q in plan.get("places", [])):
        plan["places"].append({"place": _c.get("place", ""), "file": _c["file"], "first": _c["first"], "last": _c["last"],
                               "why": _c["why"]})
# a place that a search without a model found for the goal stays in the plan: on 2026-10-29 Gemma4 got ssl.swipc and
# planned only sm.c
for p in [] if FALLBACK or EXPECTED else places:   # after a fallback, the plan is the fact places alone
    if p.get("keep") and not holds_refuted(p, src, REFUTED) and \
            not any(q.get("file") == p["file"] for q in plan.get("places", [])):
        plan.setdefault("places", []).append({"place": "interface", "file": p["file"], "first": p["line"],
                                              "last": p["line"] + 10, "why": p["why"]})
# a plan with no place is a problem of the check: on 2026-11-05 the round 134856 wrote "0 lugares, 0 problemas na
# checagem". After the pair and the kept places, the last ones that add places

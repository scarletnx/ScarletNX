def _game_disasm(run, src, lr):
    lr_l = str(lr).lower()
    entry = _func_entry_of(lr_l) or lr_l
    bin_paths = []
    for p in ("jogo", "game", "game.elf", "main", "boot.elf", "program.nso", "exefs/main"):
        cand = os.path.join(run, p)
        if os.path.exists(cand):
            bin_paths.append(cand)
    for d in (os.path.join(src, "game"), os.path.join(src, "bin")):
        if os.path.isdir(d):
            for p in os.listdir(d):
                cand = os.path.join(d, p)
                if os.path.isfile(cand) and cand not in bin_paths:
                    bin_paths.append(cand)
    objdump = None
    for c in ("aarch64-linux-gnu-objdump", "llvm-objdump", "objdump"):
        r = subprocess.run(["which", c], capture_output=True)
        if r.returncode == 0:
            objdump = c
            break
    addrs = []
    for a in (entry, lr_l):
        if a and a not in addrs:
            addrs.append(a)
    lines_out = []
    for b in bin_paths[:2]:
        for a in addrs:
            try:
                if objdump == "llvm-objdump":
                    cmd = [objdump, "-d", "--start-address=0x%x" % int(a, 16), "--stop-address=0x%x" % (int(a, 16) + 0xa0), b]
                else:
                    cmd = [objdump, "-d", "--start-address=0x%x" % int(a, 16), "-M", "no-aliases", b]
                    # limit ~40 insns by byte count approx
                    cmd = [objdump, "-d", "--start-address=0x%x" % int(a, 16), "--stop-address=0x%x" % (int(a, 16) + 0xa0), b]
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
                if r.returncode == 0 and r.stdout.strip():
                    lines_out.append(r.stdout.strip())
                    break
            except Exception:
                continue
        if lines_out:
            break
    if not lines_out:
        return ""
    block = "\n\n".join(lines_out)
    # keep ~40 instructions and highlight loads reading +0xe8 and +0xf0
    ins = []
    for l in block.splitlines():
        if re.match(r"^\s*[0-9a-fA-F]+:\s", l) or re.search(r"\bldr\b", l) or re.search(r"\bldp\b", l):
            ins.append(l)
            if len(ins) >= 80:  # cap
                break
    sel = ins[:60]
    out = ["Game disassembly (fatal lr %s, function entry %s), ~40 insns:" % (lr_l, entry)]
    out += sel
    out.append("Loads reading fields +0xe8 and +0xf0 (if present):")
    for l in sel:
        if re.search(r"#0x(?:e8|f0)\b|\[\s*x[0-9]+\s*,\s*#(?:232|240)\s*\]|\b0xe8\b|\b0xf0\b", l):
            out.append(l)
    return "\n".join(out)


_facts_extra = []
try:
    _fscan = scan.get("signature") or ""
    _ffat = (f.get("fatal") if isinstance(f, dict) else "") or ""
    _faddrs = _fatal_addrs(_fscan) + _fatal_addrs(_ffat) + _fatal_addrs(goal_line)
    # ensure the reported addresses are included if present
    for a in ("0x90760ac", "90760ac", "0x9076070", "9076070"):
        al = a.lower()
        if al not in _faddrs:
            _faddrs.append(al)
    for _alr in dict.fromkeys(_faddrs):
        _d = _game_disasm(run, src, _alr)
        if _d:
            _facts_extra.append(_d)
            break
except Exception:
    pass
if _facts_extra:
    facts = facts + "\n\n" + "\n\n".join(_facts_extra)

if dicas:
    SYSTEM += ("\n- Notes from other emulators are given as PRIOR ART. They are hints, not facts. Use one only when the "
               "game's code or this run's log agrees with it, and cite it.")
# the issue's place (issues.py, "Cited code:"): on 2026-11-05 the iPhone round 070708 got #832 (descriptor pools,
# ~470 MiB) as a hint, and no place of the plan went there, while the reviewer looked for ~1200 MiB more
if "\nCited code: " in dicas:
    SYSTEM += ("\n- A GitHub issue of the PRIOR ART can have a \"Cited code:\" line: the files and functions that it "
               "names. The issues come with the highest score first. In \"issue_place\", say for the first issue with "
               "that line whether the plan uses its cited code, and why.")
if facts:
    SYSTEM += ("\n- Facts measured in earlier runs of this game are given (each with the number of runs that showed "
               "it). Do not plan a cause that they rule out.")
# the probes of this run are measured (valores.txt): a plan with only measures sends the generator to write logs. On
# 2026-11-03 such a plan made the reviewer refuse a 5-line patch that changed the code, and a 77-line patch of logs won
measured = os.path.exists(vpath) and "probe:" in open(vpath, encoding="utf-8", errors="replace").read()
if measured:
    SYSTEM += ("\n- This run already measured the probes (the facts and failed lines below). Give at least one step "
               "that changes the runtime's behavior. A step that only logs, prints or measures does not fix the failure.")
# the conclusions of this run's measure: a "0 GPU-owned" or "never mapped" line has no failed result, but it rules out
facts += "\n" + "\n".join(l.strip() for l in open(vpath, encoding="utf-8", errors="replace")
                           if re.search(r"probe: (the crash address|page [0-9a-f]+:)", l))[:2000] if os.path.exists(vpath) else ""
# the goal warning in the log of etapa 1 (jogo.log): how many times it shows, the time of the first one and the 10 lines
# before it, so the model sees where its value comes from (2026-11-05, round 134856: "gpu texture format 0"). The match
# is the one of etapas/auto.sh on the whole warning (alvo.txt): the first word alone is the area prefix ("vulkan:")
if goal == "aviso" and goal_line:
    _alvo = _read("alvo.txt")
    _aparts = _alvo.split()

    def _is_goal(l):
        if not _alvo:
            return goal_line in l
        if len(_aparts) != 3 or len(_aparts[2]) >= 6:
            return _alvo in l
        return bool(re.search(r"\b%s\b.*\b%s\b" % (re.escape(_aparts[1]), re.escape(_aparts[2])), l))
    _ghits = [k for k, l in enumerate(log) if _is_goal(l)]
    if _ghits:
        _k = _ghits[0]
        _gt = next((_m.group(1) for _l in log[_k::-1] if (_m := re.match(r"\[\s*([\d.]+)\]", _l))), None)
        facts += ("\nThe goal warning shows %d time(s) in this run's log. The first one, at %s, with the 10 lines "
                  "before it:\n%s" % (len(_ghits), ("%s s" % _gt) if _gt else "an unknown time",
                                      "\n".join(l.rstrip()[:300] for l in log[max(0, _k - 10):_k + 1])))
user = ("PRIOR ART (hints, not facts):\n%s\n\n" % dicas if dicas else "") + \
       ("Facts measured before:\n%s\n\n" % (facts.strip() or "none")) + ("THE GOAL: %s\n\n" % ({"aviso": "the warning \"%s\" must not show in the log" % goal_line,
                                "fps": "fewer drops (seconds under the floor of frames per second). %s" % (_read("fps-quedas-resumo.txt") or "The drops of the base are unknown.")}.get(goal) or "the failure must go away")) + \
       ("Each attempt of the failure's diary, one line each (the text below is cut at 3000 characters):\n%s\n\n" %
        tried_summary if tried_summary else "") + \
       ("Patches already tried:\n%s\n\nRun summary:\n%s\n\nAnalysis:\n%s\n\nLog lines and summary lines (cite them by id):\n%s\n\n%s"
        % (tried[:3000] or "none", json.dumps(compact(scan), ensure_ascii=False), json.dumps(analysis, ensure_ascii=False),
           "\n".join("%s: %s" % kv for kv in ids.items()), "\n\n".join(blocks)))
# the regression of the goal warning (lib/historico.sh, "regressao" in scan.json): the last base without the warning,
# the first base with it, and the commits between them, so the plan starts from a known regression
_reg = scan.get("regressao") if goal == "aviso" else None
if isinstance(_reg, dict) and _reg.get("ultima_sem") and _reg.get("primeira_com"):
    SYSTEM += ("\n- THE REGRESSION gives the last base without the goal warning, the first base with it, and the commits "
               "between them. Start the hypothesis from a change of those commits that can make the warning print.")
    user += ("\n\nTHE REGRESSION: the warning is not in the log of run %s (base %s), and it is in the log of run %s "
             "(base %s). The commits between the two bases (git log %s..%s):\n%s" % (
                 _reg.get("rodada_sem"), _reg["ultima_sem"], _reg.get("rodada_com"), _reg["primeira_com"],
                 _reg["ultima_sem"], _reg["primeira_com"], _reg.get("commits") or "none (not in this repository)"))
if earlier:
    user += "\n\nEarlier plans for this failure (the newest last):\n" + "\n".join(
        "run %s: places %s. Hypothesis: %s Evidence: %s. Verdict: IGUAL (the game showed the same failure in a later run)" % (
            _d, ", ".join("%s:%s-%s" % (x.get("file"), x.get("first"), x.get("last")) for x in _o.get("places", [])[:4]),
            str(_o.get("hypothesis", ""))[:300],
            " | ".join(_same(e)[:120] for e in _o.get("evidence", [])[:6]) or "none") for _d, _o in earlier)
def ask(temperature):
    _t0 = time.monotonic()
    try:
        # a 501 (the MLX runner refuses a JSON schema) is asked again without the schema in oc.em_cascata
        return ask_once(temperature)
    finally:
        _diag.append((model, time.monotonic() - _t0))

# SNX_REVISAO: what a free opencode model found wrong in the last answer of this step (validate_step.py, after 3
# rounds in a row with no change, Fernando 2026-10-30)
OBJ4V = []
PREV4B = []
if os.environ.get("SNX_REVISAO") and os.path.exists(os.environ["SNX_REVISAO"]):
    _rev = oc.texto_do_env("SNX_REVISAO", strip=True)
    user += ("\n\nA reviewer read the last answer of this step and found this problem (the full objection). Your answer must "
             "explain how the objection was resolved:\n" + _rev +
             "\nIf you keep the same places, give an explicit justification of why the objection does not invalidate the plan.")
    # 4c (etapas/auto.sh): the objections of the plan reviewer 4v (valida-plan.txt or valida-plan-busca.txt, one per
    # lens, joined by " | "). The plan answers each one in "objecoes", and plano-4c-objecoes.md (below) gives the
    # answers to the 4v2 reviewer (2026-11-07, round 030037: the 4v2 could not see which objection the 4c resolved)
    if os.path.basename(os.environ["SNX_REVISAO"]).startswith("valida-plan"):
        OBJ4V = [o.strip() for o in re.split(r" \| ", re.sub(r"^PROBLEMA\s*", "", _rev.split("\n")[0])) if o.strip()]
        user += ("\nIn \"objecoes\", give one item for each of these objections, in this order: how this plan resolves it.\n" +
                 "\n".join("%d. %s" % (k + 1, o) for k, o in enumerate(OBJ4V)))
        # the places of the 4b plan (RUN_DIR/plano.json, before this plan writes over it). Not in the second answer
        # (SNX_PLAN_EXTRA): there plano.json is the first answer of this 4c
        if not os.environ.get("SNX_PLAN_EXTRA"):
            try:
                PREV4B = json.load(open(os.path.join(run, "plano.json"))).get("places") or []
            except (OSError, ValueError, AttributeError):
                PREV4B = []
# the commands that the game sent and no interface declares ([undeclared] lines of the log of etapa 1): on
# 2026-11-07 the reviewer of round 2026-11-07_021428 said the plan targeted another command (cmd 20) while the game
# sent 320, 321, 2400 and 5. They go to the prompt so the planner plans the real commands
if _und:
    user += ("\n\nThe game sent commands that the runtime did not declare ([undeclared] lines of the log), with the "
             "interface that received each: %s. Plan for these commands, not for a command the log does not show.\n" %
             "; ".join("%s: %s" % (k, ", ".join(dict.fromkeys(v))) for k, v in _und.items()))
# M808 (2026-11-11): what the captures of an image failure show, as text (imagem.py grid, referencia.py facts). The
# planner reads no image, and the white 3D scene with its UI over it read as "the game draws nothing"
if scan.get("outcome") in ("image wrong", "image differs"):
    _im, _rf = scan.get("image") or {}, scan.get("referencia") or {}
    if _im.get("grid"):
        user += ("\n\nThe capture in the middle of the failure (%s to %s), as a 4x4 grid row by row (w: almost all white, "
                 "b: almost all black, c: content): %s. Content cells over a white or black scene are the 2D UI or text "
                 "that the game still draws.\n" % (_im.get("first"), _im.get("last"), _im["grid"]))
    if _rf:
        user += "\nThe captures against a gameplay video of the game (referencia.py): %s\n" % json.dumps(_rf, ensure_ascii=False)[:600]
# SNX_PLAN_SO_PROMPT=1: write the prompt to RUN_DIR/prompt.txt and stop. No model reads it (testa-pipeline.sh)
if os.environ.get("SNX_PLAN_SO_PROMPT"):
    open(os.path.join(run, "prompt.txt"), "w", encoding="utf-8").write(SYSTEM + "\n\n" + user + "\n")
    sys.exit(0)
# what each model call got and how long it waited, for the report: the 124 s and 160 s of step 4 on 2026-11-07 came
# from calls with no input/wait record, so a slow network could not be told from a huge prompt or a slow model
_diag = []
_diag_tokens = (len(SYSTEM) + len(user) + 4) // 4   # a rough estimate of the prompt in tokens
if _diag_tokens > 24000:   # a prompt this big makes the model slow (2026-11-11, round 010314)
    print("Prompt muito grande, pode causar lentidão: ~%d tokens" % _diag_tokens, flush=True)
_diag_files = sorted({p["file"] for p in places})


def ask_once(temperature):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import oc
    from jsonfix import loads, shape
    # an example with values, not the schema: a model given the schema copied its "type" keys (2026-10-29)
    example = (
            '{"hypothesis": "text", "evidence": ["L1", "S1"], "places": [{"place": "P1", "file": '
            '"src/...", "first": 10, "last": 40, "why": "text", "signature": "text"}], "steps": ["text"], "edge_cases": ["text"], "verify": "text", '
            '"missing": "text", "diagnostic": false, "issue_place": "text or empty", "veredito_aviso": "runtime", '
            '"veredito_motivo": "text or empty"}')
    if oc.remoto(model):
        # Claude Code (oc.chat, Fernando 2026-10-30): no JSON schema, so the shape goes in the prompt
        return loads(oc.chat(model, SYSTEM + shape(example), user))
    # the free online models, then the large local model (it waits for memory), then Opus (oc.em_cascata, Fernando
    # 2026-11-05). gpt-oss always reasons and ignores think=False: "low" keeps its reasoning short. num_predict stops a
    # model that loops (a run on 2026-10-29 generated 15000 tokens and never ended)
    text, _ = oc.em_cascata(model, SYSTEM, user, check=loads, think="low" if model.startswith("gpt-oss") else False,
                            format=SCHEMA, num_predict=4096, temperature=temperature, shape=shape(example), timeout=900)
    if not text:
        raise RuntimeError("no answer from the online models, the local model or Opus")
    return loads(text)


try:
    try:
        plan = ask(0)
    except Exception as e:  # a broken or cut JSON: one more time, with some randomness
        print("the answer was not valid JSON (%s): asking one more time" % str(e)[:80], flush=True)
        plan = ask(0.4)
except OSError as e:  # no answer (a timeout, a refused connection, an HTTP error): the next local model, one time
    if model not in LOCAL:
        nxt = LOCAL[0]
    elif LOCAL.index(model) + 1 < len(LOCAL):
        nxt = LOCAL[LOCAL.index(model) + 1]
    else:
        raise
    print("the planner %s did not answer (%s): asking the next local model, %s" % (model, str(e)[:80], nxt), flush=True)
    model = nxt
    plan = ask(0)
# a plan that goes back to a place of a refuted plan with no new fact: ask one more time, with that problem in the
# prompt. On 2026-11-03 three iPhone runs in a row (011918, 015123, 024113) put src/nx/gpu/vk/cmd.c first in the plan,
# and the check below only wrote the problem down
def _refuted(p):
    """The places of p that overlap a place of an earlier plan, when p cites no line that that plan did not cite."""
    ev = p.get("evidence") if isinstance(p.get("evidence"), list) else []
    new_ev = {_same(ids.get(str(e).strip(), e)) for e in ev}
    out = []
    for _d, _o in earlier:
        if not new_ev <= {_same(e) for e in _o.get("evidence", [])}:
            continue
        for x in p.get("places") if isinstance(p.get("places"), list) else []:
            try:
                f, a, b = str(x["file"]).lstrip("/"), int(x["first"]), int(x["last"])
            except (TypeError, KeyError, ValueError):
                continue
            if any(str(y.get("file", "")).endswith(f) and y.get("first", 0) <= b and a <= y.get("last", 0)
                   for y in _o.get("places", [])):
                out.append("%s:%d-%d (run %s)" % (f, a, b, _d))
    return out


_back = _refuted(plan) if isinstance(plan, dict) else []
if _back:
    print("the plan goes back to %d refuted place(s) with no new fact: asking one more time" % len(_back), flush=True)
    user += ("\n\nYour last answer went back to places that the game refuted, with no new fact: %s. For each such "
             "place, give in \"evidence\" a log line that the refuted plan did not cite, or choose other places."
             % ", ".join(dict.fromkeys(_back)))
    # M1378: the names of the hypothesis, where the tree has them (the operation the place must do)
    _onde = onde_esta(plan.get("hypothesis", ""), src) if isinstance(plan, dict) else []
    if _onde:
        user += "\nWhere the names of your hypothesis are in the tree:\n" + "\n".join(_onde)
    _first = plan
    try:
        plan = ask(0)
    except Exception as e:  # no second answer: the first plan stays, and the check below names the problem
        print("no second answer (%s): the first plan stays" % str(e)[:80], flush=True)
        plan = _first


# a 4c plan that keeps only the places of the 4b plan, after the 4v said PROBLEMA: ask one more time. On 2026-11-07
# the 4c kept am.c:241 and am.swipc:154 (the 4b had am.swipc:155, am.c:241) with the objection about the save logic
# (rodadas-switch2/2026-11-07_031550/relatorio.md:17)

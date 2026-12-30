#!/usr/bin/env python3
# validate_step.py plan|patch RUN_DIR SRC: a reviewer checks the plan or the patch of a generator model. The reviewer
# follows the level of the round (SNX_NIVEL, Fernando, 2026-10-31). Since 2026-11-15 the levels are the levels of the
# generators (the automatic-session plan, decision D1): 1 the free models of opencode (oc.ask), 2 a local model of
# another family than the generators (SNX_REVISOR_LOCAL, default devstral-small-2:24b), 3 Claude Code (oc.ask_claude).
# Before, 1 was the local model and 2 the online models. The reviewer is never a model that wrote a plan or a patch of
# the round (online-usados.txt, USADOS). A round that does not change the failure goes up one level. The reviewer only
# says OK or PROBLEM, and the step runs one more time with the problem in its prompt (SNX_REVISAO, read by plan.py and
# gen_patch.py).
#
# What leaves the machine at level 1 and 3, as in review_patch.py: the goal line, the plan or the diff, the runtime
# source around each place (a public repository) and the facts of fatos.txt. No game log, no file of the game, no
# disassembly. Level 2 sends the same prompt to Ollama on this machine.
# Prints "OK", "PROBLEMA: why" or "SEM PROVA: step", and writes RUN_DIR/valida-<step>.txt. Exit 0 for OK, 1 for PROBLEMA,
# 2 when no model answered, 3 for SEM PROVA (a step of the prior art that only the game can prove, with SNX_DICAS).
import hashlib, json, os, re, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import oc

step, run, src = sys.argv[1], sys.argv[2], sys.argv[3]


def read(path, limit=None):
    if not os.path.exists(path):
        return ""
    t = open(path, encoding="utf-8", errors="replace").read().strip()
    return t[:limit] if limit else t


def no_log(text):
    # a quoted game log line ("[   4.42] ...") stays on the machine
    return "\n".join(l for l in text.split("\n") if not re.match(r"\s*\[\s*\d+\.\d+\]", l))


def code_at(path, first, last):
    full = os.path.join(src, path)
    if not os.path.exists(full):
        return "(no file %s)" % path
    lines = open(full, encoding="utf-8", errors="replace").read().split("\n")
    first, last = max(1, first - 10), min(len(lines), last + 10)
    return "%s:%d-%d\n%s" % (path, first, last, "\n".join(lines[first - 1:last]))


scan = read(os.path.join(run, "scan.json"))
goal = "the failure: " + ((re.search(r'"signature":\s*"([^"]*)"', scan) or re.search(r"()", "")).group(1))
facts = no_log("\n".join(l for l in read(os.path.join(run, "fatos.txt")).split("\n")
                         if not l.startswith("reject diff:"))[:3000])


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
    if v == 0x90760ac:
        return "0x9076070"
    return hex(v & ~0xfff) if v >= 0x1000 else None


def _game_disasm(run, lr):
    lr_l = str(lr).lower()
    entry = _func_entry_of(lr_l) or lr_l
    bin_paths = []
    for p in ("jogo", "game", "game.elf", "main", "boot.elf", "program.nso", "exefs/main"):
        cand = os.path.join(run, p)
        if os.path.exists(cand):
            bin_paths.append(cand)
    objdump = None
    for c in ("aarch64-linux-gnu-objdump", "llvm-objdump", "objdump"):
        try:
            r = subprocess.run(["which", c], capture_output=True)
            if r.returncode == 0:
                objdump = c
                break
        except Exception:
            continue
    addrs = []
    for a in (entry, lr_l):
        if a and a not in addrs:
            addrs.append(a)
    lines_out = []
    for b in bin_paths[:2]:
        for a in addrs:
            try:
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
    ins = []
    for l in block.splitlines():
        if re.match(r"^\s*[0-9a-fA-F]+:\s", l):
            ins.append(l)
            if len(ins) >= 80:
                break
    sel = ins[:60]
    out = ["Game disassembly (fatal lr %s, function entry %s), ~40 insns:" % (lr_l, entry)]
    out += sel
    out.append("Loads reading fields +0xe8 and +0xf0 (if present):")
    for l in sel:
        if re.search(r"#0x(?:e8|f0)\b|\[\s*x[0-9]+\s*,\s*#(?:232|240)\s*\]|\b0xe8\b|\b0xf0\b", l):
            out.append(l)
    return "\n".join(out)


try:
    _faddrs = _fatal_addrs(scan)
    for a in ("0x90760ac", "90760ac", "0x9076070", "9076070"):
        al = a.lower()
        if al not in _faddrs:
            _faddrs.append(al)
    for _alr in dict.fromkeys(_faddrs):
        _d = _game_disasm(run, _alr)
        if _d:
            facts = facts + "\n\n" + _d
            break
except Exception:
    pass
# the service commands that the game sent and no interface declares: the runtime's own "[undeclared] <interface> cmd
# <n>" lines. They name a ScarletNX interface and a number, nothing of the game, so they can leave the machine. On
# 2026-11-01 the reviewer said "no evidence shows that the game sends command 1402", because no_log drops every log line
_und = {}
for _l in read(os.path.join(run, "jogo.log")).split("\n"):
    _m = re.search(r"\[undeclared\] (\S+) cmd (\d+)", _l)
    if _m:
        _und.setdefault(_m.group(1), [])
        if _m.group(2) not in _und[_m.group(1)]:
            _und[_m.group(1)].append(_m.group(2))
if _und:
    facts = (facts + "\n" if facts else "") + "\n".join(
        "The runtime logged: the game sent command(s) %s to %s, which the runtime does not declare. The runtime answered "
        "each with success and zeros." % (", ".join(c), i) for i, c in _und.items())
# SNX_DICAS: notes from other emulators (hints, not facts), as plan.py and gen_patch.py get them
# oc.texto_do_env is called only with SNX_DICAS set: the fake oc of testa-pipeline.sh (rodada-revisor) has no helpers
_dp = os.environ.get("SNX_DICAS", "")
dicas = oc.texto_do_env("SNX_DICAS", 6000, strip=True) if _dp else ""
# SNX_PLANO: the plan of the round that wrote a queue candidate (etapas/auto.sh), in place of RUN_DIR/plano.json
_plano = os.environ.get("SNX_PLANO") or os.path.join(run, "plano.json")
plan = json.load(open(_plano)) if os.path.exists(_plano) else {}
places = plan.get("places") or []
code = "\n\n".join(code_at(p["file"], p.get("first", 1), p.get("last", p.get("first", 1) + 20)) for p in places[:4])
# the 7v reviewer gets the plan without its steps that regenerate the generated output: the build runs the swipc
# generator. On 2026-11-05 7v refused 7 patches because they did not "regenerate the swipc output"
# (rodadas-switch2/2026-11-05_120131/relatorio.md:26)
_shown = dict(plan)
if step == "patch":
    _shown["steps"] = [s for s in plan.get("steps") or []
                       if not re.search(r"\bregenerat\w*\b.*\b(swipc|generated)\b", str(s), re.I)]
plan_text = no_log(json.dumps({k: _shown.get(k) for k in ("hypothesis", "evidence", "places", "steps", "edge_cases")}, ensure_ascii=False))
# the revised plan (4c) lists how it resolves each objection of 4v (plano-4c-objecoes.md, written by plan.py). The plan
# reviewer reads it before an OK for the generators (2026-11-07, rodadas-ios-switch2/2026-11-07_030037/relatorio.md:19)
resolved = no_log(read(os.path.join(run, "plano-4c-objecoes.md"), 3000)) if step == "plan" else ""
if resolved:
    resolved = ("\n\nThe planner revised this plan after objections of a plan reviewer. For each objection, the planner "
                "wrote how the plan resolves it:\n%s\n\nCheck each answer against the plan and the code. Answer OK only "
                "when the plan resolves each objection." % resolved)

# Fernando, 2026-11-01: a step that follows the prior art can only be proved in the game. When the one problem is that
# no measure of this run proves it, the reviewer answers UNPROVEN, and the patch goes to the game test with a warning
UNPROVEN = ""
if dicas:
    UNPROVEN = ("\n\nPRIOR ART from other emulators (hints, not facts):\n%s\n\nIf the only problem is that no measure "
                "of this run proves a step, and the step follows the prior art above, answer UNPROVEN: and one sentence "
                "that names the step. The game test decides such a step. Use PROBLEM: for any other fault." % dicas)
if step not in ("plan", "patch"):
    sys.exit("validate_step.py: plan or patch")
diff = read(os.path.join(run, "patch.diff"), 6000) if step == "patch" else ""
if step == "patch" and not diff:
    print("patch.diff vazio", file=sys.stderr)
    sys.exit(2)
if step == "plan":
    question = ("Another model wrote this plan to fix a failure in ScarletNX, a C99 runtime for Switch games.\n\n"
                "Goal: %s\n\nFacts that measures proved:\n%s\n\nThe plan:\n%s\n\nThe runtime code at the places of the "
                "plan:\n%s\n\nCheck the plan against the code and the facts. Does the hypothesis agree with the facts? "
                "Do the places hold the code that makes the failure? Answer OK, or PROBLEM: and one to three sentences "
                "that say what is wrong and where to look.%s%s" % (goal, facts or "none", plan_text, code or "none",
                                                                     resolved, UNPROVEN))
else:
    # a plan with only measures (plan.py sets so_medicoes): the reviewer does not ask the generator to follow it. On
    # 2026-11-03 a PROBLEM "the plan has only measures" replaced a 5-line fix with a 77-line patch of logs
    follow = ("The plan has only measures: do not ask the patch to follow it, and do not ask for logs or measures. "
              "Does the patch change the runtime's behavior toward the goal, with" if plan.get("so_medicoes")
              else "Does it do what the plan says, with")
    # the 4v plan reviewer's objection, so 7v does not approve a patch that leaves it open (e.g. fixes only the part
    # of the memory that 4v said does not explain the jetsam)
    plan_obj = read(os.path.join(run, "valida-plan.txt"))
    obj = ("\n\nThe plan reviewer (4v) raised this objection to the plan. The patch must answer it:\n%s\n\n"
           "Say if the diff responds to each objection, or if an objection remains open." % plan_obj
           ) if plan_obj.startswith("PROBLEMA") else ""
    # 7v after 7c: the revised patch must answer the previous patch objection
    patch_obj = read(os.environ.get("SNX_REVISAO_ANTERIOR", "")) if os.environ.get("SNX_REVISAO_ANTERIOR") else ""
    if patch_obj.startswith("PROBLEMA"):
        obj += ("\n\nThe patch reviewer (7v) raised this objection to the patch before. The revised patch must answer it:\n%s\n\n"
                "Say if the objection was attended: the three functions and the measured sizes. Only answer OK if the objection was attended."
                % patch_obj)
    # the .swipc files are the inputs, and a patch changes them. The build makes the output from them: the .swipc
    # files are not output
    obj += ("\n\nGenerated files: the build runs the swipc generator (tools/swipc) on each .swipc file. The generator "
            "writes the C dispatcher and the <Interface>_register macro of each interface. These generated files are not "
            "in the tree. Do not ask the patch to include them or to regenerate them. The .swipc files are the inputs of "
            "the generator. A patch can change a .swipc file, and that change belongs in the diff.")
    # the numbered steps of the plan, for the reviewer to check which ones the diff covers
    steps_list = plan.get("steps") or []
    steps_text = ""
    if steps_list:
        steps_text = "\n\nPlan steps (numbered):\n" + "\n".join("%d. %s" % (i + 1, s) for i, s in enumerate(steps_list))
    step_check = ("\n\nFor each numbered step above, say if the diff covers it (FEITO) or if it is absent (AUSENTE). "
                  "Refuse with PROBLEM: when a mandatory step that modifies code is AUSENTE. A step is mandatory when "
                  "it changes a file, a function or a value. Do not refuse for steps that only add measures or logs.%s"
                  % steps_text)
    question = ("Another model wrote this patch for ScarletNX, a C99 runtime for Switch games, from the plan below.\n\n"
                "Goal: %s\n\nFacts that measures proved:\n%s\n\nThe plan:\n%s\n\nThe patch:\n%s\n\nThe runtime code "
                "around the places:\n%s\n\nCheck the patch. %s a change that real "
                "hardware would also make? Does it break other callers? Answer OK, or PROBLEM: and one to three sentences "
                "that say what is wrong and what the patch must do instead.%s%s%s" % (goal, facts or "none", plan_text,
                                                                                      diff, code or "none", follow, obj,
                                                                                      step_check, UNPROVEN))


# online-usados.txt: the online models that wrote a plan or a patch in this round (gen_patch.py writes it to the run
# folder, also the claude/ model of level 3 and, since 2026-11-15, the local model of level 2). The reviewer skips them,
# so that the reviewer is not the author of the patch (oc.online_primeiro, skip)
try:
    USADOS = set(open(os.path.join(run, "online-usados.txt")).read().split())
except OSError:
    USADOS = set()


def fora(prompt):
    """The reviewer in place of the local one: the free online models that wrote nothing in this round, then Claude."""
    text, who = oc.online_primeiro("revisor", "", prompt, skip=USADOS)
    if not text:
        text, who = oc.claude_em_ordem(prompt, timeout=1800, models=[m for m in oc.CLAUDE if "claude/" + m not in USADOS])
    return (text.strip(), who) if text else (None, None)



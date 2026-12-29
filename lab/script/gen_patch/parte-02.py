def missing_values():
    out = []
    for v in inv.get("values_needed") or []:
        tokens = re.findall(r"\b[xw]\d{1,2}\b|\b[0-9a-f]{7,9}\b", str(v).lower())
        if tokens and not any(re.search(r"\b%s\b" % t, measured.lower()) for t in tokens):
            out.append(str(v))
    return out


def _read(name):
    path = os.path.join(run, name)
    return open(path, encoding="utf-8", errors="replace").read().strip() if os.path.exists(path) else ""
# the objective on the Mac: on 2026-10-29 a generator for an interpreted MME macro wrote a descriptor set check
goal, goal_line = _read("objetivo.txt"), _read("alvo-linha.txt") or _read("alvo.txt")
# a value copied from the warning into a condition hides one case (2026-10-30: "w != 0x0001fff0")
if goal == "aviso":
    SYSTEM += ("\n- Do not compare with a value that you copy from the warning line. Find what the value means (its "
               "fields, from the hardware or the SDK), and handle that meaning for each value.")
# "sm: ssl:s is not implemented": on 2026-10-29 qwen3.8 saw ssl.swipc and gave no diff, because it did not know where
# the runtime registers a name. The generated <Interface>_register macro calls svc_register(name, ctor) for each name
if goal == "aviso" and re.search(r"sm: \S+ is not implemented", goal_line):
    SYSTEM += ("\n- How sm finds a service: in a .swipc file, \"interface nn::x::IFoo is a, b:c {\" registers IFoo under "
               "each name of the list. The build generates nn_x_IFoo_register(ctor), which calls "
               "svc_register(\"a\", ctor) and svc_register(\"b:c\", ctor), and services.c calls it.")
# the result macros of src/nx/hle/result.h are statements that return, not values: on 2026-11-07 two generators of a
# Switch 2 round wrote "rc = R_SUCCEED();" in am.c, and the build failed both times ("expected expression")
SYSTEM += ("\n- R_SUCCEED(), R_THROW(rc), R_UNLESS(cond, rc) and R_TRY(expr) (src/nx/hle/result.h) are statements: "
           "each is a do { ... return ...; } while (0). They have no value. To log the result before the return, "
           "write the LOG line before R_SUCCEED(); or before R_THROW(rc);.")
# facts that earlier measures and tests proved (fatos.txt): a plan can still point at a place they rule out. On
# 2026-10-30 the re-plan of the Mac's Z-A pointed at the budget check that a test had ruled out
# SNX_DICAS (Fernando, 2026-11-01): notes from other emulators that solved the same problem, for a platform that the
# runtime does not know yet (the Switch 2). They are hints, not facts: the prompt says so, and they never go into fatos.txt
_dicas_path = os.environ.get("SNX_DICAS", "")
dicas = open(_dicas_path, encoding="utf-8", errors="replace").read()[:9000] if _dicas_path and os.path.exists(_dicas_path) else ""
facts = _read("fatos.txt")
# a measured line whose result a fact rules out ("LimitReached is not the cause") leaves the prompt: on 2026-10-30
# qwen3.8 looped over the LimitReached line and the fact until num_predict ran out
_ruled = set(re.findall(r"(\w+) is not the cause", facts))
measured = "\n".join(l for l in measured.split("\n") if not any("(%s)" % w in l for w in _ruled))
facts = "\n".join(l for l in facts.split("\n") if not any("(%s)" % w in l for w in _ruled))
if dicas:
    SYSTEM += ("\n- Notes from other emulators are given as PRIOR ART. They are hints, not facts. Follow one only "
               "when the game's code or this run's log agrees with it."
               "\n- When the patch follows the PRIOR ART, credit it, as the license of that code requires. Put a comment "
               "above the new code that names the project and its file, for example \"From Eden-NS2 "
               "(graphics_supervisor.cpp), GPL-3.0-or-later\". Add a line for that project to docs/CREDITS.md in the "
               "same diff. Do not state a guess of the prior art as a fact in a comment.")
if facts:
    SYSTEM += ("\n- Facts proved before are given. If the plan points at a cause that they rule out, do not follow "
               "the plan there. Say so, and give no diff for that place.")
# plan explora-60fps 1.4 (2026-11-13): the goal of fps is the drops (fps-quedas-resumo.txt of step 2f), not the mean
_fps_goal = ("fewer drops, without changing the behavior. A drop is one second under the floor of frames per second. %s "
             "There is no failure to fix. The patch is accepted if the median drops of 3 runs go down, and the mean frames "
             "per second fall by 2%% at most." % (_read("fps-quedas-resumo.txt") or "The drops of the base are unknown."))
_goal_text = {"aviso": "the warning \"%s\" must not show in the log. Change only the code that prints it or its condition" % goal_line,
              "fps": _fps_goal}.get(goal) or "the failure must go away"
if goal == "fps":
    user = ("PRIOR ART (hints, not facts):\n%s\n\n" % dicas if dicas else "") + \
           ("Facts proved before:\n%s\n\n" % (facts or "none")) + ("THE GOAL: %s\n\n" % _goal_text) + \
           ("Base run (no failure logged):\n%s\n\nAnalysis:\n%s\n\nPlan (a hypothesis, not a fact; its problems are listed), with the frame profile and the places:\n%s\n\n"
            "Patches already tried in this run, with the result in the test or in the game (a result of IGUAL means no gain, so do not try it again, and use what it rules out):\n%s\n\n"
            "Values measured in this run:\n%s\n\n%s"
            % (json.dumps(scan, ensure_ascii=False), json.dumps(analysis, ensure_ascii=False),
               json.dumps(plan, ensure_ascii=False) if plan else "none",
               tried or "none", measured or "none yet", "\n\n".join(parts)))
else:
    user = ("PRIOR ART (hints, not facts):\n%s\n\n" % dicas if dicas else "") + \
           ("Facts proved before:\n%s\n\n" % (facts or "none")) + ("THE GOAL: %s\n\n" % _goal_text) + \
           ("Run summary:\n%s\n\nAnalysis:\n%s\n\nPlan (a hypothesis, not a fact; its problems are listed):\n%s\n\n"
            "Investigation of the game's code (the conditions that reach the failure):\n%s\n\n"
            "Patches already tried in this run, with the result in the test or in the game (a result of IGUAL means the "
            "same failure: that change is not the cause, so do not try it again, and use what it rules out):\n%s\n\n"
            "Values measured in this run:\n%s\n\n"
            "Values that the investigation needs and that nobody could measure (write what you assume for each one, "
            "under \"Assumptions:\", before the diff):\n%s\n\n%s"
            % (json.dumps(scan, ensure_ascii=False), json.dumps(analysis, ensure_ascii=False),
               json.dumps(plan, ensure_ascii=False) if plan else "none", json.dumps(inv, ensure_ascii=False) if inv else "none",
               tried or "none", measured or "none yet", "\n".join("- " + v for v in (missing_values() if inv else [])) or "none",
               "\n\n".join(parts)))
# SNX_REVISAO: what a free opencode model found wrong in the last answer of this step (validate_step.py, after 3
# rounds in a row with no change, Fernando 2026-10-30)
# SNX_PASSO (feature.py, 2026-11-03): one step of a feature design, in place of the goal of the run
if os.environ.get("SNX_PASSO"):
    SYSTEM = ("You write one step of a feature for ScarletNX, a recompiler and runtime for Switch games, in C99.\nRules:\n"
              "- Write only the step that the user gives, in the file that it names. Keep the style of the file.\n"
              "- Reuse the helpers and macros that the files have. Add no option or code that the step does not ask for.\n"
              "- Do not add delays, retries or special cases for one game.\n"
              "- A new file starts with \"/* SPDX-License-Identifier: GPL-3.0-or-later\" and \"   Copyright 2026 the "
              "ScarletNX contributors */\".\n- The step must compile, and its check must pass.\n" + FORMAT)
    user = open(os.environ["SNX_PASSO"], encoding="utf-8", errors="replace").read().strip() + "\n\n" + "\n\n".join(parts)
if os.environ.get("SNX_REVISAO") and os.path.exists(os.environ["SNX_REVISAO"]):
    user += ("\n\nA reviewer read the last answer of this step and found this problem. Your answer must fix it:\n" +
             open(os.environ["SNX_REVISAO"], encoding="utf-8", errors="replace").read().strip())
# the refusal of the last 9b of this round (revisao.txt, auto.sh): the generators after it got the same plan. On
# 2026-11-04 the council refused a patch of 4+ 2- lines that did only step 1 of 4, and the next two wrote 11 and 7 lines
_recusa = _read("revisao.txt")
_recusa = ("\n\nThe reviewers refused the last patch of this round, which had the same plan. The reason names the steps "
           "of the plan that the patch did not do. Your patch must do them:\n" + _recusa[len("RECUSA:"):].strip()
           ) if _recusa.startswith("RECUSA") else ""
# the new crash that a patch of this round gave in the game (etapa 9: auto.sh writes the verdict and the diff to
# tentativas.txt, after the .herdado bytes of the older rounds). On 2026-11-04 gpt-oss and then qwen3.6 wrote the
# same patch, and each one crashed in MVKDescriptorPool::reset
try:
    _herdado = int(_read(".herdado") or 0)
except ValueError:
    _herdado = 0
_tf = os.path.join(run, "tentativas.txt")
_rodada = open(_tf, "rb").read()[_herdado:].decode("utf-8", "replace") if os.path.exists(_tf) else ""
_crash = [b.strip() for b in re.split(r"(?m)^(?=## )", _rodada) if re.match(r"## [^\n]*: MUDOU: antes .*, com o patch crash", b)]
if _crash:
    _recusa += ("\n\nEarlier patches of this round gave a new crash in the game. Each one shows the verdict line with "
                "the crash, then the diff that the game ran. Before your blocks, under \"Why not the same crash:\", "
                "explain why your patch does not cause this crash:\n" + "\n\n".join(_crash[-3:]))
# the names that do not exist, found by the 8n of an earlier generator of this round (auto.sh gives its nomes.txt
# of build_names.py as SNX_REVISAO), kept in nomes-inexistentes.txt: auto.sh writes nomes.txt again after each build.
# On 2026-11-05 the 6 patches of a round called the same made-up nn_nvdrv_detail_INvDrvServices_new
_inex = [l for l in _read("nomes-inexistentes.txt").split("\n") if l.strip()]
_rev = os.environ.get("SNX_REVISAO", "")
if os.path.basename(_rev) == "nomes.txt" and os.path.exists(_rev):
    _new = [l for l in open(_rev, encoding="utf-8", errors="replace").read().split("\n")
            if re.match(r"- \S+ does not exist in the tree\.", l) and l not in _inex]
    if _new:
        with open(os.path.join(run, "nomes-inexistentes.txt"), "a", encoding="utf-8") as _f:
            _f.write("".join(l + "\n" for l in _new))
        _inex += _new
if _inex:
    _recusa += ("\n\nThese names do not exist in the runtime: %s. Earlier patches of this round used them, and the "
                "build failed. Do not use them. For each one, the names in the tree that look like it:\n%s"
                % (", ".join(dict.fromkeys(l.split()[1] for l in _inex)), "\n".join(_inex)))
# the objection of the plan reviewer 4v (2026-11-10: qwen3.8 wrote the format-0 fallback that the 4v had refused, and
# the 7c cost a round). plano-4c-objecoes.md lists each objection and how the revised plan answers it (plan.py). A
# valida-plan.txt that is not OK is an objection that no later review cleared (validate_step.py writes it again at the 4v2)
_obj4v = _read("plano-4c-objecoes.md")
_veredito = _read("valida-plan.txt")
if _obj4v:
    _recusa += ("\n\nThe plan reviewer (4v) objected to this plan. Do not repeat a step that it objected to. Your patch "
                "must answer each objection:\n" + _obj4v)
if _veredito and not _veredito.startswith("OK"):
    _recusa += "\n\nThe last verdict of the plan reviewer (4v) was not OK. Your patch must answer it:\n" + _veredito[:1200]
user += _recusa
# the size of the prompt and the code that it sends, for the line of this generator in relatorio.md (auto.sh reads
# prompt-gerador.txt). On 2026-11-06 three large models came back with no patch in 13 to 37 s, and nobody knew if
# they got the code of the 2 places of the plan. There is no tokenizer here: 4 characters count as one token
_fora = ["%s:%s-%s" % (x.get("file"), x["first"], x.get("last")) for x in (plan.get("places") or [])
         if isinstance(x, dict) and isinstance(x.get("first"), int)
         and not any(g[0] == x.get("file") and g[1] <= x["first"] and
                     (x["last"] if isinstance(x.get("last"), int) else x["first"]) <= g[2] for g in given)]
_info = "prompt de ~%d tokens (caracteres/4), codigo: %s" % (
    (len(SYSTEM) + len(user)) // 4, ", ".join("%s:%d-%d" % g for g in given) or "nenhum")
if _fora:
    _info += ". AVISO: lugar(es) do plano fora do prompt: %s" % ", ".join(_fora)
    print("gen_patch: AVISO: lugar(es) do plano fora do prompt: %s" % ", ".join(_fora), flush=True)
open(os.path.join(run, "prompt-gerador.txt"), "w", encoding="utf-8").write(_info + "\n")

if os.environ.get("SNX_GEN_RESPOSTA"):   # the self-test: an answer from a file, no model
    text = open(os.environ["SNX_GEN_RESPOSTA"], encoding="utf-8").read()
elif model.startswith(("opencode/", "opencode-go/", "openrouter/", "apinex/", "moonmath-zro/", "kilo-free/", "ovh-free/", "google/", "claude/")):
    # Fernando, 2026-10-30: the round after a failed round of the local models asks a free opencode model for the
    # patch. What leaves the machine, as in review_patch.py: the goal, the facts, the plan, the patches tried, the
    # measured values and the runtime source (a public repository). Only SNX_FILTRA_JOGO=1 removes the game log lines
    # and the disassembly (oc_user below). A game file never goes (Fernando, 2026-11-05)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import oc

    def _no_log(t):
        return "\n".join(l for l in str(t).split("\n") if not re.match(r"\s*\[\s*\d+\.\d+\]", l))
    _plan = {k: plan.get(k) for k in ("hypothesis", "evidence", "places", "steps", "verify")} if plan else {}
    _oc_goal = {"aviso": "the warning \"%s\" must not show in the log" % goal_line,
                "fps": _fps_goal}.get(goal) or "the failure must go away"
    if goal == "fps":
        oc_user = ("Facts proved before:\n%s\n\nTHE GOAL: %s\n\nPlan (a hypothesis, not a fact), with the frame profile and the places:\n%s\n\n"
                   "Patches already tried, with the result (IGUAL means no gain, so do not try it again):\n%s\n\n"
                   "Values measured in this run:\n%s\n\n%s"
                   % (_no_log(facts) or "none", _oc_goal,
                      _no_log(json.dumps(_plan, ensure_ascii=False)) if _plan else "none", tried or "none",
                      _no_log(measured) or "none", "\n\n".join(parts)))
    else:
        oc_user = ("Facts proved before:\n%s\n\nTHE GOAL: %s\n\nPlan (a hypothesis, not a fact):\n%s\n\n"
                   "Patches already tried, with the result (IGUAL means the same failure, so do not try it again):\n%s\n\n"
                   "Values measured in this run:\n%s\n\n%s"
                   % (_no_log(facts) or "none", _oc_goal,
                      _no_log(json.dumps(_plan, ensure_ascii=False)) if _plan else "none", tried or "none",
                      _no_log(measured) or "none", "\n\n".join(parts)))
    if os.environ.get("SNX_REVISAO") and os.path.exists(os.environ["SNX_REVISAO"]):
        oc_user += "\n\nA reviewer found this problem in the last answer. Fix it:\n" + open(os.environ["SNX_REVISAO"]).read()
    oc_user += _recusa
    # the named model first, then the other free models: a free limit must not end the attempt
    if os.environ.get("SNX_FILTRA_JOGO") != "1" or os.environ.get("SNX_PASSO"):
        oc_user = user
    if model.startswith("claude/"):
        # level 3: the named Claude model first, then the other one
        _c = model[len("claude/"):]
        text, _who = oc.ask_claude(SYSTEM + "\n\n" + oc_user, [_c] + [m for m in oc.CLAUDE if m != _c])
        _who = _who and "claude/" + _who
    else:
        text, _who = oc.ask(SYSTEM + "\n\n" + oc_user, [model] + [m for m in oc.FREE if m != model], timeout=oc.orcamento_gerador())
    if not text:
        open(os.path.join(run, "patch-reply.md"), "w").write("no answer from %s\n" % model)
        sys.exit("gen_patch.py: no answer from %s" % model)
    # the model that answered goes into online-usados.txt, as for a local generator below: the reviewer of the round
    # (validate_step.py, USADOS) is never the author of the patch (2026-11-15: the reviewer levels are the generator levels)
    if _who:
        with open(os.path.join(run, "online-usados.txt"), "a", encoding="utf-8") as _f:
            _f.write(_who + "\n")
else:
    body = {"model": model, "stream": False, "think": "low" if model.startswith("gpt-oss") else False,
            "options": {"temperature": float(os.environ.get("SNX_TEMPERATURA", "0.2")), "num_ctx": 32768, "num_predict": 4096},
            "messages": [{"role": "system", "content": SYSTEM}, {"role": "user", "content": user}]}
    _mm = (sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))) or __import__("memoria_mac"))
    _motivo = None
    import oc
    # the free online models before a large local model (oc.online_primeiro, Fernando 2026-11-05). _call_again then
    # asks the model that answered
    # online-usados.txt: the online models that answered in this round, one for each line. A new generator skips them,
    # and a reviewer's retry (SNX_REVISAO) goes back to the last one (oc.online_primeiro, skip and primeiro)
    _usados_f = os.path.join(run, "online-usados.txt")
    try:
        _usados = open(_usados_f).read().split()
    except OSError:
        _usados = []
    # the local generators are in the file too (below), so the retry goes back to the last online or claude/ one, as before
    _usados_on = [u for u in _usados if u in oc.FREE or u.startswith("claude/")]
    if os.environ.get("SNX_REVISAO") and os.path.exists(os.environ["SNX_REVISAO"]):
        text, _who = oc.online_primeiro(model, SYSTEM, user, primeiro=_usados_on[-1] if _usados_on else None)
    else:
        text, _who = oc.online_primeiro(model, SYSTEM, user, skip=set(_usados))
    if text:
        with open(_usados_f, "a", encoding="utf-8") as _f:
            _f.write(_who + "\n")
        print("gen_patch: respondeu %s (online gratis), e o local %s nao rodou" % (_who, model), flush=True)
        model, _c = _who, ""
        oc_user = oc.sem_jogo(user) if os.environ.get("SNX_FILTRA_JOGO") == "1" else user
    else:
        try:
            # through oc.py, with a line in oc-chamadas.tsv, under the lock of the large local model and after its memory wait
            _out = oc.pede_local_com_memoria(body, oc.orcamento_opus())
            text, _done = _out["message"]["content"], _out.get("done_reason")
            if not text.strip():
                _motivo = "o modelo local deu uma resposta vazia"
            else:
                # the local generator goes into online-usados.txt too (2026-11-15): the local reviewer of level 2
                # (validate_step.py, local_model) skips it, so that no local model reviews its own patch
                with open(_usados_f, "a", encoding="utf-8") as _f:
                    _f.write(model + "\n")
        except (OSError, ValueError, KeyError, RuntimeError) as e:
            _motivo = "o modelo local falhou (%s)" % str(e)[:100]
    if _motivo:
        # M108, and the local model that fails (Fernando, 2026-11-04): the free opencode models, then Sonnet and Opus
        # (oc.ask_fora). _call_again then asks the same model
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import oc
        text, model = oc.ask_fora(SYSTEM + "\n\n" + user)
        if not text:
            open(os.path.join(run, "patch-reply.md"), "w").write("no answer from opencode or Opus\n")
            sys.exit("gen_patch.py: no answer from opencode or Opus")
        print("gen_patch: %s, respondeu %s" % (_motivo, model), flush=True)
        with open(_usados_f, "a", encoding="utf-8") as _f:   # the author of the patch, as above: never its reviewer
            _f.write(model + "\n")
        _c = model[len("claude/"):] if model.startswith("claude/") else ""
        oc_user = oc.sem_jogo(user) if os.environ.get("SNX_FILTRA_JOGO") == "1" and not model.startswith("claude/") else user


# Fernando, 2026-10-30: an answer with no diff that names a function or a macro outside the lines it got ("layout_for is
# outside lines 632 to 704") gets that code, and the same model answers one more time. On 2026-10-30 Opus found the
# mechanism of the Z-A failure on the iPhone, and gave no diff only because layout_for was not in its input

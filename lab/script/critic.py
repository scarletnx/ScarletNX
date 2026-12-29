#!/usr/bin/env python3
# critic.py: the critic of the planner. A model reads one plan and the log lines that the planner saw, and says
# which step, hypothesis or verification contradicts a log line. On 2026-10-29, 7 plans of 10 asked for more address
# space than the log said was free, and the check (which only looks for the citations) passed them all.
#
# As a module: critique(model, plan, lines) -> list of {"item", "line", "why"}.
# As a program: critic.py MODEL PLAN.json... (the plans of bench_plan.py, which keep "lines"), to test a critic.
import json, os, re, sys, time, urllib.error, urllib.request

SYSTEM = """You check one plan for a fix against the log of the run. You do not judge if the plan is good.
The log is from the run BEFORE the fix. The fix is meant to change the failure: the FATAL, svcBreak or crash lines,
and the values that the runtime chose. A plan that expects those lines to change or go away is normal.
You look only for contradictions with facts that no change in the runtime can change: the host's limits (free
address space, RAM, OS version, hardware, entitlements) as a log line states them.
A contradiction is a hypothesis, step or verification that needs more than such a fact allows, or that says the
opposite of such a fact.
Rules:
- Each contradiction names the item (hypothesis, step 1, step 2, ..., verify), the id of the log line (L1, S1, ...)
  and one sentence why.
- Compare numbers with their units. For example 52224 MiB is about 51 GiB.
- Address space (virtual, often GiB) is not RAM (physical memory, GB). A 48 GiB address space on a host with 6 GB
  of RAM is normal, so RAM never contradicts an address space size.
- A change inside what the runtime already reserved (for example a larger heap region inside a 48 GiB space) does
  not need more than the host gives.
- A step that only reads, logs or investigates is not a contradiction.
- If there is no contradiction, give an empty list. Do not invent one."""
SCHEMA = {"type": "object", "properties": {"contradictions": {"type": "array", "maxItems": 8, "items": {
    "type": "object", "properties": {"item": {"type": "string"}, "line": {"type": "string"}, "why": {"type": "string"}},
    "required": ["item", "line", "why"]}}}, "required": ["contradictions"]}
EXAMPLE = '{"contradictions": [{"item": "step 2", "line": "L3", "why": "text"}]}'


class Skip(Exception):
    """A critic with no room for its model, after another critic of the same plan already went to Opus."""


def choose(model, box):
    """The model that reads: the local one when it fits, else Opus (M108 and M112, 2026-11-04: the critics waited 25 min
    for the memory of a 35B model). box is None in the program mode (it tests the model that it names, so it waits as
    before), else a dict of one plan or one patch: the second critic with no room is skipped, because two Opus answers
    to the same question add nothing. The local model is checked here, one time, and not again in a retry."""
    mm = (sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))) or __import__("memoria_mac"))
    if box is None:
        mm.espera(model)
        return model
    if mm.espera(model, mm.MAX_JANELAS):
        return model
    if box.get("fora"):
        mm.log("critico: sem memoria para %s, e um modelo de fora ja leu: este critico fica de fora" % model)
        raise Skip(model)
    box["fora"] = True
    mm.log("critico: sem memoria para %s, le um modelo online do opencode, ou o Opus" % model)
    mm.na_tela("Critico: sem memoria para %s, le um modelo online do opencode, ou o Opus" % model)
    return "fora"


def ask_opus(system, user, example):
    """The critic in place of the local model: the free opencode models, then Sonnet and Opus (oc.ask_fora)."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import oc
    from jsonfix import loads
    text, who = oc.ask_fora(system + "\nAnswer with one JSON object and nothing else, in this shape:\n" + example +
                            "\n\n" + user)
    if not text:
        raise RuntimeError("no answer from opencode or Opus")
    print("# critico: respondeu %s" % who, file=sys.stderr)
    return loads(text)


def local_falhou(model, e, system, user, example):
    print("# critico: %s falhou (%s), le um modelo online do opencode, ou o Opus" % (model, str(e)[:120]), file=sys.stderr)
    return ask_opus(system, user, example)


# the online models that answered for a critic in this process. The next critic skips them, so that two critics are two
# models (Fernando, 2026-11-05: qwen3.6 and Gemma4 both got the answer of OVH Qwen3.5-397B)
_USADOS = set()


def usados_da_rodada():
    """online-usados.txt of the run folder, when gen_patch.py MODEL RUN_DIR imports this module: the online models that
    wrote a patch in this round. The critics skip them too. In the program mode, sys.argv[2] is a plan, so none."""
    if len(sys.argv) > 2 and os.path.isdir(sys.argv[2]):
        try:
            return set(open(os.path.join(sys.argv[2], "online-usados.txt")).read().split())
        except OSError:
            pass
    return set()


def online(model, system, user, example):
    """The free online models before a large local critic (oc.online_primeiro, Fernando 2026-11-05). None: the local
    critic answers."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import oc
    from jsonfix import loads
    text, who = oc.online_primeiro(model, system + "\nAnswer with one JSON object and nothing else, in this shape:\n" + example, user,
                                   check=loads, skip=_USADOS | usados_da_rodada())
    if text:
        _USADOS.add(who)
    return loads(text) if text else None


def ask(model, user, schema):
    if model == "fora":
        return ask_opus(SYSTEM, user, EXAMPLE)
    body = {"model": model, "stream": False, "think": "low" if model.startswith("gpt-oss") else False,
            "options": {"temperature": 0, "num_ctx": 16384, "num_predict": 2048},
            # unload at once: the next critic is a large model too, and the two of them (24 + 18 GB) do not fit together
            # in the 36 GB of this Mac (Fernando, 2026-11-03)
            "keep_alive": 0,
            "messages": [{"role": "system", "content": SYSTEM}, {"role": "user", "content": user}]}
    if schema:
        body["format"] = SCHEMA
    else:  # the MLX runner here has no xgrammar and answers 501 to a schema
        body["messages"][0]["content"] += "\nAnswer with one JSON object and nothing else, in this shape:\n" + EXAMPLE
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import oc
    try:   # under the lock of the large local model and after its memory wait (oc.pede_local_com_memoria)
        text = oc.pede_local_com_memoria(body, 600)["message"]["content"]
        if not text.strip():
            raise ValueError("empty answer")
    except urllib.error.HTTPError as e:
        if e.code == 501:   # no schema on this runner: critique() asks again without it
            raise
        return local_falhou(model, e, SYSTEM, user, EXAMPLE)
    except (OSError, ValueError, RuntimeError) as e:   # the local model failed: opencode, then Opus (Fernando, 2026-11-04)
        return local_falhou(model, e, SYSTEM, user, EXAMPLE)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from jsonfix import loads
    return loads(text)


def critique(model, plan, lines, box=None):
    items = ["hypothesis: " + plan.get("hypothesis", "")]
    items += ["step %d: %s" % (k + 1, s) for k, s in enumerate(plan.get("steps", []))]
    items.append("verify: " + plan.get("verify", ""))
    user = "Log lines:\n%s\n\nThe plan:\n%s" % ("\n".join("%s: %s" % kv for kv in lines.items()), "\n".join(items))
    # the online models before the memory gate of choose(), not after it (Fernando, 2026-11-05)
    out = online(model, SYSTEM, user, EXAMPLE)
    if out is None:
        model = choose(model, box)
        try:
            try:
                out = ask(model, user, True)
            except urllib.error.HTTPError as e:
                if e.code != 501:
                    raise
                out = ask(model, user, False)
        except Exception:  # a broken JSON: one more time
            out = ask(model, user, False)
    found = []
    for c in out.get("contradictions", []):
        if isinstance(c, dict) and str(c.get("line", "")).strip() in lines:  # a line id that exists, or nothing
            found.append({"item": str(c.get("item", "")), "line": str(c["line"]).strip(), "why": str(c.get("why", ""))})
    return found


def item_key(item):
    """"Step 2: ..." and "step 2" are the same item."""
    m = re.match(r"\s*(hypothesis|verify|step\s*\d+)", item, re.I)
    return re.sub(r"\s+", " ", m.group(1).lower()) if m else item.strip().lower()


def critique_all(models, plan, lines, fallback=True):
    """Each model criticizes the plan. The plan is flagged only if every model finds a contradiction, and then the
    contradictions of all of them are kept, each with the models that named its item.
    Why: on 2026-10-29 one critic read a thread wait ("waiting on am:gpu error") as a GPU error and made up a
    contradiction. A rule that kept only the items that both critics named lost 2 true contradictions of 6, because
    the critics often name different steps of the same wrong plan. Returns (kept, every model's own list)."""
    box = {} if fallback else None
    each = {}
    for m in models:
        try:
            each[m] = critique(m, plan, lines, box)
        except Skip:   # no vote: the plan is judged by the critics that read it
            pass
    if not each or not all(each.values()):
        return [], each
    kept, seen = [], {}
    for m, found in each.items():
        for c in found:
            k = item_key(c["item"])
            if k in seen:
                seen[k]["by"].append(m.split("/")[-1].split(":")[0].split("-")[0])
                continue
            seen[k] = dict(c, by=[m.split("/")[-1].split(":")[0].split("-")[0]])
            kept.append(seen[k])
    return kept, each


if __name__ == "__main__":
    models = sys.argv[1].split(",")  # one model, or several joined by commas (only what they all name is kept)
    for path in sys.argv[2:]:
        plan = json.load(open(path))
        t = time.time()
        try:
            found = critique_all(models, plan, plan["lines"], fallback=False)[0]
            print(json.dumps({"plan": path.rsplit("/", 1)[-1], "s": round(time.time() - t), "found": found},
                             ensure_ascii=False), flush=True)
        except Exception as e:
            print(json.dumps({"plan": path.rsplit("/", 1)[-1], "error": str(e)[:150]}), flush=True)


PATCH_SYSTEM = """You check one patch for ScarletNX against the log of the run and the code it changes. You do not fix it.
The author of the patch wrote "Values in this run": the values from the log that choose the code path, and the branch
that they take. Answer two questions:
1. Does each value agree with the log lines? Compare numbers with their units. RAM (GB) is not address space (GiB).
2. With those values, does the changed code run? Follow the conditions of the code (if, else if, ?:) with the
   values. A patch that changes only a branch that these values do not take changes nothing in this run.
Give one sentence of reason for each answer."""
PATCH_SCHEMA = {"type": "object", "properties": {
    "values_agree_with_log": {"type": "boolean"}, "values_reason": {"type": "string"},
    "changed_code_runs": {"type": "boolean"}, "runs_reason": {"type": "string"}},
    "required": ["values_agree_with_log", "values_reason", "changed_code_runs", "runs_reason"]}
PATCH_EXAMPLE = ('{"values_agree_with_log": true, "values_reason": "text", "changed_code_runs": false, '
                 '"runs_reason": "text"}')


def ask_patch(model, user, schema):
    if model == "fora":
        return ask_opus(PATCH_SYSTEM, user, PATCH_EXAMPLE)
    body = {"model": model, "stream": False, "think": "low" if model.startswith("gpt-oss") else False,
            "options": {"temperature": 0, "num_ctx": 16384, "num_predict": 1024},
            # unload at once: the next critic is a large model too, and the two of them (24 + 18 GB) do not fit together
            # in the 36 GB of this Mac (Fernando, 2026-11-03)
            "keep_alive": 0,
            "messages": [{"role": "system", "content": PATCH_SYSTEM}, {"role": "user", "content": user}]}
    if schema:
        body["format"] = PATCH_SCHEMA
    else:
        body["messages"][0]["content"] += "\nAnswer with one JSON object and nothing else, in this shape:\n" + PATCH_EXAMPLE
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import oc
    try:   # under the lock of the large local model and after its memory wait (oc.pede_local_com_memoria)
        text = oc.pede_local_com_memoria(body, 600)["message"]["content"]
        if not text.strip():
            raise ValueError("empty answer")
    except urllib.error.HTTPError as e:
        if e.code == 501:   # no schema on this runner: critique() asks again without it
            raise
        return local_falhou(model, e, PATCH_SYSTEM, user, PATCH_EXAMPLE)
    except (OSError, ValueError, RuntimeError) as e:   # the local model failed: opencode, then Opus (Fernando, 2026-11-04)
        return local_falhou(model, e, PATCH_SYSTEM, user, PATCH_EXAMPLE)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from jsonfix import loads
    return loads(text)


def critique_patch(models, values, diff, code, lines):
    """Each critic answers the two questions. Returns {model: answer}. The caller flags a question when every critic
    that answered says no."""
    user = ("Log lines:\n%s\n\nValues in this run (by the patch's author):\n%s\n\nThe code before the patch:\n%s\n\n"
            "The patch:\n%s" % ("\n".join("%s: %s" % kv for kv in lines.items()), values or "(none given)", code, diff))
    out, box = {}, {}
    for m in models:
        # the online models before the memory gate of choose(), not after it (Fernando, 2026-11-05)
        if (r := online(m, PATCH_SYSTEM, user, PATCH_EXAMPLE)) is not None:
            out[m] = r
            continue
        try:
            mc = choose(m, box)
        except Skip:
            continue
        try:
            try:
                out[m] = ask_patch(mc, user, True)
            except urllib.error.HTTPError as e:
                if e.code != 501:
                    raise
                out[m] = ask_patch(mc, user, False)
        except Exception as e:  # a broken JSON or a failed request: this critic does not vote
            out[m] = {"error": str(e)[:120]}
    return out

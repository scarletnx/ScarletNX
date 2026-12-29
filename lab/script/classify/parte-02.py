

# GUEST_CRASH with no model (M1346, 2026-12-09): crash inside the game's recompiled code (place.kind == "game"),
# checked after GPU_OOM and NULL_CALLBACK_CALL
def rule_guest_crash(scan, scan_path):
    if scan.get("outcome") != "crash":
        return None
    f = scan.get("failure") or {}
    place = (f.get("place") or {}).get("kind")
    details = " ".join(f.get("details") or [])
    if place != "game" and "inside the recompiled code of game function" not in details:
        return None
    return {"category": "GUEST_CRASH", "evidence": [f.get("fatal") or "", scan.get("signature") or ""],
            "rule": "crash inside the game's recompiled code (place.kind == game), with no model"}


# NO_FAILURE with no model (2026-11-15, the automatic-session plan, part B): hermes3:8b gave the 5 answers that no
# rule gave in 104 analyses, and all 5 were NO_FAILURE for a summary with no failure line
def rule_no_failure(scan, scan_path):
    if scan.get("outcome") != "no failure logged":
        return None
    return {"category": "NO_FAILURE", "evidence": [scan.get("signature") or "no failure logged"],
            "rule": "the summary has no failure line, with no model"}


# the answer when no rule matches and no model runs (the model "regras", the default of the analyst since 2026-11-15).
# Not in CATS: a model never picks it. melhorias.py writes an entry for a new rule from it
def unclassified(scan):
    return {"category": "UNCLASSIFIED", "evidence": [scan.get("signature") or scan.get("outcome") or ""],
            "rule": "no rule of classify.py matched, and no model ran"}


def ask(model, scan, temperature=0, system=SYSTEM, schema=SCHEMA, user=None, num_predict=1024, timeout=600):
    """The answer of a model (Ollama, or a prefix of oc.chat) and its seconds. The analyst sends a summary. Another step
    (melhorias.py) gives its own system, schema and user text."""
    if user is None:
        user = json.dumps(compact(scan), ensure_ascii=False)
    body = {"model": model, "stream": False, "format": schema, "think": False,
            "options": {"temperature": temperature, "num_ctx": 8192, "num_predict": num_predict},
            "messages": [{"role": "system", "content": system},
                         {"role": "user", "content": user}]}
    t = time.time()
    if model.startswith(("claude/", "opencode/", "opencode-go/", "openrouter/", "apinex/", "moonmath-zro/", "kilo-free/", "ovh-free/", "google/")):
        # Claude Code (Fernando, 2026-10-30): no schema, so the keys of the schema go in the prompt
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import oc
        text = oc.chat(model, system + "\nAnswer with one JSON object and nothing else, with these keys: " +
                       ", ".join(schema.get("properties", {})), user, timeout=timeout)
        m = re.search(r"\{.*\}", text, re.S)
        return (m.group(0) if m else text), time.time() - t
    mm = (sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))) or __import__("memoria_mac"))

    def fora(motivo):
        # no room in 2 windows (M108), or the local model failed: the free opencode models, then Opus (oc.ask_fora)
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import oc
        print("# %s: %s, responde um modelo online do opencode, ou o Opus" % (model, motivo), file=sys.stderr)
        text, _ = oc.ask_fora(system + "\nAnswer with one JSON object and nothing else, with these keys: " +
                              ", ".join(schema.get("properties", {})) + "\n\n" + user)
        if not text:
            raise RuntimeError("no answer from opencode or Opus in place of %s" % model)
        m = re.search(r"\{.*\}", text, re.S)
        return (m.group(0) if m else text), time.time() - t
    # the free online models before a large local model (oc.online_primeiro, Fernando 2026-11-05)
    online, _ = __import__("oc").online_primeiro(
        model, system + "\nAnswer with one JSON object and nothing else, with these keys: " +
        ", ".join(schema.get("properties", {})), user, check=lambda s: json.loads(re.search(r"\{.*\}", s, re.S).group(0)))
    if online:
        return re.search(r"\{.*\}", online, re.S).group(0), time.time() - t
    try:   # under the lock of the large local model and after its memory wait (oc.pede_local_com_memoria)
        out = __import__("oc").pede_local_com_memoria(body, timeout)
        if not str(out["message"]["content"]).strip():
            raise ValueError("empty answer")
    except RuntimeError as e:   # no memory in 2 windows
        return fora(str(e))
    except (OSError, ValueError, KeyError) as e:
        return fora("falhou (%s)" % str(e)[:100])
    return out["message"]["content"], time.time() - t


def _self_test():
    h = {"outcome": "hang", "signature": "hang: x", "failure": {"fatal": "hang: no new frame"}, "hang": {"thread": "80 'M'"}}
    assert rule_hang(h, "")["category"] == "GUEST_HANG" and "GUEST_HANG" in CATS
    assert rule_hang(dict(h, hang=None), "") is None   # travamento.py alone: the models decide
    assert rule_hang(dict(h, outcome="no failure logged"), "") is None
    l = {"outcome": "loading stuck", "signature": "loading stuck: x", "failure": {"fatal": "loading stuck: y"},
         "loading": {"poll": "nn::hid::IHidServer cmd 214", "last_read_s": 147.3}}
    assert rule_loading(l, "")["category"] == "LOADING_STUCK" and "LOADING_STUCK" in CATS
    assert rule_loading(dict(l, loading=None), "") is None and rule_loading(h, "") is None
    im = {"outcome": "image wrong", "signature": "image wrong: almost all white", "failure": {"fatal": "x"}, "image": {"kind": "white"}}
    assert rule_image(im, "")["category"] == "IMAGE_WRONG" and rule_image(l, "") is None and "IMAGE_WRONG" in CATS
    assert rule_image({"outcome": "image differs", "failure": {"fatal": "x"}}, "")["category"] == "IMAGE_WRONG"
    assert rule_no_failure({"outcome": "no failure logged", "signature": "s"}, "")["category"] == "NO_FAILURE"
    assert rule_no_failure(h, "") is None and "UNCLASSIFIED" not in CATS
    print("self-test OK")

def _classifica_um(model, path):
    try:
        scan = json.load(open(path))
        if (answer := rule_killed(scan, path) or rule_hang(scan, path) or rule_loading(scan, path) or rule_image(scan, path) or rule_gpu_oom(scan, path) or rule_null_callback(scan, path) or rule_guest_crash(scan, path) or rule_no_failure(scan, path)):
            print(json.dumps({"model": model, "log": path.rsplit("/", 1)[-1], "s": 0.0, "answer": answer},
                             ensure_ascii=False))
            return
        # the rules only, never a model: the model "regras" (the analyst) or SNX_SO_REGRAS (testa-pipeline.sh)
        if model == "regras" or os.environ.get("SNX_SO_REGRAS"):
            print(json.dumps({"model": model, "log": path.rsplit("/", 1)[-1], "s": 0.0, "answer": unclassified(scan)},
                             ensure_ascii=False))
            return
        try:
            text, s = ask(model, scan)
            answer = json.loads(text)
            # If the model answered GPU_OOM but there is no OOM line in the scan or log,
            # keep the original GPU_OOM classification as a hint (category_model)
            # and reclassify the failure as GUEST_CRASH with a specific rule.
            if answer.get('category') == 'GPU_OOM' and rule_gpu_oom(scan, path) is None:
                answer['category_model'] = 'GPU_OOM'
                answer['category'] = 'GUEST_CRASH'
                answer['rule'] = 'GPU_OOM sem linha de falha de alocacao'
        except Exception:  # a small model sometimes breaks the JSON (or Ollama answers 500): ask one more time
            try:
                text, s = ask(model, scan, 0.4)
                answer = json.loads(text)
            except Exception:  # the analyst did not answer again: another small model, before the round stops
                if not RESERVE or RESERVE == model:
                    raise
                text, s = ask(RESERVE, scan)
                answer = json.loads(text)
                answer["fallback_model"] = RESERVE
        # evidence must be text of the input: a model mixed a frame with a category's definition (2026-10-29),
        # and the planner then cited it. The rest is kept apart, in "evidence_dropped"
        # the raw strings: json.dumps escapes quotes and backslashes. The JSON text too: the model reads it, and
        # can copy a string with its escapes
        known = '\n'.join(strings(compact(scan))) + '\n' + json.dumps(compact(scan), ensure_ascii=False)
        ev = [e for e in answer.get("evidence", []) if e.strip().strip('"') in known]
        dropped = [e for e in answer.get("evidence", []) if e not in ev]
        answer["evidence"] = ev
        if dropped:
            answer["evidence_dropped"] = dropped
        print(json.dumps({"model": model, "log": path.rsplit("/", 1)[-1], "s": round(s, 1),
                          "answer": answer}, ensure_ascii=False))
    except Exception as e:
        print(json.dumps({"model": model, "log": path.rsplit("/", 1)[-1], "error": str(e)[:200]}))

def main():
    if sys.argv[1:] == ["--self-test"]:
        _self_test()
        return
    if sys.argv[1] == "--morte":
        mark_killed(sys.argv[2], sys.argv[3], sys.argv[4] if len(sys.argv) > 4 and sys.argv[4] else None)
        return
    model = sys.argv[1]
    for path in sys.argv[2:]:
        _classifica_um(model, path)


if __name__ == "__main__":
    main()

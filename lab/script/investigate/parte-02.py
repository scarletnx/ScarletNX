

def ask(schema, temperature=0):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # python3 -I (etapas/investigar.sh): no script folder
    schema = schema and not __import__("oc").remoto(model)   # Claude Code takes no schema
    body = {"model": model, "stream": False, "think": "low" if model.startswith("gpt-oss") else False,
            "options": {"temperature": temperature, "num_ctx": 32768, "num_predict": 4096},
            "messages": [{"role": "system", "content": SYSTEM}, {"role": "user", "content": user}]}
    if schema:
        body["format"] = SCHEMA
    else:  # the MLX runner here has no xgrammar and answers 501 to a schema
        body["messages"][0]["content"] += "\nAnswer with one JSON object and nothing else, in this shape:\n" + EXAMPLE
    if __import__("oc").remoto(model):
        # Claude Code (oc.chat, Fernando 2026-10-30): no JSON schema, so the shape goes in the prompt
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import oc
        text = oc.chat(model, body["messages"][0]["content"], user)
    else:
        # the free online models before a large local model (oc.online_primeiro, Fernando 2026-11-05)
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        from jsonfix import loads as _loads
        text, _ = __import__("oc").online_primeiro(model, SYSTEM + "\nAnswer with one JSON object and nothing else, in this shape:\n" + EXAMPLE, user, check=_loads)
    if not text:
        # the large local model (it waits for memory), then Claude Code (Fernando, 2026-11-05)
        text = __import__("oc").local_ou_claude(body)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from jsonfix import loads
    return loads(text)


def ask_any():
    """With the schema, then without it (HTTP 501), then once more with some randomness, then with Gemma4."""
    global model
    try:
        return ask(True)
    except urllib.error.HTTPError as e:
        if e.code != 501:
            raise
    except ValueError:
        pass
    for temperature in (0, 0.4):
        try:
            return ask(False, temperature)
        except ValueError:
            continue
    model = "hf.co/HauhauCS/Gemma4-26B-A4B-QAT-Uncensored-HauhauCS-Balanced-MTP:Q4_K_M"
    print("the investigator's model gave no valid JSON: asking %s" % model, flush=True)
    return ask(True)


out = ask_any()
# a return value that the 6d measured is not still unknown
out["values_needed"] = [v for v in out.get("values_needed", [])
                        if not any(c in str(v).lower() and "return" in str(v).lower() for c, _ in returns)]
# a condition that the 20 facts of the history already hold is not still unknown (fatos.txt). Only the measured lines
# count: "reject diff:" and "hipotese aberta, nao medida:" are not facts. An item goes only if every address and
# every function name that it cites is in one fact line
fpath = os.path.join(run, "fatos.txt")
fact_text = ""
if os.path.exists(fpath):
    fact_text = "\n".join(l for l in open(fpath, encoding="utf-8", errors="replace").read().lower().split("\n")
                          if not l.startswith(("reject diff:", "hipotese aberta, nao medida:")))
_cite = re.compile(r"\b(?:0x)?(?=[0-9a-f]*\d)[0-9a-f]{6,}\b|\b\w+(?:::\w+)+")
kept, dropped = [], 0
for v in out.get("values_needed", []):
    cited = [t.removeprefix("0x") for t in _cite.findall(str(v).lower())]
    if cited and all(t in fact_text for t in cited):
        dropped += 1
    else:
        kept.append(v)
out["values_needed"] = kept
known = set(re.findall(r"^\s*([0-9a-f]+):", disasm, re.M))
problems = []
for c in out.get("conditions", []):
    a = str(c.get("address", "")).lower().removeprefix("0x").strip()
    c["address"] = a
    if a not in known:
        problems.append("address not in the disassembly: %s" % a)
out.update(model=model, functions=names, check=problems, caller=callers[0] if callers else "")
json.dump(out, open(os.path.join(run, "investigacao.json"), "w"), ensure_ascii=False, indent=1)
print("investigacao.json written, %d conditions, %d problems, %d values_needed dropped (in fatos.txt)"
      % (len(out.get("conditions", [])), len(problems), dropped))

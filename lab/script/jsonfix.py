#!/usr/bin/env python3
# jsonfix.py: loads(text) reads the JSON object of a model's answer, and repairs the usual faults first.
# Without a JSON schema (the MLX runner here answers 501 to one), a model wrote a comma before "}" and the investigator
# failed two times in a row (2026-10-29).
# shape(example) is the prompt text that asks for one JSON object in the shape of example.
import json, re


def shape(example):
    """The text that asks for one JSON object like example (a JSON text with values, not the schema: a model given
    the schema copied its "type" keys, 2026-10-29)."""
    return "\nAnswer with one JSON object and nothing else, in this shape:\n" + example


def loads(text):
    m = re.search(r"```json\s*(.*?)```", text, re.S)  # a ```json block first
    if m:
        text = m.group(1)
    dec = json.JSONDecoder()
    for k in re.finditer(r"\{", text):              # the first "{" that starts a dict, text outside it is ignored
        t = text[k.start():]
        for fix in (False, True):
            if fix:
                t = re.sub(r",\s*([}\]])", r"\1", t)          # a comma before } or ]
                t = re.sub(r"//[^\n\"]*\n", "\n", t)           # a // comment outside a string
            try:
                obj = dec.raw_decode(t)[0]
            except ValueError:
                continue
            if isinstance(obj, dict):
                return obj
            break
    raise ValueError("no JSON object in the answer")

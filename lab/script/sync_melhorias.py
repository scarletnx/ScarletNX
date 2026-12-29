#!/usr/bin/env python3
import os, re, sys
HERE = os.path.dirname(os.path.abspath(__file__))
md = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "MELHORIAS.md")
ENTRY = re.compile(r"^- \*\*M(\d+)\*\*, (aberta|feita|descartada)(?: \([^)]*\))?: (.*)$")
CATS = ["Desempenho","iOS","MacOS","SW2","ScarletNX","Script","Mini"]

def parse(text):
    out, cur = [], None
    for l in text.split("\n"):
        m = ENTRY.match(l)
        if m:
            cur = {"id": int(m.group(1)), "estado": m.group(2), "ideia": m.group(3), "lines": [l]}
            out.append(cur)
        elif cur is not None and (l.startswith("  ") or l.strip() == ""):
            cur["lines"].append(l)
        else:
            cur = None
    for e in out:
        while e["lines"] and e["lines"][-1].strip() == "":
            e["lines"].pop()
    return out

def field(e, name):
    for l in e["lines"]:
        m = re.match(r"^  - %s: (.*)$" % re.escape(name), l)
        if m:
            return m.group(1).strip()
    return ""

def main():
    text = open(md, encoding="utf-8").read()
    entries = parse(text)
    base = os.path.dirname(os.path.abspath(md))
    pasta = os.path.join(base, "melhorias")
    os.makedirs(pasta, exist_ok=True)
    for cat in CATS:
        os.makedirs(os.path.join(pasta, cat), exist_ok=True)
    for e in entries:
        cat = field(e, "categoria") or "Script"
        if cat not in CATS:
            cat = "Script"
            os.makedirs(os.path.join(pasta, cat), exist_ok=True)
        with open(os.path.join(pasta, cat, "M%d.md" % e["id"]), "w", encoding="utf-8") as f:
            f.write("\n".join(e["lines"]) + "\n")
    idx = ["# Melhorias do pipeline — índice", "", ""]
    rows = []
    for e in entries:
        cat = field(e, "categoria") or "Script"
        if cat not in CATS:
            cat = "Script"
        prio = field(e, "prioridade") or "?"
        arq = field(e, "arquivo") or ""
        rows.append((e["id"], e["estado"], prio, cat, arq, e["ideia"][:80],
                     os.path.join(base, "melhorias", cat, "M%d.md" % e["id"])))
    rows.sort(key=lambda x: x[0])
    for eid, estado, prio, cat, arq, resumo, path in rows:
        idx.append("- M%d | %s | p%s | %s | %s | %s | %s" % (eid, estado, prio, cat, arq, resumo, path))
    with open(os.path.join(pasta, "INDEX.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(idx) + "\n")
    return 0

if __name__ == "__main__":
    sys.exit(main())
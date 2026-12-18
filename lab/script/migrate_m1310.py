#!/usr/bin/env python3
import os, re, sys
HERE = os.path.dirname(os.path.abspath(__file__))
md = os.path.join(HERE, "MELHORIAS.md")
INDEX = os.path.join(HERE, "melhorias", "INDEX.md")

ENTRY = re.compile(r"^- \*\*M(\d+)\*\*, (aberta|feita|descartada)(?: \([^)]*\))?: (.*)$")
CATS = ["Desempenho","iOS","MacOS","SW2","ScarletNX","Script","Mini"]

def parse(text):
    out, cur = [], None
    for l in text.split("\n"):
        m = ENTRY.match(l)
        if m:
            cur = {"id": int(m.group(1)), "estado": m.group(2), "ideia": m.group(3), "lines": [l]}
            out.append(cur)
        elif cur is not None:
            if l.startswith("  ") or l.strip() == "":
                cur["lines"].append(l)
            else:
                cur = None
    # trim trailing blanks per entry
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

text = open(md, encoding="utf-8").read()
entries = parse(text)

# group by category
bycat = {c: [] for c in CATS}
for e in entries:
    cat = field(e, "categoria") or "Script"
    if cat not in bycat:
        bycat[cat] = []
    bycat[cat].append(e)

# write per-file
for cat, es in bycat.items():
    d = os.path.join(HERE, "melhorias", cat)
    os.makedirs(d, exist_ok=True)
    for e in es:
        path = os.path.join(d, "M%d.md" % e["id"])
        with open(path, "w", encoding="utf-8") as f:
            f.write("\n".join(e["lines"]) + "\n")

# build INDEX.md
lines = ["# Melhorias do pipeline — índice", "", ""]
idx_entries = []
for e in entries:
    cat = field(e, "categoria") or "Script"
    prio = field(e, "prioridade") or "?"
    arq = field(e, "arquivo") or ""
    resumo = e["ideia"][:80]
    path = os.path.join(HERE, "melhorias", cat, "M%d.md" % e["id"])
    idx_entries.append((e["id"], e["estado"], prio, cat, arq, resumo, path))

idx_entries.sort(key=lambda x: x[0])
for eid, estado, prio, cat, arq, resumo, path in idx_entries:
    lines.append("- M%d | %s | p%s | %s | %s | %s | %s" % (eid, estado, prio, cat, arq, resumo, path))

with open(INDEX, "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")

print("migrated %d entries" % len(entries))

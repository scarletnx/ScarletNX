#!/usr/bin/env python3
# bench_plan.py RUN_DIR [MODEL...]: runs the planner (plan.py) with each model, one at a time, on one run.
# Each plan goes to RUN_DIR/bench-plano/<model>.json. The table at the end has the time, the size of the hypothesis,
# the places, and the problems that the check found. Without MODEL: every model that Ollama has.
import json, os, subprocess, sys, time, urllib.request

here = os.path.dirname(os.path.abspath(__file__))
run = sys.argv[1]
src = os.path.expanduser("~/Documents/ScarletNX/lab/main")
hints = ["src/nx/hle/svc/svc_mem.c", "src/nx/memory/mem.c"]
models = sys.argv[2:] or [m["name"] for m in json.load(urllib.request.urlopen("http://localhost:11434/api/tags"))["models"]]
out_dir = os.path.join(run, "bench-plano")
os.makedirs(out_dir, exist_ok=True)
rows = []
for m in sorted(models, key=lambda x: x.lower()):
    name = m.replace("/", "_").replace(":", "_")
    t = time.time()
    r = subprocess.run([sys.executable, "-I", "-B", os.path.join(here, "plan.py"), m, run, src] + hints,
                       capture_output=True, text=True)
    s = round(time.time() - t)
    if r.returncode:
        rows.append((m, s, "FAILED: " + (r.stderr.strip().splitlines() or ["?"])[-1][:90], "", ""))
        print(rows[-1], flush=True)
        continue
    os.replace(os.path.join(run, "plano.json"), os.path.join(out_dir, name + ".json"))
    p = json.load(open(os.path.join(out_dir, name + ".json")))
    places = ", ".join("%s:%d-%d" % (x["file"].split("/")[-1], x["first"], x["last"]) for x in p["places"])
    rows.append((m, s, "hyp %d chars, %d evid" % (len(p["hypothesis"]), len(p["evidence"])), places,
                 "; ".join(c[:60] for c in p["check"]) or "ok"))
    print(rows[-1], flush=True)
with open(os.path.join(out_dir, "summary.md"), "w") as f:
    f.write("| Model | Seconds | Answer | Places | Check |\n| --- | --- | --- | --- | --- |\n")
    for r in rows:
        f.write("| %s |\n" % " | ".join(str(x) for x in r))
print("summary in", os.path.join(out_dir, "summary.md"))

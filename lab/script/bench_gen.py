#!/usr/bin/env python3
# bench_gen.py RUN_DIR FILE[:FIRST-LAST]... [-- MODEL...]: runs the patch generator (gen_patch.py) with each model,
# one at a time, on the same run and the same code, and checks each patch with no model:
#   - applies: git apply --check --recount in ~/Documents/ScarletNX/lab/main
#   - compiles: the patch applied in ~/Documents/ScarletNX/lab/wt-gencheck (a worktree at the same commit), and each changed .c file
#     compiled with clang -fsyntax-only and the flags of build/macos/compile_commands.json
# Each answer goes to RUN_DIR/bench-gerador/<model>.md and .diff, the table to summary.md.
import json, os, re, shlex, subprocess, sys, time, urllib.request

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.expanduser("~/Documents/ScarletNX/lab/main")
chk = os.path.expanduser("~/Documents/ScarletNX/lab/wt-gencheck")
args = sys.argv[1:]
run = os.path.abspath(args.pop(0))  # absolute: git -C runs in another folder
specs = args[:args.index("--")] if "--" in args else args
models = args[args.index("--") + 1:] if "--" in args else \
    [m["name"] for m in json.load(urllib.request.urlopen("http://localhost:11434/api/tags"))["models"]]
out = os.path.join(run, "bench-gerador")
os.makedirs(out, exist_ok=True)

head = subprocess.run(["git", "-C", src, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
if not os.path.exists(os.path.join(chk, ".git")):
    subprocess.run(["git", "-C", src, "worktree", "add", "--detach", chk, head], check=True, capture_output=True)
commands = {e["file"]: e for e in json.load(open(os.path.join(src, "build/macos/compile_commands.json")))
            if "/tests/" not in e.get("command", "") or True}


def compile_cmd(path):
    """The compile command of src/<path>, for the copy in wt-gencheck, as a syntax check."""
    e = commands.get(os.path.join(src, path))
    if not e:
        return None
    a = shlex.split(e["command"]) if "command" in e else list(e["arguments"])
    # drop "-o OUT" and "-c SRC": with "-o" left, clang took "-fsyntax-only" as the output and linked (2026-10-29)
    a = [x for i, x in enumerate(a) if x not in ("-c", "-o") and not (i and a[i - 1] in ("-o", "-c"))]
    a = [x for x in a if not x.endswith(path)]
    a = [x.replace(src + "/src", chk + "/src") if x.startswith("-I" + src + "/src") else x for x in a]
    return a + ["-fsyntax-only", os.path.join(chk, path)], e["directory"]


rows = []
for m in sorted(models, key=str.lower):
    name = m.replace("/", "_").replace(":", "_")
    for f in ("patch.diff", "patch-reply.md"):
        if os.path.exists(os.path.join(run, f)):
            os.remove(os.path.join(run, f))
    t = time.time()
    r = subprocess.run([sys.executable, "-I", "-B", os.path.join(here, "gen_patch.py"), m, run, src] + specs,
                       capture_output=True, text=True)
    s = round(time.time() - t)
    if r.returncode or not os.path.exists(os.path.join(run, "patch-reply.md")):
        rows.append([m, s, "FAILED: " + ((r.stderr.strip().splitlines() or ["?"])[-1])[:80], "", ""])
        print(rows[-1], flush=True)
        continue
    os.replace(os.path.join(run, "patch-reply.md"), os.path.join(out, name + ".md"))
    if not os.path.exists(os.path.join(run, "patch.diff")):
        rows.append([m, s, "no diff", "", ""])
        print(rows[-1], flush=True)
        continue
    diff = os.path.join(out, name + ".diff")
    os.replace(os.path.join(run, "patch.diff"), diff)
    changed = sorted(set(re.findall(r"^\+\+\+ b/(\S+)", open(diff).read(), re.M)))
    a = subprocess.run(["git", "-C", src, "apply", "--check", "--recount", diff], capture_output=True, text=True)
    if a.returncode:
        rows.append([m, s, "does not apply: " + (a.stderr.strip().splitlines() or ["?"])[0][:70], ",".join(changed), ""])
        print(rows[-1], flush=True)
        continue
    subprocess.run(["git", "-C", chk, "checkout", "-q", "--detach", head], capture_output=True)
    subprocess.run(["git", "-C", chk, "checkout", "-q", "--", "."], capture_output=True)
    subprocess.run(["git", "-C", chk, "apply", "--recount", diff], capture_output=True)
    stat = subprocess.run(["git", "-C", chk, "diff", "--shortstat"], capture_output=True, text=True).stdout.strip()
    result = "compiles"
    for path in changed:
        if not path.endswith(".c"):
            continue
        cmd = compile_cmd(path)
        if not cmd:
            result = "no compile command for " + path
            break
        c = subprocess.run(cmd[0], cwd=cmd[1], capture_output=True, text=True)
        if c.returncode:
            err = next((l for l in c.stderr.splitlines() if "error:" in l), c.stderr.strip()[:80])
            result = "does not compile: " + err.split("error:", 1)[-1].strip()[:70]
            break
    subprocess.run(["git", "-C", chk, "checkout", "-q", "--", "."], capture_output=True)
    rows.append([m, s, result, ",".join(changed), stat])
    print(rows[-1], flush=True)

with open(os.path.join(out, "summary.md"), "w") as f:
    f.write("| Model | Seconds | Result | Files | Size |\n| --- | --- | --- | --- | --- |\n")
    for r in rows:
        f.write("| %s |\n" % " | ".join(str(x) for x in r))
print("summary in", os.path.join(out, "summary.md"))

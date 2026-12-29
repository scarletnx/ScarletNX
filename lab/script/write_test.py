#!/usr/bin/env python3
# write_test.py MODEL RUN_DIR TREE: the tester of etapa 8 (M080, 2026-11-04). A patch that only deleted the warning
# passed the ctest on 2026-10-31 (rodada 2026-10-31_100721), because the ctest runs only the tests that exist. Here a
# model gets the plan (hypothesis, steps, edge_cases), the patch and one neighbor test, and writes one new test,
# tests/lab_novo.c, with its lines for tests/CMakeLists.txt. TREE is the worktree with the patch applied.
# Writes RUN_DIR/teste-novo.diff (never inside patch.diff) and RUN_DIR/teste-novo-alvo.txt (the CMake target).
# The shell builds it and runs it without and with the patch: it must fail without and pass with.
# Before the diff, clang -fsyntax-only compiles the test with the flags of the neighbor from
# TREE/build/macos/compile_commands.json. A compiler error goes back to the model for one more answer: 14 of 31 new
# tests did not compile (plan of 2026-11-15, part B, row 9). check_compile.py skips an untracked file, so it cannot do
# this check. With no compile_commands.json, no entry for the neighbor or no clang, one line says the check is skipped.
# Env: SNX_TESTADOR_RESPOSTA (a file with an answer, in place of the model, for testa-pipeline.sh). A list of files
# with ":" between them gives one file for each call, and the last file for each call after it.
# Exit 0 with the diff, 1 when there is no usable answer, 2 when an input file is missing. It never touches TREE.
import difflib, json, os, re, shlex, shutil, subprocess, sys

model, run, tree = sys.argv[1], sys.argv[2], sys.argv[3]
NAME = "lab_novo"
PATH = "tests/%s.c" % NAME


def read(path, limit=None):
    try:
        t = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return ""
    return t[:limit] if limit else t


# the inputs of this step: a file that is missing stops the step with 2 and its name, before any work
for _need in ("plano.json", "patch.diff"):
    if not os.path.isfile(os.path.join(run, _need)):
        print("write_test.py: the input file is missing: %s" % os.path.join(run, _need), file=sys.stderr)
        sys.exit(2)
plan_all = json.loads(read(os.path.join(run, "plano.json")) or "{}")
plan = {k: plan_all.get(k) for k in ("hypothesis", "steps", "edge_cases") if plan_all.get(k)}
patch = read(os.path.join(run, "patch.diff"))
if not plan or not patch:
    sys.exit("write_test.py: no plano.json or no patch.diff")

# the neighbor: the shortest test in tests/ that includes the header of a file of the patch, or names its basename
changed = [p for p in re.findall(r"^\+\+\+ b/(\S+)", patch, re.M) if p.startswith("src/")]
keys = set()
for p in changed:
    keys.add(re.sub(r"^src/|\.c$", "", p) + ".h")
    keys.add(os.path.basename(p))
tests_dir = os.path.join(tree, "tests")
cands = []
for f in sorted(os.listdir(tests_dir)):
    if f.endswith(".c") and f != NAME + ".c":
        body = read(os.path.join(tests_dir, f))
        if any(k in body for k in keys):
            cands.append((body.count("\n"), f, body))
if not cands:
    sys.exit("write_test.py: no test in tests/ includes a file of the patch")
_, neighbor, nbody = min(cands)
cmake = read(os.path.join(tests_dir, "CMakeLists.txt"))
cm_lines = cmake.split("\n")
stem = neighbor[:-2]
hit = [i for i, l in enumerate(cm_lines) if re.search(r"[\s(]%s\.c\b" % re.escape(stem), l)]
if not hit:
    sys.exit("write_test.py: the neighbor %s is not in tests/CMakeLists.txt" % neighbor)
first = hit[0]
last = first
# to the add_test of the neighbor, past its if()/endif() lines: the loop stopped at "if(NOT WIN32)", and the block of
# the prompt had no add_test, so the model wrote none and the answer was refused (2026-11-04, M080, shader_structure)
while (last + 1 < len(cm_lines) and last - first < 15 and cm_lines[last + 1].strip()
       and not cm_lines[last + 1].lstrip().startswith(("add_executable", "#"))
       and not cm_lines[last].lstrip().startswith("add_test")):
    last += 1
block = "\n".join(cm_lines[first:last + 1])

SYSTEM = """You write one C99 test for ScarletNX, a static recompiler and runtime for Switch games.
A patch changes the runtime. Your test proves the mechanism that the plan describes. It must fail on the code before
the patch, and pass on the code after it. A test that passes on both proves nothing.
Rules:
- Copy the form of the neighbor test: its includes, its helpers and its way to fail (a nonzero exit).
- The file starts with "// SPDX-License-Identifier: GPL-3.0-or-later" and the copyright line of the neighbor.
- Test each edge case of the plan that the patched code can see.
- No game data, no title ID, no sleep, no retry, no environment variable.
- The CMake lines copy the block of the neighbor. The target is snx-test-lab-novo, the source %s.c, and the test
  NAME is %s.
Answer with exactly two sections and nothing else:
=== %s
(the whole C file)
=== CMAKE
(the CMake lines)""" % (NAME, NAME, PATH)

user = "The plan:\n%s\n\nThe patch:\n%s\n\nThe neighbor test, tests/%s:\n%s\n\nIts block in tests/CMakeLists.txt:\n%s\n" % (
    json.dumps(plan, ensure_ascii=False)[:3000], patch[:8000], neighbor, nbody[:12000], block)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
_sections = r"^=== %s\s*\n(.*?)^=== CMAKE\s*\n(.*)\Z" % re.escape(PATH)


_calls = [0]


def _ask(user_msg):
    if os.environ.get("SNX_TESTADOR_RESPOSTA"):
        files = os.environ["SNX_TESTADOR_RESPOSTA"].split(":")
        _calls[0] += 1
        return read(files[min(_calls[0], len(files)) - 1])
    if model.startswith("claude/"):
        import oc
        _c = model[len("claude/"):]
        t, _ = oc.ask_claude(SYSTEM + "\n\n" + user_msg, [_c] + [m for m in oc.CLAUDE if m != _c])
        return t
    if model.startswith(("opencode/", "opencode-go/", "openrouter/", "apinex/", "moonmath-zro/", "kilo-free/", "ovh-free/", "google/")):
        import oc
        t, _ = oc.ask(SYSTEM + "\n\n" + user_msg, [model] + [m for m in oc.FREE if m != model],
                      timeout=oc.TESTADOR_ONLINE_TIMEOUT)
        return t
    # the free online models before a large local model (oc.online_primeiro, Fernando 2026-11-05)
    import oc
    t, _ = oc.online_primeiro(model, SYSTEM, user_msg, check=lambda s: re.search(_sections, s, re.M | re.S).group(0))
    if not t:
        body = {"model": model, "stream": False, "think": "low" if model.startswith("gpt-oss") else False,
                "options": {"temperature": 0.2, "num_ctx": 32768, "num_predict": 6144},
                "messages": [{"role": "system", "content": SYSTEM}, {"role": "user", "content": user_msg}]}
        t = oc.local_ou_claude(body)   # then Claude Code when the local model fails (Fernando, 2026-11-05)
    return t


def _save_reply(t):
    open(os.path.join(run, "teste-novo-reply.md"), "w", encoding="utf-8").write(t or "")
    # each reply kept too: a later call wrote over the replies that the checks refused (2026-11-04, M080)
    _n = 1
    while os.path.exists(os.path.join(run, "teste-novo-reply-%d.md" % _n)):
        _n += 1
    open(os.path.join(run, "teste-novo-reply-%d.md" % _n), "w", encoding="utf-8").write(t or "")


def _compile_error(csrc):
    """The errors of clang -fsyntax-only on csrc, "" when it compiles, None when the check cannot run."""
    db = os.path.join(tree, "build", "macos", "compile_commands.json")
    try:
        entries = json.load(open(db))
    except (OSError, ValueError):
        print("write_test.py: no %s, the compile check of the test is skipped" % db)
        return None
    want = os.path.realpath(os.path.join(tests_dir, neighbor))
    e = next((x for x in entries if os.path.realpath(os.path.join(x["directory"], x["file"])) == want), None)
    if not e:
        print("write_test.py: no compile command for tests/%s, the compile check of the test is skipped" % neighbor)
        return None
    a = shlex.split(e["command"]) if "command" in e else list(e["arguments"])
    if not shutil.which(a[0]):
        print("write_test.py: no %s, the compile check of the test is skipped" % a[0])
        return None
    a = [x for i, x in enumerate(a) if x not in ("-c", "-o") and not (i and a[i - 1] == "-o")]
    a = [x for x in a if os.path.realpath(os.path.join(e["directory"], x)) != want]
    # stdin, so TREE stays as it is. -iquote gives the "support/name.h" includes of tests/
    r = subprocess.run(a + ["-fsyntax-only", "-iquote", tests_dir, "-x", "c", "-"], input=csrc, cwd=e["directory"],
                       capture_output=True, text=True)
    return "" if r.returncode == 0 else (r.stderr.replace("<stdin>", PATH)[:4000] or "clang exit %d" % r.returncode)


def _parse(t):
    """(C source, CMake lines, target) of an answer, None when it has not the two sections. Exit on a bad answer."""
    m = re.search(_sections, t or "", re.M | re.S)
    if not m:
        return None
    strip = lambda s: re.sub(r"^```[a-z]*\n|\n```\s*$", "", s.strip()).strip("\n")   # noqa: E731
    csrc, cm_new = strip(m.group(1)), strip(m.group(2))
    target = re.search(r"add_executable\(\s*([A-Za-z0-9_.-]+)\s+%s\.c" % NAME, cm_new)
    if not target or not re.search(r"add_test\(\s*NAME\s+%s\b" % NAME, cm_new):
        sys.exit("write_test.py: the CMake lines have no add_executable of %s.c or no add_test NAME %s" % (NAME, NAME))
    if "SPDX-License-Identifier: GPL-3.0-or-later" not in csrc.split("\n", 1)[0]:
        sys.exit("write_test.py: the test does not start with the SPDX line")
    return csrc, cm_new, target


text = _ask(user)
_save_reply(text)

m = re.search(_sections, text or "", re.M | re.S)
if not m:
    # one retry with the same model, the previous answer and the format rule (2026-11-05)
    # only the suffix takes %: the prompt holds C code with %d (2026-11-11, TypeError and no test)
    retry = user + ("\n\nYour previous answer did not have the two sections. Reply with exactly two sections "
                    "and nothing else:\n=== %s\n(the whole C file)\n=== CMAKE\n(the CMake lines)\n\n"
                    "Your previous answer:\n%s") % (PATH, (text or "")[:12000])
    text2 = _ask(retry)
    _save_reply(text2)
    open(os.path.join(run, "teste-novo-respostas.txt"), "w", encoding="utf-8").write(
        "=== CHAMADA 1 ===\n%s\n\n=== CHAMADA 2 ===\n%s\n" % (text or "", text2 or ""))
    m = re.search(_sections, text2 or "", re.M | re.S)
    if not m:
        sys.exit("write_test.py: the answer has not the two sections (2 chamadas, ver teste-novo-respostas.txt)")
    text = text2
csrc, cm_new, target = _parse(text)
err = _compile_error(csrc)
if err:
    # one more answer with the errors of clang. A second test that does not compile is no usable answer (exit 1)
    open(os.path.join(run, "teste-novo-compila.txt"), "w", encoding="utf-8").write(err)
    retry = user + ("\n\nYour previous test does not compile. The errors of clang -fsyntax-only:\n%s\n"
                    "Correct the test. Reply with exactly two sections and nothing else:\n=== %s\n(the whole C file)\n"
                    "=== CMAKE\n(the CMake lines)\n\nYour previous answer:\n%s") % (err, PATH, (text or "")[:12000])
    open(os.path.join(run, "teste-novo-pedido-compila.md"), "w", encoding="utf-8").write(retry)
    text = _ask(retry)
    _save_reply(text)
    got = _parse(text)
    if not got:
        sys.exit("write_test.py: the answer after the compiler error has not the two sections")
    csrc, cm_new, target = got
    err = _compile_error(csrc)
    if err:
        open(os.path.join(run, "teste-novo-compila.txt"), "a", encoding="utf-8").write("\n=== CHAMADA 2 ===\n" + err)
        sys.exit("write_test.py: the test does not compile after one more answer (teste-novo-compila.txt)")

# the diff, made here and not from git: the patch can change tests/CMakeLists.txt too, and it must stay out
new_cm = cm_lines[:last + 1] + cm_new.split("\n") + cm_lines[last + 1:]
c_lines = csrc.split("\n")
diff = "diff --git a/%s b/%s\nnew file mode 100644\n--- /dev/null\n+++ b/%s\n@@ -0,0 +1,%d @@\n%s\n" % (
    PATH, PATH, PATH, len(c_lines), "\n".join("+" + l for l in c_lines))
diff += "diff --git a/tests/CMakeLists.txt b/tests/CMakeLists.txt\n" + "".join(
    l + "\n" for l in difflib.unified_diff(cm_lines, new_cm, "a/tests/CMakeLists.txt", "b/tests/CMakeLists.txt",
                                           n=3, lineterm=""))
open(os.path.join(run, "teste-novo.diff"), "w", encoding="utf-8").write(diff)
open(os.path.join(run, "teste-novo-alvo.txt"), "w").write(target.group(1) + "\n")
print("teste novo: %s (vizinho tests/%s, alvo %s)" % (PATH, neighbor, target.group(1)))

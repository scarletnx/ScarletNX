def _call_again(extra, messages=None):
    """messages: the whole conversation for the local model, in place of the user text with extra."""
    if os.environ.get("SNX_GEN_RESPOSTA"):
        return ""
    if model.startswith("claude/"):
        t, _ = oc.ask_claude(SYSTEM + "\n\n" + oc_user + extra, [_c] + [m for m in oc.CLAUDE if m != _c])
        return t or ""
    # model in oc.FREE: an online model that answered first (groq/, tokenharbor/...) asks again online, not the local one
    if model in oc.FREE or model.startswith(("opencode/", "opencode-go/", "openrouter/", "apinex/", "moonmath-zro/", "kilo-free/", "ovh-free/", "google/")):
        t, _ = oc.ask(SYSTEM + "\n\n" + oc_user + extra, [model] + [m for m in oc.FREE if m != model], timeout=oc.orcamento_gerador())
        return t or ""
    b = dict(body)
    b["messages"] = messages or [{"role": "system", "content": SYSTEM}, {"role": "user", "content": user + extra}]
    try:
        t = __import__("oc").pede_local_com_memoria(b, oc.orcamento_opus())["message"]["content"]   # under the lock and the memory wait
        if t.strip():
            return t
    except (OSError, ValueError, KeyError, RuntimeError) as e:
        print("gen_patch: o modelo local falhou de novo (%s)" % str(e)[:100], flush=True)
    # the local model failed: opencode, then Opus. Not "import oc" here: a local name oc made each oc. above in this
    # function an UnboundLocalError (2026-11-05, 6 feature steps of a night)
    t, _ = __import__("oc").ask_fora(SYSTEM + "\n\n" + user + extra)
    return t or ""


def _best_hit(hits):
    """Of the definitions of one name ("path:line:text"), the one in a file that the model got, else in the folder
    of such a file, else the first. git grep lists src/gui before src/nx: on 2026-11-05 the model asked for the
    bar_room of src/nx/gpu/vk/cmd.c and got the bar_room of the menu in src/gui/main.c, 3 times."""
    files = {g[0] for g in given}
    dirs = {os.path.dirname(f) for f in files}
    for want in (lambda p: p in files, lambda p: os.path.dirname(p) in dirs):
        for h in hits:
            if want(h.split(":", 1)[0]):
                return h
    return hits[0] if hits else None


def _code_it_asks_for(answer):
    """(path, first, last) for each function or macro that the answer names in backticks or as name(), whose
    definition is in src/ and outside the lines already given. At most 4, each at most 160 lines."""
    names = set(re.findall(r"`([A-Za-z_][A-Za-z0-9_]{2,})`", answer)) | set(re.findall(r"\b([a-z_][a-z0-9_]{3,})\(\)", answer))
    out = []
    for n in sorted(names):
        if n.isupper():
            pat = r"^#define %s([^A-Za-z0-9_]|$)" % n   # git grep -E on macOS has no \\b
        else:
            pat = r"^(static |inline )*[A-Za-z_][A-Za-z0-9_ *]*[ *]%s\(" % n
        r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", pat, "--", "src/"], capture_output=True, text=True)
        hits = [l for l in r.stdout.splitlines() if not l.rstrip().endswith(";")]
        hit = _best_hit(hits)
        if not hit:
            continue
        path, num, _ = hit.split(":", 2)
        num = int(num)
        if any(path == g[0] and g[1] <= num <= g[2] for g in given):
            continue
        body = open(os.path.join(src, path), encoding="utf-8", errors="replace").read().split("\n")
        if n.isupper():
            first, last = max(1, num - 8), min(len(body), num + 12)   # the macros around it too
        else:
            first = max(1, num - 4)
            last = next((k for k in range(num, min(len(body), num + 160) + 1) if body[k - 1].startswith("}")), num + 60)
        if not any(path == o[0] and o[1] <= num <= o[2] for o in out):
            out.append((path, first, min(last, len(body))))
    return out[:4]


from repair_diff import BLOCK, blocks_to_diff  # noqa: E402


def _diff_of(t):
    """(the diff of an answer, the reason why its blocks do not apply). The blocks of old and new text first, then a
    ```diff block with a hunk. A diff block with no hunk ("No diff" inside, 2026-10-29) is no patch."""
    err = ""
    try:
        d, _ = blocks_to_diff(t, src)
        if d:
            return d, ""
    except ValueError as ex:
        err = str(ex)
    m = re.search(r"```diff\n(.*?)```", t, re.S)
    return (m.group(1) if m and "@@" in m.group(1) else ""), err


# the token limit cut the answer of the local model, with no diff: one more call, for the assumptions and the diff only
if cut_with_no_diff(_done, bool(_diff_of(text)[0] or BLOCK.search(text))):
    print("the token limit cut the answer, with no diff: asking for the assumptions and the diff only", flush=True)
    _second = _call_again("", length_messages(SYSTEM, user, text))
    if _second:
        open(os.path.join(run, "patch-reply-1.md"), "w").write(text)   # the first answer, cut
        text = _second
elif truncated_diff(text, _diff_of(text)[0], _done):
    print("the answer was cut mid-diff: asking for the complete diff", flush=True)
    _second = _call_again("\n\nYour last answer was cut off mid-diff. Give only the complete change as blocks of old "
                          "and new text (FILE:, <<<<<<< OLD, =======, >>>>>>> NEW) or one complete ```diff block, "
                          "with no prose.")
    if _second:
        open(os.path.join(run, "patch-reply-1.md"), "w").write(text)
        text = _second
if not _diff_of(text)[0] and not BLOCK.search(text):
    _more = _code_it_asks_for(text)
    if _more:
        _extra = []
        for path, first, last in _more:
            # not "body": that is the request that _call_again sends again (2026-11-04: dict(body) of the file's lines)
            _flines = open(os.path.join(src, path), encoding="utf-8", errors="replace").read().split("\n")
            _extra.append("File %s, lines %d to %d. Each line starts with its number:\n%s" % (
                path, first, last, "\n".join("%d: %s" % (i, _flines[i - 1]) for i in range(first, last + 1))))
        print("no diff, and the answer names code outside its lines: asking again with %s" %
              ", ".join("%s:%d-%d" % m for m in _more), flush=True)
        _second = _call_again("\n\nYour last answer gave no diff, because this code was not in the input. Here it "
                              "is. Answer again, and end with the blocks of old and new text:\n\n" + "\n\n".join(_extra))
        if _second:
            open(os.path.join(run, "patch-reply-1.md"), "w").write(text)   # the first answer, with no diff
            text = _second

raw, berr = _diff_of(text)
if not raw and berr:
    # a block whose OLD text is not in the file: the same model once more, with the reason
    print("the blocks do not apply (%s): asking again" % berr[:120], flush=True)
    _second = _call_again("\n\nYour blocks did not apply: %s\nCopy each OLD text exactly from the files above, without "
                          "the line-number prefixes, and give all the blocks again." % berr)
    if _second:
        open(os.path.join(run, "patch-reply-1.md"), "w").write(text)
        text = _second
        raw, berr = _diff_of(text)
if berr:
    print("BLOCKS: %s" % berr[:200])
open(os.path.join(run, "patch-reply.md"), "w").write(text)
def add_headers(diff):
    # Some models write "diff --git a/X b/X" and then the @@ hunks, with no ---/+++ lines. git apply needs them.
    out, lines = [], diff.split("\n")
    for i, line in enumerate(lines):
        out.append(line)
        g = re.match(r"diff --git a/(\S+) b/(\S+)$", line)
        if g and not (i + 1 < len(lines) and lines[i + 1].startswith(("---", "index ", "new file", "deleted file"))):
            out += ["--- a/" + g.group(1), "+++ b/" + g.group(2)]
    return "\n".join(out)


def changes_nothing(diff):
    # A diff whose removed lines are the same as its added lines applies, but changes nothing.
    rem = [l[1:] for l in diff.split("\n") if l.startswith("-") and not l.startswith("---")]
    add = [l[1:] for l in diff.split("\n") if l.startswith("+") and not l.startswith("+++")]
    return rem == add


if raw and changes_nothing(raw):
    open(os.path.join(run, "patch.diff.noop"), "w").write(add_headers(raw))
    if os.path.exists(os.path.join(run, "patch.diff")):
        os.rename(os.path.join(run, "patch.diff"), os.path.join(run, "patch.diff.old"))
    print("the diff changes nothing (patch.diff.noop)")
still_missing = missing_values() if inv else []
# the lock blocks only with no measure at all. With a measure, what is still unknown goes to the model (above), the
# model writes what it assumes, and the tester and the game run (etapas 8 and 9) judge the patch. A hard lock stopped
# every run on 2026-10-29: the return values of calls do not survive until the svcBreak
if raw and inv.get("values_needed") and not measured:
    # the lock: the investigation lists values that nobody measured, so no patch can know which path it changes.
    # On 2026-10-29, 4 of 10 generators wrote "no values were measured" and gave a diff all the same
    open(os.path.join(run, "patch.diff.blocked"), "w").write(add_headers(raw))
    if os.path.exists(os.path.join(run, "patch.diff")):
        os.rename(os.path.join(run, "patch.diff"), os.path.join(run, "patch.diff.old"))
    print("BLOCKED: the investigation needs values that nobody measured (%s). Measure them first (etapa 6). "
          "The model's diff is in patch.diff.blocked" % ", ".join((still_missing or inv["values_needed"])[:4]))
elif raw:
    diff = add_headers(raw)
    path = os.path.join(run, "patch.diff")
    open(path, "w").write(diff)
    # a broken diff (no line numbers, no ---, context that skips lines): rebuild it from the file (repair_diff.py).
    # A bare "@@" applies with no change at all (numstat 0 0, 2026-10-29): that counts as broken too
    ns = subprocess.run(["git", "-C", src, "apply", "--numstat", "--recount", path], capture_output=True, text=True)
    empty = not any(l.split()[:2] != ["0", "0"] for l in ns.stdout.splitlines() if l.strip())
    if empty or subprocess.run(["git", "-C", src, "apply", "--check", "--recount", path], capture_output=True).returncode:
        from repair_diff import repair  # noqa: E402
        fixed, notes = repair(diff, src)
        if fixed and not subprocess.run(["git", "-C", src, "apply", "--check", "-"], input=fixed.encode(),
                                        capture_output=True).returncode:
            open(os.path.join(run, "patch.diff.model"), "w").write(diff)
            open(path, "w").write(fixed)
            print("the model's diff did not apply: repaired from the file (%s)" % ("; ".join(notes) or "headers"))
    # still no line changed or still does not apply after the repair: no patch
    ns = subprocess.run(["git", "-C", src, "apply", "--numstat", "--recount", path], capture_output=True, text=True)
    if os.path.exists(path) and not any(l.split()[:2] != ["0", "0"] for l in ns.stdout.splitlines() if l.strip()):
        os.rename(path, os.path.join(run, "patch.diff.empty"))
        print("EMPTY: the diff changes no line, even after the repair (patch.diff.empty)")
    elif os.path.exists(path) and subprocess.run(["git", "-C", src, "apply", "--check", "--recount", path], capture_output=True).returncode:
        os.rename(path, os.path.join(run, "patch.diff.broken"))
        print("BROKEN: the diff does not apply, even after the repair (patch.diff.broken)")
    print("patch.diff written" if os.path.exists(path) else "no patch.diff")
    # a hunk far from each place of the plan, in a file of the plan: no patch (patch.diff.outside)
    _far = outside_hunks(open(path).read(), plan.get("places") or []) if os.path.exists(path) and plan else []
    if _far:
        os.rename(path, os.path.join(run, "patch.diff.outside"))
        print("OUTSIDE: a hunk is more than 10 lines from each place of the plan in its file: %s (patch.diff.outside)"
              % ", ".join("%s:%d, %d lines away" % x for x in _far))
    # the same change as an attempt of tentativas.txt is no new attempt: on 2026-10-29 a model sent back the diff that
    # had just given the same failure in the game, with the history in its prompt
    def changes(t):
        """What a diff really changes: its "-" lines that are not "+" lines, and the other way, without spaces. A
        context line given as both "-" and "+" (a "}" on 2026-10-29) does not count"""
        from collections import Counter
        lines = [l for l in t.split("\n") if l[:1] and l[:1] in "+-" and not l.startswith(("+++", "---"))
                 and not re.match(r"\s*(/\*|\*|//)", l[1:])]  # a comment changes no behavior
        minus = Counter(re.sub(r"\s+", "", l[1:]) for l in lines if l[0] == "-")
        plus = Counter(re.sub(r"\s+", "", l[1:]) for l in lines if l[0] == "+")
        return sorted(("-" + k) for k in (minus - plus).elements()) + sorted(("+" + k) for k in (plus - minus).elements())
    mine = changes(open(path).read()) if os.path.exists(path) else []
    for block in tried.split("\n## ")[0 if tried.startswith("## ") else 1:] if tried else []:
        # a patch that worked (MELHOROU, MUDOU) can come again: a new run starts from main without it (2026-10-30)
        if re.match(r"[^\n]*: (MELHOROU|MUDOU)", block):
            continue
        if mine and changes(block) == mine:
            os.rename(path, os.path.join(run, "patch.diff.repeat"))
            print("REPEAT: this diff is an attempt of tentativas.txt (patch.diff.repeat)")
            break
    # a patch that removes or edits the line that prints the goal warning only hides it. On 2026-10-29 the goal was an
    # "interpreted" MME macro: the interpreter runs it correctly, and a changed LOG_LIMIT would make the warning go
    if os.path.exists(path) and subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                               "silences.py"), run, path]).returncode:
        os.rename(path, os.path.join(run, "patch.diff.silences"))
        print("SILENCES: the diff hides the goal warning (patch.diff.silences)")
else:
    if os.path.exists(os.path.join(run, "patch.diff")):
        os.rename(os.path.join(run, "patch.diff"), os.path.join(run, "patch.diff.old"))
    print("no diff in the answer")

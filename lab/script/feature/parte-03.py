def codigo(src, paths, limit):
    code, total = "", 0
    for p in paths:
        if not os.path.isfile(os.path.join(src, p)):
            continue
        lines = open(os.path.join(src, p), encoding="utf-8", errors="replace").read().split("\n")[:3000]
        if total + len(lines) > limit:
            lines = lines[:max(0, limit - total)]
            if not lines:
                break
        total += len(lines)
        code += "\n=== %s (%d lines)\n%s\n" % (p, len(lines), "\n".join(lines))
    return code, total


def decisao(text):
    m = re.search(r"\{\s*\"decisao\"\s*:.*\}", text or "", re.S)
    if not m:
        return None
    try:
        d = json.loads(m.group(0)).get("decisao")
    except ValueError:
        return None
    return " ".join(str(d).split()) if d else None


def callers(src, sts, limit=CALLERS_MAX):
    """The call sites of the names in the where: field of each step: each identifier followed by "(", or that the file
    of the step defines. git grep -n -w NAME -- src tests, without the line of the definition, 5 call sites at most,
    5 lines before and 4 after each. At most limit lines."""
    names = []
    for s in sts:
        w = s.get("where", "")
        f = os.path.join(src, s.get("file", ""))
        body = open(f, encoding="utf-8", errors="replace").read() if os.path.isfile(f) else ""
        for m in re.finditer(r"\b([A-Za-z_][A-Za-z0-9_]{2,})\b(\s*\()?", w):
            n = m.group(1)
            if m.group(2) or re.search(r"(?m)^[A-Za-z_][^;\n]*\b%s\s*\(" % re.escape(n), body):
                names.append((n, s.get("file", "")))
    out, total = [], 0
    for n, f in dict.fromkeys(names):
        r = subprocess.run(["git", "-C", src, "grep", "-n", "-w", n, "--", "src", "tests"], capture_output=True, text=True)
        sites = []
        for line in r.stdout.split("\n"):
            m = re.match(r"^(.+?):(\d+):(.*)$", line)
            if not m or (m.group(1) == f and re.match(r"^[A-Za-z_][^;]*\b%s\s*\(" % re.escape(n), m.group(3))):
                continue
            sites.append((m.group(1), int(m.group(2))))
        for p, ln in sites[:5]:
            lines = open(os.path.join(src, p), encoding="utf-8", errors="replace").read().split("\n")
            part = lines[max(0, ln - 6):ln + 4]
            if total + len(part) > limit:
                return "".join(out)
            total += len(part)
            out.append("\n=== a call of %s: %s:%d\n%s\n" % (n, p, ln, "\n".join(part)))
    return "".join(out)


def review_issue(key, text, src, issue_md):
    """The 3 reviewers of an issue design, one after the other (R9: opencode, then the local model, then Opus with
    Read, Grep and Glob). Each reviewer gets another model: the ones that answered before are skipped."""
    import seguro
    issue_text = open(issue_md, encoding="utf-8", errors="replace").read() if issue_md else ""
    sts = steps(text)
    files = list(dict.fromkeys(s["file"] for s in sts))
    calls = callers(src, sts)
    ncalls = calls.count("\n")
    code, _ = codigo(src, files, NO_TOOLS_MAX - ncalls)
    code_c, _ = codigo(src, files, CLAUDE_MAX)
    head = ("A design of a change to ScarletNX, a recompiler and runtime for Switch games, in strict C99 (Clang only), "
            "for one GitHub issue. Small models write it one step at a time, and each step must compile and pass its "
            "check alone. Also look for a plan that drifts from what the issue asks.\n\nTHE ISSUE:\n%s\n\n"
            "The rules of the steps:\n%s\n\nTHE DESIGN:\n%s\n\n" % (bloco(issue_text), FORMAT, text))
    user = head + "THE CODE THAT THE DESIGN NAMES:%s\n\nTHE CALLERS:%s" % (code or " none (only new files)", calls or " none")
    claude_user = (head + "THE CODE THAT THE DESIGN NAMES:%s\n\nTHE CALLERS:%s\n\nYou can read and search the source tree "
                   "with your tools: look also at the code that the design does not name."
                   % (code_c or " none (only new files)", calls or " none"))

    def ok(t):
        if len((t or "").strip()) < 40:
            raise ValueError("an answer of less than 40 characters")
    out, answered = [], set()
    for name in REVISORES:
        try:
            persona = open(os.path.join(REVISOR_DIR, name + ".md"), encoding="utf-8").read()
        except OSError:
            persona = "You review a software design as the %s reviewer. Give its defects." % name.replace("_", " ")
        t, who = pergunta(persona, user, ok, claude_user=claude_user, skip=set(answered), tools="Read,Grep,Glob",
                          cwd=src, settings=seguro.settings())
        if t:
            answered.add(who)
        out.append((name, t.strip() if t else "(no answer: no model gave an answer of 40 characters)",
                    who or "nenhum"))
    os.makedirs(EST, exist_ok=True)
    rev = "# Revisao do desenho da issue #%s (%s)\n" % (key[1:], datetime.datetime.now().strftime("%Y-%m-%d %H:%M"))
    rev += "".join("\n## %s (%s)\n\n%s\n" % (n, w, f) for n, f, w in out)
    open(os.path.join(EST, "%s-revisao.md" % key), "w", encoding="utf-8").write(rev)
    return [(n, f) for n, f, _ in out]


def _files_of(t, in_tree):
    """The files that the model names to read: at most 6 of the tree. NENHUM: no file is the place of the change."""
    if t.strip() == "NENHUM":
        return []
    got = [p for p in re.findall(r"^FILE:\s*`?(\S+?)`?\s*$", t, re.M) if p in in_tree]
    if not got:
        raise ValueError("no FILE: line of the tree, and not NENHUM")
    return got[:6]


def _di_cut(t, title):
    m = re.search(r"^TITLE:\s*(.+)$", t, re.M)
    return (m.group(1).strip() if m else title), (t[t.index("STEP 1"):].strip() if "STEP 1" in t else t.strip())


def _di_contexto(n, issue_text, title, tracked):
    """-> user (the folders and the files of the title), claude_user (all the files), the question of the files."""
    words = {w.lower() for w in re.findall(r"[A-Za-z][A-Za-z0-9_]{3,}", title)}
    near = [p for p in tracked if any(w in p.lower() for w in words)][:300]
    folders = sorted({os.path.dirname(p) for p in tracked})
    goal = ("THE ISSUE: #%s.\n%s\n\nThe objective of this version: the change must not make the game worse (no "
            "regression), and the check of each step must pass." % (n, bloco(issue_text)))
    user = "%s\n\nThe folders of the tree:\n%s\n\nThe files whose path has a word of the issue title:\n%s" % (
        goal, "\n".join(folders), "\n".join(near) or "none")
    claude_user = "%s\n\nThe files of the tree:\n%s" % (goal, "\n".join(tracked))
    ask_files = ("\n\nDo not write the design yet. Give the files that you must read to design the change, at most 6, one "
                 "a line, as FILE: path. When no file of the tree is the place of the change, answer only NENHUM.")
    return user, claude_user, ask_files


def _di_desenho(n, run, src, user, claude_user):
    """The design: the model, and a second try with the problems of the first. -> text, who. Ends the run (fim) when
    there is no design or it needs a decision."""
    last = {}

    def design_ok(t):
        if decisao(t):
            return
        bad = problems(t, src)
        if bad:
            last.update(text=t, bad=bad)
            raise ValueError("; ".join(bad))
    text, who = pergunta(SYSTEM_ISSUE, user, design_ok, claude_user=claude_user)
    if text is None and last:
        again = ("\n\nYour design before had these problems. Write it again:\n- " + "\n- ".join(last["bad"]) +
                 "\n\nYour design before:\n" + last["text"])
        text, who = pergunta(SYSTEM_ISSUE, user + again, design_ok, claude_user=claude_user + again)
    if text is None:
        fim(run, 1 if last else 7, "o desenho da issue #%s tem problemas: %s" % (n, "; ".join(last["bad"]))
            if last else "sem resposta: nenhum modelo deu um desenho")
    d = decisao(text)
    if d:
        fim(run, 5, "PRECISA DE DECISAO: %s" % d)
    return text, who


def _di_revisa(key, run, src, issue_md, user, claude_user, change, text, title):
    """3 reviewers with no context read the design, and the model writes it again once. -> change, text, rev_note."""
    found = [(r, x) for r, x in review(key, text, src, issue_md) if x and not x.startswith("(no answer")]
    if not found:
        return change, text, ", sem revisao (nenhum revisor respondeu)" + " (%s-revisao.md)" % key
    again = ("\n\nYour design before:\nTITLE: %s\n%s\n\nThree reviewers that did not see this conversation read the "
             "design, the issue and the code. Their findings:\n%s\n\nWrite the design again, once. Use the findings "
             "that are correct, and leave out the ones that the code shows are wrong."
             % (change, text, "\n".join("\n== %s\n%s" % (r, x) for r, x in found)))
    guarda(run, again)

    def rewrite_ok(t):
        if problems(t, src):
            raise ValueError("; ".join(problems(t, src)))
    t2, _ = pergunta(SYSTEM_ISSUE, user + again, rewrite_ok, claude_user=claude_user + again)
    if t2 is None:
        note = ", revisto por %d revisores, mas o desenho novo tinha problemas: fica o primeiro" % len(found)
    else:
        change, text = _di_cut(t2, title)
        note = ", revisto por %d revisores" % len(found)
    return change, text, note + " (%s-revisao.md)" % key


def design_issue(n, issue_md, run, src):
    key = "i%s" % n
    st = load(key)
    if st and st["design"] and not problems(st["design"], src):
        return 0
    issue_text = open(issue_md, encoding="utf-8", errors="replace").read()
    guarda(run, issue_text)
    title = (issue_text.split("\n", 1)[0].split(": ", 1)[-1] or "#%s" % n).strip()
    tracked = subprocess.run(["git", "-C", src, "ls-files", "src", "tests", "cmake"], capture_output=True, text=True).stdout.split()
    in_tree = set(tracked)
    user, claude_user, ask_files = _di_contexto(n, issue_text, title, tracked)
    a, _ = pergunta(SYSTEM_ISSUE, user + ask_files, lambda t: _files_of(t, in_tree), claude_user=claude_user + ask_files)
    if a is None:
        fim(run, 7, "sem resposta: nenhum modelo deu os arquivos do desenho")
    want = _files_of(a, in_tree)
    if not want:
        fim(run, 3, "sem lugar no codigo")
    code, _ = codigo(src, want, NO_TOOLS_MAX)
    code_c, _ = codigo(src, want, CLAUDE_MAX)
    tail = ("\n\nWhen the issue needs a choice of a person before any code (a design choice, a missing fact), answer "
            "only the JSON {\"decisao\": \"the reason\"}. Else start the answer with the line TITLE: <the change, as an "
            "imperative sentence>, then the steps.\n\n" + FORMAT)
    user += "\n\nThe files that you asked for:%s%s" % (code or " none", tail)
    claude_user += "\n\nThe files that you asked for:%s%s" % (code_c or " none", tail)
    text, who = _di_desenho(n, run, src, user, claude_user)
    change, text = _di_cut(text, title)
    guarda(run, text)
    change, text, rev_note = _di_revisa(key, run, src, issue_md, user, claude_user, change, text, title)
    st = {"head": "# Issue #%s: %s" % (n, change), "design": text, "history": (st or {}).get("history", []),
          "fields": {"categoria": "ISSUE", "estado": "passos", "passos feitos": "0", "falhas do passo": "0",
                     "jogos sem veredito": "0"}}
    save(key, st, "desenho: %d passos (%s)%s" % (len(steps(text)), who, rev_note))
    print("%d passos" % len(steps(text)))
    return 0


def main(a):
    cmd = a[0] if a else ""
    if cmd == "proxima":
        for f in features(a[1]):
            st = load(f["issue"])
            if not st or st["fields"].get("estado") not in ("feita", "testada", "parada"):
                print(f["issue"])
                return
    elif cmd == "desenho":
        return design(a[1], a[2], a[3], a[4])
    elif cmd == "desenho-issue":
        if len(a) != 5 or not a[1].isdigit():
            sys.exit("feature.py desenho-issue N ISSUE_MD RUN SRC")
        return design_issue(a[1], a[2], a[3], a[4])
    elif cmd == "passo":
        next_step(a[1], a[2])
    elif cmd == "prompt":
        prompt(a[1], int(a[2]), open(a[3], encoding="utf-8", errors="replace").read().strip()
               if len(a) > 3 and os.path.exists(a[3]) else "", a[4] if len(a) > 4 else None)
    elif cmd == "pendente":
        print(pendente(a[1]))
    elif cmd == "marca":
        mark(a[1], a[2], a[3:])
    else:
        sys.exit(__doc__ or "feature.py: proxima, desenho, passo, prompt or marca")


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

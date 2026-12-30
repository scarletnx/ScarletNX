#!/usr/bin/env python3
# repair_diff.py: rebuilds a model's unified diff from the file it changes, so that git apply takes it.
# On 2026-10-29, 4 of 10 diffs did not apply: "@@" with no line numbers, " a/file" with no "---", context lines
# that skipped lines of the file. The repair keeps only what the model meant to change (its "-" and "+" lines),
# finds the "-" lines in the file, and writes each hunk again with the file's own context and numbers.
# As a module: repair(diff_text, src) -> (new_text or None, notes), and blocks_to_diff(text, root) for blocks of
# old and new text. As a program: repair_diff.py SRC DIFF.
import os, re, sys

CTX = 3


def split_files(text):
    """[(path, [hunk lines...])] from a diff whose headers can be broken."""
    files, path, lines = [], None, []
    for l in text.split("\n"):
        m = re.match(r"^(?:\+\+\+ |\s)b/(\S+)\s*$", l) or re.match(r"^diff --git a/\S+ b/(\S+)", l)
        if m:
            if path and lines:
                files.append((path, lines))
            path, lines = m.group(1), []
            continue
        if re.match(r"^(?:--- |\s)a/\S+\s*$", l) or l.startswith("index "):
            continue
        if path is not None:
            lines.append(l)
    if path and lines:
        files.append((path, lines))
    return files


def hunks(lines):
    """The model's hunks as lists of (kind, text): kind is " ", "-" or "+"."""
    out, cur = [], []
    for l in lines:
        if l.startswith("@@"):
            if cur:
                out.append(cur)
            cur = []
        elif l[:1] in ("-", "+", " ") and not l.startswith(("---", "+++")):
            cur.append((l[0], l[1:]))
    if cur:
        out.append(cur)
    return out


def find(file_lines, block, near=0):
    """The index in file_lines where block starts (the nearest to near), or -1."""
    hits = [i for i in range(len(file_lines) - len(block) + 1) if file_lines[i:i + len(block)] == block]
    return min(hits, key=lambda i: abs(i - near)) if hits else -1


def repair(text, src):
    notes, out = [], []
    for path, lines in split_files(text):
        full = os.path.join(src, path)
        if not os.path.exists(full):
            return None, ["no file %s" % path]
        fl = open(full, encoding="utf-8", errors="replace").read().split("\n")
        out += ["--- a/" + path, "+++ b/" + path]
        shift = 0
        for h in hunks(lines):
            old = [t for k, t in h if k in " -"]
            at = find(fl, old)
            if at >= 0:  # the old side is exact: only the header was broken
                first, removed, added = at, old, [t for k, t in h if k in " +"]
                body = [(k, t) for k, t in h]
            else:  # the context skipped lines: keep the change, take the context from the file
                minus = [t for k, t in h if k == "-"]
                plus = [t for k, t in h if k == "+"]
                if not minus:
                    return None, ["a hunk of %s only adds lines, and its place is unknown" % path]
                at = find(fl, minus)
                if at < 0:
                    return None, ["the removed lines are not in %s" % path]
                notes.append("context of %s taken from the file at line %d" % (path, at + 1))
                a, b = max(0, at - CTX), min(len(fl), at + len(minus) + CTX)
                body = [(" ", t) for t in fl[a:at]] + [("-", t) for t in minus] + [("+", t) for t in plus] + \
                       [(" ", t) for t in fl[at + len(minus):b]]
                first = a
            n_old = sum(1 for k, _ in body if k in " -")
            n_new = sum(1 for k, _ in body if k in " +")
            out.append("@@ -%d,%d +%d,%d @@" % (first + 1, n_old, first + 1 + shift, n_new))
            out += [k + t for k, t in body]
            shift += n_new - n_old
    return ("\n".join(out) + "\n" if out else None), notes


# blocks of old and new text (2026-11-03): aplica_melhoria.py asks for them since a diff of a model missed its context
# lines in a file of 3000 lines, and about half of the diffs of the generators did not apply in the night of 11-02
BLOCK = re.compile(r"FILE:\s*`?(\S+?)`?\s*\n<<<<<<< OLD\n(.*?)\n?=======\n(.*?)\n?>>>>>>> NEW", re.S)
NUM = re.compile(r"^\d+: ?", re.M)   # the "123: " of a numbered input line


def blocks_to_diff(text, root, allowed=None):
    """The blocks of an answer ("FILE: path", "<<<<<<< OLD", old lines, "=======", new lines, ">>>>>>> NEW") as one
    unified diff of the files under root. Returns (diff, {path: new text}), or ("", {}) when the answer has no block.
    Raises ValueError for a block whose OLD text is not in its file exactly one time, or whose file is not in allowed.
    An empty OLD text for a file that does not exist makes that file. When the OLD text has the line-number prefixes of
    the input on each line and is not in the file with them, the prefixes go away."""
    import difflib
    new, made = {}, set()
    for f, old, rep in BLOCK.findall(text):
        f = f[2:] if f.startswith(("a/", "b/")) else f
        if os.path.isabs(f) or os.path.normpath(f).startswith(".."):
            raise ValueError("a block for %s, which is not a path under the tree" % f)
        if allowed is not None and f not in allowed:
            raise ValueError("a block for %s, which is not a file of the entry" % f)
        p = os.path.join(root, f)
        if f not in new and not os.path.isfile(p):
            if old.strip():
                raise ValueError("a block for %s, which does not exist (a new file has an empty OLD text)" % f)
            new[f] = rep + "\n"
            made.add(f)
            continue
        cur = new[f] if f in new else open(p, encoding="utf-8").read()
        if cur.count(old) != 1 and all(NUM.match(l) for l in old.split("\n") if l.strip()):
            old = NUM.sub("", old)
            rep = NUM.sub("", rep) if all(NUM.match(l) for l in rep.split("\n") if l.strip()) else rep
        n = cur.count(old) if old else 0
        if n == 0 and old.strip():
            # the same words with other spaces: a model copied a declaration of two lines with less indent in its
            # second line, and the OLD text was there 0 times (2026-11-03, step 6 of feature #731). One match only
            rx = re.compile(r"\s+".join(re.escape(w) for w in old.split()))
            hits = list(rx.finditer(cur))
            if len(hits) == 1:
                old, n = hits[0].group(0), 1
        if n != 1:
            raise ValueError("the OLD text of a block of %s is there %d times, not 1: %s" % (f, n, old[:80]))
        new[f] = cur.replace(old, rep, 1)
    out = ""
    for f, body in new.items():
        a = [] if f in made else open(os.path.join(root, f), encoding="utf-8").read().splitlines(True)
        lines = list(difflib.unified_diff(a, body.splitlines(True), "/dev/null" if f in made else "a/" + f, "b/" + f))
        if not lines:
            continue
        # the "diff --git" line: without it, git apply --recount takes the "--- a/" of the next file as a removed line
        out += "diff --git a/%s b/%s\n%s" % (f, f, "new file mode 100644\n" if f in made else "")
        out += "".join(l if l.endswith("\n") else l + "\n\\ No newline at end of file\n" for l in lines)
    return out, new


if __name__ == "__main__":
    new, notes = repair(open(sys.argv[2]).read(), sys.argv[1])
    for n in notes:
        print("note:", n, file=sys.stderr)
    if new is None:
        sys.exit(1)
    sys.stdout.write(new)

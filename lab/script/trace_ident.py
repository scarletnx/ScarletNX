#!/usr/bin/env python3
# trace_ident.py SRC IDENT...
# Finds, without a model, where each C identifier gets its value in SRC/src: its assignments, and when it is a
# function parameter, the argument that each caller passes, followed to where that argument is set (3 levels).
# 2026-10-30: the plan said "Falta: the definition of needs_f64 and can_preserve_f64", nothing sent that code, and
# the 3 generators said "the files do not show where can_preserve_f64 is set" (it is a parameter of to_spirv, which
# gets g_vk_preserve_f64 from pipeline.c, which device.c sets from the device features).
import os, re, subprocess, sys, time

MAX_LINES = 90
# a common name (size, r, p) has thousands of hits, and each parameter hit greps its callers again. On 2026-10-31 the
# ifs of mem.c and thread.c kept the iPhone generator 20 min in trace(), with no model call. Such a name tells the
# model nothing, so trace() skips it, and it stops after MAX_SECONDS
MAX_HITS = 150
MAX_SECONDS = 30


def grep(src, word):
    r = subprocess.run(["git", "-C", src, "grep", "-n", "-w", "-I", word, "--", "src"],
                       capture_output=True, text=True)
    out = []
    for l in r.stdout.splitlines():
        path, _, rest = l.partition(":")
        num, _, text = rest.partition(":")
        if num.isdigit():
            out.append((path, int(num), text))
    return out


_cache = {}


def lines_of(src, path):
    if path not in _cache:
        _cache[path] = open(os.path.join(src, path), encoding="utf-8", errors="replace").read().split("\n")
    return _cache[path]


def split_args(text):
    """the arguments of the first (...) in text, split at the commas of depth 1"""
    start = text.find("(")
    if start < 0:
        return None
    depth, cur, args = 0, "", []
    for ch in text[start:]:
        if ch == "(":
            depth += 1
            if depth == 1:
                continue
        elif ch == ")":
            depth -= 1
            if depth == 0:
                args.append(cur.strip())
                return args
        if ch == "," and depth == 1:
            args.append(cur.strip())
            cur = ""
        else:
            cur += ch
    return None


def joined(src, path, num, before=3, after=4):
    ls = lines_of(src, path)
    return "\n".join(ls[max(0, num - 1 - before):num + after])


def function_param(src, path, num, ident):
    """(function name, parameter index) when line num of path is in the signature of a definition with ident as a
    parameter"""
    ls = lines_of(src, path)
    for start in range(num - 1, max(-1, num - 5), -1):
        m = re.match(r"\s*(?:static\s+|inline\s+)*[\w\s\*]+?\b(\w+)\s*\(", ls[start])
        if not m:
            continue
        text = "\n".join(ls[start:num + 4])
        head = text[:text.find("{")] if "{" in text else ""
        if not head or ";" in head:
            return None
        args = split_args(head)
        if not args:
            return None
        for i, a in enumerate(args):
            if re.search(r"\b%s\s*$" % re.escape(ident), a):
                return m.group(1), i
        return None
    return None


def callers(src, fn, index):
    """(path, line, argument text) for each call of fn"""
    out = []
    for path, num, text in grep(src, fn):
        if not re.search(r"\b%s\s*\(" % re.escape(fn), text) or path.endswith(".h"):
            continue
        if re.match(r"\s*(?:static\s+)?[\w\*\s]+\b%s\s*\(" % re.escape(fn), text) and not re.search(r"[=\(]\s*%s\s*\(" % re.escape(fn), text):
            continue  # the definition
        ls = lines_of(src, path)
        call = "\n".join(ls[num - 1:num + 4])
        call = call[re.search(r"\b%s\s*\(" % re.escape(fn), call).start():]
        args = split_args(call)
        if args and index < len(args):
            out.append((path, num, args[index]))
    return out


def trace(src, idents, depth=3):
    shown, out, seen = set(), [], set()
    deadline = time.monotonic() + MAX_SECONDS

    def show(path, num, why):
        key = (path, num)
        if key in shown:
            return
        shown.add(key)
        ls = lines_of(src, path)
        lo, hi = max(1, num - 1), min(len(ls), num + 1)
        out.append("%s:%d (%s):\n%s" % (path, num, why,
                                         "\n".join("%d: %s" % (i, ls[i - 1]) for i in range(lo, hi + 1))))

    def walk(ident, level):
        if ident in seen or level > depth:
            return
        seen.add(ident)
        hits = grep(src, ident)
        if len(hits) > MAX_HITS:
            return
        for path, num, text in hits:
            if time.monotonic() > deadline:
                return
            if re.search(r"\b%s\s*(\[[^\]]*\])?\s*(\|=|&=|\+=|=(?!=))" % re.escape(ident), text):
                show(path, num, "%s is set here" % ident)
                for other in re.findall(r"=(?!=)(.*)", text)[:1]:
                    for word in re.findall(r"\b(g_\w+)\b", other):
                        walk(word, level + 1)
                continue
            fp = function_param(src, path, num, ident)
            if fp:
                fn, i = fp
                show(path, num, "%s is parameter %d of %s" % (ident, i + 1, fn))
                for cpath, cnum, arg in callers(src, fn, i):
                    show(cpath, cnum, "a call of %s passes %s as %s" % (fn, arg, ident))
                    if re.fullmatch(r"\w+", arg):
                        walk(arg, level + 1)

    for ident in idents:
        walk(ident, 0)
    text = "\n\n".join(out)
    lines = text.split("\n")
    if len(lines) > MAX_LINES:
        text = "\n".join(lines[:MAX_LINES]) + "\n(cut at %d lines)" % MAX_LINES
    return text


if __name__ == "__main__":
    print(trace(sys.argv[1], sys.argv[2:]))

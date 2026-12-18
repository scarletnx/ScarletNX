#!/usr/bin/env python3
# build_names.py BUILD_TXT SRC
# A build that failed on a name: the names that the compiler or the linker did not find, and for each one, where the
# tree declares it, or the names in the tree that look like it. Prints the text for the generator, exits 1 when the
# build failed for another reason.
# 2026-10-31: the iPhone generators wrote THREAD_MAX in mem.c (kernel.h has it, mem.c does not include it) and
# g_thread_stack_mb (the setting is g_settings.thread_stack_mb). Both patches failed the build, and the round went to
# the next generator with the error lost.
import re, subprocess, sys

build, src = sys.argv[1], sys.argv[2]
text = open(build, encoding="utf-8", errors="replace").read()
names = []
for pat in (r"use of undeclared identifier '(\w+)'", r"call to undeclared function '(\w+)'",
            r"unknown type name '(\w+)'", r"no member named '(\w+)' in '[^']+'", r'^\s*"_(\w+)", referenced from:'):
    for n in re.findall(pat, text, re.M):
        if n not in names:
            names.append(n)
if not names:
    sys.exit(1)
members = {}
for m, s in re.findall(r"no member named '(\w+)' in '(?:struct )?(\w+)'", text):
    members.setdefault(m, s)
errors = [l.strip() for l in text.splitlines() if re.search(r"error:|referenced from:", l)][:8]


def grep(args):
    r = subprocess.run(["git", "-C", src, "grep", "-n", "-I"] + args, capture_output=True, text=True)
    return r.stdout.splitlines()


def declared(name):
    """the lines of the headers that declare name: a #define, an extern, a prototype or a type"""
    out = []
    for h in grep(["-w", name, "--", "src/*.h"]):
        path, num, line = h.split(":", 2)
        if re.match(r"\s*#\s*define\s+%s([^\w]|$)" % name, line) or re.match(r"\s*extern\b", line) or \
           re.match(r"\s*(typedef\b|struct\s+%s\s*\{|[\w\s\*]+\b%s\s*\()" % (name, name), line):
            out.append("%s:%s: %s" % (path, num, line.strip()))
    return out[:3]


def struct_def(name):
    """the members of the struct name, up to 60 lines: 'struct name {' or 'typedef struct ... name;' in src/*.h"""
    for args, tail in ((["-A", "59", "-E", r"^\s*(typedef\s+)?struct\s+%s\s*\{" % name], False),
                       (["-B", "59", "-E", r"^\s*\}\s*%s\s*;" % name], True)):
        group = []
        for l in grep(args + ["--", "src/*.h"]):
            if l == "--":
                if group:
                    break
                continue
            group.append(l)
        if tail:
            starts = [i for i, l in enumerate(group) if re.search(r"typedef\s+struct\b", l)]
            group = group[starts[-1]:] if starts else []
        if group:
            return group[:60]
    return []


def look_alike(name):
    """the names in src/ that hold the part of name after a g_ or s_ prefix, the most frequent first"""
    core = re.sub(r"^(g|s)_", "", name)
    if len(core) < 4:
        return []
    count, example = {}, {}
    for h in grep(["-o", "-i", "-E", r"[A-Za-z0-9_.>-]*%s[A-Za-z0-9_]*" % re.escape(core), "--", "src"]):
        path, num, ident = h.split(":", 2)
        if ident == name:
            continue
        count[ident] = count.get(ident, 0) + 1
        example.setdefault(ident, "%s:%s" % (path, num))
    return ["%s (%d uses, for example %s)" % (i, count[i], example[i])
            for i in sorted(count, key=lambda i: -count[i])[:4]]


print("Your patch does not build. The compiler or the linker did not find these names:")
for e in errors:
    print("    " + e)
for n in names:
    d = declared(n)
    if d:
        print("- %s is declared here. Include that header in the file that uses it:" % n)
        for l in d:
            print("    " + l)
    else:
        like = look_alike(n)
        print("- %s does not exist in the tree. %s" % (n, "Names that look like it: " + "; ".join(like)
                                                        if like else "No name in src/ looks like it."))
    if n in members:
        sd = struct_def(members[n])
        if sd:
            print("  The struct %s now has these members:" % members[n])
            for l in sd:
                print("    " + l)
print("Write the diff again with names that exist. Give only one unified diff.")

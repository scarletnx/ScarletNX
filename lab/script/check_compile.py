#!/usr/bin/env python3
# check_compile.py WORKTREE: compiles each .c file that WORKTREE changes (git diff) with clang -fsyntax-only, with the
# flags of ~/Documents/ScarletNX/lab/main/build/macos/compile_commands.json, on macOS and again with -DSNX_IOS.
# A check of seconds before a build of 15 minutes: on 2026-10-29 a lab patch applied with no conflict and then broke
# the iOS build with an #ifdef that had no #endif. Exit 1 and the first errors when a file does not compile.
import json, os, shlex, subprocess, sys

wt = os.path.abspath(sys.argv[1])
# the base of the run (SRC of lib/config.sh, wt-switch2 for Switch 2), so its headers and flags: with the flags of
# wt-main, a probe for the Switch 2 base compiled against headers 657 commits newer (2026-11-05)
src = os.path.expanduser("~/Documents/ScarletNX/lab/main")
if os.environ.get("SRC") and os.path.exists(os.path.join(os.environ["SRC"], "build/macos/compile_commands.json")):
    src = os.path.abspath(os.environ["SRC"])
commands = {e["file"]: e for e in json.load(open(os.path.join(src, "build/macos/compile_commands.json")))}
changed = subprocess.run(["git", "-C", wt, "diff", "--name-only"], capture_output=True, text=True).stdout.split()
# the generated snx_settings.h is the one of wt-main: a settings.txt with new settings has members that header lacks.
# Those errors are not the patch's: the full build generates the header again (2026-11-02, moltenvk_config)
settings = "src/nx/runtime/settings.txt"
def text(p):
    try:
        return open(p, "rb").read()
    except OSError:
        return b""
# also when the diff itself changes settings.txt: with SRC the test tree (run.sh of za-mem-variants), both files are
# the patched one, and its build's header is still the one before the patch (2026-11-12, guest_files)
new_settings = text(os.path.join(wt, settings)) != text(os.path.join(src, settings)) or settings in changed
def settings_error(line):
    return new_settings and "in 'Settings'" in line and "no member named" in line
# the generated headers (ui.h, a64_decode.h, snx_settings.h) are the ones of the build of SRC. For another tree with a
# build of its own, that build can be of an older commit: 'undeclared' and 'file not found' that are not the patch's
# (2026-11-16, wt-test-ios). So ninja makes the .h and .inc of the CUSTOM_COMMAND rules in the build of that tree, and
# its flags point to them. Without ninja or without that build, the headers stay the ones of SRC
gen = False
build = os.path.join(wt, "build/macos")
if wt != src and any(p.endswith(".c") for p in changed) and os.path.exists(os.path.join(build, "build.ninja")):
    try:
        t = subprocess.run(["ninja", "-C", build, "-t", "targets", "all"], capture_output=True, text=True).stdout
        heads = [l.split(": ")[0] for l in t.splitlines() if l.endswith(": CUSTOM_COMMAND") and l.split(": ")[0].endswith((".h", ".inc"))]
        gen = bool(heads) and subprocess.run(["ninja", "-C", build] + heads, capture_output=True).returncode == 0
    except OSError:
        pass
bad = 0
for path in changed:
    if not path.endswith(".c"):
        continue
    e = commands.get(os.path.join(src, path))
    if not e:
        print("no compile command for %s: not checked" % path)
        continue
    a = shlex.split(e["command"]) if "command" in e else list(e["arguments"])
    a = [x for i, x in enumerate(a) if x not in ("-c", "-o") and not (i and a[i - 1] in ("-o", "-c"))]
    a = [x for x in a if not x.endswith(path)]
    a = [x.replace(src + "/src", wt + "/src") if x.startswith("-I" + src + "/src") else x for x in a]
    if gen:
        a = [x.replace(src + "/build/macos", build) if x.startswith("-I" + src + "/build/macos/") and "/openssl/" not in x else x
             for x in a]
    for extra in ([], ["-DSNX_IOS"]):
        r = subprocess.run(a + extra + ["-fsyntax-only", os.path.join(wt, path)], cwd=e["directory"],
                           capture_output=True, text=True)
        errs = [l for l in r.stderr.splitlines() if "error:" in l and not settings_error(l)][:3]
        if r.returncode and not errs:
            print("%s%s: only errors of settings that settings.txt adds, which the full build generates" %
                  (path, " (with SNX_IOS)" if extra else ""))
            continue
        if r.returncode:
            bad += 1
            print("%s%s does not compile:\n  %s" % (path, " (with SNX_IOS)" if extra else "", errs[0]))
            break
    else:
        print("%s compiles (macOS and SNX_IOS)" % path)
sys.exit(1 if bad else 0)

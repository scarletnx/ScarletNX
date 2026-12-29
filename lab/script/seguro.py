#!/usr/bin/env python3
# seguro.py: the guards of the option "Issues abertas" (plan issues-option.md revision 4, "Untrusted input"). The issue
# text comes from the public internet, and nothing of the game leaves the machine.
#   sensivel(text) -> [reasons]: a key line, a name with a game data extension, a path into a secret place. A user path
#                     in a pasted log is not a reason.
#   settings()     -> the path of a --settings file for Claude Code that denies the secret places to its read tools.
#   seguro.py --teste
import json, os, re, sys, tempfile

KEY_LINE = re.compile(r"^\s*[a-z0-9_]+\s*=\s*[0-9a-fA-F]{32,}\s*$", re.M)   # the format of prod.keys and title.keys
EXT = (".keys", ".nsp", ".nsz", ".xci", ".nca")
PLACES = ("/.config/", "/.ssh/", "/.local/share/scarletnx/", "/work/", "/recompiled/")
SPLIT = re.compile(r"[\s\"'`()\[\]{}<>]+")
# Claude Code applies the Read rules also to Grep and Glob. A deny rule wins over an allow rule
DENY = ["~/.config/**", "~/.ssh/**", "~/.local/share/scarletnx/**", "**/*.keys", "**/*.nca", "**/*.xci", "**/*.nsp",
        "**/*.nsz", "**/work/**"]


def sensivel(text):
    out = []
    if KEY_LINE.search(text or ""):
        out.append("a line in the format of a key file")
    for tok in SPLIT.split(text or ""):
        t = tok.rstrip(".,;:!?")
        if t.lower().endswith(EXT) and re.search(r"[A-Za-z0-9_-]\.[a-z]+$", t.lower()):
            out.append("a name with a game data extension: %s" % t[-60:])
        p = next((x for x in PLACES if x in "/" + t.lstrip("~")), None)
        if p:
            out.append("a path into a secret place (%s): %s" % (p, t[-80:]))
    return list(dict.fromkeys(out))


def settings():
    path = os.path.join(tempfile.gettempdir(), "snx-seguro-settings-%d.json" % os.getuid())
    data = {"permissions": {"deny": ["Read(%s)" % p for p in DENY]}}
    tmp = path + ".%d" % os.getpid()
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=1)
    os.replace(tmp, path)
    return path


def teste():
    assert sensivel("header_key = " + "0f" * 16 + "\n")
    assert any("extension" in r for r in sensivel("I put the file 0123abcd.nca. in the folder"))
    assert any(".ssh" in r for r in sensivel("cat ~/.ssh/id_ed25519"))
    assert any("work" in r for r in sensivel("see /home/a/ScarletNX/work/Game/exefs"))
    assert sensivel("[ 4.42] loaded /Users/someone/Library/Logs/x.log in 3 ms\n/home/u/snx/build/scarletnx") == []
    assert sensivel('int fd = open("/dev/null", O_RDONLY); /* NCA, XCI and .nca files */') == []
    d = json.load(open(settings()))
    assert "Read(~/.ssh/**)" in d["permissions"]["deny"] and "Read(**/work/**)" in d["permissions"]["deny"]
    print("seguro.py: teste OK")


if __name__ == "__main__":
    if sys.argv[1:] == ["--teste"]:
        teste()
    else:
        sys.exit("seguro.py --teste")

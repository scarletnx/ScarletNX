

def prs_abertos():
    """The issue numbers that an open PR names as #N, from `gh pr list` (cache prs.json, 1 h)."""
    path = os.path.join(CACHE, "prs.json")
    if not (os.path.exists(path) and time.time() - os.path.getmtime(path) < 3600):
        try:
            data = gh("pr", "list", "-R", REPO, "--state", "open", "--limit", "500", "--json", "number,title,body")
            os.makedirs(CACHE, exist_ok=True)
            json.dump(data, open(path + ".tmp", "w"))
            os.replace(path + ".tmp", path)
        except Exception as e:
            if not os.path.exists(path):
                raise
            print("issues.py: gh pr list: %s, the old cache" % e, file=sys.stderr)
    out = set()
    for p in json.load(open(path)):
        out |= {int(x) for x in re.findall(r"(?<![\w&])#(\d+)\b", (p.get("title") or "") + "\n" + (p.get("body") or ""))}
    return sorted(out)


def teste():
    import tempfile
    global CACHE
    CACHE = tempfile.mkdtemp(prefix="snx-issues-")
    lab = lambda *n: [{"name": x} for x in n]
    json.dump([{"number": 3, "title": "Old one", "body": "b3", "state": "OPEN", "labels": [], "updatedAt": "2026-01-01T00:00:00Z"},
               {"number": 5, "title": "Closed one", "body": "b5", "state": "CLOSED", "labels": [], "updatedAt": "2026-03-01T00:00:00Z"},
               {"number": 7, "title": "New one", "body": "text\n```\ncode\n```", "state": "OPEN",
                "labels": lab("platform: macos", "preview-effort: small"), "updatedAt": "2026-02-01T00:00:00Z"}],
              open(os.path.join(CACHE, "cache.json"), "w"))
    json.dump({"updatedAt": "2026-02-01T00:00:00Z", "comments": [{"author": "a%d" % k, "body": "c%d" % k} for k in range(12)]},
              open(os.path.join(CACHE, "c7.json"), "w"))
    json.dump([{"number": 9, "title": "Fix #7", "body": "See &#3; and issue#5"}], open(os.path.join(CACHE, "prs.json"), "w"))
    got = [(i["number"], labels(i)) for i in abertas()]
    assert got == [(7, "platform: macos,preview-effort: small"), (3, "")], got
    out = os.path.join(CACHE, "issue.md")
    texto(7, out)
    t = open(out).read()
    assert t.startswith("# #7: New one\n") and "```\ncode\n```" in t and "Labels: platform: macos" in t, t
    assert "### a1\n" not in t and "### a2\n" in t and "### a11\n" in t and "last 10 comments" in t, t
    assert prs_abertos() == [7], prs_abertos()
    try:
        texto(99, out)
        raise AssertionError("no error for #99")
    except RuntimeError:
        pass
    j = ["Pokémon Legends: Z-A", "0100F43008C44000"]
    assert fora({"title": "[vk] A depth texture copy refused on RADV", "labels": []}, "macos", j)
    assert fora({"title": "[vk] x", "labels": lab("platform: android")}, "macos", j)
    assert not fora({"title": "[macos, ios] x", "labels": lab("platform: ios")}, "macos", j)
    assert not fora({"title": "[gpu] x", "labels": []}, "macos", j)
    assert fora({"title": "[game] Echos of Wisdom has incorrect color values", "body": ""}, "macos", j)
    assert not fora({"title": "[game] Pokemon Legends Z-A crash", "body": ""}, "macos", j)
    assert not fora({"title": "[game] x", "body": "title id 0100f43008c44000"}, "macos", j)
    assert not fora({"title": "[game] x", "body": ""}, "macos", ["", ""])
    print("issues.py: teste OK")


def novo(a):
    """The new commands, or None for the old call RUN OUT [TARGET]."""
    if a[:1] == ["abertas"]:
        for i in abertas():
            print("%d\t%s\t%s\t%s" % (i["number"], i.get("updatedAt") or "", labels(i), " ".join(i["title"].split())))
    elif a[:1] == ["texto"] and len(a) == 3 and a[1].isdigit():
        texto(int(a[1]), a[2])
    elif a == ["prs-abertos"]:
        print("\n".join(map(str, prs_abertos())))
    elif a[:1] == ["usadas"] and len(a) == 2:
        r = usadas_no_plano(a[1])
        if r:
            print(r)
    elif a == ["--teste"]:
        teste()
    else:
        return None
    return 0


if __name__ == "__main__":
    if sys.argv[1:2] in (["abertas"], ["texto"], ["prs-abertos"], ["usadas"], ["--teste"]):
        try:
            if novo(sys.argv[1:]) is None:
                sys.exit("issues.py: abertas | texto N OUT | prs-abertos | usadas RUN | --teste")
            sys.exit(0)
        except Exception as e:
            print("issues.py: %s" % e, file=sys.stderr)
            sys.exit(1)
    try:
        main()
    except Exception as e:   # never stop the round
        print("issues.py: %s" % e, file=sys.stderr)

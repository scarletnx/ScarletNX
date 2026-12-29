def grep(text):
    r = subprocess.run(["git", "-C", src, "grep", "-n", "-F", text, "--", "src/*.c", "src/*.h", "src/**/*.c",
                        "src/**/*.h"], capture_output=True, text=True)
    out = []
    # logscan.c reads the log for --scan-log: it holds the text of the messages, and it never prints one
    # a Switch game runs only src/nx and src/common: on 2026-10-30 a Jamboree plan got 3DS files, which print a
    # message with the same text
    other = ("src/common/utilities/logscan.c:", "src/3ds/", "src/vita/", "src/gnuabi/", "src/agb/", "src/gui/", "src/multicall/")
    for hit in [h for h in r.stdout.splitlines() if not h.startswith(other)][:3]:
        path, num, rest = hit.split(":", 2)
        # M1344: only files that actually print the line's fixed text (a printf/fprintf/LOG in that line).
        # args.c:2 and args.h:2 hold the string but do not print it, so they are not places.
        if not re.search(r"printf|fprintf|\bLOG\b|\blog\b", rest, re.I):
            continue
        out.append((path, int(num)))
    return out


# the log lines worth locating: the runtime's own messages (memory, warnings, errors) and the last lines
wanted = [l for l in log if re.search(r"memory:|error|fail|warn|cannot|could not|refused|FATAL|unsupported", l, re.I)]
wanted += [l for l in log[-40:] if l.strip()]
# the objective on the Mac (objetivo.txt): a warning that must go away. Its log line comes first and alone: on
# 2026-10-29 the plan for an interpreted MME macro chose the descriptor set warning, the first line with "fail"
def _read(name):
    path = os.path.join(run, name)
    return open(path, encoding="utf-8", errors="replace").read().strip() if os.path.exists(path) else ""
goal, goal_line = _read("objetivo.txt"), _read("alvo-linha.txt") or _read("alvo.txt")
if goal == "aviso" and goal_line:
    wanted = [l for l in log if goal_line.split()[0] in l and _read("alvo.txt") in l][:1] or [goal_line]
# after a measure (etapa 6), each call that failed: its line becomes citable, and the code of that SVC is a place.
# On 2026-10-29 the only svcMapPhysicalMemory that failed (LimitReached) never reached the plan, made before the measure
vpath = os.path.join(run, "valores.txt")
failed = []
if os.path.exists(vpath):
    failed = [l.strip() for l in open(vpath, encoding="utf-8", errors="replace")
              if "probe:" in l and (re.search(r"-> [0-9a-f]+", l) and not re.search(r"-> 0( |$)", l)
                                    or "crash address" in l)]
# a failed result that a proven fact rules out ("LimitReached is not the cause", fatos.txt) is no place: on 2026-10-30
# the re-plan of the Mac's Z-A went back to the budget check from the only failed line, the LimitReached
_facts0 = open(os.path.join(run, "fatos.txt"), encoding="utf-8", errors="replace").read() \
    if os.path.exists(os.path.join(run, "fatos.txt")) else ""
_ruled = set(re.findall(r"(\w+) is not the cause", _facts0))
failed = [l for l in failed if not any("(%s)" % w in l for w in _ruled)]
wanted = [l for l in wanted if not any(w in l for w in _ruled)]
# the runtime's last line of each crash tells nothing about the cause (2026-10-30: 4 places of the Jamboree plan)
wanted = [l for l in wanted if "FATAL: The game crashed" not in l]
# the lines that each run prints at its start, on this host, failure or not: on 2026-10-30 three crash plans in a row
# (Z-A, Jamboree) went to the address-space line. They stay citable for a warning goal of their own
STARTUP = re.compile(r"memory: the task's address space|memory: \d+ KiB host pages|memory: no traps on this host|"
                     r"descriptor set \(.*\) is past this GPU's per-stage limits")
if goal != "aviso":
    wanted = [l for l in wanted if not STARTUP.search(l)]
# a hang locates no log line (2026-10-30: 17 places from the JIT lines of the exit and the startup lines): its places
# are the SVC handlers that the hang facts name, below
HANG = scan.get("outcome") == "hang" and bool(scan.get("hang"))
if HANG:
    failed, wanted = [], []
places, seen = [], set()
for l in failed[:6]:
    m = re.search(r"probe: svc([A-Za-z]+)", l)
    if not m or m.group(1) in seen:
        continue
    seen.add(m.group(1))
    for path, num in grep(m.group(1))[:3]:
        if "/svc/" in path or "/memory/" in path:
            places.append({"file": path, "line": num, "why": "the SVC that failed in the measure: " + l[:150]})
for line in wanted:
    frag = fragment(line)
    if not frag or frag in seen:
        continue
    seen.add(frag)
    hits = grep(frag)
    if not hits:
        # a value printed with %s stays in the fragment: "sm: ssl:s is not implemented, ..." (2026-10-29). Without the
        # words that look like a value (a ":" or "/" or "." inside the word), the longest piece is the format text
        alt = max((q.strip(" :,=-") for q in re.split(r"\S*\w[:/.]\w\S*", frag)), key=len, default="")
        hits = grep(alt) if len(alt) >= 18 else []
    if not hits or goal == "aviso":  # one goal line: the outer format alone hides the reason inside it
        # a message inside a message: "vulkan: shader H (stage 0) not translated: LDC size 4 index 0 addr 13" is
        # pipeline.c's "not translated: %s" around spirv_translate.c's "LDC size %u index %u addr %u" (2026-10-30).
        # Each piece between the numbers, alone
        text = re.sub(r"^\[\s*[\d.]+\]\s*", "", line).strip()
        # the inner reason comes last in the line, and it is the specific one: try it first
        for q in reversed(re.split(r"0x[0-9a-fA-F]+|\b[0-9a-fA-F]{8,}\b|\d+(?:\.\d+)?|[()\"%]|:\s", text)):
            q = q.strip(" :,=-")
            if len(q) >= 8 and q not in seen:
                seen.add(q)
                hits += grep(q)[:2]
    for path, num in hits:
        if all(not (p["file"] == path and abs(p["line"] - num) < CTX) for p in places):
            places.append({"file": path, "line": num, "why": "prints: " + line.strip()[:160]})
    if len(places) >= MAX_PLACES:
        break

# "sm: ssl:s is not implemented": the runtime can already have the interface under another name of the same family
# (ssl). SwIPC gives an interface more than one name ("is time:a, time:s"). On 2026-10-29 the plan saw only sm.c
m_sm = re.search(r"sm: (\S+) is not implemented", goal_line) if goal == "aviso" else None
if m_sm:
    base = m_sm.group(1).split(":")[0]
    r_sm = subprocess.run(["grep", "-rnE", r"^interface .* is ([^{]*[ ,])?%s(:[a-z0-9]+)?[ ,{]" % re.escape(base),
                           os.path.join(src, "src/nx/hle/services")], capture_output=True, text=True)
    for hit in r_sm.stdout.splitlines()[:2]:
        path, num, _ = hit.split(":", 2)
        places.append({"file": os.path.relpath(path, src), "line": int(num), "keep": True,
                       "why": "an interface that answers the name %s now. A name list such as \"is time:a, time:s\" "
                              "gives it more names" % base})
# "not translated: RED ebf9000000270406": a Maxwell opcode and its instruction word. The text is too short for the
# fragment search (2026-10-30, Arceus). The places are the opcode's cases in the translator: supported() and the emitter
m_op = re.search(r"not translated: ([A-Z][A-Z0-9_]{1,9}) ([0-9a-f]{16})\b", goal_line) if goal == "aviso" else None
if m_op:
    r_op = subprocess.run(["git", "-C", src, "grep", "-n", "case O_%s:" % m_op.group(1), "--", "src/nx/gpu/shader/"],
                          capture_output=True, text=True)
    w = int(m_op.group(2), 16)
    # the fields that global_atomic_opcode() reads, by its own code: RED has its size at bits 20-22 and its op at 23-25,
    # ATOM at 49-51 and 52-55. On 2026-10-30 a list of both made the plan read RED's op from ATOM's bits
    op_name = m_op.group(1)
    # M1296: ler sm53/<OPCODE>.html da copia local do manual e anexar tabela de campos, mantendo fields de reserva
    manual_fields = parse_sm53_manual(op_name, w)
    fields = {"RED": "size (bits 20-22) = %u, op (bits 23-25) = %u" % ((w >> 20) & 7, (w >> 23) & 7),
              "ATOM": "size (bits 49-51) = %u, op (bits 52-55) = %u" % ((w >> 49) & 7, (w >> 52) & 15)}
    fld_desc = manual_fields or fields.get(op_name, "")
    for hit in r_op.stdout.splitlines()[:3]:
        path, num, _ = hit.split(":", 2)
        places.append({"file": path, "line": int(num), "keep": True,
                       "why": "a case of O_%s in the translator. The instruction word is %016x%s" % (
                           op_name, w, (": " + fld_desc) if fld_desc else "")})
# the SVC that a proven fact shows refused ("svcMapPhysicalMemory ... -> 10801 (LimitReached)"): its handler is a place,
# found by a search with no model. On 2026-10-30 the Z-A on the iPhone had that fact 8 times, but the planner got only
# lines 1-120 of svc_mem.c (a hint file), so it cited ipc.c and the round stopped with no place
_svc_seen = set()
for _m in re.finditer(r"\bsvc([A-Z]\w+)\b[^\n]*->\s*([0-9a-f]+)\s*\((\w+)\)", _facts0):
    name, code, err = _m.groups()
    if code == "0" or name in _svc_seen:
        continue
    _svc_seen.add(name)
    r_svc = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^/\* svc%s([^A-Za-z0-9_]|$)" % name, "--", "src/nx/hle/svc/"],
                           capture_output=True, text=True)
    for hit in r_svc.stdout.splitlines()[:1]:
        path, num, _ = hit.split(":", 2)
        body = read_src(src, path) or []
        # the first function that is not static after the comment: the handler that svc.c calls
        at = next((k for k in range(int(num), min(len(body), int(num) + 40) + 1)
                   if re.match(r"^u32 svc_\w+\(", body[k - 1])), int(num))
        places.insert(0, {"file": path, "line": at, "keep": True,
                          "why": "a proven fact: svc%s returned %s (%s). This is the handler of that SVC" % (name, code, err)})
# SNX_PLAN_EXTRA="path:first-last ...": the places that the last plan cited outside its code, for one more question
# (Fernando, 2026-10-30, as in gen_patch.py). They come first, with their own lines
for _x in os.environ.get("SNX_PLAN_EXTRA", "").split():
    _m = re.match(r"(\S+):(\d+)-(\d+)$", _x)
    if _m and os.path.isfile(os.path.join(src, _m.group(1))):
        places.insert(0, {"file": _m.group(1), "line": int(_m.group(2)), "first": int(_m.group(2)),
                          "last": int(_m.group(3)), "asked": True, "why": "the last plan cited this code, outside its input"})
# the service commands that the game sent and no interface declares ("[undeclared] nn::gsv::IUserSession cmd 1402"):
# the runtime answered them with success and zeros. The place is the interface's .swipc declaration and the C code that
# makes the object. On 2026-11-01 a Switch 2 game aborted after such commands, and 2 rounds found "0 places", because
# the stand-in prints nothing that the fragment search could match. The newest 3 interfaces come first
_und = {}
for _l in log:
    _m = re.search(r"\[undeclared\] (\S+) cmd (\d+)", _l)
    if _m:
        _und.setdefault(_m.group(1), []).append(_m.group(2))
        _und[_m.group(1)] = _und.pop(_m.group(1))  # the newest goes to the end
_tp = os.path.join(run, "tentativas.txt")
_igual = igual_files(open(_tp, encoding="utf-8", errors="replace").read() if os.path.exists(_tp) else "")
# an image failure takes no [undeclared] places: on 2026-11-11 the Switch 2 game's white 3D scene had only the am and
# hid commands as kept places, so 7 rounds planned them (IGUAL each time), and the present path was not in the input
IMAGE = scan.get("outcome") in ("image wrong", "image differs")
for _iface in [] if IMAGE else list(_und)[::-1][:3]:
    # M703/M807: an interface whose handlers 2 IGUAL patches changed is not the cause
    _h0 = iface_handlers(src, _iface)
    if _h0 and _igual.get(_h0[0], 0) >= 2:
        continue
    _cmds = ", ".join(dict.fromkeys(_und[_iface]))
    _r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^interface %s( |\{)" % re.escape(_iface), "--", "src/*.swipc",
                         "src/**/*.swipc"], capture_output=True, text=True)
    _swipc = None
    for _hit in _r.stdout.splitlines()[:1]:
        _path, _num, _ = _hit.split(":", 2)
        _swipc = {"file": _path, "line": int(_num), "keep": True,
                          "why": "the game sent command(s) %s to %s, which this interface does not declare: the runtime "
                                 "answered success with zeros (the log's [undeclared] lines)" % (_cmds, _iface)}
        places.insert(0, _swipc)
    # the handlers of the interface, not the call of its _new(): on 2026-11-07 the C place was am.c:208, inside the
    # handler of another interface, and 14 generators of a Switch 2 pass said "the files do not show the cause"
    _h = iface_handlers(src, _iface)
    if _h:
        places.insert(1 if _swipc else 0, {"file": _h[0], "line": _h[1], "first": _h[1], "last": _h[2], "span": True, "keep": True,
                          "why": "the C handlers of %s (a new command of the interface gets its handler here)" % _iface})
        if _swipc:   # each one takes the other: a handler needs its declaration, and a declaration its handler
            _swipc["pair"], places[1]["pair"] = places[1], _swipc
# alvos.txt: the probe lines of the last 3 s of the log name what grew or waited, and the table names the code behind
# them. A death by memory has no failure line, and the plan went to lines that only print (2026-11-02, pass 9)
_alvos = []
_ap = os.path.join(os.path.dirname(os.path.abspath(__file__)), "alvos.txt")
if os.path.exists(_ap):
    for _l in open(_ap, encoding="utf-8"):
        _p = [x.strip() for x in _l.split("|")]
        if len(_p) == 3 and not _l.startswith("#"):
            _alvos.append((re.compile(_p[0]), _p[1].split(","), _p[2]))
_ts = [float(_m.group(1)) for _l in log if (_m := re.match(r"\[\s*([\d.]+)\]", _l))]
_tail = [_l for _l in log if (_m := re.match(r"\[\s*([\d.]+)\]", _l)) and _ts and float(_m.group(1)) >= _ts[-1] - 3]
_count = sorted(((sum(1 for _l in _tail if rx.search(_l)), fns, why) for rx, fns, why in _alvos), key=lambda x: -x[0])
_put = 0
for _n, _fns, _why in [x for x in _count if x[0]][:3]:
    for _fn in _fns:
        # "file:function" names one file: two files can define a static function with the same name (2026-11-21)
        _file, _, _fn = _fn.rpartition(":")
        _r = subprocess.run(["git", "-C", src, "grep", "-n", "-E", r"^[A-Za-z].*[ *]%s\(" % re.escape(_fn), "--"]
                            + ([_file] if _file else ["src/*.c", "src/**/*.c"]), capture_output=True, text=True)
        _hit = next((h for h in _r.stdout.splitlines() if not h.rstrip().endswith(";")), None)
        if _hit and not any(p.get("why", "").startswith("alvos.txt: %s()" % _fn) for p in places):
            _path, _num, _ = _hit.split(":", 2)
            places.insert(_put, {"file": _path, "line": int(_num), "keep": True,
                                 "why": "alvos.txt: %s(): %s (%d probe lines in the last 3 s of the log)" % (_fn, _why, _n)})
            _put += 1
# 2026-11-11 (white scene): an image failure prints no line, so the places came from the log's other lines. In the
# Switch 2 game's white 3D scene, 6 rounds planned the [undeclared] am and hid commands, and the planner wrote "this
# input does not show the mechanism". Its log had "vulkan: 945720 draws, 379341 skipped" (40%) and no line of a
# skip with a message. So the renderer's skip sites come first, the silent ones (no LOG in the 6 lines before) first
def skip_places(log, src, share=0.05, most=3):
    # 2026-11-11 (teoria sw2-shadows): with shadows=0 the skips are the depth-only passes into shadow maps, on purpose
    # (0 of 4059580 skipped with shadows=1, and the same white scene). They point at no cause
    if any(re.search(r"settings: .*\bshadows=0\b", l) for l in log[:400]):
        return []
    last = next((m for l in reversed(log) if (m := re.search(r"vulkan: (\d+) draws, (\d+) skipped", l))), None)
    if not last or int(last.group(1)) == 0 or int(last.group(2)) / int(last.group(1)) < share:
        return []
    n, k = int(last.group(1)), int(last.group(2))
    r = subprocess.run(["git", "-C", src, "grep", "-n", r"g_vk_skipped++", "--", "src/nx/gpu/vk/*.c"],
                       capture_output=True, text=True)
    out = []
    for hit in r.stdout.splitlines():
        path, num, _ = hit.split(":", 2)
        body = read_src(src, path) or []
        before = "\n".join(body[max(0, int(num) - 7):int(num) - 1])
        silent = "LOG" not in before
        out.append((not silent, {"file": path, "line": int(num), "keep": True,
                    "why": "a draw skip site%s: the log has %d of %d draws skipped (%.0f%%) in the image failure" % (
                        " with no log line (the log names no skip reason)" if silent else "", k, n, 100.0 * k / n)}))
    return [p for _, p in sorted(out, key=lambda x: x[0])[:most]]


places[:0] = (skip_places(log, src) if IMAGE else []) + category_places(src, analysis.get("category"))
hints = [] if HANG else sys.argv[4:]  # the category's suggested files, from the shell script
if HANG:   # only the SVC handlers, and the places that the last plan asked for (SNX_PLAN_EXTRA)
    places[:] = [p for p in places if p.get("asked")] + hang_places(scan, src)
for h in hints:
    if len(places) < MAX_PLACES + len(hints) and not any(p["file"] == h for p in places):
        places.append({"file": h, "line": 0, "why": "file that the category suggests"})
# a summary that names nn::audio: the audio service sources are places, with no check of the hints. On 2026-11-10 the
# plan of "loading stuck: nn::audio::detail::IAudioOut cmd 8" had only the am and hid files
if "nn::audio" in str(scan.get("signature") or ""):
    for _a in ("src/nx/hle/services/audio.c", "src/nx/hle/services/audio.swipc"):
        if os.path.isfile(os.path.join(src, _a)) and not any(p["file"] == _a for p in places):
            places.append({"file": _a, "line": 0, "why": "the audio service: the summary names nn::audio"})
# the files that a proven fact rules out: on 2026-10-30 the startup line "memory: no traps on this host" pulled own.c
# and 4 of its functions into the Mac's Z-A plan, and 4 measures had shown no GPU-owned range at the crash
RULED_FILES = {r"no GPU-owned range": "src/nx/memory/own.c"}
_out = {f for pat, f in RULED_FILES.items() if re.search(pat, _facts0)}
places[:] = [p for p in places if p["file"] not in _out and not p["file"].startswith("src/android/")]
# a function that a fact says is not the place ("layout_for() is not the place"): on 2026-10-30 three Z-A plans in a
# row went to layout_for, which never runs on the Mac
_ruled_fn = set(re.findall(r"(\w+)\(\) is not the place", _facts0))
places[:] = [p for p in places if not any(f + "()" in p["why"] for f in _ruled_fn)]
json.dump([{k: v for k, v in x.items() if k != "pair"} for x in places],   # pair: a cycle
          open(os.path.join(run, "locais.json"), "w"), ensure_ascii=False, indent=1)

C_WORDS = {"if", "for", "while", "switch", "return", "sizeof", "LOG", "case", "do"}



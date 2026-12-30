# parte 05 do aplica_melhoria.py (M1255): executada pelo aplica_melhoria.py no mesmo namespace, em ordem de nome.

def testes_antigos(files):
    """Plan part C, item 5: a change to testa-pipeline.sh also runs the testa-pipeline.sh of the base commit on the
    changed tree, so a change that removes or weakens a case fails. Another judge file needs no second run: the cases of
    the base commit are the cases of now. -> the failure as text, or None."""
    if "testa-pipeline.sh" not in files:
        return None
    base = BASE or "HEAD"   # worker mode: the main tree when this apply started, also after a cherry-pick in no_main
    velho = git("show", "%s:testa-pipeline.sh" % base).stdout
    if not velho.strip():
        return "os casos do commit base: sem testa-pipeline.sh em %s" % base
    p = os.path.join(HERE, ".testa-pipeline-base.sh")   # in HERE: the script finds its folder by its own path
    with open(p, "w", encoding="utf-8") as f:
        f.write(velho)
    os.chmod(p, 0o755)
    try:
        r = subprocess.run([p], capture_output=True, text=True, timeout=900)
    finally:
        os.remove(p)
    if r.returncode == 0:
        return None
    casos = re.findall(r"^FALHOU ([^:\s]+)", r.stdout, re.M)
    # no "testa-pipeline" in the text: melhorias-todas.sh (tipo_falha) counts that as a failure of the system
    return "os casos do commit base falham: %s" % (" ".join(casos) or "saida %d" % r.returncode)


def arquiva(md):
    """The feita and descartada entries go to their files (arquiva_melhorias.py). -> the files for git add."""
    arquiva_melhorias.arquiva(md)
    return [md] + [p for p in arquiva_melhorias.caminhos(md) if os.path.exists(p)]


def save_files(eid, ideia, files):
    """The arquivo: field of entry eid becomes FILES (M124), so that a later try uses them too."""
    with open(md + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        lines = open(md, encoding="utf-8").read().split("\n")
        e = next((x for x in parse(lines) if x["id"] == eid and x["ideia"] == ideia), None)
        if not e:
            return
        k = e["at"] + 1
        while k < len(lines) and lines[k].startswith("  - "):
            if lines[k].startswith("  - arquivo: "):
                lines[k] = "  - arquivo: %s (antes: %s)" % (", ".join(files), lines[k][len("  - arquivo: "):][:120])
                write(lines)
                return
            k += 1
        lines.insert(k, "  - arquivo: %s" % ", ".join(files))
        write(lines)


def save(eid, state, note, ideia=None):
    """The state or the tries of entry eid, in the file as it is now: the model takes minutes, and an entry that came in
    meanwhile was lost when the copy of the start went back (2026-11-03, two entries of the night)."""
    with open(md + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)   # melhorias.py of another pass can write at the same time
        lines = open(md, encoding="utf-8").read().split("\n")
        # the id and the idea: two entries had one id (M013), and the second stayed open after its commit (2026-11-03)
        e = next((x for x in parse(lines) if x["id"] == eid and (ideia is None or x["ideia"] == ideia)), None)
        if e:
            mark(lines, e, state, note)
            write(lines)
            if EXTERNA and not state:   # the whole reason, for the second prompt (externa.sh)
                os.makedirs(externa_dir(eid), exist_ok=True)
                open(os.path.join(externa_dir(eid), "erro-%s.txt" % note.split(" ")[0]), "w", encoding="utf-8").write(
                    re.sub(r"^\d+ \(a ultima: (.*)\)$", r"\1", note, flags=re.S) + "\n")
            if not state:
                arquiva_melhorias.arquiva(md, travado=True)   # an entry that went to decidir (mark): MELHORIAS-DECIDIR.md


def parts_of(text, files):
    """The lines "PART: path, path | change" of a split answer. -> [(files, change)]. Raises when the parts are fewer
    than 2, when a part has no file or more than 3, or when a file of FILES is in no part."""
    out = []
    for l in text.split("\n"):
        m = re.match(r"\s*PART:\s*(.*?)\s*\|\s*(.+)$", l)
        if m:
            fs = [f for f in valid_files(m.group(1), None) if f in files]
            if not 1 <= len(fs) <= 3:
                raise ValueError("a part with %d files of the entry: %s" % (len(fs), l[:120]))
            out.append((fs, m.group(2).strip()))
    sem = set(files) - {f for fs, _ in out for f in fs}
    if len(out) < 2 or sem:
        raise ValueError("%d parts, files in no part: %s" % (len(out), " ".join(sorted(sem))))
    return out


def divide(e):
    """Fernando, 2026-11-13: an entry with more than 3 files becomes 2 or more entries of 1 to 3 files, and each one works
    without the others. A model gives the parts (oc.em_cascata). With no answer that passes parts_of, one entry for each
    file. Before, the entry waited for a person ("divida a entrada"), and M967 waited the whole night.
    SNX_MELHORIA_DIVISAO: a file with the answer, in place of the model (testa-pipeline.sh). -> (parts, who)."""
    files = valid_files(e.get("arquivo", ""), None)
    if os.environ.get("SNX_MELHORIA_DIVISAO"):
        text, who = open(os.environ["SNX_MELHORIA_DIVISAO"], encoding="utf-8").read(), "SNX_MELHORIA_DIVISAO"
    else:
        import oc
        system = ("You split one entry of a list of changes to the scripts of a test pipeline. The entry names more files "
                  "than one change can take. Split it into 2 or more parts. Each part changes 1 to 3 of the files of the "
                  "entry. Each part must work and pass the tests without the other parts: keep a function and its "
                  "callers in the same part. Each file of the entry goes into a part. Answer only with one line for "
                  "each part, in this form:\nPART: path, path | the change of this part, in one sentence")
        user = "The entry:\n%s\nfiles: %s\nevidence: %s\nchange: %s%s" % (
            e["ideia"], ", ".join(files), e.get("evidencia", ""), e.get("mudanca", ""),
            "\nThe approach that the owner chose: " + e["decisao"] if e.get("decisao") else "")
        text, who = oc.em_cascata(LOCAL, system, user, check=lambda t: parts_of(t, files),
                                  claude_user=user + "\n\nRead the files with your tools before you split.",
                                  tools="Read,Grep,Glob", cwd=HERE, dirs=TREES)
    try:
        return parts_of(text or "", files), who
    except ValueError as ex:
        print("# aplica_melhoria: sem divisao do modelo (%s), uma entrada por arquivo" % ex, file=sys.stderr)
        return [([f], e.get("mudanca", "")) for f in files], "uma por arquivo"


def split_entry(e, parts, who):
    """The parts become open entries at the end of the list, and E becomes descartada. -> the new ids, or [] when E is
    no longer open (a worker split it before)."""
    with open(md + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        lines = open(md, encoding="utf-8").read().split("\n")
        x = next((y for y in parse(lines) if y["id"] == e["id"] and y["ideia"] == e["ideia"] and y["estado"] == "aberta"), None)
        if not x:
            return []
        campos = []   # the fields of E that each part keeps
        k = x["at"] + 1
        while k < len(lines) and lines[k].startswith("  - "):
            if not lines[k].startswith(("  - arquivo: ", "  - mudanca: ", "  - tentativas: ", "  - chave: ")):
                campos.append(lines[k])
            k += 1
        ids = [int(y) for p in [md] + arquiva_melhorias.caminhos(md) if os.path.exists(p)
               for y in re.findall(r"^- \*\*M(\d+)\*\*", open(p, encoding="utf-8").read(), re.M)]
        novos = list(range(max(ids or [0]) + 1, max(ids or [0]) + 1 + len(parts)))
        mark(lines, x, "descartada", "dividida em %s pelo pipeline, mais de 3 arquivos, divisao de %s" % (
            ", ".join("M%03d" % n for n in novos), who))
        while lines and not lines[-1].strip():
            lines.pop()
        for i, (n, (fs, mud)) in enumerate(zip(novos, parts), 1):
            outros = ", ".join("M%03d" % m for m in novos if m != n)
            lines += ["- **M%03d**, aberta: %s (parte %d de %d da M%03d)" % (n, x["ideia"], i, len(parts), x["id"])] + campos + [
                "  - arquivo: %s" % ", ".join(fs),
                "  - mudanca: %s (a mudanca toda da M%03d: %s)" % (mud, x["id"], x.get("mudanca", "")),
                "  - parte: %d de %d, junto com %s" % (i, len(parts), outros),
                "  - chave: %s:parte%d" % (x.get("chave", "M%03d" % x["id"]), i)]
        write(lines + [""])
    return novos


def autor():
    """Who wrote the patch, for the commit: an external AI by its name (R3), else the pipeline (the old form)."""
    return QUEM[0] if EXTERNA and QUEM[0].startswith("externo/") else "the pipeline"


def externa_recusa(e, files):
    """The reason why an external AI cannot do entry e, or "" (externa.sh, design R4 and E5)."""
    if e.get("dividir"):
        return "tem mais de 3 arquivos: divida a entrada antes (uma passada divide sozinha)"
    if any(NEW_PROBE.fullmatch(f) and not os.path.isfile(os.path.join(HERE, f)) for f in files):
        return "precisa de uma probe nova: so um modelo que le a arvore do ScarletNX a escreve"
    n = int((re.match(r"(\d+)", e.get("externa", "0")) or ["", "0"])[1])
    if (EXTERNA or EXTERNA_PROMPT) and n >= EXTERNA_MAX:   # also before the prompt, so no answer is lost
        return "ja teve %d tentativas externas" % n
    return ""


def de_volta_do_decidir(lines, n):
    """Entry n of MELHORIAS-DECIDIR.md back in MELHORIAS.md, with no "decidir (...):" head, for an external try (R4).
    -> the lines of MELHORIAS.md."""
    dec = os.path.join(os.path.dirname(os.path.abspath(md)), "MELHORIAS-DECIDIR.md")
    if not os.path.exists(dec):
        return lines
    t = open(dec, encoding="utf-8").read()
    m = re.search(r"(?ms)^- \*\*M%03d\*\*, .*?(?=^- \*\*M|\Z)" % n, t)
    if not m:
        return lines
    bloco = re.sub(r"\*\*, aberta: decidir \([^)]*\): ", "**, aberta: ", m.group(0), count=1)
    bloco = re.sub(r"\*\*, aberta: decidir: ", "**, aberta: ", bloco, count=1)
    open(dec, "w", encoding="utf-8").write(t[:m.start()] + t[m.end():])
    lines = lines + [l for l in bloco.rstrip("\n").split("\n")]
    write(lines)
    print("aplica_melhoria: M%03d volta do Decidir melhorias para a tentativa externa" % n)
    return open(md, encoding="utf-8").read().split("\n")


# 2026-11-08: a closed Terminal window (SIGHUP) killed a try with no undo, and left the patch of M174 in
# lib/experimentos.sh. As an exception, the signal goes through desfaz() below
def _sinal(n, _frame):
    raise SystemExit(128 + n)


for _s in (signal.SIGHUP, signal.SIGTERM):
    signal.signal(_s, _sinal)

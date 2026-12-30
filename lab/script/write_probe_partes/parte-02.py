for attempt in range(3):
    # abort if total time exceeds 15 minutes (900 seconds)
    if time.time() - _total_start > 15 * 60:
        break
    text, model = ask(prompt + (("\n\nThe last diff failed a check: %s. Give a corrected diff." % why) if why else ""),
                      left)
    if not text:
        break
    if re.match(r"\s*NONE\b", text) or ("```" not in text and re.search(r"\bNONE\b", text)):
        print("NONE: %s (%s)" % (" ".join(text.split())[:300], model.split("/")[-1]))
        sys.exit(3)
    m = re.search(r"```(?:diff)?\n(.*?)```", text, re.S)
    if not m:
        why = "no ```diff block"
        continue
    diff = m.group(1)
    fixed, _ = repair(diff, src)
    diff = fixed or diff
    why = checks(diff)
    print("# %s: %s" % (model.split("/")[-1], why or "passed"), file=sys.stderr)
    # the diff does not apply, even with -C1 (am.c:472 in 2026-11-10_201701): stop at once, no new try of 48 minutes
    if why and why.startswith("it does not apply"):
        break
    if why:
        continue
    # the saved probe: one line of context, so that it applies next to the others (2026-10-30)
    if git("apply", "--recount", os.path.join(run, "probe-auto.diff")).returncode:
        git("apply", "--recount", "-C1", os.path.join(run, "probe-auto.diff"))   # as checks() applied it
    saved = git("diff", "-U1").stdout
    git("checkout", "-q", "--", ".")
    name = "auto-" + datetime.datetime.now().strftime("%Y%m%d-%H%M")
    open(os.path.join(here, "probes", name + ".patch"), "w").write(saved)
    open(os.path.join(here, "probes", name + ".txt"), "w").write(
        "Written by %s on %s (write_probe.py, step 6b). Logs: %s.\nUse it for (%s).\n" % (
            model.split("/")[-1], datetime.date.today(), "; ".join(str(v) for v in needed)[:400], category))
    print(name)
    sys.exit(0)
print("no probe passed the checks: %s" % (why or "no model answered"))
sys.exit(1)

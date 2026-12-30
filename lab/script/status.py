#!/usr/bin/env python3
# status.py [INICIO] [WT_DIR] [MAIN_DIR] [OC_CHAMADAS]: status of the pass and workspace git status.
# Shows commits made, worker states/durations, top 3 failure causes, pipeline funnel,
# model scoreboard (last 24 h), and git status of logcls and ScarletNX workspaces.
import glob, os, re, subprocess, sys, time

RESULT = re.compile(r"^aplica_melhoria: M(\d+)(:?) ?(.*)$")


def classe(resto):
    return re.sub(r"\d+", "N", re.split(r"[:(]", resto, maxsplit=1)[0]).strip() or "?"


def fmt_duracao(secs):
    secs = int(max(0, secs))
    h, m, s = secs // 3600, (secs % 3600) // 60, secs % 60
    return f"{h}h{m:02d}m" if h > 0 else f"{m}m{s:02d}s" if m > 0 else f"{s}s"


def commits_da_passada(inicio, wt, main_dir):
    feitas = []
    for p in sorted(glob.glob(os.path.join(wt, "w*", "testes", "melhorias", "*-M*.log"))):
        m = re.match(r"(\d{4}-\d{2}-\d{2}_\d{6})-M(\d+)\.log$", os.path.basename(p))
        if not m or time.mktime(time.strptime(m.group(1), "%Y-%m-%d_%H%M%S")) < inicio:
            continue
        last = [l.rstrip("\n") for l in open(p, encoding="utf-8", errors="replace") if l.startswith("aplica_melhoria: M")]
        r = RESULT.match(last[-1]) if last else None
        if r and r.group(3).startswith("feita pelo pipeline"):
            feitas.append((m.group(2), r.group(3)))
    return feitas


def estado_workers(wt, now):
    workers = []
    for w_dir in sorted(glob.glob(os.path.join(wt, "w*"))):
        w_name = os.path.basename(w_dir)
        log = os.path.join(w_dir, "melhorias-todas.log")
        if not os.path.exists(log):
            continue
        lines = [l.rstrip("\n") for l in open(log, encoding="utf-8", errors="replace") if l.strip()]
        if not lines:
            continue
        cur_entry, state, t_start = "?", "inativo", os.path.getmtime(log)
        for l in reversed(lines):
            if "comeca" in l:
                m = re.search(r"\bM(\d+)\b", l)
                if m:
                    cur_entry = "M" + m.group(1)
                t_start = os.path.getmtime(log)
                state = "rodando"
                break
            elif "parou:" in l or "fim:" in l:
                state = "parado"
                break
        dur = fmt_duracao(now - t_start)
        workers.append(f"{w_name}: {cur_entry} ({state}, {dur})")
    return workers


def falhas_e_funil(inicio, wt, oc_path):
    falhas, tries = {}, 0
    testes_count = 0
    for p in sorted(glob.glob(os.path.join(wt, "w*", "testes", "melhorias", "*-M*.log"))):
        m = re.match(r"(\d{4}-\d{2}-\d{2}_\d{6})-M(\d+)\.log$", os.path.basename(p))
        if not m or time.mktime(time.strptime(m.group(1), "%Y-%m-%d_%H%M%S")) < inicio:
            continue
        tries += 1
        content = open(p, encoding="utf-8", errors="replace").read()
        if "testa-pipeline" in content or "ctest" in content or "OK " in content:
            testes_count += 1
        last = [l.rstrip("\n") for l in content.splitlines() if l.startswith("aplica_melhoria: M")]
        r = RESULT.match(last[-1]) if last else None
        resto = r.group(3) if r else "sem resultado"
        if not resto.startswith("feita pelo pipeline"):
            c = classe(resto)
            falhas[c] = falhas.get(c, 0) + 1

    geracoes = 0
    if os.path.exists(oc_path):
        desde = time.strftime("%Y-%m-%d\t%H:%M:%S", time.localtime(inicio))
        for line in open(oc_path, encoding="utf-8", errors="replace"):
            c = line.rstrip("\n").split("\t")
            if len(c) >= 5 and c[0] + "\t" + c[1] >= desde:
                geracoes += 1
    else:
        geracoes = tries

    top_falhas = sorted(falhas.items(), key=lambda x: x[1], reverse=True)[:3]
    return top_falhas, geracoes, testes_count


def placar_modelos(inicio_placar, oc_path):
    stats = {}
    if not os.path.exists(oc_path):
        return []
    desde = time.strftime("%Y-%m-%d\t%H:%M:%S", time.localtime(inicio_placar))
    for line in open(oc_path, encoding="utf-8", errors="replace"):
        c = line.rstrip("\n").split("\t")
        if len(c) < 5 or c[0] + "\t" + c[1] < desde:
            continue
        model, dur_str, res = c[2], c[3], c[4]
        try:
            dur = float(dur_str)
        except ValueError:
            dur = 0.0
        st = stats.setdefault(model, {"calls": 0, "ok": 0, "sem_uso": 0, "timeout": 0, "dur_sum": 0.0})
        st["calls"] += 1
        st["dur_sum"] += dur
        if res == "ok":
            st["ok"] += 1
        elif res == "sem-uso":
            st["sem_uso"] += 1
        elif "timeout" in res:
            st["timeout"] += 1

    linhas = []
    for model, st in sorted(stats.items(), key=lambda x: x[1]["calls"], reverse=True):
        med = st["dur_sum"] / st["calls"] if st["calls"] > 0 else 0.0
        linhas.append(f"- {model}: {st['calls']} chamadas, {st['ok']} ok, {st['sem_uso']} sem-uso, {st['timeout']} timeout, {med:.1f}s med")
    return linhas


def git_repo_status(path, name):
    if not os.path.exists(os.path.join(path, ".git")):
        return None
    r_stat = subprocess.run(["git", "-C", path, "status", "--porcelain"], capture_output=True, text=True)
    if r_stat.returncode != 0:
        return None
    dirty = [l for l in r_stat.stdout.splitlines() if l.strip()]
    r_branch = subprocess.run(["git", "-C", path, "status", "-sb"], capture_output=True, text=True)
    sb = r_branch.stdout.splitlines()[0] if r_branch.stdout.splitlines() else ""
    r_unpushed = subprocess.run(["git", "-C", path, "log", "@{u}..HEAD", "--oneline"], capture_output=True, text=True)
    unpushed = [l for l in r_unpushed.stdout.splitlines() if l.strip()] if r_unpushed.returncode == 0 else []
    r_stash = subprocess.run(["git", "-C", path, "stash", "list"], capture_output=True, text=True)
    stashes = [l for l in r_stash.stdout.splitlines() if l.strip()] if r_stash.returncode == 0 else []
    r_unmerged = subprocess.run(["git", "-C", path, "branch", "--no-merged"], capture_output=True, text=True)
    unmerged = [l.strip() for l in r_unmerged.stdout.splitlines() if l.strip()] if r_unmerged.returncode == 0 else []

    res = [f"[{name}] {sb}"]
    if dirty:
        res.append(f"  uncommitted ({len(dirty)}): " + ", ".join(l[:40] for l in dirty[:5]))
    if unpushed:
        res.append(f"  unpushed ({len(unpushed)}): " + "; ".join(unpushed[:3]))
    if unmerged:
        res.append(f"  unmerged branches ({len(unmerged)}): " + ", ".join(unmerged[:4]))
    if stashes:
        res.append(f"  stashes ({len(stashes)}): " + "; ".join(stashes[:3]))
    if not dirty and not unpushed and not unmerged and not stashes:
        res.append("  limpo (sem mudancas, sem unpushed, sem stashes)")
    return res


def git_section(main_dir):
    linhas = ["## Git"]
    dirs = [(main_dir, "logcls")]
    extra = os.environ.get("SNX_GIT_EXTRA_DIRS")
    if extra:
        for item in extra.split(","):
            if ":" in item:
                p, n = item.split(":", 1)
                dirs.append((p, n))
    else:
        dirs.extend([
            (os.path.expanduser("~/Documents/ScarletNX"), "ScarletNX"),
            (os.path.expanduser("~/Documents/ScarletNX/lab/main"), "ScarletNX (main)"),
        ])
    seen_git = False
    for p, name in dirs:
        info = git_repo_status(p, name)
        if info:
            seen_git = True
            linhas.extend(info)
    if not seen_git:
        linhas.append("- nenhum repositorio acessivel")
    return linhas


def main():
    now = time.time()
    inicio = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].isdigit() else int(now - 86400)
    wt = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("SNX_MELHORIA_WT", os.path.expanduser("~/Documents/ScarletNX/lab/script-wt"))
    main_dir = sys.argv[3] if len(sys.argv) > 3 else os.path.dirname(os.path.abspath(__file__))
    oc_path = sys.argv[4] if len(sys.argv) > 4 else os.environ.get("SNX_OC_CHAMADAS", os.path.join(main_dir, "oc-chamadas.tsv"))

    feitas = commits_da_passada(inicio, wt, main_dir)
    top_falhas, geracoes, testes_count = falhas_e_funil(inicio, wt, oc_path)
    workers = estado_workers(wt, now)
    scoreboard = placar_modelos(now - 86400, oc_path)
    git_sec = git_section(main_dir)

    print(f"# Status da Passada ({time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(now))})")
    print(f"- Commits ({len(feitas)}): " + (", ".join(f"M{i}" for i, _ in feitas) if feitas else "nenhum"))
    print("- Workers: " + (", ".join(workers) if workers else "nenhum"))
    print("- Falhas mais comuns: " + ("; ".join(f"{k} ({v})" for k, v in top_falhas) if top_falhas else "nenhuma"))
    print(f"- Funil: {geracoes} geracoes, {testes_count} testes, {len(feitas)} commits")
    print("\n## Modelos (ultimas 24 h)")
    if scoreboard:
        for s in scoreboard:
            print(s)
    else:
        print("- sem chamadas nas ultimas 24 h")
    print()
    for g in git_sec:
        print(g)


if __name__ == "__main__":
    main()

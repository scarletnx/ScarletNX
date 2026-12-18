#!/usr/bin/env python3
# commit_patch.py RUN_DIR REPO MODEL RESULT REVIEW TARGET
# Commits RUN_DIR/patch.diff, after the judge and the opencode reviewer accepted it, to the local branch
# main of ScarletNX in its tree ~/Documents/ScarletNX/lab/main, or to branch script when REPO is lab/script (Fernando, 2026-12-17). (Fernando, 2026-10-30: "if it works, save it in a commit, and
# we open the PR together"). It never pushes. The signing key is in 1Password: when it is locked, the commit fails,
# and this script does not turn signing off. It undoes the apply and prints PENDENTE; the diff stays in aceitos/.
# Prints one line: COMMIT <sha> <subject>, or PENDENTE: <reason>.
# SNX_COMMIT_ASSUNTO and SNX_COMMIT_CORPO (files, from issue_commit.sh) replace the text of the subject (the [area] stays
# in front) and the whole body. The title ID filter runs on both.
# M1303 and M1304: the body names the cell (SNX_SW2) and the runs. After the commit, problemas.py exige writes the
# other cells that the commit must run on into verificar.tsv.
# SNX_COMMIT_ASSINATURA (text, from etapas/auto.sh): the signature of a queue candidate (its .assin). It replaces the
# signature of scan.json, which is the failure of the round and can be another failure (Fernando, 2026-11-07).
import os, re, subprocess, sys, tempfile

run, repo, model, result, review, target = sys.argv[1:7]
WT = os.environ.get("SNX_COMMIT_WT") or os.path.expanduser("~/Documents/ScarletNX/lab/main")  # the env: for a test
BRANCH = os.environ.get("SNX_COMMIT_BRANCH") or "main"
# branch-alvo-<target>.conf, one line "BRANCH WORKTREE": the branch of a Conductor workspace, so that each accepted
# patch is a commit there (Fernando, 2026-10-31: "the tests add code to the workspace's branch"). The env wins
_conf = os.path.join(os.path.dirname(os.path.abspath(__file__)), "branch-alvo-%s.conf" % target)
if not os.environ.get("SNX_COMMIT_BRANCH") and os.path.exists(_conf):
    _parts = open(_conf).read().split()
    if len(_parts) >= 2:
        BRANCH, WT = _parts[0], os.path.expanduser(os.path.expandvars(_parts[1]))
# the repo of the pipeline (lab/script) commits on its branch script, never on main (Fernando, 2026-12-17). ScarletNX code
# goes to main of lab/main, as above
_SCRIPT_GIT = os.path.realpath(os.path.expanduser("~/Documents/ScarletNX/lab/script/.git"))
if not os.environ.get("SNX_COMMIT_BRANCH") and os.path.realpath(os.path.join(repo, subprocess.run(
        ["git", "-C", repo, "rev-parse", "--git-common-dir"], capture_output=True, text=True).stdout.strip())) == _SCRIPT_GIT:
    BRANCH, WT = "script", os.path.expanduser("~/Documents/ScarletNX/lab/script")
# the worktree must belong to REPO: on 2026-10-30 a test with a scratch repo left wt-commits in that repo
if os.path.exists(os.path.join(WT, ".git")):
    _mine = subprocess.run(["git", "-C", WT, "rev-parse", "--git-common-dir"], capture_output=True, text=True).stdout.strip()
    _repo = subprocess.run(["git", "-C", repo, "rev-parse", "--git-common-dir"], capture_output=True, text=True).stdout.strip()
    if os.path.realpath(os.path.join(WT, _mine)) != os.path.realpath(os.path.join(repo, _repo)):
        print("PENDENTE: %s is a worktree of another repository" % WT)
        sys.exit(0)


def checked_out_in(branch, cwd):
    # the worktree path that has BRANCH checked out, or None
    path = None
    for line in subprocess.run(["git", "-C", cwd, "worktree", "list", "--porcelain"],
                               capture_output=True, text=True).stdout.splitlines():
        if line.startswith("worktree "):
            path = line[len("worktree "):]
        elif line == "branch refs/heads/" + branch:
            return path
    return None


# BRANCH checked out in another worktree (apple, in wt-apple): WT takes it detached, the commit goes there, and
# BRANCH moves to it by a fast-forward. A branch cannot be checked out twice, and this never touches that worktree's files
ELSEWHERE = checked_out_in(BRANCH, repo)
DETACHED = bool(ELSEWHERE) and os.path.realpath(ELSEWHERE) != os.path.realpath(WT)


def git(*args, cwd=WT, timeout=120):
    return subprocess.run(["git", "-C", cwd] + list(args), capture_output=True, text=True, timeout=timeout)


def read(name):
    p = os.path.join(run, name)
    return open(p, encoding="utf-8", errors="replace").read().strip() if os.path.exists(p) else ""


def done(line):
    print(line)
    sys.exit(0)


if not os.path.exists(os.path.join(WT, ".git")):
    base = git("rev-parse", "HEAD", cwd=repo).stdout.strip()  # the base of the rounds (main), so the diffs apply
    exists = git("rev-parse", "--verify", "-q", BRANCH, cwd=repo).returncode == 0
    if DETACHED:
        r = git("worktree", "add", "--detach", WT, BRANCH, cwd=repo)
    else:
        r = git("worktree", "add", WT, BRANCH, cwd=repo) if exists else git("worktree", "add", "-b", BRANCH, WT, base, cwd=repo)
    if r.returncode:
        done("PENDENTE: worktree: " + r.stderr.strip()[-200:])
if git("status", "--porcelain", "--untracked-files=no").stdout.strip():
    done("PENDENTE: %s has changes that are not committed" % WT)
if DETACHED:
    # WT is clean (checked above), so moving it to the tip of BRANCH loses nothing
    r = git("checkout", "-q", "--detach", BRANCH)
    if r.returncode:
        done("PENDENTE: could not move %s to %s: %s" % (WT, BRANCH, r.stderr.strip()[-200:]))
elif git("symbolic-ref", "-q", "--short", "HEAD").stdout.strip() != BRANCH:
    # a workspace checks out its own branch, and a commit there must go on BRANCH, not on what a person checked out
    done("PENDENTE: %s is not on the branch %s" % (WT, BRANCH))
# a branch behind the base of the rounds (main moved, the branch has none of its own commits since): fast-forward it
# first, or the patch, made on the new main, does not apply. A fast-forward makes no commit, so no signature
_base = git("rev-parse", "HEAD", cwd=repo).stdout.strip()
if not DETACHED and _base and git("merge-base", "--is-ancestor", "HEAD", _base).returncode == 0 and \
        git("rev-parse", "HEAD").stdout.strip() != _base:
    r = git("merge", "-q", "--ff-only", _base)
    if r.returncode:
        done("PENDENTE: the fast-forward of %s to %s failed: %s" % (BRANCH, _base[:8], r.stderr.strip()[-200:]))

diff = os.path.join(run, "patch.diff")
# --recount like the tester: the hunk counts of the models are often wrong (LICOES.md, 2026-10-29)
r = git("apply", "--recount", "--index", diff)
if r.returncode:
    # M1214: a model diff often has a context line that moved. One try with 1 line of context, like the tester, before PENDENTE
    r2 = git("apply", "--recount", "-C1", "--index", diff)
    if r2.returncode == 0:
        print("commit_patch: git apply falhou (%s), e aplicou com -C1" % r.stderr.strip()[-120:].replace("\n", " "))
    else:
        done("PENDENTE: the patch does not apply on %s, also with -C1: %s" % (BRANCH, r.stderr.strip()[-200:]))

files = [l[6:] for l in open(diff, encoding="utf-8", errors="replace").read().split("\n") if l.startswith("+++ b/")]
AREAS = [("src/nx/gpu/shader", "shader"), ("src/nx/gpu/vk", "vk"), ("src/nx/gpu", "gpu"), ("src/nx/hle/services", "hle"),
         ("src/nx/hle/kernel", "kernel"), ("src/nx/hle/svc", "hle"), ("src/nx/memory", "memory"),
         ("src/common/cpu", "recompiler"), ("src/nx/runtime", "runtime"), ("src/gui", "gui")]
area = next((a for p, a in AREAS if files and files[0].startswith(p)), "runtime")

goal = read("objetivo.txt") or "falha"
platform = {"macos": "macOS", "sim": "the iOS simulator"}.get(target, "iOS")
SW2 = os.environ.get("SNX_SW2") == "1"
if SW2:
    platform += " (Switch 2)"
CELL = target + ("-sw2" if SW2 else "")
# M1304: the runs of the game with the patch (CLAUDE.md: the commit tells what you ran). jogo.sh writes the first run,
# repete_tarde the 2 more for a verdict of one run, and the fps objective its own runs
RUNS = sum(1 for f in os.listdir(run) if re.fullmatch(r"jogo-com-patch(-\d+)?\.log|fps-patch-\d+\.log", f))
# a title ID is no better than a name in a commit (CLAUDE.md, Git)
def clean(t):
    return re.sub(r"\b0[14][0-9A-Fa-f]{14}\b", "the game", t)
line = clean(read("alvo-linha.txt") or read("alvo.txt"))
short = re.sub(r"\b[0-9a-f]{8,}\b", "", line.split("] ", 1)[-1] if line.startswith("[") else line)
short = re.sub(r"\s+", " ", re.sub(r"\(\s*\)", "", short)).strip()
if goal == "aviso" and len(short) > 40 and ": " in short:
    short = short.rsplit(": ", 1)[1]  # "vulkan: shader (stage 4) not translated: FP64 ..." gives "FP64 ..."
if goal == "aviso":
    subject = '[%s] Stop the warning "%s"' % (area, short)
    what = 'On %s, the runtime printed this warning:\n"%s"' % (platform, line)
    seen = "The game ran with the patch, and the warning did not show."
else:
    sig = clean(os.environ.get("SNX_COMMIT_ASSINATURA") or str(re.search(r'"signature":\s*"([^"]*)"', read("scan.json")).group(1)
                    if re.search(r'"signature":\s*"([^"]*)"', read("scan.json")) else "a failure"))
    sig = re.sub(r"\s+in the game\b.*", "", sig)
    subject = "[%s] Fix %s" % (area, sig)
    what = "On %s, the game stopped with this failure: %s." % (platform, sig)
    seen = "The game ran with the patch, and the failure changed or went away."
if len(subject) > 72:
    subject = subject[:69].rstrip() + '..."' if goal == "aviso" else subject[:72]
verdict = {"aviso": "the warning went away", "fps": "the frame rate got better"}.get(
    goal, "the run with the patch was better than the run without it") \
    if result.startswith("MELHOROU") else "the failure changed"
if "pico do footprint" in result:   # the measure of veredito.py (2026-11-03): the game can still die
    verdict = "the peak footprint before the death of the base fell by 100 MiB or more"
reviewer = re.search(r"\(([^()]*)\)\s*$", review)
body = "\n\n".join([
    what,
    "The patch changes %s." % ", ".join(files),
    "Verified on %s: the build and ctest passed. The game ran %d time(s) with the patch. %s The judge said that %s."
    % (platform, RUNS, seen, verdict),
    "The model %s wrote the patch. The reviewer models %s approved it:\n%s"
    % (model.split("/")[-1], reviewer.group(1) if reviewer else "(unknown)", clean(review)),
    "This commit came from the logcls pipeline (round %s). Read it again before a PR. Before the PR, the commit must "
    "also run on the other cells that it changes (problemas.py verifica)." % os.path.basename(run),
])
if os.environ.get("SNX_COMMIT_ASSUNTO"):
    subject = "[%s] %s" % (area, clean(" ".join(open(os.environ["SNX_COMMIT_ASSUNTO"], encoding="utf-8").read().split())))
if os.environ.get("SNX_COMMIT_CORPO"):
    body = clean(open(os.environ["SNX_COMMIT_CORPO"], encoding="utf-8").read().strip())
with tempfile.NamedTemporaryFile("w", delete=False, suffix=".txt") as f:
    f.write(subject + "\n\n" + body + "\n")
try:
    r = git("commit", "-q", "-F", f.name, timeout=90)
    err = r.stderr.strip() if r.returncode else ""
except subprocess.TimeoutExpired:
    err = "the commit waited more than 90 s (1Password locked?)"
os.unlink(f.name)
if err:
    git("reset", "-q", "--hard", "HEAD")
    done("PENDENTE: the commit failed, the signing key may be locked: " + err[-200:])
sha = git("rev-parse", "HEAD").stdout.strip()
if DETACHED:
    r = git("merge", "--ff-only", sha, cwd=ELSEWHERE)
    if r.returncode:
        done("PENDENTE: commit %s is on %s (detached), and %s did not fast-forward to it: %s"
             % (sha[:9], WT, BRANCH, r.stderr.strip()[-200:]))
# M1303: the other cells that this commit must run on before a PR. problemas.py verifica reads verificar.tsv against the
# base runs of the next passes, which have this commit in their base
subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "problemas.py"), "exige",
                sha, CELL] + files, capture_output=True, timeout=30)
done("COMMIT %s %s" % (sha[:9], subject))

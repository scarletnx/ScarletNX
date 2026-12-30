#!/usr/bin/env python3
# aplica_melhoria.py MELHORIAS_MD [--escolhe] [--id N] [--categoria X] [--pula N,...]: after melhorias.py, the pipeline implements one open entry by itself
# (Fernando, 2026-11-02: "deixa o script mesmo implementar as melhorias"). It takes the oldest open entry, asks a model
# for a unified diff of the files that the entry names, applies it, checks the syntax, runs testa-pipeline.sh, and
# commits only when every case passes. Otherwise it restores the files and counts the try in the entry: after 2 tries
# the entry waits for a person. An entry whose idea starts with "decidir" is a decision of Fernando, never a patch.
# --escolhe: print the entry that a run would take, and change nothing (for testa-pipeline.sh).
# --categoria X: only the entries of category X (iOS, MacOS, SW2, Simulador, Mini, Script; categoria.py).
# --id N: take entry MN (open, not a decision, with files), also after 2 tries (option 8 of the menu, 2026-11-06).
# An entry with more than 3 files is split into entries of 1 to 3 files, and the run ends there (divide, 2026-11-13).
# --pula N,N...: do not take these entries (melhorias-todas.sh: their files have changes of another session).
# When the model answers that the change belongs in other files of the folder (MOVE:), the entry gets those files and
# the model is asked again with them (M124). Before, 7 entries of 2026-11-06 were discarded for that reason.
# One run at a time: testes/.aplica-melhoria.lock (a round and option 8 can start it together).
# The patch and the review: the order of the other steps (Fernando, 2026-11-06, oc.em_cascata). First the free online
# models of opencode, then LOCAL, with only the text of the files. Claude is the last one (Sonnet, then Opus, oc.CLAUDE),
# with its tools in the folder.
# Before 2026-11-06 only Opus answered (Fernando, 2026-11-04: "sempre o Opus").
# A SKIP or a MOVE comes only from Claude: from the other models it is no answer, and the next model answers.
# Env: SNX_MELHORIA_PATCH (a diff file in place of the model),
# SNX_MELHORIA_RESPOSTA (a file with the blocks of an answer, in place of the model).
# Worker mode (melhorias-paralelo.sh, plan melhorias-3workers, 2026-11-13): SNX_MELHORIA_WORKER names the worker, and this
# file runs in its git worktree. SNX_MELHORIA_MAIN is the main tree, with the claims (testes/claims). The pick takes only
# an entry whose files no other worker holds. Its commit goes to the main tree by a fast-forward, one worker at a time
# (testes/.melhorias-integra.lock), and only after testa-pipeline.sh passed on top of the main tree of that moment.
# Then the list of the main tree gets its commit there.
# The judge (the automatic-session plan, part C, decision D3 of 2026-11-15): the GATE files, this file, a .md file and a
# file outside logcls (FORA_OK) change only by a patch of Claude (juiz_ok). Such an entry goes to Claude directly, and
# Sonnet reviews a judge change of Opus, Opus one of Sonnet. A change to testa-pipeline.sh also runs the cases of the
# base commit (testes_antigos). Env: SNX_MELHORIA_QUEM, the model of SNX_MELHORIA_RESPOSTA (the self-test).
# Prints one line, which the caller puts in the round report. It never stops the round.
import contextlib, fcntl, glob, hashlib, os, re, shutil, signal, subprocess, sys, tempfile, time, traceback

HERE = os.path.dirname(os.path.abspath(__file__))
LOCAL = os.environ.get("SNX_MELHORIA_LOCAL", "qwen3.8:27b")
sys.path.insert(0, HERE)
import arquiva_melhorias  # noqa: E402
# M1039: "aplica_melhoria.py --escolhe" took the option as the list and made the lock "--escolhe.lock" in the cwd
if len(sys.argv) < 2 or sys.argv[1].startswith("-") or not os.path.isfile(sys.argv[1]):
    sys.exit("uso: aplica_melhoria.py MELHORIAS_MD [--escolhe] [--id N] [--categoria X] [--pula N,...]")
md = os.path.abspath(sys.argv[1])
only_pick = "--escolhe" in sys.argv[2:]
_ida = sys.argv.index("--id") if "--id" in sys.argv else -1
only_id = int(sys.argv[_ida + 1].lstrip("Mm")) if _ida > 0 and len(sys.argv) > _ida + 1 else None
_ica = sys.argv.index("--categoria") if "--categoria" in sys.argv else -1
only_cat = sys.argv[_ica + 1].lower() if _ica > 0 and len(sys.argv) > _ica + 1 else None
_ipu = sys.argv.index("--pula") if "--pula" in sys.argv else -1
pula = {int(x.lstrip("Mm")) for x in sys.argv[_ipu + 1].split(",") if x} if _ipu > 0 and len(sys.argv) > _ipu + 1 else set()
MAX_TRIES = 2
MAX_TRIES_CASO = 3   # Fernando, 2026-11-20: an entry whose last try failed on the new case (step 4) gets one try more
CASO_FALHOU = re.compile(r"a ultima: .*(o caso nao tem a forma|caso novo)")


# M1255: o resto do aplicador esta em aplica/parte-NN.py. Cada parte roda aqui no mesmo namespace,
# entao as variaveis globais e o 'global BASE' funcionam como antes.
for _parte in sorted(glob.glob(os.path.join(HERE, "aplica", "parte-*.py"))):
    with open(_parte, encoding="utf-8") as _f:
        exec(compile(_f.read(), _parte, "exec"), globals())

def main():
    # the state of the entries is committed at the end of every run, whatever the run did (2026-12-11: a passada of 34
    # tries left the lists dirty). A run with nothing changed commits nothing
    try:
        _main()
    finally:
        commit_estado("%d tentativa(s)" % TRIES[0] if TRIES[0] else "sem tentativa")


def _main():
    global BASE
    _r = _main_setup()
    if _r is None:
        return
    e, tries = _r
    TRIES[0] = tries
    files = files_of(e)
    _v = _main_valida(e, files)
    if _v is None:
        return
    files, caso, com_caso = _v
    _t = _main_tenta(e, files, caso, com_caso, tries)
    if _t is None:
        return
    diff, _w = _t
    why, touched, cota = _main_aplica_patch(e, files, diff, caso, com_caso)
    if why and EXTERNA and why.startswith("revisao: sem resposta"):   # R7: no try, the same answer runs again later
        print("aplica_melhoria: M%03d: nenhum revisor respondeu, rode a mesma resposta de novo depois" % e["id"])
        return
    if why and cota:   # plan part C, item 10: no review for the Claude limit is not a try of the entry
        print("aplica_melhoria: M%03d: o Claude esta sem cota (%s), fica para outra passada" % (e["id"], cota))
        return
    if why:
        why = " ".join(why.split())   # one line in MELHORIAS.md
        save(e["id"], None, "%d (a ultima: %s)" % (tries + 1, why), e["ideia"])
        print("aplica_melhoria: M%03d: desfeito, %s" % (e["id"], why))
        return
    _main_commit(e, files, diff, touched, why, cota)
# 2026-11-08: a closed Terminal window (SIGHUP) killed a try with no undo, and left the patch of M174 in
# lib/experimentos.sh. As an exception, the signal goes through desfaz() below
def _sinal(n, _frame):
    raise SystemExit(128 + n)


for _s in (signal.SIGHUP, signal.SIGTERM):
    signal.signal(_s, _sinal)
try:
    main()
except BaseException as ex:   # also a timeout of checks() and a Ctrl+C (M364)
    desfaz()
    if isinstance(ex, KeyboardInterrupt):   # a Ctrl+C: one line, not a traceback (2026-11-08)
        print("aplica_melhoria: parado com Ctrl+C, o patch foi desfeito")
        sys.exit(130)
    if not isinstance(ex, Exception):
        raise
    # M1263: the file and the line of the error, so that the next "embedded null byte" names its call
    _tb = traceback.extract_tb(ex.__traceback__)
    print("aplica_melhoria: erro: %s%s" % (str(ex)[:200], " (%s:%d)" % (os.path.basename(_tb[-1].filename), _tb[-1].lineno)
                                             if _tb else ""))

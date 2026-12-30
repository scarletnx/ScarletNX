#!/bin/bash
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio mini-pr "$(cd "$(dirname "$0")" && pwd)" "$@"; }
# mini-pr.sh PR MAIN: the test of one pull request on the mini-server (Fernando, 2026-11-04). With PR "base", only step 1. snx-etapas.sh --pr copies
# it with the PR diff (results/prs/inbox/pr<PR>.diff) and starts it with nohup. It runs in ~/lab/scarletnx, in the
# snx-play image, in the tree src/main (the main of the Mac, that pr_mini pushes). mini-prepara.sh makes what is missing.
#   1. the base, one time for each MAIN: the build, ctest, the recompile of Z-A when its .abi is older than SNX_ABI,
#      and three game runs (results/prs/base-<MAIN>/run.log, run2.log, run3.log)
#   2. the PR diff on MAIN: the build, ctest (a new failure is one that passes in the base) and one game run, only when
#      the PR changes src/, cmake/ or CMakeLists.txt (a PR without code is a control of the noise, and gets no game verdict).
#      Three game runs too: the HD 520 loses the GPU device in about half of the runs, with or without a PR (M102)
# The game runs headless for 120 s with a new save, with the menu script that reaches the first cutscene. The save
# goes back at the end, and the tree goes back to its commit. Out: results/prs/pr<PR>-<MAIN>/ with teste.txt (the first
# line is PASSOU or FALHOU, as snx-etapas.sh writes it), build.txt, ctest.txt, run.log, and DONE at the end.
set -uo pipefail
N=$1 MAIN=$2
R=/home/odntht/lab/scarletnx T=$R/src/main P=$R/results/prs ID=0100F43008C44000
WORK=$R/data/.local/share/scarletnx/work/Game   # the extracted Z-A (mini-prepara.sh)
G=$R/data/.local/share/scarletnx/recompiled/$ID SV=$R/data/.local/share/scarletnx/recompiled/$ID/${ID}_data/save
B=$P/base-$MAIN O=$P/pr$N-$MAIN D=$P/inbox/pr$N.diff
ARGS="--seconds=120 --press_len=300 --script=15000:1,20000:8000,25000:1,30000:8000,35000:8000,40000:1"
# one test at a time: a test whose Mac side stopped keeps its nohup run here, with the tree, the box and $O.
# pr_mini checks the lock before it starts us. This exit, before rm, keeps the first test intact in a race
exec 9> "$R/mini-pr.lock"
flock -n 9 || { echo "a test already runs"; exit 1; }
rm -rf "$O"; mkdir -p "$O" "$B"
fim() { printf '%s\n' "$*" >> "$O/teste.txt"; echo DONE > "$O/DONE"; exit 0; }
livre() { df -BG --output=avail "$R" | tail -1 | tr -dc 0-9; }
# SNX_NO_WW=1: with write tracking on, main 60733c7f loses the GPU device on the HD 520 (Mesa 25.0.7 ANV) right after
# the first present, in 2 of 2 runs. With it off, the same main runs the 120 s (2026-11-04, base-60733c7f/run*.log)
# --memory: the mini-server has 7 GB and runs other services. On 2026-12-17 a build with -j4 took all of it, and the
# machine stopped to answer. The box gets 4 GB, with no swap of its own, and the build 2 jobs
box() { docker run --rm --name "snx-prs-$N" --memory=4g --memory-swap=4g --device /dev/dri -e HOME=$R/data -e SDL_AUDIO_DRIVER=dummy -e SNX_NO_WW=${SNX_NO_WW:-1} \
    -e CPM_SOURCE_CACHE=$R/cpm -v $R:$R ${DUMPS:+-v "$DUMPS:/dumps:ro"} -w "$1" snx-play bash -c "git config --global --add safe.directory '*'; $2; r=\$?; chown -R 1000:1000 $T $R/cpm $R/data $P; exit \$r"; }
build() { box "$T" "cmake -B build -DSNX_RECOMPILED_DIR=$R/data/.local/share/scarletnx/recompiled && cmake --build build -j2" > "$1" 2>&1; }
tests() { box "$T" "ctest --test-dir build -j2 --output-on-failure" > "$1" 2>&1
    sed -nE 's/^[[:space:]]*[0-9]+ - ([A-Za-z0-9_.-]+) \(Failed\).*/\1/p' "$1" | sort > "$1.falhas"; }
game() { rm -rf "$SV"/*/main; box "$G" "./$ID --headless $ARGS > $1 2>&1; echo exit \$? >> $1"; }
# a box of an earlier test that lost its ssh keeps the tree and the name: never start a second one beside it
c=$(docker ps -a --filter name=^snx-prs- --format '{{.Names}} {{.Status}}' | tr '\n' ' ')
[ -z "$c" ] || fim "FALHOU (um teste anterior ainda roda no mini-server: $c)"
[ -z "$(git -C "$T" status --porcelain --untracked-files=no)" ] || fim "FALHOU (a arvore $T tem mudancas: o teste nao mexe nela)"
. "$R/mini-prepara.sh"
prev=$(git -C "$T" rev-parse -q --verify HEAD || echo "$MAIN")   # a repo that pr_mini just made has no HEAD
[ -d "$SV" ] && [ ! -d "$P/save-backup" ] && cp -a "$SV" "$P/save-backup"
volta() { git -C "$T" reset -q --hard "$prev"; [ -d "$P/save-backup" ] && { rm -rf "$SV"; mkdir -p "${SV%/*}"; cp -a "$P/save-backup" "$SV"; }; }
trap 'type log_fim >/dev/null 2>&1 && log_fim mini-pr $?; volta' EXIT
{ git -C "$T" fetch -q origin main || :; }   # a main do Mac chega antes por push (pr_mini)
git -C "$T" checkout -q --detach "$MAIN" || fim "FALHOU (a main $MAIN nao chegou ao mini-server)"
prepara || fim "FALHOU (o preparo do lab do mini-server falhou: $R/prepara.log)"
[ "$(livre)" -ge 2 ] || fim "FALHOU (o mini-server tem $(livre) GB livres, e o build pede 2 GB)"
# a base of before M102 has run.log only: the main is built again, and the runs that are missing run
if [ ! -s "$B/run.log" ] || [ ! -s "$B/run2.log" ] || [ ! -s "$B/run3.log" ]; then
    build "$B/build.txt" || fim "FALHOU (o build da main falhou no mini-server)"
    tests "$B/ctest.txt"
    abi=$(sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p' "$T/src/common/cpu/aarch64/cpu.h")
    if [ "$(head -1 "$G/$ID.abi" 2>/dev/null)" != "$abi" ]; then
        # the old code goes first (Fernando, 2026-11-04: "pode apagar o antigo"): the runtime of the new ABI refuses it,
        # and the disk has no room for two copies. The recompile writes the game folder again, about 6.3 GB with the
        # romfs, and deploys the runtime. The save is in save-backup, and volta puts it back
        old=$(head -1 "$G/$ID.abi" 2>/dev/null)
        rm -rf "$G"
        [ "$(livre)" -ge 7 ] || fim "FALHOU (o codigo velho do jogo, ABI $old, saiu, mas a recompilacao para o ABI $abi pede 7 GB livres: ha $(livre) GB)"
        box "$T" "./build/scarletnx -r $WORK" > "$B/recompile.txt" 2>&1 ||
            fim "FALHOU (a recompilacao do jogo falhou no mini-server)"
    fi
    for k in "" 2 3; do [ -s "$B/run$k.log" ] || game "$B/run$k.log"; done
fi
[ "$N" = base ] && { echo DONE > "$O/DONE"; exit 0; }
if ! git -C "$T" apply --index "$D"; then
    # MAIN (the main of the Mac) can be some commits behind origin/main (pr1179, 2026-11-04: 3 commits behind, and on
    # origin/main the merge-tree has no conflict). The PR needs a rebase only when it also fails on origin/main
    om=$(git -C "$T" rev-parse -q --verify origin/main)
    if [ -n "$om" ] && git -C "$T" checkout -q --detach "$om" && git -C "$T" apply --check "$D"; then
        # no teste.txt: with one, testar-prs.sh:67 marks the PR as tested, and no later pass runs it again
        echo "o patch nao aplicou na main ${MAIN:0:8}, mas aplica na origin/main ${om:0:8}: a main do Mac esta atras (o PR roda de novo na proxima passada)" > "$O/pulado.txt"
        echo DONE > "$O/DONE"; exit 0
    fi
    fim "FALHOU (o patch nao aplicou)
base ${MAIN:0:8}, patch $D, origin/main ${om:0:8}"
fi
build "$O/build.txt" || fim "FALHOU (o build falhou)
base ${MAIN:0:8}, patch $D"
tests "$O/ctest.txt"
novos=$(comm -23 "$O/ctest.txt.falhas" "$B/ctest.txt.falhas" | tr '\n' ' ')
if [ -n "$novos" ]; then fim "FALHOU (o patch quebrou: $novos)
base ${MAIN:0:8}, patch $D, filtro todos"; fi
antigos=$(tr '\n' ' ' < "$O/ctest.txt.falhas")
printf 'PASSOU %s\nbase %s, patch %s, filtro todos\n' "${antigos:+(so falhas que ja existem no main: $antigos)}" "${MAIN:0:8}" "$D" > "$O/teste.txt"
if ! grep -qE '^(\+\+\+ b|--- a)/(src/|cmake/|CMakeLists\.txt)' "$D"; then
    echo "o PR nao muda codigo (nada em src/, cmake/ ou CMakeLists.txt: o jogo com o PR ficou de fora)" > "$O/pulado.txt"
elif grep -qE '^[-+].*#define SNX_ABI\b' "$D"; then
    echo "o PR muda o SNX_ABI, e o jogo precisa ser recompilado com ele (o jogo com o PR ficou de fora)" > "$O/pulado.txt"
else
    for k in "" 2 3; do game "$O/run$k.log"; done
fi
echo DONE > "$O/DONE"

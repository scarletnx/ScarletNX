# lib/config.sh: the settings of the target, the folders and the worktrees. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# 6 jobs de build, nao 10: o build roda com os modelos locais no mesmo Mac de 36 GB (Fernando, 2026-10-30)
JOBS=${JOBS:-6}
# RUNS_DIR: a pasta das runs do jogo (game.log, shots, .parou). Uma passada pode mudar. Nao use RUNS: za-mem-variants/run.sh usa RUNS como contagem
: "${RUNS_DIR:=$HOME/Documents/ScarletNX/lab/iphone/runs}"; export RUNS_DIR
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"   # SRC, LLVM_MACOS, PATH do cmake e ninja, wait_machine_free, game_id
RODADAS=$HERE/rodadas
TESTE=$HOME/Documents/ScarletNX/lab/wt-test          # worktree onde o testador aplica o patch e compila
ACUM=$HOME/Documents/ScarletNX/lab/wt-acum           # main + os patches aceitos (modo automatico)
STATUS=$HERE/testes/status.txt
# Fernando, 2026-10-30: a passada do iPhone roda junto com a do Mac. Ela tem as pastas e as worktrees dela, e a do Mac
# (ou a copia ~/Documents/ScarletNX/lab/script-cap) fica com as de sempre. O wt-gencheck e o do write_probe.py (SNX_GENCHECK)
if [ "${TARGET:-ios}" = ios ]; then
    RODADAS=$HERE/rodadas-ios
    TESTE=$HOME/Documents/ScarletNX/lab/wt-test-ios
    ACUM=$HOME/Documents/ScarletNX/lab/wt-acum-ios
    STATUS=$HERE/testes/status-ios.txt
    export SNX_GENCHECK=$HOME/Documents/ScarletNX/lab/wt-gencheck-ios
fi
# Fernando, 2026-10-31: um jogo de Switch 2 (SNX_SW2=1, que o testar-macos.sh liga para um title ID 04...) usa sempre
# uma branch separada, com switch2 no nome: as rodadas, as worktrees e os patches aceitos (switch2/aceitos em
# wt-commits-switch2) nunca se misturam com os do Switch 1 (logcls/aceitos em wt-commits). O lock e o mesmo do Mac
if [ "${SNX_SW2:-0}" = 1 ]; then
    # desde 2026-11-05 a base e a branch feat/ounce do fuddlesworth (origin, em wt-switch2), mais avancada que a
    # nossa switch2/pokopia-boot, que fica guardada. Antes: a main ainda nao tem o PAuth nem o SNX_ABI 16, e o jogo
    # para no rtld sem eles (2026-10-31). switch2/aceitos parte dela. A meta do fps e SNX_FPS_ALVO, 120 (Fernando, 2026-11-13; antes 30)
    # desde 2026-12-17 a base do Switch 2 e a main, como a dos outros alvos (base_main.sh)
    # o que outros emuladores acharam para o Switch 2 (dicas/switch2.md), como dica e nao como fato: plan.py e
    # gen_patch.py o leem (Fernando, 2026-11-01: "olhar outros projetos no github")
    export SNX_DICAS=${SNX_DICAS:-$HERE/dicas/switch2.md}
    SNX_FPS_ALVO=${SNX_FPS_ALVO:-120}
    RODADAS=$HERE/rodadas-switch2
    TESTE=$HOME/Documents/ScarletNX/lab/wt-test-switch2
    ACUM=$HOME/Documents/ScarletNX/lab/wt-acum-switch2
    STATUS=$HERE/testes/status-switch2.txt
    # Switch 2 no iOS (a opcao 2 com um jogo 04..., Fernando 2026-11-06): as pastas, as worktrees e a branch dele, para rodar junto com a
    # passada do Switch 2 no Mac. Antes da linha da branch: FEATWT, ACEITOS_BRANCH e PENDENTES leem estes valores
    if [ "${TARGET:-ios}" = ios ]; then
        # a base do Switch 2 no iOS tambem e a main (2026-12-17)
            # its own probes (2026-11-10): the sw2-macos moved to main, and the probes of probes/switch2 followed it
        export PROBES_BASE=$HERE/probes/switch2-ios
        RODADAS=$HERE/rodadas-ios-switch2
        TESTE=$HOME/Documents/ScarletNX/lab/wt-test-ios-switch2
        ACUM=$HOME/Documents/ScarletNX/lab/wt-acum-ios-switch2
        STATUS=$HERE/testes/status-ios-switch2.txt
        export SNX_COMMIT_BRANCH=${SNX_COMMIT_BRANCH:-main} SNX_COMMIT_WT=${SNX_COMMIT_WT:-$HOME/Documents/ScarletNX/lab/main}
    fi
    # 2026-12-17 (Fernando): os patches aceitos do Switch 2 sao commits na main, como os do iPhone e do Mac.
    # As rodadas, as worktrees de teste e as probes do Switch 2 continuam separadas
    export SNX_COMMIT_BRANCH=${SNX_COMMIT_BRANCH:-main} SNX_COMMIT_WT=${SNX_COMMIT_WT:-$HOME/Documents/ScarletNX/lab/main}
    # as probes portadas para esta base (2026-11-05): as de probes/ seguem a main, 657 commits a frente, e 20 de 26 nao
    # aplicavam aqui (o _probe-ns tambem, e a medicao das rodadas 2 e 3 parou em "probe_ns" sem declaracao)
    export PROBES_BASE=${PROBES_BASE:-$HERE/probes/switch2}
fi
# probe_patch NOME|CAMINHO: o patch da probe para a base desta rodada, o de $PROBES_BASE quando ha um, senao o de probes/
probe_patch() {
    local n
    n=$(basename "$1" .patch)
    if [ -n "${PROBES_BASE:-}" ] && [ -f "$PROBES_BASE/$n.patch" ]; then printf '%s\n' "$PROBES_BASE/$n.patch"
    else printf '%s\n' "$HERE/probes/$n.patch"; fi
}
FEATWT=${TESTE/wt-test/wt-feature}   # a soma dos passos de uma feature (rodada_feature), sem build
# a branch dos patches aceitos e a worktree dela: commit_patch.py le as mesmas variaveis
# desde 2026-12-17 (Fernando): a main, na arvore dela
ACEITOS_BRANCH=${SNX_COMMIT_BRANCH:-main}
ACEITOS_WT=${SNX_COMMIT_WT:-$HOME/Documents/ScarletNX/lab/main}
# branch-alvo-<TARGET>.conf ("BRANCH WORKTREE"): a branch de um workspace do Conductor recebe os commits e e a base das
# passadas (Fernando, 2026-10-31). commit_patch.py le o mesmo arquivo
if [ -z "${SNX_COMMIT_BRANCH:-}" ] && [ -s "$HERE/branch-alvo-${TARGET:-ios}.conf" ]; then
    read -r ACEITOS_BRANCH ACEITOS_WT < "$HERE/branch-alvo-${TARGET:-ios}.conf"
    ACEITOS_WT=${ACEITOS_WT//\$HOME/$HOME}   # o .conf escreve $HOME, e o read nao o expande
fi
# os patches aceitos com o commit PENDENTE (o 1Password travado), um par .diff e .cmd por rodada, por branch
PENDENTES=$HERE/pendentes/${ACEITOS_BRANCH//\//_}
# pesado.sh (worcester, 2026-10-30): um trabalho pesado por vez no Mac (build, recompilacao, jogo no Mac). Desde 2026-11-05 cada alvo tem seu próprio lock, armazenado em MEU_LOCK.
MEU_LOCK=$HERE/testes/.lock
[ "${TARGET:-ios}" = ios ] && MEU_LOCK=$HERE/testes/.lock-ios
# Fernando, 2026-11-05: cada alvo com as pastas e o lock dele, para o iOS, o simulador, o macOS e o Switch 2 rodarem
# juntos. O simulador tinha as pastas do macOS e o packs-ios do iPhone. O Switch 2 tinha o lock e o home do macOS
if [ "${TARGET:-ios}" = sim ]; then
    RODADAS=$HERE/rodadas-sim
    TESTE=$HOME/Documents/ScarletNX/lab/wt-test-sim
    ACUM=$HOME/Documents/ScarletNX/lab/wt-acum-sim
    STATUS=$HERE/testes/status-sim.txt
    MEU_LOCK=$HERE/testes/.lock-sim
    export PACKS=$L/packs-sim SNX_GENCHECK=$HOME/Documents/ScarletNX/lab/wt-gencheck-sim
    # desde 2026-12-17 a base do simulador e a main (base_main.sh)
fi
if [ "${SNX_SW2:-0}" = 1 ]; then
    MEU_LOCK=$HERE/testes/.lock-sw2
    export LAB_HOME=$L/home-sw2 SNX_GENCHECK=$HOME/Documents/ScarletNX/lab/wt-gencheck-switch2
    DATA=$SW2_DATA   # common.sh
    # no iPhone: a trava do iPhone, que e um so, e 240 s por execucao (o primeiro conteudo vem aos 162 s, 2026-11-06)
    if [ "${TARGET:-ios}" = ios ]; then
        MEU_LOCK=$HERE/testes/.lock-ios
        export SNX_GENCHECK=$HOME/Documents/ScarletNX/lab/wt-gencheck-ios-switch2 SNX_IOS_SECS=${SNX_IOS_SECS:-240}
    fi
fi
B=$'\e[1m' D=$'\e[2m' G=$'\e[32m' Y=$'\e[33m' R=$'\e[31m' N=$'\e[0m'
info() { printf '%s%s%s\n' "$D" "$*" "$N"; }
ok() { printf '%s%s%s\n' "$G" "$*" "$N"; }
aviso() { printf '%s%s%s\n' "$Y" "$*" "$N"; }
erro() { printf '%s%s%s\n' "$R" "$*" "$N"; }
# a worktree do write_probe.py nasce aqui na primeira passada de um alvo novo
if [ -n "${SNX_GENCHECK:-}" ] && [ ! -e "$SNX_GENCHECK/.git" ]; then
    git -C "$SRC" worktree add --detach "$SNX_GENCHECK" HEAD >/dev/null 2>&1 || :
fi
# a wt-test do Switch 2 no iOS nasce aqui: instala_base_ios a usa antes de qualquer etapa que crie a TESTE (revisao EGM,
# 2026-11-06). O primeiro build de iOS dela e um build inteiro
if [ "${TARGET:-ios}" = ios ] && [ "${SNX_SW2:-0}" = 1 ] && [ ! -e "$TESTE/.git" ]; then
    git -C "$SRC" worktree add --detach "$TESTE" HEAD >/dev/null 2>&1 || erro "Nao criei a worktree $TESTE: git -C $SRC worktree add --detach $TESTE HEAD"
fi
# desde 2026-12-17 (Fernando) cada alvo usa a main (~/Documents/ScarletNX/lab/main, o SRC de common.sh). O iPhone usa as
# probes portadas em probes/ios/ (as outras vem de probes/)
if [ "${TARGET:-ios}" = ios ] && [ "${SNX_SW2:-0}" != 1 ]; then
    PROBES_BASE=$HERE/probes/ios
fi
. "$HERE/pesado.sh"
SCAN_BIN=$SRC/build/macos/scarletnx
TOOLS=$SRC   # tools/disasm.py and the scanner: usually wt‑main (the current source worktree). SRC may point to wt‑acum when using accepted patches. The run of the base: base_rt
# BASE_DIFF: the patches that an earlier automatic round accepted. They go on top of the base in wt-test, so that
# the next round starts from the code that already passed the game
BASE_DIFF=${BASE_DIFF:-}
# o rc do git apply (M370): 0 quando BASE_DIFF esta vazio ou nao existe. etapas/medir.sh ignora o rc
# a marca $RODADAS/.mexeu-teste-$$ (limpa_teste, lib/jogar.sh): a etapa 8 e a de medir aplicam o patch depois daqui, sem
# limpa_teste quando a arvore ja esta limpa, e um Ctrl+C entao limpa a wt-test
# BASE_SUJA_DIFF (base_suja_no_inicio): the changes of the base that are not commits. The generators read the code of
# $SRC with them, so the test tree gets them first. Without them, a patch of a dirty file did not apply (2026-12-11)
apply_base() {
    { : > "$RODADAS/.mexeu-teste-$$"; } 2>/dev/null
    if [ -n "${BASE_SUJA_DIFF:-}" ] && [ -s "$BASE_SUJA_DIFF" ]; then git -C "$TESTE" apply --recount "$BASE_SUJA_DIFF" || return 1; fi
    [ -n "$BASE_DIFF" ] && [ -s "$BASE_DIFF" ] || return 0
    git -C "$TESTE" apply --recount "$BASE_DIFF"
}
# base_rt: the root of the runtime of the base of this round, in BASE_RT, for the runs without patch of etapa_auto. With
# no accepted patch (or on the iPhone), $TOOLS. In the simulator, $SRC: jogar_sim builds the diff of the root. On the Mac,
# the $TESTE with apply_base and its build (RODADAS/build-base.txt): the wt-acum has no build/macos. 1 when the base does
# not apply or does not build. The caller cleans the $TESTE after the run (limpa_teste)
base_rt() {
    BASE_RT=$TOOLS
    { [ -n "${BASE_DIFF:-}" ] && [ -s "$BASE_DIFF" ] && [ "${TARGET:-ios}" != ios ]; } || return 0
    [ "$TARGET" = sim ] && { BASE_RT=$SRC; return 0; }
    BASE_RT=$TESTE
    limpa_teste && git -C "$TESTE" checkout -q --detach "$(git -C "$SRC" rev-parse HEAD)" && apply_base || return 1
    wait_machine_free
    antes_de_pesar "o build" && (cd "$TESTE" && stale_sdk_fix "$TESTE/build/macos" && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" > /dev/null &&
        log_cmd build_base_macos nice -n 10 cmake --build --preset macos --parallel "$JOBS") > "$RODADAS/build-base.txt" 2>&1 < /dev/null
}
mkdir -p "$RODADAS"

# alvo_nome: o nome do alvo para as mensagens (TARGET e SNX_SW2), para cada etapa dizer onde o jogo roda
alvo_nome() { case ${TARGET:-ios} in ios) echo iPhone ;; sim) echo 'simulador de iOS' ;; *) [ "${SNX_SW2:-0}" = 1 ] && echo 'Mac (Switch 2)' || echo Mac ;; esac; }
[ "${TARGET:-ios}" = ios ] && [ "${SNX_SW2:-0}" = 1 ] && alvo_nome() { echo 'iPhone (Switch 2)'; }
# o titulo da janela do Terminal (Fernando, 2026-11-05): o caminho dos menus (SNX_TITULO, que os scripts de dentro
# herdam), a rodada e a etapa. Vai direto ao tty, porque a saida passa pelo lib/hora.pl
TITULO_JANELA=${SNX_TITULO:-} TITULO_RODADA=""
titulo_janela() {
    local t=${TITULO_JANELA:-ScarletNX Etapas}
    [ -n "$TITULO_RODADA" ] && t="$t · $TITULO_RODADA"
    [ -n "${1:-}" ] && t="$t · $1"
    { printf '\033]0;%s\007' "$t" > /dev/tty; } 2>/dev/null || :
}
titulo_mais() {
    # o semi-automatico pergunta o jogo em mais de uma etapa: uma parte que ja esta no titulo nao entra de novo
    case " · $TITULO_JANELA · " in *" · $1 · "*) titulo_janela; return 0 ;; esac
    TITULO_JANELA="${TITULO_JANELA:+$TITULO_JANELA · }$1"; export SNX_TITULO=$TITULO_JANELA; titulo_janela
}
titulo_zera() { TITULO_JANELA="" TITULO_RODADA=""; export SNX_TITULO=""; titulo_janela; }
# jogo_curto ID [NOME]: o apelido do jogo (ZA, MK8) quando game_id tem um, senao o nome, com no maximo 24 letras
jogo_curto() {
    local a
    for a in AC ZA SMB TOTK SILK MK8 ODYSSEY WONDER POKOPIA; do
        [ "$(game_id "$a" 2>/dev/null)" = "$1" ] && { echo "$a"; return; }
    done
    printf '%s\n' "$(printf '%s' "${2:-$1}" | cut -c1-24)"
}
# titulo: o cabecalho de uma etapa na tela. Todo cabecalho tambem vai ao titulo da janela, sem o parenteses. So o do menu
# ("ScarletNX Etapas") fica de fora: o titulo_janela ja o usa como base, e ele sairia duas vezes
titulo() {
    printf '\n%s== %s ==%s\n' "$B" "$*" "$N"
    case $* in "ScarletNX Etapas") ;; *) titulo_janela "${*%% (*}" ;; esac
}

# No modo automatico (AUTO=1, opcao 0 do menu) as perguntas se respondem sozinhas:
#   pergunta: AUTO_REPLY se houver, senao o padrao. sim: "nao" para "Seguir pra etapa..." (o modo automatico chama
#   a proxima etapa), "sim" para o resto. menu: AUTO_PICK (padrao 1). pausa: nao espera.
AUTO=${AUTO:-}
# andamento [LOG]: lib/hora.pl gives the last line of LOG each minute with no text on the screen. With no LOG, it stops.
# A step that sends its output to a file for minutes calls it before and after (Fernando, 2026-11-13)
andamento() { [ -n "${SNX_ANDAMENTO:-}" ] && printf '%s\n' "${1:-}" > "$SNX_ANDAMENTO"; return 0; }
# M1282: o agy (Antigravity CLI) na cascata do oc.py: o teto de chamadas por dia (conta o oc-chamadas.tsv). SNX_AGY=0 desliga
: "${SNX_AGY_MAX_DIA:=0}"; export SNX_AGY_MAX_DIA   # 0: sem teto (a conta do Google avisa e bloqueia no limite dela)

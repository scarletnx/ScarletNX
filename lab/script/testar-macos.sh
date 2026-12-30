#!/bin/bash
# testar-macos.sh [JOGO...]: uma passada no Mac. Para cada jogo do lab (sem JOGO: cada jogo de macOS de
# $DATA/recompiled), roda o modo automatico do snx-etapas.sh com TARGET=macos: falha, aviso ou fps.
# O caffeinate deixa o Mac acordado enquanto o script roda. No fim, RELATORIO.md junta o relatorio de cada
# jogo. Cada passada fica em testes/<data>/. Nada entra no git.
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testar-macos "$(cd "$(dirname "$0")" && pwd)" "$@"; }
# o plano da sessao automatica, decisao D6 (2026-11-15): toda passada exploratoria roda da worktree logcls-noite, tambem a
# do menu. O aplicador faz commits no main durante a passada, e uma passada do main misturava duas versoes dos scripts
. "$HERE/lib/noite-wt.sh"; noite_entra "$0" "$@"
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
caffeinate -dimsu -w $$ &
# o teto do objetivo fps nos alvos do Mac: 120 fps na resolution 1, Switch 1 e Switch 2 (Fernando, 2026-11-13; antes 60). jogar_mac troca o
# --fps_limit=0 dele por este numero
export SNX_FPS_ALVO=${SNX_FPS_ALVO:-120}
# so uma passada por vez de cada alvo: ela acha a rodada pela pasta mais nova das rodadas dela. Uma passada so de jogos de
# Switch 2 (a opcao 4 do menu com um jogo 04...) tem o lock, o home-sw2 e as rodadas dela, e roda junto com a do macOS (Fernando, 2026-11-05)
LK=lock suf=""
if [ $# -gt 0 ]; then
    LK=lock-sw2 suf=-sw2
    for g in "$@"; do is_sw2 "$(game_id "$g")" || { LK=lock suf=""; break; }; done
fi
[ "$LK" = lock-sw2 ] && LAB_HOME=$L/home-sw2 DATA="$L/home-sw2/Library/Application Support/scarletnx"   # como lib/config.sh
mkdir -p "$HERE/testes"
espera_lock() {
    # mostra quem esta com o lock e ha quanto tempo, a cada 5 min (o app do Dock ficava em silencio, 2026-10-30)
    local n=0 dono
    while ! mkdir "$HERE/testes/.$LK" 2>/dev/null; do
        # uma trava cujo dono morreu (kill -9, travamento: o trap EXIT nao roda) fica para sempre. A pasta sem o PID vivo,
        # ou sem dono por mais de 2 min, e velha: sai, e a passada a pega (Fernando, 2026-11-02)
        local pid
        pid=$(grep -oE 'PID [0-9]+' "$HERE/testes/.$LK/dono" 2>/dev/null | head -1 | cut -d' ' -f2)
        if { [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; } ||
            { [ -z "$pid" ] && [ $(( $(date +%s) - $(stat -f %m "$HERE/testes/.$LK" 2>/dev/null || date +%s) )) -gt 120 ]; }; then
            echo "$(date +%H:%M) a trava testes/.$LK era de uma passada que morreu ($([ -n "$pid" ] && echo "PID $pid" || echo "sem dono")): tirei"
            rm -f "$HERE/testes/.$LK/dono"; rmdir "$HERE/testes/.$LK" 2>/dev/null
            continue
        fi
        if [ $((n % 10)) -eq 0 ]; then
            dono=$(cat "$HERE/testes/.$LK/dono" 2>/dev/null || echo "outra passada")
            echo "$(date +%H:%M) esperando: $dono esta rodando (testes/.$LK). Comeco quando ela terminar."
        fi
        n=$((n + 1)); sleep 30
    done
    printf '%s, PID %s, desde %s\n' "$(basename "$0") $*" "$$" "$(date +%H:%M)" > "$HERE/testes/.$LK/dono"
}
espera_lock "$@"
trap 'type log_fim >/dev/null 2>&1 && log_fim testar-macos $?; rm -f "$HERE/testes/.$LK/dono"; rmdir "$HERE/testes/.$LK" 2>/dev/null' EXIT
passada=$HERE/testes/$(date +%Y-%m-%d_%H%M)$suf
mkdir -p "$passada"
jogos=("$@")
if [ ${#jogos[@]} -eq 0 ]; then
    # cada jogo base (v0) dos NSPs de $GAMES. Os que ja tem codigo de macOS vao primeiro: comecam sem recompilar
    prontos=() novos=()
    for id in $(ls "$GAMES" | sed -nE 's/.*\[(0[14][0-9A-Fa-f]{11}000)\]\[v0\].*/\1/p' | tr a-f A-F | sort -u); do
        if [ -f "$DATA/recompiled/$id/${id}_code.so" ]; then prontos+=("$id"); else novos+=("$id"); fi
    done
    jogos=(${prontos[@]+"${prontos[@]}"} ${novos[@]+"${novos[@]}"})
fi
echo "passada: ${#jogos[@]} jogos: ${jogos[*]}" | tee "$passada/passada.log"
# cada passada usa a wt-main local e avisa quantos commits ela esta atras da main (Fernando, 2026-11-04, base_main.sh)
. "$HERE/base_main.sh"
. "$HERE/lib/passada-jogo.sh"
. "$HERE/lib/parar.sh"
parar_vigia etapa="no fim da etapa" rodada="no fim da rodada"
atualiza_main "$passada/passada.log"
# a passada com um jogo de Switch 2: a wt-switch2 segue a branch sw2-macos (Fernando, 2026-11-06, o nome era sw2 ate 11-07)
for id in "${jogos[@]}"; do is_sw2 "$(game_id "$id")" && { atualiza_sw2 "$passada/passada.log" || exit 1; break; }; done
# a passada com um jogo de Switch 1: a base e a main (Fernando, 2026-12-17)
for id in "${jogos[@]}"; do is_sw2 "$(game_id "$id")" || { atualiza_macos "$passada/passada.log" || exit 1; break; }; done
for id in "${jogos[@]}"; do
    parar_pedido && { echo "== $(date +%H:%M) PAROU pelo Ctrl+Esc: os jogos que faltam ficam para outra passada" | tee -a "$passada/passada.log"; break; }
    # um nome curto (ZA) vira o title ID: sem isso o guarda de disco e o arquivo de progresso usavam "ZA" (2026-10-30)
    id=$(game_id "$id")
    # D6: o main de agora antes de cada jogo (os commits do aplicador da rodada de antes). Fora da logcls-noite, nada
    noite_avanca "$passada/passada.log"
    wait_machine_free
    # disco: um jogo novo ocupa de 2 a 3,2 vezes o NSP (6 jogos em 2026-10-30), o Silksong 6 vezes. O fator e 4
    # (2026-10-29). Fica um piso de 15 GiB livres. A Lixeira fica no mesmo disco: apagar com trash nao libera espaco
    # um jogo ja compilado ocupa poucos MB por rodada (logs, uma captura): so o piso conta (disco_ok, base_main.sh)
    if ! disco_ok "$id" 4 2 "$DATA/recompiled/$id/${id}_code.so"; then
        echo "== $(date +%H:%M) $id PULADO: $DISCO_LIVRE GiB livres, o jogo pede uns $DISCO_PRECISA GiB e o piso e 15" | tee -a "$passada/passada.log"
        continue
    fi
    # um jogo de Switch 2 (title ID 04...) roda na branch separada dele: SNX_SW2=1, rodadas-switch2/ (Fernando, 2026-10-31)
    sw2=0 rod=rodadas
    is_sw2 "$id" && sw2=1 rod=rodadas-switch2
    roda_jogo "$id" macos "$rod" "$([ $sw2 = 1 ] && echo 1)"
done
echo "== $(date +%H:%M) fim da passada" | tee -a "$passada/passada.log"

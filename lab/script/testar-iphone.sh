#!/bin/bash
# testar-iphone.sh [--after PID] JOGO...: o modo automatico do snx-etapas.sh com TARGET=ios, jogo por jogo, no iPhone.
# O iPhone fica ligado, carregando, no Wi-Fi, com o app instalado (status-ios.sh). Cada corrida usa fps_limit=10 (valor padrão SNX_IOS_FPS)
# (ios_fps no snx-etapas.sh). O caffeinate deixa o Mac acordado. Cada passada fica em testes/<data>-ios/.
#   --after PID   espera o processo PID (por exemplo um testar-macos.sh que ja roda) antes de comecar
# Um lock (testes/.lock-ios) deixa so uma passada do iPhone por vez. A do Mac tem o testes/.lock e as pastas dela (2026-10-30).
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testar-iphone "$(cd "$(dirname "$0")" && pwd)" "$@"; }
# o plano da sessao automatica, decisao D6 (2026-11-15): toda passada exploratoria roda da worktree logcls-noite, tambem a
# do menu. O aplicador faz commits no main durante a passada, e uma passada do main misturava duas versoes dos scripts
. "$HERE/lib/noite-wt.sh"; noite_entra "$0" "$@"
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
caffeinate -dimsu -w $$ &
# o teto do objetivo fps nos alvos do iPhone: 120 fps na resolution 1, Switch 1 e Switch 2 (Fernando, 2026-11-13; antes 30)
export SNX_FPS_ALVO=${SNX_FPS_ALVO:-120}
# Fernando, 2026-12-10: with no person at the iPhone. The path with no passcode (the JIT link and autorun.txt) is the
# default, as in noite.sh and the menu. The UI robot asks for the passcode after each restart of the iPhone
export SNX_IOS_SEM_SENHA=${SNX_IOS_SEM_SENHA-1}
if [ "${1:-}" = --after ]; then
    echo "esperando o processo $2 terminar"
    while kill -0 "$2" 2>/dev/null; do sleep 30; done
    shift 2
fi
# Switch 2 no iOS (a opcao 2 do menu com um jogo 04..., Fernando 2026-11-06): so jogos 04..., a base wt-switch2-ios e as rodadas
# rodadas-ios-switch2 (lib/config.sh). A trava continua a .lock-ios, porque o iPhone e um so
sw2=0 nsw2=0
for g in "$@"; do is_sw2 "$(game_id "$g")" && nsw2=$((nsw2 + 1)); done
if [ "$nsw2" -gt 0 ]; then
    [ "$nsw2" -eq $# ] || { echo "testar-iphone.sh: nao misture jogos de Switch 1 e de Switch 2 na mesma passada"; exit 2; }
    [ -z "${SNX_IOS_SEM_JIT:-}" ] || { echo "testar-iphone.sh: o Switch 2 no iOS roda so com JIT (sem SNX_IOS_SEM_JIT)"; exit 2; }
    sw2=1
fi
export SNX_SW2=$sw2
mkdir -p "$HERE/testes"
espera_lock() {
    # mostra quem esta com o lock e ha quanto tempo, a cada 5 min (o app do Dock ficava em silencio, 2026-10-30)
    local n=0 dono
    while ! mkdir "$HERE/testes/.lock-ios" 2>/dev/null; do
        # uma trava cujo dono morreu (kill -9, travamento: o trap EXIT nao roda) fica para sempre. A pasta sem o PID vivo,
        # ou sem dono por mais de 2 min, e velha: sai, e a passada a pega (Fernando, 2026-11-02)
        local pid
        pid=$(grep -oE 'PID [0-9]+' "$HERE/testes/.lock-ios/dono" 2>/dev/null | head -1 | cut -d' ' -f2)
        if { [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; } ||
            { [ -z "$pid" ] && [ $(( $(date +%s) - $(stat -f %m "$HERE/testes/.lock-ios" 2>/dev/null || date +%s) )) -gt 120 ]; }; then
            echo "$(date +%H:%M) a trava testes/.lock-ios era de uma passada que morreu ($([ -n "$pid" ] && echo "PID $pid" || echo "sem dono")): tirei"
            if [ -L "$HERE/testes/.lock-ios" ]; then
                rm -f "$HERE/testes/.lock-ios"
            else
                rm -f "$HERE/testes/.lock-ios/dono"; rmdir "$HERE/testes/.lock-ios" 2>/dev/null
            fi
            continue
        fi
        if [ $((n % 10)) -eq 0 ]; then
            dono=$(cat "$HERE/testes/.lock-ios/dono" 2>/dev/null || echo "outra passada")
            echo "$(date +%H:%M) esperando: $dono esta rodando (testes/.lock-ios). Comeco quando ela terminar."
        fi
        n=$((n + 1)); sleep 30
    done
    printf '%s, PID %s, desde %s\n' "$(basename "$0") $*" "$$" "$(date +%H:%M)" > "$HERE/testes/.lock-ios/dono"
}
espera_lock "$@"
trap 'type log_fim >/dev/null 2>&1 && log_fim testar-iphone $?; rm -f "$HERE/testes/.lock-ios/dono"; rmdir "$HERE/testes/.lock-ios" 2>/dev/null' EXIT
passada=$HERE/testes/$(date +%Y-%m-%d_%H%M)-ios$([ "$sw2" = 1 ] && echo -sw2)
mkdir -p "$passada"
[ $# -gt 0 ] || { echo "testar-iphone.sh: diga o jogo (ZA ou um title ID)"; exit 2; }
echo "passada iOS: $#: $*" | tee "$passada/passada.log"
# a base da passada e a main (Fernando, 2026-12-17, base_main.sh)
. "$HERE/base_main.sh"
. "$HERE/lib/parar.sh"
parar_vigia etapa="no fim da etapa" rodada="no fim da rodada"
if [ "$sw2" = 1 ]; then
    # a wt-switch2-ios segue a branch sw2-ios (amarillo, Fernando 2026-11-07). Ela e outra worktree que a wt-switch2 da
    # passada do Switch 2 no Mac, entao atualizar aqui nao troca o SRC daquela passada
    atualiza_sw2_ios "$passada/passada.log" || exit 1
else
    atualiza_iphone "$passada/passada.log" || exit 1
fi
"$HOME/Documents/ScarletNX/lab/iphone/status-ios.sh" > "$passada/status.txt" 2>&1
# o iPhone que nao responde (bloqueado, com a tela apagada ou fora do Wi-Fi) da o erro 4016 do CoreDevice, e o
# status-ios.sh mostra "not installed" (2026-10-30). As duas causas pedem coisas diferentes da pessoa
# o plano da sessao automatica, parte D, item 5 (2026-11-15): antes de cada jogo, e nao uma vez so antes de todos. Um
# iPhone que nao responde tem 3 tentativas, 10 min uma da outra: uma tela que apagou no meio da noite nao para a passada
espera_iphone() {   # espera_iphone LOG: 0 com o iPhone e o app, 1 (e uma linha PAROU no LOG) sem eles
    local t apps
    for t in 1 2 3; do
        apps=$(limite 30 xcrun devicectl device info apps --device "$UDID" 2>&1)
        if ! printf '%s' "$apps" | grep -qE 'error 4016|usage assertion|not connected|unavailable'; then
            printf '%s' "$apps" | grep -q "$BUNDLE" && return 0
            echo "== $(date +%H:%M) PAROU: o iPhone nao tem o ScarletNX ($BUNDLE). Rode ~/Documents/ScarletNX/lab/iphone/install-scarletnx.sh" | tee -a "$1"
            return 1
        fi
        [ "$t" -lt 3 ] || break
        echo "== $(date +%H:%M) o iPhone nao responde (tentativa $t de 3): espero 10 min" | tee -a "$1"
        sleep 600
    done
    echo "== $(date +%H:%M) PAROU: o iPhone nao responde (bloqueado, tela apagada ou fora do Wi-Fi) em 3 tentativas: desbloqueie o iPhone e deixe o Bloqueio Automatico em Nunca" | tee -a "$1"
    return 1
}
for g in "$@"; do
    parar_pedido && { echo "== $(date +%H:%M) PAROU pelo Ctrl+Esc: os jogos que faltam ficam para outra passada" | tee -a "$passada/passada.log"; break; }
    id=$(game_id "$g")
    # D6: o main de agora antes de cada jogo (os commits do aplicador da rodada de antes). Fora da logcls-noite, nada
    noite_avanca "$passada/passada.log"
    espera_iphone "$passada/passada.log" || exit 1
    echo "== $(date +%H:%M) $id" | tee -a "$passada/passada.log"
    # na tela e no arquivo: quem roda pelo app do Dock ve cada etapa (2026-10-30)
    touch "$passada/.inicio-$id"   # so uma rodada desta passada vai ao relatorio (2026-10-31)
    TARGET=ios "$HERE/snx-etapas.sh" --auto "$id" 2>&1 | tee >(perl "$HERE/lib/hora.pl" > "$passada/$id.txt")
    rc=${PIPESTATUS[0]}
    # o TARGET=ios grava em rodadas-ios/: o RELATORIO.md do iPhone lia a rodada do simulador (2026-10-31)
    rod=rodadas-ios; [ "$sw2" = 1 ] && rod=rodadas-ios-switch2
    run=$(ls -1dt "$HERE/$rod"/*/ 2>/dev/null | head -1)
    # sem rodada nova (parou antes da rodada 1), a mais nova e de outra passada: em 2026-10-31 o print mostrou
    # o PAROU das 22:09 numa passada das 22:26
    [ -n "$run" ] && [ "${run%/}" -nt "$passada/.inicio-$id" ] || { echo "== $(date +%H:%M) $id: nenhuma rodada nova nesta passada" | tee -a "$passada/passada.log"; run=/nenhuma/; }
    { printf '\n## %s (%s)\n\n' "$id" "$(basename "$run")"; cat "${run}relatorio.md" 2>/dev/null; } >> "$passada/RELATORIO.md"
    grep -E '^- .* (FIM|PAROU|PROXIMA)' "${run}relatorio.md" 2>/dev/null | tail -1 | tee -a "$passada/passada.log"
    # uma quebra do snx-etapas.sh nao deixava linha nenhuma no passada.log (2026-10-31)
    [ "$rc" -eq 0 ] || echo "== $(date +%H:%M) $id PAROU: snx-etapas.sh saiu com $rc" | tee -a "$passada/passada.log"
done
echo "== $(date +%H:%M) fim da passada" | tee -a "$passada/passada.log"

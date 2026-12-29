#!/bin/bash
# noite.sh [ALVO] [HH:MM|sempre] [JOGO] [--dry]: the exploratory pass of ALVO (macos, iphone or simulador) in a loop until
# HH:MM (default 08:00 of the next morning) or until a FIM with no warning left to try, with
# no person (Fernando, 2026-11-02: "rodando a exploratoria ate, pelo menos, as 8 horas"). When a pass ends before
# that time, the loop waits 1 min, removes a lock whose owner is gone, and starts the next pass. caffeinate keeps the
# Mac awake while it runs. The log of each pass: noites/<data>/passada-N.out, and the loop's own lines: noite.log.
# With no ALVO, the old night: the iPhone, with no passcode and no JIT. The automatic-session plan, part D (2026-11-15):
# the other targets, the night option of the menu (escolhe_loop), the default answers at the top of noite.log, and
# noites/<data>/RELATORIO.md. SNX_NOITE_INICIO starts the Claude limit of the night (SNX_CLAUDE_MAX, oc.py). Each pass
# runs from the worktree logcls-noite-ALVO (testar-*.sh, lib/noite-wt.sh). --dry prints the answers and the command only.
# When an iPhone pre-flight PAROU (devicectl not responding), the loop goes to macos for 30 min before retrying iPhone.
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio noite "$(cd "$(dirname "$0")" && pwd)" "$@"; }
trap 'type log_fim >/dev/null 2>&1 && log_fim noite $?' EXIT
dry="" args=()
for a in "$@"; do case $a in --dry) dry=1 ;; *) args+=("$a") ;; esac; done
set -- ${args[@]+"${args[@]}"}
alvo=iphone velho=1
case ${1:-} in macos | iphone | simulador) alvo=$1 velho=""; shift ;; esac
ate=${1:-08:00}
# the games of the target that the exploratory mode uses: with no JOGO, testar-macos.sh takes each macOS game, and
# testar-iphone.sh and testar-simulador.sh need one game (ZA, as before)
jogo=${2-}
[ -z "$jogo" ] && [ "$alvo" != macos ] && jogo=ZA
alvo_ini=$alvo velho_ini=$velho jogo_ini=$jogo
define_alvo() {   # the script, the lock and the variables of the pass for the target $1
    vars=(SNX_ATE_CORRIGIR=1 SNX_EXPLORA=1 SNX_JOGA=1)
    case $1 in
    # a game of Switch 2 on the Mac (2026-11-16, menu option 4): testar-macos.sh takes .lock-sw2 for it, so the stale
    # lock check of the loop must look at that lock
    macos) script=testar-macos.sh lk=lock
       case $( . "$HOME/Documents/ScarletNX/lab/iphone/common.sh" > /dev/null 2>&1; game_id "${jogo:-}" 2>/dev/null) in 04*) lk=lock-sw2 ;; esac ;;
    simulador) script=testar-simulador.sh lk=lock-sim ;;
    *) script=testar-iphone.sh lk=lock-ios vars+=(SNX_IOS_SEM_SENHA=1)
       [ -n "$velho" ] && vars+=(SNX_IOS_SEM_JIT=1) ;;
    esac
}
define_alvo "$alvo"
padroes() {   # the answers that a person gives in the menu, given here by the night
    printf '%s\n' "alvo: $alvo" "jogos: ${jogo:-cada jogo de macOS (testar-macos.sh sem jogo)}" "Jogar sozinho?: Sim"
    [ "$alvo" = iphone ] && printf '%s\n' "Como abrir o jogo no iPhone?: Sem senha$([ -n "$velho" ] && echo ', sem JIT')"
    printf '%s\n' "ate: $ate" "comando: ${vars[*]} caffeinate -dims ./$script${jogo:+ $jogo}"
}
if [ -n "$dry" ]; then padroes; exit 0; fi
if [ "$ate" = sempre ]; then   # until a person stops it (Fernando, 2026-11-03: "segue")
    fim=$(( $(date +%s) + 365 * 86400 ))
else
    fim=$(date -j -f "%H:%M" "$ate" +%s)
    [ "$fim" -le "$(date +%s)" ] && fim=$((fim + 86400))   # 08:00 already past today: the one of tomorrow
fi
export SNX_NOITE_INICIO
SNX_NOITE_INICIO=$(date +%s)
dir=$HERE/noites/$(date +%Y-%m-%d_%H%M)
mkdir -p "$dir"
touch "$dir/.inicio"
# the state at the start, for RELATORIO.md: the patches of PATCHES.md and the ids of the done and dropped entries
patches0=$(grep -c '^## .*, patch [0-9]' "$HERE/PATCHES.md" 2>/dev/null)
for l in FEITAS DESCARTADAS; do grep -oE '^- \*\*M[0-9]+\*\*' "$HERE/MELHORIAS-$l.md" > "$dir/.$l" 2>/dev/null; done
say() { printf '== %s %s\n' "$(date +%H:%M:%S)" "$*" | tee -a "$dir/noite.log"; }
padroes > "$dir/noite.log"
say "ate $(date -r "$fim" '+%d/%m %H:%M'), alvo $alvo, jogo ${jogo:-todos}"
relatorio() {   # noites/<data>/RELATORIO.md: the rounds, the accepted patches, the entries done or dropped, each stop
    local r l
    # Fernando, 2026-11-21: o resultado primeiro. Os patches do jogo que a noite aceitou, as chamadas de modelo da noite
    # (oc-chamadas.tsv desde o inicio) e as entradas novas de MELHORIAS.md (testes/melhorias-novas.tsv, melhorias.py)
    local np nc ne ini
    np=$(grep '^## .*, patch [0-9]' "$HERE/PATCHES.md" 2>/dev/null | tail -n +"$((patches0 + 1))" | grep -c .)
    ini=$(date -r "$SNX_NOITE_INICIO" '+%Y-%m-%d %H:%M:%S')
    nc=$(awk -F'\t' -v ini="$ini" '($1 " " $2) >= ini' "$HERE/oc-chamadas.tsv" 2>/dev/null | grep -c .)
    ne=$(awk -F'\t' -v ini="$SNX_NOITE_INICIO" '$1 >= ini' "$HERE/testes/melhorias-novas.tsv" 2>/dev/null | grep -c .)
    {   printf '# Noite %s (%s)\n\n## Resultado\n\n' "$(basename "$dir")" "$alvo"
        printf -- '- patches do jogo aceitos: %d\n- chamadas de modelo: %d (%s)\n- entradas novas em MELHORIAS.md: %d\n' \
            "$np" "$nc" "$([ "$np" -gt 0 ] && echo "$((nc / np)) por patch" || echo "nenhum patch")" "$ne"
        printf '\n## Rodadas\n\n'
        for r in $(find "$HERE"/rodadas "$HERE"/rodadas-ios "$HERE"/rodadas-sim "$HERE"/rodadas-switch2 "$HERE"/rodadas-ios-switch2 \
            -mindepth 1 -maxdepth 1 -type d -newer "$dir/.inicio" 2>/dev/null | sort); do
            printf -- '- %s: %s\n' "${r#"$HERE"/}" "$(grep -E '^- .* (FIM|PAROU|PROXIMA)' "$r/relatorio.md" 2>/dev/null | tail -1 | cut -c1-200)"
        done
        printf '\n## Patches aceitos\n\n'
        grep '^## .*, patch [0-9]' "$HERE/PATCHES.md" 2>/dev/null | tail -n +"$((patches0 + 1))" | sed 's/^## /- /'
        for l in FEITAS DESCARTADAS; do
            printf '\n## Entradas %s\n\n' "$(printf '%s' "$l" | tr 'A-Z' 'a-z')"
            grep -E '^- \*\*M[0-9]+\*\*' "$HERE/MELHORIAS-$l.md" 2>/dev/null | grep -vF -f "$dir/.$l" | cut -c1-200
        done
        printf '\n## Paradas\n\n'
        grep -ah 'PAROU' "$dir/noite.log" "$dir"/passada-*.out 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | cut -c1-200 | sed 's/^/- /'
    } > "$dir/RELATORIO.md"
}
# the iPhone did not answer the pre-flight of a pass (PAROU): until ios_fora (epoch) the passes go to macos, each with its own
# lock (lock, not lock-ios). The iPhone comes back only when devicectl answers again (the same test as confere_iphone)
ios_fora=0
udid_ios=$(grep -m1 '^UDID=' "$HOME/Documents/ScarletNX/lab/iphone/common.sh" 2>/dev/null | cut -d= -f2)
usa_alvo() {
    [ "$alvo_ini" = iphone ] || return 0
    if [ "$ios_fora" -gt 0 ] && [ "$(date +%s)" -ge "$ios_fora" ]; then
        local apps
        apps=$(xcrun devicectl device info apps --device "$udid_ios" --timeout 30 2>&1)
        if [ -n "$apps" ] && ! printf '%s' "$apps" | grep -qE 'error 4016|usage assertion|not connected|unavailable'; then
            ios_fora=0; say "o iPhone respondeu: volto ao iPhone"
        else
            ios_fora=$(( $(date +%s) + 1800 )); say "o iPhone ainda nao respondeu: macOS por mais 30 min"
        fi
    fi
    if [ "$ios_fora" -gt 0 ]; then alvo=macos velho="" jogo=""; else alvo=$alvo_ini velho=$velho_ini jogo=$jogo_ini; fi
    define_alvo "$alvo"
}
n=0
while [ "$(date +%s)" -lt "$fim" ]; do
    n=$((n + 1))
    usa_alvo
    lock=$HERE/testes/.$lk
    if [ -d "$lock" ]; then
        dono=$(grep -o 'PID [0-9]*' "$lock/dono" 2>/dev/null | cut -d' ' -f2)
        if [ -n "$dono" ] && kill -0 "$dono" 2>/dev/null; then
            say "a trava e de uma passada viva (PID $dono): espero 5 min"; sleep 300; continue
        fi
        say "trava sem dono vivo (PID ${dono:-?}): vai para a Lixeira"
        trash "$lock" || { say "PAROU: nao consegui tirar a trava $lock"; relatorio; exit 1; }
    fi
    say "passada $n"
    # M1097: the screen showed only "ainda rodando" for 4 hours. The file keeps all the output, and the screen gets the
    # lines of the steps, the rounds and the stops
    start=$(date +%s)
    (cd "$HERE" && env "${vars[@]}" caffeinate -dims "./$script" ${jogo:+"$jogo"}) 2>&1 | tee "$dir/passada-$n.out" |
        grep --line-buffered -aE '== auto:|Etapa [0-9]+ de [0-9]+|rodada [0-9]+ de|PAROU|FIM|AVISO|Encerro'
    rc=${PIPESTATUS[0]}
    say "passada $n acabou (rc=$rc): $(grep -a '== auto:' "$dir/passada-$n.out" | tail -1 | cut -c1-160)"
    relatorio   # after each pass: a night that a person stops still has its report
    # the iPhone did not answer in 3 tries (testar-iphone.sh, part D, item 5): the next pass would wait the same 30 min
    if grep -aq 'desbloqueie o iPhone e deixe o Bloqueio Automatico em Nunca' "$dir/passada-$n.out"; then
        say "PAROU: o iPhone nao respondeu em 3 tentativas (passada-$n.out)"; relatorio; break
    fi
    # the pre-flight of the iPhone said PAROU (rodadas-ios/2026-11-12_231028): the iPhone is out for 30 min, the next pass is macos
    if [ "$alvo" = iphone ] && grep -aq 'Conferencia do iPhone antes da rodada: o iPhone nao respondeu ao devicectl' "$dir/passada-$n.out"; then
        ios_fora=$(( $(date +%s) + 1800 ))
        say "PAROU: o iPhone nao respondeu ao pre-voo (passada-$n.out): macOS por 30 min"; continue
    fi
    # a FIM with no warning left to try and no fps goal for ios: the same pass again finds the same thing (rodadas-ios/
    # 2026-11-05_084049/relatorio.md:8). The game goes to concluidos.txt and the loop stops: noite.sh has only one game.
    # The text comes in the middle of the line (rel prints "\e[1m== auto: FIM: ...", testar-iphone.sh prints "- HH:MM:SS FIM: ...")
    if grep -aq 'FIM: nenhum aviso para tentar .*ainda nao e objetivo' "$dir/passada-$n.out"; then
        printf '%s\n' "$jogo" >> "$dir/concluidos.txt"
        say "$jogo concluido no ios (FIM sem aviso para tentar, concluidos.txt): sem outra passada"; break
    fi
    # decide waiting before next pass
    elapsed=$(( $(date +%s) - start ))
    if [ "$elapsed" -lt 120 ] && grep -aq -e 'PAROU: o jogo nao rodou no iPhone' -e 'LocalDevVPN' "$dir/passada-$n.out"; then
        backoff=2
        while [ "$backoff" -le 1800 ] && [ "$(date +%s)" -lt "$fim" ]; do
            say "esperando $backoff seg por causa do VPN"
            sleep "$backoff"
            backoff=$(( backoff * 2 ))
        done
    else
        [ "$(date +%s)" -lt "$fim" ] && sleep 60
    fi
done
say "fim: $n passada(s)"
relatorio

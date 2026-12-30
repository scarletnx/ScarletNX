#!/bin/bash
# ios_sem_jit_hints.sh GAME [VOLTAS] [SEGUNDOS]
#
# The hints loop of the no-JIT app (ios_sem_jit.sh): with no JIT, code that the AOT build missed stops the game with
# "The game reached code at <pc> that the recompiler missed". Each turn opens the game with no StikDebug (devicectl
# and Documents/autorun.txt), reads that pc from the log, adds it to <pack>/<id>.hints, and builds and installs the
# app again. It stops when a run reaches SEGUNDOS with no such stop, or on another failure, or after VOLTAS turns.
# Fernando, 2026-11-02: the first no-JIT runs of Z-A went 1.6 s, then 47 s at 15 fps, each time to one missed pc.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio ios_sem_jit_hints "$(cd "$(dirname "$0")" && pwd)" "$@"; }
trap 'type log_fim >/dev/null 2>&1 && log_fim ios_sem_jit_hints $?' EXIT
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh" > /dev/null 2>&1
game=${1:?diga o jogo (ZA ou um title ID)} voltas=${2:-10} secs=${3:-180}
id=$(game_id "$game")
hints=$HOME/Documents/ScarletNX/lab/packs-ios-static/$id/$id.hints
glog=Library/scarletnx/state/recompiled/$id/$id.log
say() { printf '== %s %s\n' "$(date +%H:%M)" "$*"; }
for volta in $(seq 1 "$voltas"); do
    d=${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/$(date +%Y-%m-%d_%H%M%S)-$id-semjit
    mkdir -p "$d"
    pid=$(xcrun devicectl device info processes --device "$UDID" 2>/dev/null | awk '/ScarletNX.app\/scarletnx/ {print $1; exit}')
    [ -n "$pid" ] && xcrun devicectl device process terminate --device "$UDID" --pid "$pid" > /dev/null 2>&1
    printf 'lab: log cleared before the run %s\n' "$(date +%H:%M:%S)" > "$d/vazio.log"; phone_put "$d/vazio.log" "$glog" || :
    printf '%s\n' "$id" > "$d/autorun.txt"; phone_put "$d/autorun.txt" Documents/autorun.txt || { say "PAROU: o iPhone nao responde"; exit 1; }
    limite 90 xcrun devicectl device process launch --terminate-existing --device "$UDID" "$BUNDLE" > /dev/null 2>&1 || { say "PAROU: o app nao abriu"; exit 1; }
    t0=$(date +%s) fim="" pc="" u_antes="" parado=0
    while [ $(( $(date +%s) - t0 )) -lt $((secs + 30)) ]; do
        sleep 10
        phone_get "$glog" "$d/game.log" 2> /dev/null || continue
        if grep -a -q "FATAL\|Crash (signal\|\*\*\* Shutdown:" "$d/game.log"; then fim=$(grep -a -m1 "FATAL\|Crash (signal\|\*\*\* Shutdown:" "$d/game.log"); break; fi
        # the game writes a line each 5 s at the least (perf:): a log that stays the same at two reads in a row, with
        # no FATAL, is an app that the system closed (2026-11-02: a wait of 15 s more than the run hid it). parado.txt
        # tells classify.py --morte
        u=$(grep -a -o '^\[ *[0-9.]*\]' "$d/game.log" | tail -1 | tr -d '[] ')
        if [ -n "$u" ] && [ "$u" = "${u_antes:-}" ]; then parado=$((${parado:-0} + 1)); else parado=0; fi
        u_antes=$u
        if [ "$parado" -ge 2 ]; then printf '%s\n' "$u" > "$d/parado.txt"; fim="o log parou aos $u s, sem FATAL (o app morreu)"; break; fi
    done
    # the wait of the run, for classify.py --morte: a log that stops long before it, with no FATAL, is a kill by the system
    printf '%s\n' "$(( $(date +%s) - t0 ))" > "$d/duracao.txt"
    if ! grep -a -q '^\[ *[0-9]' "$d/game.log" 2> /dev/null; then
        say "volta $volta: PAROU: o jogo nao abriu, o log so tem a marca da limpeza (capturas: nenhuma, veja o iPhone)"
        exit 1
    fi
    ultimo=$(grep -a -o '^\[ *[0-9.]*\]' "$d/game.log" | tail -1 | tr -d '[] ')
    fps=$(grep -a 'perf:' "$d/game.log" | tail -1 | grep -o '[0-9.]* frames a second' | cut -d' ' -f1)
    pc=$(printf '%s' "$fim" | grep -o 'reached code at [0-9a-f]* that the recompiler missed' | awk '{print $4}')
    # a log that stops long before the wait time is a stop too (an abort, or the system killed the app): pass 3 of
    # 2026-11-02 read 71.75 s of a 300 s wait as "no failure"
    if [ -z "$fim" ] && [ "${ultimo%.*}" -lt $((secs * 9 / 10)) ] 2> /dev/null; then
        fim="o log parou aos ${ultimo:-?} s de $secs s, sem FATAL"
    fi
    if [ -z "$fim" ]; then
        say "volta $volta: ${ultimo:-?} s sem falha, ${fps:-?} fps. Fim: nenhum codigo faltou em $secs s ($d)"
        exit 0
    fi
    if [ -z "$pc" ]; then
        say "volta $volta: parou aos ${ultimo:-?} s por outra falha: $(printf '%s' "$fim" | cut -c1-160) ($d)"
        exit 1
    fi
    if grep -qix "$pc" "$hints" 2> /dev/null; then
        say "volta $volta: PAROU: $pc ja esta nos hints e faltou de novo (o recompilador nao o gera?) ($d)"
        exit 1
    fi
    printf '%s\n' "$pc" >> "$hints"
    say "volta $volta: parou aos ${ultimo:-?} s (${fps:-?} fps) no codigo $pc, que vai para os hints ($(wc -l < "$hints" | tr -d ' ') no total)"
    "$HERE/ios_sem_jit.sh" "$id" --base "${SNX_SEM_JIT_BASE:-iphone}" > "$d/sem_jit.txt" 2>&1 || { say "PAROU: ios_sem_jit.sh ($d/sem_jit.txt: $(tail -1 "$d/sem_jit.txt"))"; exit 1; }
done
say "fim: $voltas voltas, ainda falta codigo"

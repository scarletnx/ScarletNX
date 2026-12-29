# pesado.sh: one heavy job at a time on this Mac, for every lab pass (the Mac pass, the iPhone pass, a capability
# test). Source it. A heavy job is a build, a recompile or a game run on the Mac. The Mac has 36 GB for the game,
# the builds and the local models, and a build during a Mac game run changes its timing (Fernando, 2026-10-30: the
# Mac and iPhone passes run together).
#
#   pesado_pega LABEL SECONDS   waits until no other pass holds the lock, then takes it for at most SECONDS
#   pesado_solta                gives the lock back (only the pass that holds it)
#
# The lock is the folder ~/Documents/ScarletNX/lab/script/testes/.pesado, with the file dono: "PID UNTIL LABEL". A lock whose PID is
# gone, or whose UNTIL is past, is stale, and the next pass takes it. The PID is the pass's script ($$), so a
# heavy step of the same pass takes the lock again with no wait. The SECONDS is a safety limit, not the wait.
PESADO_DIR=$HOME/Documents/ScarletNX/lab/script/testes/.pesado
pesado_pega() {
    local label=$1 secs=${2:-1800} n=0 pid ate
    mkdir -p "$(dirname "$PESADO_DIR")"
    while :; do
        if mkdir "$PESADO_DIR" 2>/dev/null; then break; fi
        read -r pid ate _ 2>/dev/null < "$PESADO_DIR/dono" || { pid=; ate=0; }
        if [ "$pid" = "$$" ]; then break; fi
        # a pasta sem o dono ainda: a outra passada acabou de pegar o lock e vai escrever o dono. Em 2026-10-30 a outra
        # passada apagou a pasta nesse meio tempo, e o printf do dono falhou. So e velha depois de 30 s
        if [ -z "$pid" ] && [ $(( $(date +%s) - $(stat -f %m "$PESADO_DIR" 2>/dev/null || echo 0) )) -lt 30 ]; then
            sleep 1; continue
        fi
        if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null || [ "${ate:-0}" -lt "$(date +%s)" ]; then
            rm -f "$PESADO_DIR/dono"; rmdir "$PESADO_DIR" 2>/dev/null; continue
        fi
        [ $((n % 20)) -eq 0 ] && echo "$(date +%H:%M) esperando o lock de trabalho pesado: $(cut -d' ' -f3- "$PESADO_DIR/dono" 2>/dev/null) (PID $pid)" >&2
        n=$((n + 1)); sleep 15
    done
    printf '%s %s %s\n' "$$" "$(( $(date +%s) + secs ))" "$label" > "$PESADO_DIR/dono"
}
pesado_solta() {
    local pid
    read -r pid _ 2>/dev/null < "$PESADO_DIR/dono" || return 0
    [ "$pid" = "$$" ] || return 0
    rm -f "$PESADO_DIR/dono"; rmdir "$PESADO_DIR" 2>/dev/null
    return 0
}
# a model stop aborts a request of another pass: stop the models only when no other pass holds its pass lock.
# The lock folders: testes/.lock (macOS pass or capability test), .lock-ios (iPhone), .lock-sim (simulator),
# .lock-sw2 (Switch 2 on the Mac). MEU_LOCK names the lock of this pass
outra_passada_ativa() {
    local l
    for l in "$HOME/Documents/ScarletNX/lab/script/testes/".lock{,-ios,-sim,-sw2}; do
        [ "$l" = "${MEU_LOCK:-}" ] && continue
        [ -d "$l" ] && return 0
    done
    return 1
}

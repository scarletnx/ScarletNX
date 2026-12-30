# lib/parar.sh: Ctrl+Esc during a pass asks when the pass stops (M544). Ctrl+C still stops now. parar.py reads the key.
# snx-etapas.sh, the testar-*.sh scripts and melhorias-todas.sh source this file. It is not a program.
# The first script of a pass that has a terminal starts the reader. The scripts that it starts see PARAR_ARQ, and they
# only read the stop file at their checkpoints.

# parar_vigia CHAVE=TEXTO...: the levels of this pass, in order (for example etapa="no fim da etapa")
parar_vigia() {
    [ -z "${PARAR_ARQ:-}" ] || return 0
    [ -t 0 ] && { : < /dev/tty; } 2>/dev/null || return 0
    mkdir -p "$HERE/testes"
    export PARAR_ARQ=$HERE/testes/.parar-$$
    rm -f "$PARAR_ARQ" "$PARAR_ARQ.pausa"
    python3 -I "$HERE/parar.py" "$PARAR_ARQ" "$@" < /dev/null >> "$HERE/testes/parar.log" 2>&1 &
    PARAR_PID=$!
    printf 'Ctrl+Esc: escolher quando parar (%s, ou agora). Ctrl+C: parar agora.\n' \
        "$(for a in "$@"; do printf '%s, ' "${a#*=}"; done | sed 's/, $//')"
}
# parar_solta: stops the reader that this process started (the menu goes on after the pass)
parar_solta() {
    [ -n "${PARAR_PID:-}" ] || return 0
    kill "$PARAR_PID" 2>/dev/null
    wait "$PARAR_PID" 2>/dev/null
    rm -f "$PARAR_ARQ" "$PARAR_ARQ.pausa"
    unset PARAR_PID PARAR_ARQ
}
# parar_pedido [CHAVE...]: 0 when a stop was asked, at one of the CHAVEs (with no CHAVE, at any level)
parar_pedido() {
    local q
    [ -n "${PARAR_ARQ:-}" ] && [ -s "$PARAR_ARQ" ] || return 1
    [ $# -eq 0 ] && return 0
    q=$(cat "$PARAR_ARQ" 2>/dev/null)
    case " $* " in *" $q "*) return 0 ;; esac
    return 1
}
# parar_pausa / parar_volta: around a read of the terminal. The reader gives the terminal back in its normal mode
parar_pausa() { [ -n "${PARAR_ARQ:-}" ] || return 0; : > "$PARAR_ARQ.pausa"; sleep 0.2; }
parar_volta() { [ -n "${PARAR_ARQ:-}" ] || return 0; rm -f "$PARAR_ARQ.pausa"; }

# caso M1188: painel fim imprime "fim" e nao "fim. inicio"
casos=$((casos + 1))
(   unset SNX_CLAUDE
    TARGET=macos; RUN=$OUT/r; B=""; N=""; STATUS=/dev/null; PAINEL_NOMES=(0 1 2 3 4 5 6 7 8 9 10); PAINEL_TI=(0 60); PAINEL_D=(); mkdir -p "$RUN"
    pesado_solta() { :; }; parar_pedido() { return 1; }; titulo_janela() { :; }; rel() { echo "$*" >> "$OUT/m1188.log"; }
    painel_tempo() { echo 60; }
    eval "$(awk '/^PAINEL_ETAPA=/,/^}/' "$HERE/lib/historico.sh")"
    painel 1 x > /dev/null
    painel fim > /dev/null
    cat "$OUT/m1188.log"
) > "$OUT/M1188.txt" 2>&1
printf '%s\n' "1. inicio" "fim" > "$OUT/M1188.esperado"
compara M1188 "$OUT/M1188.txt" "$OUT/M1188.esperado" || falhas=$((falhas + 1))

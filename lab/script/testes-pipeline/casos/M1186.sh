# caso M1186: painel numera cada inicio com contador unico crescente no relatorio
casos=$((casos + 1))
(   unset SNX_CLAUDE
    TARGET=macos; RUN=$OUT/m1186; B=""; N=""; STATUS=/dev/null; PAINEL_NOMES=(0 1 2 3 4 5 6 7 8 9 10); PAINEL_TI=(0 60); PAINEL_D=(); mkdir -p "$RUN"
    pesado_solta() { :; }; parar_pedido() { return 1; }; titulo_janela() { :; }; rel() { echo "$*" >> "$OUT/m1186.log"; }
    painel_tempo() { echo 60; }
    eval "$(awk '/^PAINEL_ETAPA=/,/^}/' "$HERE/lib/historico.sh")"
    painel 1 x > /dev/null
    painel 4 x > /dev/null
    painel 4 x > /dev/null
    painel fim > /dev/null
    cat "$OUT/m1186.log"
) > "$OUT/M1186.txt" 2>&1
printf '%s\n' "1. inicio" "2. inicio (etapa 4)" "3. inicio (etapa 4)" "fim" > "$OUT/M1186.esperado"
compara M1186 "$OUT/M1186.txt" "$OUT/M1186.esperado" || falhas=$((falhas + 1))

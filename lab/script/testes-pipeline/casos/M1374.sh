# caso M1374: o pre-voo toca "Allow" no aviso de rede local do iOS depois do JIT
casos=$((casos + 1))
(   unset SNX_CLAUDE
    awk '/^_toques_abre_normal\(\) *\{/,/^\}/' "$HERE/lib/jogar-toques.sh" | grep -Eq 'tapif.*Allow' && \
        echo "M1374: o pre-voo toca Allow no aviso de rede local"
) > "$OUT/M1374.txt" 2>&1
printf '%s\n' "M1374: o pre-voo toca Allow no aviso de rede local" > "$OUT/M1374.esperado"
compara M1374 "$OUT/M1374.txt" "$OUT/M1374.esperado" || falhas=$((falhas + 1))

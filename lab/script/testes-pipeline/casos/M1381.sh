# caso M1381: o contexto inclui o plano de tempo e as chamadas de oc da rodada
casos=$((casos + 1))
(   unset SNX_CLAUDE
    grep -q '"tempo-plano.txt"' "$HERE/aplica/parte-02.py" && \
    grep -q '"oc-chamadas.tsv"' "$HERE/aplica/parte-02.py" && \
    echo "M1381: contexto da rodada inclui os dois arquivos"
) > "$OUT/M1381.txt" 2>&1
printf '%s\n' "M1381: contexto da rodada inclui os dois arquivos" > "$OUT/M1381.esperado"
compara M1381 "$OUT/M1381.txt" "$OUT/M1381.esperado" || falhas=$((falhas + 1))

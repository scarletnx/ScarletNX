# caso M695: o nome do arquivo de resposta do passo inclui o modelo para nao sobrescrever
casos=$((casos + 1))
(
    # confere que lib/experimentos.sh usa o nome do modelo no arquivo de resposta
    grep -q 'resp="\$est-passo\$n-\$m-resposta\.txt"' "$HERE/lib/experimentos.sh" "$HERE/lib/experimentos-feature.sh" && echo "ok M695"
) > "$OUT/M695.txt" 2>&1
echo "ok M695" > "$OUT/M695.esperado"
compara M695 "$OUT/M695.txt" "$OUT/M695.esperado" || falhas=$((falhas + 1))

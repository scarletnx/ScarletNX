# caso M877: plano_resumo formata 4. e 4b. com modelo, tempo, lugares e problemas da checagem
casos=$((casos + 1))
(   unset SNX_CLAUDE
    cat > "$OUT/m877.json" <<'JSON'
{"model": "m/x", "seconds": 12, "places": [{"file": "src/a.c", "first": 10}], "check": ["prob 1"]}
JSON
    eval "$(awk '/^plano_resumo\(\) *\{/,/^}/' "$HERE/lib/historico.sh")"
    echo "4. plano $(plano_resumo "$OUT/m877.json")"
    echo "4b. plano com os valores $(plano_resumo "$OUT/m877.json" 7)"
) > "$OUT/M877.txt" 2>&1
printf '%s\n' \
    "4. plano (modelo m/x, 12 s): 1 lugares: src/a.c:10 1 problemas na checagem: prob 1" \
    "4b. plano com os valores (modelo m/x, 7 s): 1 lugares: src/a.c:10 1 problemas na checagem: prob 1" > "$OUT/M877.esperado"
compara M877 "$OUT/M877.txt" "$OUT/M877.esperado" || falhas=$((falhas + 1))

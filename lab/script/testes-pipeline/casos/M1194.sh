# caso M1194: sem missing no plano, o investigador grava o JSON vazio que a etapa 5 espera
casos=$((casos + 1))
(   unset SNX_CLAUDE
    r=$OUT/M1194-run
    mkdir -p "$r"
    printf '{}\n' > "$r/scan.json"
    printf '{"missing": ""}\n' > "$r/plano.json"
    python3 -I "$HERE/investigate.py" nenhum "$r" "$OUT" "$OUT"
    echo "saida: $?"
    python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); print("resposta:", d["conditions"], d["values_needed"], d["functions"])' "$r/investigacao.json"
) > "$OUT/M1194.txt" 2>&1
printf '%s\n' "faltam: nada" "saida: 0" "resposta: [] [] []" > "$OUT/M1194.esperado"
compara M1194 "$OUT/M1194.txt" "$OUT/M1194.esperado" || falhas=$((falhas + 1))

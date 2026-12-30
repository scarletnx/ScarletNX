# caso M1385: FORA_OK includes the lab iphone folder
casos=$((casos + 1))
(   unset SNX_CLAUDE
    grep -q '~/Documents/ScarletNX/lab/iphone' "$HERE/aplica/parte-01.py" && echo ok || echo falta
) > "$OUT/M1385.txt" 2>&1
printf '%s\n' "ok" > "$OUT/M1385.esperado"
compara M1385 "$OUT/M1385.txt" "$OUT/M1385.esperado" || falhas=$((falhas + 1))

# caso M1265: nenhum_com_cota() manda parar a passada so quando todo provedor online esta pulado (o agy tambem, por cota, SNX_AGY=0 ou teto) e o Claude esta desligado
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1265; rm -rf "$A"; mkdir -p "$A"
    py='import sys; sys.path.insert(0, sys.argv[1]); import oc
todos = set(oc.REMOTOS)
quais = {"todos": todos, "falta um": todos - {"groq"}, "sem agy": todos - {"agy"}}[sys.argv[2]]
print(oc.nenhum_com_cota(quais)[:25] or "segue")'
    roda() { SNX_AGY=$2 SNX_OC_CHAMADAS=$A/ch SNX_OC_ESGOTADOS=$A/esg SNX_AGY_MAX_DIA=60 python3 -I -c "$py" "$HERE" "$1" 2> /dev/null; }
    echo "todos pulados: $(roda todos 1)"
    echo "um provedor sobra: $(roda 'falta um' 1)"
    echo "agy ligado sobra: $(roda 'sem agy' 1)"
    echo "agy desligado, os outros pulados: $(roda 'sem agy' 0)"
) > "$OUT/M1265.txt" 2>&1
printf '%s\n' "todos pulados: nenhum modelo com cota (o" "um provedor sobra: segue" "agy ligado sobra: segue" \
    "agy desligado, os outros pulados: nenhum modelo com cota (o" > "$OUT/M1265.esperado"
compara M1265 "$OUT/M1265.txt" "$OUT/M1265.esperado" || falhas=$((falhas + 1))

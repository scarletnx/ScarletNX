# caso M1282: o agy na cascata do oc.py. Um agy falso (SNX_AGY_BIN) responde SUCCESS, ou cota esgotada, e o teto por dia
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1282; rm -rf "$A"; mkdir -p "$A"
    cat > "$A/agy" <<AGY
#!/bin/sh
echo x >> "$A/chamou"
case "\$FAKE_AGY" in
  ok) printf '%s\\n' '{"status":"SUCCESS","response":"ola"}' ;;
  cota) printf '%s\\n' '{"status":"ERROR","response":"","error":"quota exhausted"}'; exit 1 ;;
esac
AGY
    chmod +x "$A/agy"
    py='import sys; sys.path.insert(0, sys.argv[1]); import oc
oc.FREE = []
t, q = oc.online_primeiro(None, "", "pergunta", skip=("agy/gemini-3.8-flash-medium",) if len(sys.argv) > 2 else ())
print(t, q)'
    roda() { : > "$A/chamou"; SNX_AGY=${3:-1} FAKE_AGY=$1 SNX_AGY_BIN=$A/agy SNX_OC_CHAMADAS=$A/ch$2 SNX_OC_ESGOTADOS=$A/esg$2 SNX_AGY_MAX_DIA=${4:-60} \
        python3 -I -c "$py" "$HERE" ${5:-} 2> /dev/null; echo "chamadas: $(wc -l < "$A/chamou" | tr -d ' ')"; }
    echo "sucesso: $(roda ok 1 | tr '\n' ' ')"
    echo "cota: $(roda cota 2 | tr '\n' ' ')"
    echo "cota marca o agy: $(cut -f2 "$A/esg2" | tr '\n' ' ')"
    echo "depois da cota: $(roda ok 2 | tr '\n' ' ')"
    echo "teto: $(roda ok 1 1 1 | tr '\n' ' ')"
    echo "skip: $(roda ok 4 1 60 skip | tr '\n' ' ')"
    echo "desligado: $(roda ok 3 0 | tr '\n' ' ')"
) > "$OUT/M1282.txt" 2>&1
printf '%s\n' "sucesso: ola agy/claude-sonnet-5-5-medium chamadas: 1 " "cota: None None chamadas: 1 " "cota marca o agy: agy " \
    "depois da cota: None None chamadas: 0 " "teto: None None chamadas: 0 " "skip: ola agy/claude-sonnet-5-5-medium chamadas: 1 " "desligado: None None chamadas: 0 " > "$OUT/M1282.esperado"
compara M1282 "$OUT/M1282.txt" "$OUT/M1282.esperado" || falhas=$((falhas + 1))

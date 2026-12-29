# caso M1287: no passo aplica_melhoria, o agy Sonnet vem antes dos modelos gratis da cascata
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1287; rm -rf "$A"; mkdir -p "$A"
    cat > "$A/agy" <<AGY
#!/bin/sh
while [ \$# -gt 0 ]; do
  [ "\$1" = "--model" ] && { modelo=\$2; break; }
  shift
done
echo "\$modelo" >> "$A/chamou"
case "\$FAKE_AGY" in
  ok) printf '%s\n' '{"status":"SUCCESS","response":"ola do agy"}' ;;
  err) printf '%s\n' '{"status":"ERROR","response":"","error":"quota exhausted"}'; exit 1 ;;
esac
AGY
    chmod +x "$A/agy"
    cat > "$A/opencode" <<OC
#!/bin/sh
echo "opencode-run" >> "$A/chamou"
printf '%s\n' 'ola do opencode'
OC
    chmod +x "$A/opencode"
    py='import sys; sys.path.insert(0, sys.argv[1]); import oc
t, q = oc.online_primeiro(None, "", "pergunta")
print(t, q)
'
    roda() { : > "$A/chamou"; PATH=$A:$PATH SNX_ETAPA=aplica_melhoria SNX_AGY=1 FAKE_AGY=$1 SNX_AGY_BIN=$A/agy \
        SNX_OC_CHAMADAS=$A/ch$2 SNX_OC_ESGOTADOS=$A/esg$2 SNX_AGY_MAX_DIA=${3:-60} \
        python3 -I -c "$py" "$HERE" 2> /dev/null; }

    echo "com cota: $(roda ok 1 | tr '\n' ' ')"
    echo "chamou com cota: $(cat "$A/chamou" | tr '\n' ' ')"
    echo "primeira linha oc-chamadas: $(head -1 "$A/ch1" | cut -f3)"

    # the cap of 1 call a day (0 is no cap, 2026-12-11): one agy call of today is already in the file, after an opencode line
    printf '%s\t10:00:00\topencode/x\t1\tok\n%s\t10:00:00\tagy/x\t1\tok\n' "$(date +%Y-%m-%d)" "$(date +%Y-%m-%d)" > "$A/ch2"
    roda ok 2 1 > /dev/null
    echo "chamou com teto: $(head -1 "$A/chamou")"
    echo "primeira linha com teto nao e agy: $(head -1 "$A/ch2" | grep -qv '^agy/' && echo sim || echo nao)"
) > "$OUT/M1287.txt" 2>&1
printf '%s\n' "com cota: ola do opencode opencode-go/glm-5.3 " "chamou com cota: opencode-run " \
    "primeira linha oc-chamadas: opencode-go/glm-5.3" \
    "chamou com teto: opencode-run" "primeira linha com teto nao e agy: sim" > "$OUT/M1287.esperado"
compara M1287 "$OUT/M1287.txt" "$OUT/M1287.esperado" || falhas=$((falhas + 1))

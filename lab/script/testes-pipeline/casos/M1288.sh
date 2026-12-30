# caso M1288: o disjuntor de timeouts conta por provedor, nao so por modelo
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1288; rm -rf "$A"; mkdir -p "$A"
    cat > "$A/opencode" <<OC
#!/bin/sh
while [ \$# -gt 0 ]; do
  [ "\$1" = "-m" ] && { modelo=\$2; break; }
  shift
done
echo "\$modelo" >> "$A/chamou"
case "\$modelo" in
  lento/*) sleep 10 ;;   # timeout
  outro/*) printf '%s\n' 'ola outro' ;;
esac
OC
    chmod +x "$A/opencode"
    py='import sys; sys.path.insert(0, sys.argv[1]); import oc
modelos = ["lento/m1", "lento/m2", "lento/m3", "outro/ok"]
oc.ask("pergunta", models=modelos, timeout=1)
'
    : > "$A/chamou"
    PATH=$A:$PATH SNX_AGY=0 SNX_OC_CHAMADAS=$A/ch.tsv SNX_OC_ESGOTADOS=$A/esg.tsv \
        python3 -I -c "$py" "$HERE" > /dev/null 2>&1

    echo "chamados: $(cat "$A/chamou" | tr '\n' ' ')"
    echo "marca provedor: $(awk '{print $2}' "$A/esg.tsv" 2>/dev/null)"
) > "$OUT/M1288.txt" 2>&1
printf '%s\n' "chamados: lento/m1 lento/m2 outro/ok " "marca provedor: lento" > "$OUT/M1288.esperado"
compara M1288 "$OUT/M1288.txt" "$OUT/M1288.esperado" || falhas=$((falhas + 1))

# caso M1284: arquivo somente leitura vai ao decidir com liberar a escrita, e decidir.py auto pula essa entrada
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1284; rm -rf "$A"; mkdir -p "$A"
    ro_f=$A/readonly.sh
    echo "echo oi" > "$ro_f"
    chmod 444 "$ro_f"
    cat > "$A/MELHORIAS-DECIDIR.md" <<DEC
# Melhorias a decidir

- **M998**, aberta: decidir (liberar a escrita em $ro_f): teste ro
  - arquivo: $ro_f
  - falta: $ro_f is read-only
DEC
    touch "$A/MELHORIAS.md"
    py='import sys; sys.path.insert(0, sys.argv[1]); import decidir
md = sys.argv[2]
print("auto:", decidir.auto(md))
print("opcoes:", decidir.opcoes(md, "M998"))
'
    python3 -I -c "$py" "$HERE" "$A/MELHORIAS.md" 2> /dev/null
) > "$OUT/M1284.txt" 2>&1
printf '%s\n' "auto: []" "opcoes: ['liberar a escrita (Fernando faz o chmod)', 'descartar']" > "$OUT/M1284.esperado"
compara M1284 "$OUT/M1284.txt" "$OUT/M1284.esperado" || falhas=$((falhas + 1))

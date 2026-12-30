# caso M1285: a linha de decisao diz quem decidiu: decisao (Fernando) vs decisao (auto)
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1285; rm -rf "$A"; mkdir -p "$A"
    cat > "$A/MELHORIAS-DECIDIR.md" <<DEC
# Melhorias a decidir

- **M991**, aberta: decidir: teste fernando
  - opcao: fazer X
- **M992**, aberta: decidir: teste auto
  - opcao: fazer Y
DEC
    touch "$A/MELHORIAS.md"
    py='import sys; sys.path.insert(0, sys.argv[1]); import decidir
md = sys.argv[2]
# escolhe do menu (Fernando)
decidir.escolhe(md, "M991", 1)
# auto escolhe (auto)
decidir.escolhe(md, "M992", 1, quem="auto")
with open(md) as f:
    for line in f:
        if "decisao" in line:
            print(line.strip())
'
    python3 -I -c "$py" "$HERE" "$A/MELHORIAS.md" 2> /dev/null
) > "$OUT/M1285.txt" 2>&1
printf '%s\n' "- decisao (Fernando): fazer X" "- decisao (auto): fazer Y" > "$OUT/M1285.esperado"
compara M1285 "$OUT/M1285.txt" "$OUT/M1285.esperado" || falhas=$((falhas + 1))

# caso M1247: tas.py trim desloca eventos preservando intervalos e guarda .original
casos=$((casos + 1))
( d=$OUT/m1247; mkdir -p "$d"
  printf '# input_record\n13973:1:0,0,0,0\n14013:0:0,0,0,0\n14200:2:10,0,0,0\n' > "$d/g.9.snxtas"
  python3 -I "$HERE/tas.py" trim "$d/g.9.snxtas" --primeiro 700
  [ -f "$d/g.9.snxtas.original" ] && echo "orig: sim"
  python3 -I "$HERE/tas.py" tag-fps "$d/g.9.snxtas" 15
  cat "$d/g.9.snxtas"
  python3 -I "$HERE/tas.py" check-fps "$d/g.9.snxtas" 120
  python3 -I "$HERE/tas.py" --self-test
) > "$OUT/M1247.txt" 2>&1
printf '%s\n' "orig: sim" "# input_record" "# fps_limit=15" "700:1:0,0,0,0" "740:0:0,0,0,0" "927:2:10,0,0,0" \
    "AVISO tas: gravacao feita com fps_limit=15, mas a run usa fps_limit=120 (g.9.snxtas)" "self-test OK" > "$OUT/M1247.esperado"
compara M1247 "$OUT/M1247.txt" "$OUT/M1247.esperado" || falhas=$((falhas + 1))

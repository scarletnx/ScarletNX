# caso M1215: vigia_fps para o jogo quando 3 linhas perf apos 60 s ficam abaixo do piso
casos=$((casos + 1))
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null
  d=$OUT/m1215; mkdir -p "$d"
  printf '[ 50.0] perf: 30.0 frames a second\n[ 55.0] perf: 30.0 frames a second\n[ 59.0] perf: 30.0 frames a second\n' > "$d/antes60.log"
  printf '[ 65.0] perf: 65.0 frames a second\n[ 70.0] perf: 30.0 frames a second\n[ 75.0] perf: 30.0 frames a second\n' > "$d/duas.log"
  printf '[ 65.0] perf: 30.0 frames a second\n[ 70.0] perf: 30.0 frames a second\n[ 75.0] perf: 30.0 frames a second\n' > "$d/tres.log"
  vigia_fps "$d/antes60.log" 60; echo "antes60: $?"
  vigia_fps "$d/duas.log" 60; echo "duas: $?"
  vigia_fps "$d/tres.log" 60; echo "tres: $?"
) > "$OUT/M1215.txt" 2>&1
printf '%s\n' "antes60: 0" "duas: 0" "fps 30.0 under 60 at 75.0 s" "tres: 1" > "$OUT/M1215.esperado"
compara M1215 "$OUT/M1215.txt" "$OUT/M1215.esperado" || falhas=$((falhas + 1))

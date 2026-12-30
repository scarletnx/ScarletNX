# caso M189: veredito.py compara pico de memoria contra mediana de multiplas runs da base
casos=$((casos + 1))
( d=$OUT/m189; mkdir -p "$d/run"
  printf '{"outcome":"fatal","signature":"sig","seconds":10}\n' > "$d/run/scan.json"
  printf '{"outcome":"fatal","signature":"sig","seconds":10}\n' > "$d/run/jogo-com-patch.scan.json"
  printf 'falha\n' > "$d/run/objetivo.txt"
  printf '[ 5.0] probe: heap 0 usage 10 MiB of 100, VMA blocks 10 MiB, allocations 5, descriptor pools 1, footprint 1000 MiB\n[ 9.0] FATAL sig\n' > "$d/run/jogo.log"
  printf '[ 5.0] probe: heap 0 usage 10 MiB of 100, VMA blocks 10 MiB, allocations 5, descriptor pools 1, footprint 1100 MiB\n[ 9.0] FATAL sig\n' > "$d/run/b2.log"
  printf '[ 5.0] probe: heap 0 usage 10 MiB of 100, VMA blocks 10 MiB, allocations 5, descriptor pools 1, footprint 1200 MiB\n[ 9.0] FATAL sig\n' > "$d/run/b3.log"
  printf '[ 5.0] probe: heap 0 usage 10 MiB of 100, VMA blocks 10 MiB, allocations 5, descriptor pools 1, footprint 900 MiB\n[ 9.0] FATAL sig\n' > "$d/run/jogo-com-patch.log"
  printf '[ 5.0] probe: heap 0 usage 10 MiB of 100, VMA blocks 10 MiB, allocations 5, descriptor pools 1, footprint 910 MiB\n[ 9.0] FATAL sig\n' > "$d/run/p2.log"
  SNX_BASE_EXTRA="$d/run/b2.log $d/run/b3.log" SNX_LOGS_EXTRA="$d/run/p2.log" SNX_TEMPOS_EXTRA=1 \
      HERE=$HERE python3 -I "$HERE/veredito.py" "$d/run" falha "" "" ""
) > "$OUT/M189.txt" 2>&1
printf '%s\n' "MELHOROU: o pico do footprint caiu 100 MiB ou mais em 2 de 2 runs (900 MiB, 910 MiB, contra mediana de 1100 MiB (3 runs da base)): sig" > "$OUT/M189.esperado"
compara M189 "$OUT/M189.txt" "$OUT/M189.esperado" || falhas=$((falhas + 1))

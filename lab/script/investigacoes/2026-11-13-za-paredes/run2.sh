#!/bin/bash
# Z-A no Mac com o runtime da wt-macos, sem teto de fps, 600 s com o roteiro. Mede min, max e media do fps.
set -uo pipefail
GID=0100F43008C44000 SECS=${SECS:-600} L=$HOME/Documents/ScarletNX/lab LAB_HOME=$HOME/Documents/ScarletNX/lab/home
DATA="$LAB_HOME/Library/Application Support/scarletnx" G="$DATA/recompiled/$GID"
RT=${RT_BIN:-$L/wt-macos/build/macos/scarletnx} ROT=${ROT:-$L/logcls/roteiros/$GID.ini}
OUT=${OUT_DIR:?}; mkdir -p "$OUT"
log() { echo "$(date +%H:%M:%S) $*"; }
# espera o teste da outra sessao e a carga baixar (no maximo 30 min)
for pid in ${ESPERA_PID:-}; do while kill -0 "$pid" 2>/dev/null; do sleep 5; done; done
for i in $(seq ${ESPERA_CICLOS:-360}); do
  l=$(sysctl -n vm.loadavg | awk '{print int($2)}'); [ "$l" -lt 16 ] && break; [ $((i % 12)) = 1 ] && log "carga $l, esperando"; sleep 5
done
log "carga: $(sysctl -n vm.loadavg)"
caffeinate -dimsu -w $$ &
# sem save, como o exploratorio (o roteiro comeca de um jogo novo)
for s in "$DATA"/save/user.*/"$GID" "$DATA"/save/user.*/"$GID".version; do
  [ -e "$s" ] || continue; d="$DATA/save-explora/$GID/$(date +%Y-%m-%d_%H%M%S)-fps-livre/$(basename "$(dirname "$s")")"
  mkdir -p "$d" && mv "$s" "$d/" && log "save movido para $d"
done
cp -p "$G/$GID" "$OUT/runtime-de-antes" && cp "$RT" "$G/$GID.novo" && mv -f "$G/$GID.novo" "$G/$GID"
log "runtime: wt-macos $(git -C $L/wt-macos log --oneline -1 | cut -c1-60), extra: ${EXTRA:-}"
: > "$DATA/state/recompiled/$GID/$GID.log" 2>/dev/null || :
script=$(grep -m1 '^script=' "$ROT" | cut -d= -f2-); press=$(grep -m1 '^press=' "$ROT" | cut -d= -f2-); nome=$(grep -m1 '^tipo=' "$ROT" | cut -d= -f2-)
log "jogo: $SECS s, --fps_limit=0 --resolution=1 --frames=13100 --shot_every=250 ${EXTRA:-}"
( cd "$G" && HOME=$LAB_HOME SDL_AUDIO_DRIVER=dummy SDL_VULKAN_LIBRARY=$L/lab/mvk-macos/libMoltenVK.dylib DYLD_LIBRARY_PATH=$L/lab/mvk-macos \
  env ${ENVX:-} nice -n 10 "./$GID" --seconds="$SECS" --shot="$OUT/shot" --stats=2 --script="$script" --press_len="$press" \
  --swkbd_text="$nome" --fps_limit=0 --resolution=1 --frames=13100 --shot_every=250 ${EXTRA:-} > "$OUT/run.log" 2>&1 ); rc=$?
cp "$DATA/state/recompiled/$GID/$GID.log" "$OUT/game.log" 2>/dev/null
cp "$OUT/runtime-de-antes" "$G/$GID.novo" && mv -f "$G/$GID.novo" "$G/$GID" && rm -f "$OUT/runtime-de-antes"
log "jogo saiu com $rc, runtime de antes devolvido"
python3 -I - "$OUT/game.log" > "$OUT/fps.txt" <<'PY'
import re, statistics, sys
w = [(float(t), float(f)) for t, f in re.findall(r"\[\s*([\d.]+)\] perf: ([\d.]+) frames a second", open(sys.argv[1], errors="replace").read())]
j = [f for t, f in w if t > 60]   # os primeiros 60 s sao o boot e o menu
print("janelas de 5 s: %d no total, %d depois dos 60 s" % (len(w), len(j)))
if j:
    print("depois dos 60 s: min %.1f, max %.1f, media %.1f, mediana %.1f, desvio %.1f" % (min(j), max(j), statistics.mean(j), statistics.median(j), statistics.pstdev(j)))
    for p in (30, 45, 55):
        print("  janelas abaixo de %d fps: %d de %d" % (p, sum(f < p for f in j), len(j)))
print("serie (s:fps): " + " ".join("%d:%.0f" % (t, f) for t, f in w))
PY
cat "$OUT/fps.txt"; log "fim"

# caso M1232: imagem_feito grava base:<sha> e objetivo() invalida marcador quando o commit muda
casos=$((casos + 1))
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null
  d=$OUT/m1232; mkdir -p "$d/src" "$d/rod" "$d/run"
  export GIT_CONFIG_GLOBAL=/dev/null
  git -C "$d/src" init -q
  echo a > "$d/src/f.c"; git -C "$d/src" -c user.name=t -c user.email=t@t add f.c
  git -C "$d/src" -c user.name=t -c user.email=t@t commit -qm c1
  SRC=$d/src RODADAS=$d/rod TARGET=macos AUTO_JOGO=G RUN=$d/run SNX_EXPLORA=1
  rel() { :; }; fps_piso() { echo 60; }; alvo_aviso() { :; }
  printf '{"outcome":"no failure logged","missed":[],"warnings":[]}\n' > "$RUN/scan.json"
  imagem_feito G "ok"
  echo "mesma-base: $(objetivo)"
  echo b > "$d/src/f.c"; git -C "$d/src" -c user.name=t -c user.email=t@t add f.c
  git -C "$d/src" -c user.name=t -c user.email=t@t commit -qm c2
  echo "outra-base: $(objetivo)"
) > "$OUT/M1232.txt" 2>&1
printf '%s\n' "mesma-base: fps" "outra-base: imagem" > "$OUT/M1232.esperado"
compara M1232 "$OUT/M1232.txt" "$OUT/M1232.esperado" || falhas=$((falhas + 1))

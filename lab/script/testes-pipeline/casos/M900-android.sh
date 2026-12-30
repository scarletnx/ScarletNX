# caso M900: plan.py descarta arquivos src/android/ dos lugares enviados ao planejador
casos=$((casos + 1))
( d=$OUT/m900; mkdir -p "$d/run" "$d/src/src/android/bridge" "$d/src/src/nx/gpu"
  export GIT_CONFIG_GLOBAL=/dev/null
  git -C "$d/src" init -q
  printf 'void jni(void) { LOG("erro gpu"); }\n' > "$d/src/src/android/bridge/gles.c"
  printf 'void vk(void) { LOG("erro gpu"); }\n' > "$d/src/src/nx/gpu/vk.c"
  git -C "$d/src" -c user.name=t -c user.email=t@t add src/
  git -C "$d/src" -c user.name=t -c user.email=t@t commit -qm init
  printf '{"outcome":"fatal","signature":"sig","error_lines":["erro gpu"]}\n' > "$d/run/scan.json"
  printf '{"category":"GPU"}\n' > "$d/run/analysis.json"
  : > "$d/run/jogo.log"
  SNX_PLAN_EXTRA="src/android/bridge/gles.c:1-1 src/nx/gpu/vk.c:1-1" SNX_PLAN_SO_PROMPT=1 python3 -I "$HERE/plan.py" m "$d/run" "$d/src" >/dev/null
  grep -q "src/android/" "$d/run/locais.json" && echo "tem-android: sim" || echo "tem-android: nao"
  grep -q "src/nx/gpu/vk.c" "$d/run/locais.json" && echo "tem-nx: sim" || echo "tem-nx: nao"
) > "$OUT/M900.txt" 2>&1
printf '%s\n' "tem-android: nao" "tem-nx: sim" > "$OUT/M900.esperado"
compara M900 "$OUT/M900.txt" "$OUT/M900.esperado" || falhas=$((falhas + 1))

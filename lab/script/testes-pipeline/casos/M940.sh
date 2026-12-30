# caso M940: copia de autorun.txt valida presenca no iPhone via phone_get
casos=$((casos + 1))
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  d=$OUT/m940; mkdir -p "$d/runs"; RUNS_DIR=$d/runs UDID=U
  info() { :; }; aviso() { echo "aviso: $*"; }; limite() { shift; "$@"; }
  sem_last_run_ios() { :; }; _toques_escolhe() { return 0; }; _toques_vpn() { return 0; }
  _toques_abre() { return 0; }; _toques_log_syslog() { :; }; ios_roteiro() { :; }; ios_fps() { return 0; }
  logsink_put() { :; }
  phone_put() { cp "$1" "$d/remote.txt"; }
  phone_get() { [ -f "$d/remote.txt" ] && [ "${FAIL_CHK:-0}" = 0 ] && cp "$d/remote.txt" "$2"; }
  dir=$d/run1; mkdir -p "$dir"
  printf '%s\n' "0100A" > "$dir/autorun.txt"
  local_ok=0
  phone_put "$dir/autorun.txt" "Documents/autorun.txt" && phone_get "Documents/autorun.txt" "$dir/autorun.chk" && cmp -s "$dir/autorun.txt" "$dir/autorun.chk" && local_ok=1
  echo "chk-ok: $local_ok"
  FAIL_CHK=1
  local_bad=0
  phone_put "$dir/autorun.txt" "Documents/autorun.txt" && phone_get "Documents/autorun.txt" "$dir/autorun.chk" && cmp -s "$dir/autorun.txt" "$dir/autorun.chk" && local_bad=1 || :
  echo "chk-fail: $local_bad"
) > "$OUT/M940.txt" 2>&1
printf '%s\n' "chk-ok: 1" "chk-fail: 0" > "$OUT/M940.esperado"
compara M940 "$OUT/M940.txt" "$OUT/M940.esperado" || falhas=$((falhas + 1))

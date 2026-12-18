#!/bin/bash
# testar-teorias.sh TARGET JOGO TEORIA: a passada de uma teoria, a opcao 7 do menu (Fernando, 2026-11-05). TARGET e ios
# ou macos. TEORIA e o nome de teorias/<nome>.txt (teorias.py lista). Cada variante roda no TARGET, com as corridas
# alternadas, e o relatorio fica em teorias/resultados/<nome>/<data>-<TARGET>-<title ID>/RELATORIO.md. So relatorio:
# nada vai ao MELHORIAS.md, ao PATCHES.md nem a uma branch. A trava e a da plataforma (lib/trava.sh), a mesma das
# passadas do iPhone e do Mac, entao uma teoria espera a passada que ja roda.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testar-teorias "$(cd "$(dirname "$0")" && pwd)" "$@"; }
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
[ $# -eq 3 ] || { sed -n '2,6p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
TARGET=$1 JOGO=$2 TEORIA=$3
case $TARGET in ios | macos) ;; *) echo "TARGET e ios ou macos, nao $TARGET"; exit 2 ;; esac
[ -f "$HERE/teorias/$TEORIA.txt" ] || { echo "Sem a teoria $HERE/teorias/$TEORIA.txt"; exit 2; }
python3 -I "$HERE/teorias.py" le "$TEORIA" > /dev/null || exit 2
id=$(game_id "$JOGO") || { echo "Jogo desconhecido: $JOGO"; exit 2; }
export TARGET
# um jogo de Switch 2 (2026-11-06): a base wt-switch2, o home-sw2 e a trava .lock-sw2, como a opcao 4 com um jogo de Switch 2 (lib/config.sh)
trava=$TARGET
# 2026-11-16: o Switch 2 tambem no iPhone, com a .lock-ios (o iPhone e um so) e a base wt-switch2-ios (lib/config.sh)
if is_sw2 "$id"; then
    export SNX_SW2=1
    [ "$TARGET" = macos ] && trava=sw2
fi
caffeinate -dimsu -w $$ &
. "$HERE/lib/trava.sh"
toma_trava "$trava" "$(basename "$0") $TARGET $id $TEORIA"
trap 'type log_fim >/dev/null 2>&1 && log_fim testar-teorias $?; rm -f "$LOCK/dono"; rmdir "$LOCK" 2>/dev/null' EXIT
# o Switch 2 roda no mesmo Mac com outra trava (.lock-sw2): uma teoria do Mac espera ele terminar
while [ "$trava" = macos ] && [ -d "$HERE/testes/.lock-sw2" ] &&
    kill -0 "$(grep -oE 'PID [0-9]+' "$HERE/testes/.lock-sw2/dono" 2>/dev/null | cut -d' ' -f2)" 2>/dev/null; do
    echo "$(date +%H:%M) esperando a passada do Switch 2 no Mac: $(cat "$HERE/testes/.lock-sw2/dono" 2>/dev/null)"; sleep 300
done
res=$HERE/teorias/resultados/$TEORIA/$(date +%Y-%m-%d_%H%M)-$TARGET-$id
mkdir -p "$res"
echo "teoria $TEORIA: $TARGET, $id" | tee "$res/passada.log"
. "$HERE/base_main.sh"
. "$HERE/lib/parar.sh"
parar_vigia corrida="no fim da corrida"
if [ "${SNX_SW2:-0}" = 1 ] && [ "$TARGET" = ios ]; then atualiza_sw2_ios "$res/passada.log" || exit 1
elif [ "${SNX_SW2:-0}" = 1 ]; then atualiza_sw2 "$res/passada.log" || exit 1
else atualiza_main "$res/passada.log" || exit 1
    # macOS de Switch 1: a base e a main (Fernando, 2026-12-17)
    [ "$TARGET" = macos ] && { atualiza_macos "$res/passada.log" || exit 1; }
fi
AUTO=1 "$HERE/snx-etapas.sh" --teoria "$TEORIA" "$id" "$res" 2>&1 | tee >(perl "$HERE/lib/hora.pl" >> "$res/passada.log")
rc=${PIPESTATUS[0]}
if [ -s "$res/RELATORIO.md" ]; then
    echo "== $(date +%H:%M) fim da teoria: $res/RELATORIO.md" | tee -a "$res/passada.log"
else
    echo "== $(date +%H:%M) a teoria parou sem relatorio (saida $rc): veja $res/passada.log" | tee -a "$res/passada.log"
fi
exit "$rc"

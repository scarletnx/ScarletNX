#!/bin/bash
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio recompila-mac "$(cd "$(dirname "$0")" && pwd)" "$@"; }
trap 'type log_fim >/dev/null 2>&1 && log_fim recompila-mac $?' EXIT
# recompila-mac.sh GAME [--KEY=VALUE ...]: recompiles a game for this Mac, as iphone/recompile-macos.sh does.
# A Switch 2 game (title ID 04...) has no NSP: it recompiles the extracted folder $DATA/cache/work/<title ID>
# (common.sh, sw2_ids). Any other game goes to recompile-macos.sh, which is read-only (Fernando, 2026-10-31)
set -euo pipefail
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
[ $# -ge 1 ] || die "usage: recompila-mac.sh GAME [--KEY=VALUE ...]"
id=$(game_id "$1")
usa_home_do_jogo "$id"
is_sw2 "$id" || exec "$HOME/Documents/ScarletNX/lab/iphone/recompile-macos.sh" "$@"
shift
extra=()
for a in "$@"; do [ "$a" = --no-update ] || extra+=("$a"); done
w=$DATA/cache/work/$id
[ -d "$w/exefs" ] || die "no extracted Switch 2 dump in $w (it needs exefs/ and romfs/)"
b=$(recompiler)
say "game:   $(sw2_nome "$id") ($id, Switch 2, $w)"
say "source: $(git -C "$SRC" log -1 --format='%h %s')"
wait_machine_free
t0=$(date +%s)
HOME=$LAB_HOME "$b" -r "$w" ${extra[@]+"${extra[@]}"}
say "game ready in $(( ($(date +%s) - t0) / 60 )) min: $DATA/recompiled/$id"

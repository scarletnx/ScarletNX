#!/bin/bash
# testar-matriz.sh JOGO_SW1 JOGO_SW2: one pass on the 4 cells of the matrix, one after the other (M1301, 2026-11-25).
# The cells are the Mac with a Switch 1 game, the Mac with a Switch 2 game, the iPhone with the Switch 1 game and the
# iPhone with the Switch 2 game. Each cell is a pass of testar-macos.sh or testar-iphone.sh, with its own lock, and
# SNX_MAX_RODADAS rounds (3 by default), because an exploratory pass has no cap. The pass of a cell reads the modes of
# the menu (SNX_MODO, SNX_MINUTOS, SNX_IOS_SEM_SENHA, SNX_IOS_SEM_JIT) from the environment. A Switch 2 game on the
# iPhone runs only with JIT, so its cell drops SNX_IOS_SEM_JIT. At the end, testes/<data>-matriz/RELATORIO.md has the
# result of each cell, problemas.py tabela for the 2 games and problemas.py verifica.
# SNX_MATRIZ_SECO=1 prints the command of each cell and runs nothing (for testa-pipeline).
set -uo pipefail
unset SNX_CLAUDE   # Fernando, 2026-11-21: the scripts never call Claude Code
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testar-matriz "$(cd "$(dirname "$0")" && pwd)" "$@"; }
trap 'type log_fim >/dev/null 2>&1 && log_fim testar-matriz $?' EXIT
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
. "$HERE/lib/parar.sh"
[ $# = 2 ] || { echo "uso: testar-matriz.sh JOGO_SW1 JOGO_SW2"; exit 2; }
sw1=$(game_id "$1") && sw2=$(game_id "$2") || { echo "testar-matriz.sh: jogo desconhecido"; exit 2; }
is_sw2 "$sw1" && { echo "testar-matriz.sh: $1 e de Switch 2, o primeiro jogo e de Switch 1"; exit 2; }
is_sw2 "$sw2" || { echo "testar-matriz.sh: $2 e de Switch 1, o segundo jogo e de Switch 2"; exit 2; }
export SNX_MAX_RODADAS=${SNX_MAX_RODADAS:-3}
# a worktree that git no longer knows: on 2026-11-25 19 of them (wt-test-ios and others) had lost their entry in
# .git/worktrees, and the iPhone cells stopped with "fatal: not a git repository: (null)" after 2 hours of the Mac cells
quebradas=$(for f in "$HOME"/Documents/ScarletNX/lab/wt-*/.git; do [ -f "$f" ] && ! [ -d "$(sed -n 's/^gitdir: //p' "$f")" ] && basename "$(dirname "$f")"; done | tr '\n' ' ')
[ -z "$quebradas" ] || { echo "testar-matriz.sh: o git nao conhece estas worktrees: $quebradas"; exit 2; }
passada=${SNX_MATRIZ_PASTA:-$HERE/testes/$(date +%Y-%m-%d_%H%M)-matriz}
mkdir -p "$passada"
[ -n "${SNX_MATRIZ_SECO:-}" ] || { caffeinate -dimsu -w $$ & parar_vigia alvo="no fim do alvo" etapa="no fim da etapa" rodada="no fim da rodada"; }
echo "matriz: $sw1 (Switch 1) e $sw2 (Switch 2), $SNX_MAX_RODADAS rodada(s) por celula" | tee "$passada/passada.log"
resumo=()
for c in "macos $sw1" "macos $sw2" "ios $sw1" "ios $sw2"; do
    set -- $c
    alvo=$1 jogo=$2 script=testar-macos.sh nome=Mac
    [ "$alvo" = ios ] && script=testar-iphone.sh nome=iPhone
    is_sw2 "$jogo" && nome="$nome (Switch 2)"
    if parar_pedido; then
        echo "== $(date +%H:%M) PAROU pelo Ctrl+Esc: as celulas que faltam ficam para outra passada" | tee -a "$passada/passada.log"
        break
    fi
    sem_jit=${SNX_IOS_SEM_JIT:-}
    is_sw2 "$jogo" && sem_jit=""
    echo "== $(date +%H:%M) celula $nome: $script $jogo" | tee -a "$passada/passada.log"
    if [ -n "${SNX_MATRIZ_SECO:-}" ]; then
        echo "SNX_IOS_SEM_JIT=$sem_jit bash $script $jogo"; rc=0
    else
        SNX_IOS_SEM_JIT=$sem_jit bash "$HERE/$script" "$jogo"; rc=$?
    fi
    # the testar-*.sh pass of the cell writes its own folder in testes/: the newest one after the start of the cell
    resumo+=("| $nome | $jogo | $([ "$rc" = 0 ] && echo ok || echo "saiu com $rc") |")
done
{
    printf '# Matriz %s\n\n| Celula | Jogo | Passada |\n|---|---|---|\n' "$(basename "$passada")"
    printf '%s\n' ${resumo[@]+"${resumo[@]}"}
    printf '\n## Problemas\n\n'
    python3 -I "$HERE/problemas.py" tabela "$sw1"; python3 -I "$HERE/problemas.py" tabela "$sw2" | tail -n +3
    printf '\n## Commits e as celulas que eles mudam\n\n'
    python3 -I "$HERE/problemas.py" verifica
} > "$passada/RELATORIO.md" 2>&1
echo "== $(date +%H:%M) fim da matriz: $passada/RELATORIO.md" | tee -a "$passada/passada.log"
[ -n "${SNX_MATRIZ_SECO:-}" ] || parar_solta

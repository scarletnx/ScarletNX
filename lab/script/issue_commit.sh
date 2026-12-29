#!/bin/bash
# issue_commit.sh N RUN_ISSUE: the local commit of an issue fix (the option "Issues abertas", plan issues-option.md
# revision 4). It reads RUN_ISSUE/<platform>/resultado.txt of this pass. With no ACEITO, no commit. The first platform
# with ACEITO, in the order macos, sw2, sim, ios, gives the run folder and the base tree (its src.txt). The branch is
# issue-<N>-<date> in the worktree ~/Documents/ScarletNX/lab/wt-issues/issue-<N>-<date>, from the HEAD of that tree. The subject ends
# with (partial) when a platform of the set has no ACEITO (R6). It never pushes.
# Prints the line of commit_patch.py (COMMIT <sha> <subject>, or PENDENTE: <reason>), or "SEM COMMIT: <why>".
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio issue_commit "$(cd "$(dirname "$0")" && pwd)" "$@"; }
trap 'type log_fim >/dev/null 2>&1 && log_fim issue_commit $?' EXIT
n=$1 ri=$2
nome() { case $1 in macos) echo macOS ;; sw2) echo "SW2 (a Switch 2 game on macOS)" ;; sim) echo "the iOS Simulator" ;; ios) echo iOS ;; *) echo "$1" ;; esac; }
run="" verificado=() parcial=""
for p in macos sw2 sim ios; do
    [ -f "$ri/$p/resultado.txt" ] || continue
    if grep -q '^ACEITO' "$ri/$p/resultado.txt"; then
        [ -n "$run" ] || run=$ri/$p
        verificado+=("$(nome "$p")")
    else
        parcial=" (partial)"
    fi
done
[ -n "$run" ] || { echo "SEM COMMIT: nenhuma plataforma com ACEITO"; exit 0; }
repo=$(cat "$run/src.txt" 2>/dev/null)
[ -d "$repo" ] || { echo "SEM COMMIT: sem a arvore base ($run/src.txt)"; exit 0; }
est=$HERE/features/estado/i$n.md
titulo=$(sed -n '1s/^# Issue #[0-9]*: //p' "$est" 2>/dev/null)
pedido=$(sed -n '1s/^# #[0-9]*: //p' "$ri/issue.md" 2>/dev/null)
data=$(date +%Y%m%d-%H%M)   # a second pass never writes on the branch of the first one
printf '%s (#%s)%s\n' "${titulo:-Fix issue $n}" "$n" "$parcial" > "$ri/assunto.txt"
{   printf 'The issue #%s asked: %s\n\n' "$n" "${pedido:-(no title)}"
    printf 'The steps:\n'
    grep '^STEP [0-9]' "$est" 2>/dev/null | sed 's/^/- /'
    printf '\nNo regression, and the check of each step passed.\n\n'
    printf 'Verified on: %s\n\n' "$(IFS=,; echo "${verificado[*]}" | sed 's/,/, /g')"
    printf 'This commit came from the logcls pipeline (%s). Read it again before a PR.\n' "$(basename "$ri")"
} > "$ri/corpo.txt"
alvo=$(basename "$run")
SNX_COMMIT_WT=$HOME/Documents/ScarletNX/lab/wt-issues/issue-$n-$data SNX_COMMIT_BRANCH=issue-$n-$data \
    SNX_COMMIT_ASSUNTO=$ri/assunto.txt SNX_COMMIT_CORPO=$ri/corpo.txt \
    python3 -I "$HERE/commit_patch.py" "$run" "$repo" feature ACEITO - "$alvo"

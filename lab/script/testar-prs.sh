#!/bin/bash
# testar-prs.sh TARGET JOGO [PR...]: uma passada de pull requests (Fernando, 2026-11-04). TARGET e ios, sim, macos ou
# mini (o mini-server, so o Z-A: mini-pr.sh roda la).
# Sem PR, os PRs abertos de scarletnx/ScarletNX que nao sao rascunho e que ainda nao foram testados neste commit, nesta
# plataforma e neste jogo (prs/testados.tsv). Cada PR roda snx-etapas.sh --pr: o build e todos os testes com o PR, e o
# jogo com o PR contra a main. Cada PR fica em prs/<TARGET>/<data>-pr<N>-<jogo>/ (RELATORIO.md e comentario.md, o
# rascunho em ingles). A passada fica em testes/<data>-prs-<TARGET>/RELATORIO.md. Nada vai ao GitHub.
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testar-prs "$(cd "$(dirname "$0")" && pwd)" "$@"; }
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
[ $# -ge 2 ] || { sed -n '2,6p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
TARGET=$1 JOGO=$2
shift 2
case $TARGET in ios | sim | macos | mini) ;; *) echo "TARGET e ios, sim, macos ou mini, nao $TARGET"; exit 2 ;; esac
# o mini-server so tem o Z-A (extraido em data/.cache/scarletnx/work/Game)
[ "$TARGET" = mini ] && JOGO=0100F43008C44000
export TARGET
caffeinate -dimsu -w $$ &
# o mesmo lock das passadas da plataforma (.lock-ios do iPhone, .lock-sim do simulador, .lock do macOS). O mini-server
# tem o dele: um teste por vez la, e o Mac fica livre
. "$HERE/lib/trava.sh"
toma_trava "$TARGET" "$(basename "$0") $TARGET $JOGO"
trap 'type log_fim >/dev/null 2>&1 && log_fim testar-prs $?; rm -f "$LOCK/dono"; rmdir "$LOCK" 2>/dev/null' EXIT
passada=$HERE/testes/$(date +%Y-%m-%d_%H%M)-prs-$TARGET
mkdir -p "$passada"
id=$(game_id "$JOGO") || { echo "Jogo desconhecido: $JOGO" | tee "$passada/passada.log"; exit 1; }
. "$HERE/base_main.sh"
. "$HERE/lib/parar.sh"
parar_vigia etapa="no fim da etapa" pr="no fim do PR"
# a base de cada plataforma (o SRC de lib/config.sh). O sim e o macos tambem fazem o atualiza_main de antes: o fetch, a
# conta de commits atras e a build de macOS da wt-main
case $TARGET in
    # desde 2026-12-17 (Fernando) cada alvo usa a main, tambem o mini-server (pr_mini manda a main para la)
    *) atualiza_main "$passada/passada.log" || exit 1; src=$HOME/Documents/ScarletNX/lab/main ;;
esac
main=$(git -C "$src" rev-parse --short=8 HEAD)
gh_() { GH_CONFIG_DIR=$HOME/.config/gh-odntht gh "$@"; }
prs=("$@")
if [ ${#prs[@]} -eq 0 ]; then
    # numero e head de cada PR aberto que nao e rascunho, do mais novo para o mais velho
    while read -r num headsha; do
        [ -n "$num" ] || continue
        grep -qxF "$(printf '%s\t%s\t%s\t%s' "$num" "$headsha" "$TARGET" "$id")" "$HERE/prs/testados.tsv" 2>/dev/null && continue
        prs+=("$num")
    done <<< "$(gh_ pr list -R scarletnx/ScarletNX --state open --limit 100 --json number,headRefOid,isDraft \
        --jq '.[] | select(.isDraft | not) | "\(.number) \(.headRefOid[0:8])"')"
fi
echo "passada de PRs: $TARGET, $id, main $main, ${#prs[@]} PR(s): ${prs[*]:-nenhum}" | tee "$passada/passada.log"
mkdir -p "$HERE/prs"
for pr in ${prs[@]+"${prs[@]}"}; do
    parar_pedido && { echo "== $(date +%H:%M) PAROU pelo Ctrl+Esc: os PRs que faltam ficam para outra passada" | tee -a "$passada/passada.log"; break; }
    [ "$TARGET" = mini ] || wait_machine_free
    echo "== $(date +%H:%M) PR #$pr" | tee -a "$passada/passada.log"
    touch "$passada/.inicio-$pr"
    "$HERE/snx-etapas.sh" --pr "$pr" "$id" 2>&1 | tee >(perl "$HERE/lib/hora.pl" > "$passada/pr$pr.txt")
    run=$(ls -1dt "$HERE/prs/$TARGET"/*-pr"$pr"-"$id"/ 2>/dev/null | head -1)
    if [ -z "$run" ] || [ ! "${run%/}" -nt "$passada/.inicio-$pr" ]; then
        echo "== $(date +%H:%M) PR #$pr: nenhum relatorio novo (veja $passada/pr$pr.txt)" | tee -a "$passada/passada.log"; continue
    fi
    { printf '\n'; cat "${run}RELATORIO.md"; printf '\nPasta: %s\n' "$run"; } >> "$passada/RELATORIO.md"
    echo "== $(date +%H:%M) PR #$pr: $(sed -n 's/^- veredito: //p; s/^- etapa 8 (build e ctest): //p' "${run}RELATORIO.md" | tail -1)" | tee -a "$passada/passada.log"
    # so um PR que chegou ao fim da etapa 8 conta como testado: um gh sem rede tenta de novo na proxima passada.
    # Uma falha da maquina (arvore suja, main, disco, build da main, recompilacao) tambem tenta de novo.
    [ -s "${run}teste.txt" ] && ! grep -qE 'ainda roda no mini-server|tem mudancas|nao chegou ao mini-server|GB livres|build da main falhou|recompilacao' "${run}teste.txt" && printf '%s\t%s\t%s\t%s\n' "$pr" "$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1]))['headRefOid'][:8])" "${run}pr.json")" \
        "$TARGET" "$id" >> "$HERE/prs/testados.tsv"
done
echo "== $(date +%H:%M) fim da passada: $passada/RELATORIO.md" | tee -a "$passada/passada.log"

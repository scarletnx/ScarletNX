#!/bin/bash
# melhorias-paralelo.sh [N] [--so-prepara]: aplica as entradas do MELHORIAS.md com N workers ao mesmo tempo (1 por padrao desde 2026-11-21,
# de 1 a 5). Plano melhorias-3workers (Fernando, 2026-11-13). Todas as categorias desde 2026-11-19 (Fernando).
# Cada worker e um melhorias-todas.sh na sua worktree (~/Documents/ScarletNX/lab/script-wt/wN, branch melhorias/wN), com a lista do main
# (--lista). O aplica_melhoria.py da worktree reserva os arquivos da entrada (testes/claims do main) e leva o commit ao
# main por fast-forward, um worker por vez, depois do testa-pipeline.sh sobre o main daquele momento.
# Cada worktree recebe as copias dos jogo.log de testes-pipeline/ (fora do git, e o testa-pipeline.sh precisa deles) e
# links para rodadas, rodadas-ios, rodadas-sim e rodadas-switch2 do main (o aplica_melhoria.py le a rodada da entrada).
# Cada categoria vai aos workers: o aplica_melhoria.py so muda arquivos do logcls e do FORA_OK, e o teste de todas e o
# testa-pipeline.sh, sem build do ScarletNX. O que os workers dividem tem trava: um arquivo (testes/claims), o FORA_OK
# (a trava FORA do claim), o main e a wt-switch2 (integra). --script: so as Script, como antes de 2026-11-19.
# --categoria=X: so as entradas da categoria X, tambem nos N workers.
# --cada=K: cada worker para depois de K entradas (o N de melhorias-todas.sh). A 1a run do plano: 3 workers, --cada=2.
# --todas: o padrao, aceito para quem ja chama assim (etapas/auto.sh, 1 worker no fim de cada rodada do exploratorio).
# --prazo=M: o fim em M minutos (SNX_MELHORIA_ATE), contados aqui, antes das worktrees e da espera pela maquina livre.
# A espera faz parte dos 30 minutos da decisao D4 (o fim de cada rodada do exploratorio usa --prazo=30), e ela para no
# prazo. Com o prazo passado, nem o Ollama nem os workers sobem. Um SNX_MELHORIA_ATE de fora vale do mesmo jeito.
# --so-prepara: so faz as worktrees, sem os workers (testa-pipeline.sh). SNX_MELHORIA_WT: outra pasta de worktrees.
# Ctrl+C para todos os workers agora, e o patch de cada um e desfeito. Ctrl+Esc: cada worker para no fim da sua entrada.
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio melhorias-paralelo "$(cd "$(dirname "$0")" && pwd)" "$@"; }
WT=${SNX_MELHORIA_WT:-$HOME/Documents/ScarletNX/lab/script-wt}
n=1 so_prepara="" cada=() cat=() inicio=$(date +%s)
for a in "$@"; do
    case $a in
    --so-prepara) so_prepara=1 ;;
    --todas) cat=() ;;
    --script) cat=(--categoria Script) ;;
    --categoria=?*) cat=(--categoria "${a#--categoria=}") ;;
    [1-5]) n=$a ;;
    --cada=[1-9]*) cada=("${a#--cada=}") ;;
    --prazo=[0-9]*) export SNX_MELHORIA_ATE=$(( $(date +%s) + ${a#--prazo=} * 60 )) ;;
    *) echo "uso: melhorias-paralelo.sh [1-5] [--cada=K] [--todas | --script | --categoria=X] [--prazo=M] [--so-prepara]"; exit 2 ;;
    esac
done
. "$HERE/lib/worktree.sh"
prepara() { faz_worktree "$WT/$1"; }   # prepara wN: lib/worktree.sh
# uma run por vez: o prepara faz o reset --hard de cada wN, e uma segunda run apagava o trabalho dos workers da primeira.
# O macOS nao tem o flock(1): o python3 trava o fd 9 do shell, e a trava fica com esse fd (e com o de cada worker)
mkdir -p "$HERE/testes"
exec 9> "$HERE/testes/.melhorias-paralelo.lock"
python3 -I -c 'import fcntl; fcntl.flock(9, fcntl.LOCK_EX | fcntl.LOCK_NB)' 2> /dev/null ||
    { echo "melhorias-paralelo: outra run ja roda (testes/.melhorias-paralelo.lock), esta sai sem fazer nada"; exit 0; }
for i in $(seq 1 "$n"); do prepara "w$i" || { echo "melhorias-paralelo: a worktree w$i falhou"; exit 1; }; done
[ -n "$so_prepara" ] && exit 0
# confere_main: lib/worktree.sh (plano autonomia, passo 1)
confere_main || exit 1
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
prazo_passou() { [ -n "${SNX_MELHORIA_ATE:-}" ] && [ "$(date +%s)" -ge "$SNX_MELHORIA_ATE" ]; }
if [ -n "${SNX_MELHORIA_ATE:-}" ]; then
    # o wait_machine_free num subshell: a espera acaba no prazo, sem uma copia da conferencia do common.sh
    wait_machine_free 9>&- & espera=$!   # sem o fd 9: um sleep da espera fica vivo depois do kill, e a trava com ele
    while kill -0 "$espera" 2>/dev/null && ! prazo_passou; do sleep 1; done
    kill "$espera" 2>/dev/null; wait "$espera" 2>/dev/null
    prazo_passou && { echo "melhorias-paralelo: fim: 0 entrada(s), o prazo SNX_MELHORIA_ATE passou na espera pela maquina livre"; exit 0; }
else
    wait_machine_free
fi
# o Ollama uma vez aqui: sem ele, cada worker subia o seu ollama serve, e o primeiro que acabasse o parava para os outros
ollama_no_ar() { curl -s -o /dev/null http://127.0.0.1:11434/api/version; }
if ! ollama_no_ar; then
    echo "subindo ollama serve"
    OLLAMA_FLASH_ATTENTION=1 OLLAMA_KV_CACHE_TYPE=q8_0 nohup ollama serve >> "$HOME/lab-ollama/serve.log" 2>&1 9>&- &   # sem o fd 9: o ollama fica no ar depois da run, e a trava nao
    subi_ollama=$!
    for _ in $(seq 1 30); do ollama_no_ar && break; sleep 1; done
    ollama_no_ar || echo "aviso: o ollama serve nao subiu em 30 s (~/lab-ollama/serve.log), sigo sem o modelo local"
fi
. "$HERE/lib/parar.sh"
parar_vigia entrada="no fim da entrada" 9>&-   # o leitor sem o fd 9 (a trava). exporta PARAR_ARQ: os workers leem esse arquivo, sem leitor proprio
pids=()
para() { for p in ${pids[@]+"${pids[@]}"}; do kill -TERM -- "-$p" 2>/dev/null; done; }
parado=""
trap 'echo "melhorias-paralelo: Ctrl+C, paro os $n workers"; parado=1; para' INT TERM
python3 -I "$HERE/lint_melhorias.py" "$HERE/MELHORIAS.md" || echo "aviso: o lint_melhorias.py falhou"   # M1248: sem modelo
set -m   # cada worker no seu grupo de processos: o kill do grupo chega tambem ao aplica_melhoria.py e ao caffeinate
for i in $(seq 1 "$n"); do
    # 15 s entre os workers (Fernando, 2026-11-20): o --escolhe de cada worker solta a trava ao sair, e os 3 no mesmo
    # segundo davam a mesma entrada na linha "comeca" e no nome do log. Em 15 s o worker de antes ja travou a dele
    [ "$i" -gt 1 ] && sleep 15
    [ -n "$parado" ] && break   # um Ctrl+C no sleep nao abre os workers que faltam
    SNX_MELHORIA_WORKER=w$i SNX_MELHORIA_MAIN=$HERE SNX_OC_ESGOTADOS=$HERE/cota-esgotada.tsv \
        SNX_OC_CHAMADAS=$HERE/oc-chamadas.tsv "$WT/w$i/melhorias-todas.sh" ${cat[@]+"${cat[@]}"} --lista "$HERE/MELHORIAS.md" \
        ${cada[@]+"${cada[@]}"} < /dev/null > >(sed -u "s/^/w$i /") 2>&1 &
    pids+=($!)
done
set +m
# so os workers: um wait sem argumento esperava tambem o ollama serve de cima, que nao sai (2026-11-13, a 1a run ficou
# parada 25 min depois do fim dos 3). Um Ctrl+C interrompe o wait, e o laco espera os workers acabarem de verdade
while kill -0 "${pids[@]}" 2>/dev/null; do wait "${pids[@]}" 2>/dev/null; done
parar_solta
[ -n "${subi_ollama:-}" ] && kill "$subi_ollama" 2>/dev/null
echo "melhorias-paralelo: fim dos $n workers (as linhas de cada um: $WT/wN/melhorias-todas.log)"
# plano autonomia, passo 2: o relatorio da passada (testes/passadas/). Depois de um Ctrl+C tambem: o trap nao sai do script
python3 -I "$HERE/relatorio_passada.py" "$inicio" "$WT" "$HERE" || echo "aviso: o relatorio_passada.py falhou"

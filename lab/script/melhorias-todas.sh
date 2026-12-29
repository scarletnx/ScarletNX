#!/bin/bash
# melhorias-todas.sh [--categoria X] [N | MNNN...]: run aplica_melhoria.py again and again (Fernando, 2026-11-03: "pode rodar as
# melhorias ... que nao precisam do iphone"). Option 8 of the Etapas menu calls it (2026-11-06).
#   no argument   every open entry, until none is left for the pipeline
#   N             at most N entries, in the order of aplica_melhoria.py
#   MNNN...       these entries, in this order (aplica_melhoria.py --id), also after 2 tries
#   --categoria X only the entries of category X (iOS, MacOS, SW2, Simulador, Mini, Script; categoria.py)
#   --lista PATH  the list of entries (default: MELHORIAS.md of this folder). A worker of melhorias-paralelo.sh runs in
#                 its worktree and takes the list of the main tree
# Each run commits one entry or counts one try, so the loop ends. It stops:
#   - after 10 different entries in a row fail in a way that can come from the system and not from the entry: the
#     self-test, an error of the model call (timeout, quota, network) or a failed commit (tipo_falha). A person must look.
#     A failure of the entry itself does not count: a PROBLEM of the reviewer, a patch out of the entry or that does
#     not apply, another place, a discard. That entry keeps its count of tries, and after 2 tries the pipeline leaves
#     it for a person (Fernando, 2026-11-06: before, 2 tries of one bad entry stopped the whole loop)
#   - on a run that changes nothing (an entry with changes that are not in a commit, or another application runs)
#   - when the disk has less than 2 GiB free (testa-pipeline.sh and the model's tools write files)
#   - before the next entry when the time SNX_MELHORIA_ATE (a Unix time) is past. An entry that runs ends first. The end
#     of an exploratory round sets it to 30 minutes (etapas/auto.sh, the automatic-session plan, part C, decision D4)
# It does not wait for other sessions (Fernando, 2026-11-07: "nao quero que ele pare por conta de outro"). When the files
# of an entry have changes that are not in a commit, aplica_melhoria.py leaves the entry, and the loop skips it (--pula)
# and takes the next one. The commits name their files, so they do not take the work of another session.
# The lines of each run: melhorias-todas.log. Each line goes to stdout too. Before each entry: a "comeca" line with the
# path of its log. After it: the last line of the run, and a line with the path of its log. All the output of each try
# (the model of the patch, of the review, the checks): testes/melhorias/DATE-MNNN.log.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio melhorias-todas "$(cd "$(dirname "$0")" && pwd)" "$@"; }
export SNX_MELHORIAS_RUN=$$
log=$HERE/melhorias-todas.log
diga() { echo "$(date +%H:%M:%S) $*" | tee -a "$log"; }
# titulo_mel TEXTO: o titulo da janela do Terminal, com o caminho do menu (SNX_TITULO) e a entrada que roda (este script nao le lib/config.sh)
titulo_mel() { { printf '\033]0;%s\007' "${SNX_TITULO:-Melhorias} · $1" > /dev/tty; } 2>/dev/null || :; }
max=0 ids=() cat=() lista=$HERE/MELHORIAS.md
uso() { echo "uso: melhorias-todas.sh [--categoria X] [--lista PATH] [N | MNNN...]"; exit 2; }
while :; do
    case ${1:-} in
    --categoria) [ -n "${2:-}" ] || uso; cat=(--categoria "$2"); shift 2 ;;
    --lista) [ -f "${2:-}" ] || uso; lista=$2; shift 2 ;;
    *) break ;;
    esac
done
for a in "$@"; do
    case $a in
    [Mm][0-9]*) ids+=("${a#[Mm]}") ;;
    *[!0-9]* | "") uso ;;
    *) max=$a ;;
    esac
done
tipo_falha() {   # tipo_falha LINHA: ok, entrada (a falha e da entrada) or sistema (it can be the same for each entry)
    case $1 in
    *" feita pelo pipeline"*) echo ok ;;
    *testa-pipeline* | *"o commit falhou"* | *"o Claude esta sem cota"*) echo sistema ;;
    *"sem patch, o modelo apontou"* | *"sem patch, o lugar certo"* | *"sem patch, o juiz so muda pelo Claude"* | *"sem patch, no usable answer"*) echo entrada ;;
    *"sem patch, "*) echo sistema ;;
    *) echo entrada ;;
    esac
}
prazo_passou() { [ -n "${SNX_MELHORIA_ATE:-}" ] && [ "$(date +%s)" -ge "$SNX_MELHORIA_ATE" ]; }
# before the Ollama start too: with the time past, the run starts nothing
prazo_passou && { diga "fim: 0 entrada(s), o prazo SNX_MELHORIA_ATE ja passou"; exit 0; }
# Ollama up before the first entry, like precisa_ollama of lib/menu.sh (this script does not source it). From the menu,
# option 8 already started it. If it is not up in 30 s, the loop continues: the online models and the Opus still work.
# This script stops the ollama serve that it started when it exits
ollama_no_ar() { curl -s -o /dev/null http://127.0.0.1:11434/api/version; }
if ! ollama_no_ar; then
    diga "subindo ollama serve"
    OLLAMA_FLASH_ATTENTION=1 OLLAMA_KV_CACHE_TYPE=q8_0 nohup ollama serve >> "$HOME/lab-ollama/serve.log" 2>&1 &
    subi_ollama=$!
    trap 'type log_fim >/dev/null 2>&1 && log_fim melhorias-todas $?; kill "$subi_ollama" 2>/dev/null' EXIT
    for _ in $(seq 1 30); do ollama_no_ar && break; sleep 1; done
    ollama_no_ar || diga "aviso: o ollama serve nao subiu em 30 s (~/lab-ollama/serve.log), sigo sem o modelo local"
fi
. "$HERE/lib/parar.sh"
parar_vigia entrada="no fim da entrada"
n=0 k=0 pulas="" falhas=" "   # falhas: the ids of the entries with a sistema failure since the last commit
while :; do
    parar_pedido && { diga "parou: Ctrl+Esc, no fim da entrada"; break; }
    prazo_passou && { diga "fim: $n entrada(s), o prazo SNX_MELHORIA_ATE passou"; break; }
    [ "$max" -gt 0 ] && [ "$n" -ge "$max" ] && { diga "fim: $n entrada(s), o limite pedido"; break; }
    if [ ${#ids[@]} -gt 0 ]; then
        [ "$k" -ge ${#ids[@]} ] && { diga "fim: as ${#ids[@]} entrada(s) pedidas"; break; }
        extra=(--id "${ids[$k]}"); k=$((k + 1))
    else
        extra=(${cat[@]+"${cat[@]}"})
        [ -n "$pulas" ] && extra+=(--pula "$pulas")
    fi
    pega=$(python3 -I "$HERE/aplica_melhoria.py" "$lista" --escolhe ${extra[@]+"${extra[@]}"})
    case $pega in
    aplica_melhoria:*)
        [ "${extra[0]:-}" = --id ] && { diga "pulada: M${extra[1]} nao esta aberta, e decisao ou nao tem arquivo"; continue; }
        diga "fim: $pega"; break ;;
    esac
    livre=$(df -k "$HERE" | awk 'NR == 2 {print int($4 / 1048576)}')
    [ "${livre:-0}" -lt 2 ] && { diga "parou: so ${livre:-0} GiB livres no disco"; break; }
    n=$((n + 1))
    det=$HERE/testes/melhorias/$(date +%Y-%m-%d_%H%M%S)-${pega%% *}.log   # each step of the try, also stderr
    mkdir -p "${det%/*}"
    diga "$n $pega: comeca (as etapas: $det)"
    # o "de N" so entra quando ha um limite pedido: sem limite, max e 0 e o titulo diria "de 0"
    if [ "$max" -gt 0 ]; then titulo_mel "${pega%% *} · $n de $max"; else titulo_mel "${pega%% *} · $n"; fi
    caffeinate -ims python3 -I "$HERE/aplica_melhoria.py" "$lista" ${extra[@]+"${extra[@]}"} >"$det" 2>&1
    rc=$?
    linha=$(tail -1 "$det")
    # If Ctrl+C stopped the run (exit code 130 or log line), report and exit the loop
    if [ "$rc" -eq 130 ] || [[ "$linha" == *"parado com Ctrl+C"* ]]; then
        diga "parou: Ctrl+C"
        break
    fi
    # the entry of the run: a worker (melhorias-paralelo.sh) can take another entry than --escolhe, when a worker
    # claimed that one in between
    id=$(sed -n 's/^aplica_melhoria: \(M[0-9]*\)[: ].*/\1/p' <<< "$linha")
    id=${id:-${pega%% *}}
    # M1035: the log file carries the entry that ran, not the one --escolhe gave
    if [ "$id" != "${pega%% *}" ] && [ -f "$det" ]; then
        antigo=$det
        det="${det%-${pega%% *}.log}-${id}.log"
        [ -e "$det" ] || mv "$antigo" "$det" 2>/dev/null || det=$antigo
    fi
    rotulo=$pega
    [ "$id" != "${pega%% *}" ] && rotulo=$id   # the label shows the entry that ran, not the one of --escolhe
    diga "$n $rotulo: $linha"
    [ -f "$det" ] && grep -E '^# .*: (sem cota|disjuntor|disjuntor-provedor), pulado |^# decidir .* descartada |^# .*: (nenhum modelo online respondeu, roda o local|sem memoria em 2 janelas)' "$det" \
        | awk '!seen[$0]++' | while IFS= read -r av; do diga "   aviso: ${av#\# }"; done
    diga "   as etapas: $det"
    case $linha in
    *"parar a passada: nenhum modelo com cota"*) diga "parou: ${linha#*parar a passada: }"; break ;;
    *"tem mudancas sem commit, fica para depois"*)
        [ "${extra[0]:-}" != --id ] && { n=$((n - 1)); pulas="$pulas$id,"; diga "pulada: $id, os arquivos tem mudancas de outra sessao"; }
        continue ;;
    *"o Claude esta sem cota"*)
        [ "${extra[0]:-}" != --id ] && pulas="$pulas$id," ;;
    *"fica para outra passada"*)   # worker mode: another worker holds a file of the entry. No try counted
        [ "${extra[0]:-}" != --id ] && { n=$((n - 1)); pulas="$pulas$id,"; diga "pulada: $id, fica para outra passada"; }
        continue ;;
    *"fica para depois"*) diga "parou: sem progresso"; break ;;
    esac
    case $(tipo_falha "$linha") in
    ok) falhas=" " ;;
    sistema) case $falhas in *" $id "*) ;; *) falhas="$falhas$id " ;; esac ;;
    esac
    [ $(echo $falhas | wc -w) -ge 10 ] && { diga "parou: 10 entradas seguidas com falha que pode ser do sistema ($falhas), a ultima: $linha"; break; }
done

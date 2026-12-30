#!/bin/bash
# testar-issues.sh MODO PLATAFORMA=JOGO... -- N...: uma passada de issues abertas (a opcao 6 "Issues abertas", plano
# issues-option.md revisao 4). MODO e auto ou confirma. Cada PLATAFORMA=JOGO e ios=ID, sim=ID, macos=ID ou sw2=ID: o
# jogo de cada plataforma da categoria. Uma issue roda em cada plataforma da categoria dela (issues_plataforma.py), na
# ordem macos, sw2, sim, ios, cada uma num processo (snx-etapas.sh --issue), com a trava dela so enquanto roda.
# Pula uma issue com o label "preview-effort: large" (a nao ser com SNX_ISSUES_GRANDES=1) e uma issue que um PR aberto
# cita como #N. Para entre duas issues em SNX_ISSUES_HORAS horas (8) ou SNX_ISSUES_MAX issues (10).
# Cada issue: issues/runs/<data>-issue<N>/ (RELATORIO.md e rascunho-pr.md, em ingles). A passada:
# testes/<data>-issues/RELATORIO.md. Um ACEITO vira um commit local em issue-<N>-<data> (issue_commit.sh). Nada vai ao GitHub.
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testar-issues "$(cd "$(dirname "$0")" && pwd)" "$@"; }
. "$HOME/Documents/ScarletNX/lab/iphone/common.sh"
. "$HERE/lib/trava.sh"
. "$HERE/base_main.sh"
. "$HERE/lib/parar.sh"
parar_vigia etapa="no fim da etapa" issue="no fim da issue"
[ $# -ge 3 ] || { sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
MODO=$1; shift
case $MODO in auto | confirma) ;; *) echo "MODO e auto ou confirma, nao $MODO"; exit 2 ;; esac
# /bin/bash 3.2 has no associative array: one variable for each platform
J_ios="" J_sim="" J_macos="" J_sw2=""
jogo_de() { eval "printf '%s' \"\${J_$1:-}\""; }
while [ $# -gt 0 ] && [ "$1" != -- ]; do
    case $1 in ios=* | sim=* | macos=* | sw2=*) eval "J_${1%%=*}=\${1#*=}" ;; *) echo "plataforma desconhecida: $1"; exit 2 ;; esac
    shift
done
[ "${1:-}" = -- ] && shift
[ $# -gt 0 ] || { echo "nenhuma issue depois de --"; exit 2; }
caffeinate -dimsu -w $$ &
dia=$(date +%Y-%m-%d_%H%M)
passada=$HERE/testes/$dia-issues
mkdir -p "$passada" "$HERE/issues/runs"
log=$passada/passada.log
LOCK=""
solta() { [ -n "$LOCK" ] && { rm -f "$LOCK/dono"; rmdir "$LOCK" 2>/dev/null; }; LOCK=""; }
trap 'type log_fim >/dev/null 2>&1 && log_fim testar-issues $?; solta' EXIT
diz() { echo "== $(date +%H:%M) $*" | tee -a "$log"; }
{ echo "# Passada de issues ($dia, modo $MODO)"; echo; } > "$passada/RELATORIO.md"

# a classificacao das issues novas ou mudadas, e as issues que um PR aberto cita
python3 -I "$HERE/issues_plataforma.py" classifica 2>> "$log" | tee -a "$log"
prs=" $(python3 -I "$HERE/issues.py" prs-abertos 2>> "$log" | tr '\n' ' ') "
abertas=$(python3 -I "$HERE/issues.py" abertas 2>> "$log")

atualiza() {   # atualiza PLATAFORMA: a base da plataforma (a tabela do plano)
    case $1 in
        ios) atualiza_iphone "$log" ;;
        sim) atualiza_sim "$log" ;;
        macos) atualiza_main "$log"; atualiza_macos "$log" ;;
        sw2) atualiza_sw2 "$log" ;;
    esac
}
plataformas() {   # plataformas N: os alvos da categoria, na ordem macos, sw2, sim, ios, ou "nao NOME"
    local cats out=() c p
    cats=$(python3 -I "$HERE/issues_plataforma.py" de "$1" 2>/dev/null) || { echo "nao sem-categoria"; return; }
    if [ "$cats" = Qualquer ]; then
        for p in macos sw2 sim ios; do [ -n "$(jogo_de "$p")" ] && out+=("$p"); done
        echo "${out[*]:-nao sem-jogo}"; return
    fi
    for c in $cats; do case $c in iOS | Simulador | macOS | SW2) ;; *) echo "nao $c"; return ;; esac; done
    for p in macos sw2 sim ios; do
        case $p in macos) c=macOS ;; sw2) c=SW2 ;; sim) c=Simulador ;; ios) c=iOS ;; esac
        printf '%s\n' "$cats" | grep -qx "$c" && out+=("$p")
    done
    echo "${out[*]:-}"
}

t0=$(date +%s) feitas=0
max=${SNX_ISSUES_MAX:-10} horas=${SNX_ISSUES_HORAS:-8}
diz "passada de issues: modo $MODO, jogos: $(for p in macos sw2 sim ios; do [ -n "$(jogo_de "$p")" ] && printf '%s=%s ' "$p" "$(jogo_de "$p")"; done), issues: $*"
for n in "$@"; do
    parar_pedido && { diz "PAROU pelo Ctrl+Esc: as issues que faltam ficam para outra passada"; echo "- Parou pelo Ctrl+Esc." >> "$passada/RELATORIO.md"; break; }
    # o orcamento, entre duas issues: a que roda termina, mesmo depois do limite
    if [ "$feitas" -ge "$max" ]; then diz "limite: $max issues"; echo "- Parou no limite de $max issues." >> "$passada/RELATORIO.md"; break; fi
    if [ $(( $(date +%s) - t0 )) -ge $(( horas * 3600 )) ]; then diz "limite: $horas h"; echo "- Parou no limite de $horas h." >> "$passada/RELATORIO.md"; break; fi
    linha=$(printf '%s\n' "$abertas" | awk -F'\t' -v n="$n" '$1 == n')
    [ -n "$linha" ] || { diz "#$n: nao esta entre as issues abertas"; echo "- #$n: nao esta aberta, pulada" >> "$passada/RELATORIO.md"; continue; }
    IFS=$'\t' read -r _ upd labels titulo <<< "$linha"
    case ",$labels," in *",preview-effort: large,"*)
        if [ "${SNX_ISSUES_GRANDES:-}" != 1 ]; then diz "#$n: preview-effort: large, pulada"; echo "- #$n $titulo: pulada (preview-effort: large)" >> "$passada/RELATORIO.md"; continue; fi ;;
    esac
    case $prs in *" $n "*) diz "#$n: um PR aberto cita a issue, pulada"; echo "- #$n $titulo: pulada (um PR aberto cita a issue)" >> "$passada/RELATORIO.md"; continue ;; esac
    plats=$(plataformas "$n")
    case $plats in nao\ *) diz "#$n: ${plats#nao } nao roda aqui, pulada"; echo "- #$n $titulo: pulada (${plats#nao } nao roda aqui)" >> "$passada/RELATORIO.md"; continue ;; esac
    cat=$(python3 -I "$HERE/issues_plataforma.py" de "$n" | paste -sd+ - | sed 's/+/ + /g')
    if [ "$MODO" = confirma ]; then
        printf '\n#%s: %s\n  categoria: %s, plataformas aqui: %s\n' "$n" "$titulo" "$cat" "$plats"
        parar_pausa; read -r -p "Rodar (r), pular (p) ou parar (s, 99 = voltar)? " resp < /dev/tty; parar_volta
        # 99 = voltar (2026-11-13): a passada ja comecou, entao 99 para, como o s, e o menu volta
        case $resp in p | P) echo "- #$n $titulo: pulada por voce" >> "$passada/RELATORIO.md"; continue ;; s | S | 99) diz "parou por voce"; break ;; esac
    fi
    feitas=$((feitas + 1))
    ri=$HERE/issues/runs/$(date +%Y-%m-%d_%H%M%S)-issue$n
    mkdir -p "$ri"
    primeira=1 res=()
    for p in $plats; do
        # "no fim da etapa": a plataforma de antes parou no meio, e esta issue fica sem commit
        parar_pedido etapa && { diz "#$n: PAROU pelo Ctrl+Esc no fim da etapa"; echo "- #$n $titulo: parou pelo Ctrl+Esc no fim da etapa" >> "$passada/RELATORIO.md"; break 2; }
        jogo=$(jogo_de "$p")
        if [ -z "$jogo" ]; then mkdir -p "$ri/$p"; echo "MAQUINA sem jogo para $p no menu" > "$ri/$p/resultado.txt"; res+=("$p MAQUINA"); continue; fi
        toma_trava "$p" "$(basename "$0") #$n $p"
        if ! atualiza "$p"; then
            mkdir -p "$ri/$p"; echo "MAQUINA a base de $p nao atualizou (passada.log)" > "$ri/$p/resultado.txt"
            solta; res+=("$p MAQUINA"); continue
        fi
        wait_machine_free
        diz "#$n no $p ($jogo)"
        tgt=$p sw2=0; [ "$p" = sw2 ] && tgt=macos sw2=1
        TARGET=$tgt SNX_SW2=$sw2 SNX_ISSUE_RUN=$ri SNX_ISSUE_UPDATED=$upd SNX_ISSUE_PRIMEIRA=$primeira \
            SNX_IOS_SEM_SENHA=${SNX_IOS_SEM_SENHA:-} SNX_IOS_SEM_JIT=${SNX_IOS_SEM_JIT:-} \
            "$HERE/snx-etapas.sh" --issue "$n" "$jogo" < /dev/null 2>&1 | perl "$HERE/lib/hora.pl" > "$passada/issue$n-$p.txt"
        solta
        primeira=0
        r=$(head -1 "$ri/$p/resultado.txt" 2>/dev/null)
        diz "#$n no $p: ${r:-sem resultado}"
        res+=("$p ${r%% *}")
        # R10: so uma plataforma que chegou ao fim das etapas conta como tentada. MAQUINA e SEM REVISAO tentam de novo
        case $r in ACEITO* | FALHOU* | PULADA*) cat "$ri/$p/tentada.txt" >> "$HERE/issues/tentadas.tsv" ;; esac
    done
    bash "$HERE/issue_commit.sh" "$n" "$ri" > "$ri/commit.txt" 2>&1
    diz "#$n: $(tail -1 "$ri/commit.txt")"
    python3 -I "$HERE/pr_relatorio.py" --issue "$n" "$ri" > /dev/null 2>> "$log"
    echo "- #$n $titulo: ${res[*]:-nada rodou}. $(tail -1 "$ri/commit.txt"). $ri/RELATORIO.md" >> "$passada/RELATORIO.md"
done
diz "fim da passada: $passada/RELATORIO.md"

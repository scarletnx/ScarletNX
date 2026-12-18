# lib/menu.sh: the questions, the menus, the choice of the game, the exit and the round state. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# pergunta "texto" [padrao] -> REPLY
pergunta() {
    local def=${2:-}
    if [ -n "$AUTO" ]; then REPLY=${AUTO_REPLY:-$def}; printf '%s: %s (auto)\n' "$1" "$REPLY"; return 0; fi
    parar_pausa; read -r -p "$1${def:+ ${D}[Enter = $def]${N}} ${D}(99 = voltar)${N}: " REPLY; parar_volta
    # 99 = voltar a pergunta anterior (Fernando, 2026-11-13): o chamador volta com o codigo 1
    [ "$REPLY" = 99 ] && return 1
    [ -z "$REPLY" ] && REPLY=$def
    return 0
}
sim() {
    if [ -n "$AUTO" ]; then
        case $1 in Seguir*) printf '%s nao (auto)\n' "$1"; return 1 ;; esac
        printf '%s sim (auto)\n' "$1"; return 0
    fi
    parar_pausa; read -r -p "$1 ${D}[S/n, 99 = voltar]${N}: " REPLY; parar_volta
    case $REPLY in [nN]* | 99) return 1 ;; esac
    return 0
}
# menu "titulo" opcao1 opcao2 ... -> ESCOLHA (numero)
# 99 = voltar (Fernando, 2026-11-13): a ultima opcao "Voltar", "Sair" ou "Cancelar" aparece como 99, e o 99 da a
# ESCOLHA dela ($#). Assim os chamadores comparam com o mesmo numero de antes
menu() {
    local t=$1 i=1 o ult=0 faixa
    shift
    case ${!#} in Voltar | Sair | Cancelar) ult=$# ;; esac
    printf '%s\n' "$t"
    for o in "$@"; do
        if [ "$i" = "$ult" ]; then printf '  %s99%s) %s\n' "$B" "$N" "$o"; else printf '  %s%d%s) %s\n' "$B" "$i" "$N" "$o"; fi
        i=$((i + 1))
    done
    if [ -n "$AUTO" ]; then
        ESCOLHA=${AUTO_PICK:-1}
        # AUTO_PICK que nao e um numero: a primeira opcao cujo texto o contem (Fernando, 2026-11-16)
        case $ESCOLHA in
        *[!0-9]*)
            i=1; ESCOLHA=0
            for o in "$@"; do
                case $o in *"$AUTO_PICK"*) ESCOLHA=$i; break ;; esac
                i=$((i + 1))
            done
            printf 'Escolha: %s (auto)\n' "$ESCOLHA"
            [ "$ESCOLHA" != 0 ] || { erro "Nenhuma opcao tem o texto: $AUTO_PICK"; return 1; }
            return 0 ;;
        esac
        printf 'Escolha: %s (auto)\n' "$ESCOLHA"; return 0
    fi
    faixa="1-$#"; [ "$ult" != 0 ] && faixa="1-$(($# - 1)) ou 99"
    while true; do
        parar_pausa; read -r -p "Escolha ($faixa): " ESCOLHA || { erro 'Sem entrada'; exit 2; }; parar_volta
        [ "$ult" != 0 ] && [ "$ESCOLHA" = 99 ] && { ESCOLHA=$ult; return 0; }
        case $ESCOLHA in '' | *[!0-9]*) ;; *) [ "$ESCOLHA" -ge "${MENU_MIN:-1}" ] && [ "$ESCOLHA" -le $# ] && [ "$ESCOLHA" != "$ult" ] && return 0 ;; esac
        erro "Opcao invalida."
    done
}
# passos "cmd1" "cmd2" ...: uma pergunta depois da outra. Um passo que volta (codigo 1) leva ao passo anterior, e o
# primeiro que volta sai com 1. Codigo 2 = passo pulado: segue na mesma direcao (Fernando, 2026-11-13: 99 = voltar)
passos() {
    local i=1 dir=1 r
    while [ "$i" -ge 1 ] && [ "$i" -le $# ]; do
        eval "${!i}"; r=$?
        case $r in 0) dir=1 ;; 1) dir=-1 ;; esac
        i=$((i + dir))
    done
    [ "$i" -gt $# ]
}
# caminho arrastado pro terminal vem com aspas ou barras de escape
limpa_caminho() {
    local p=${1//\\ / }
    p=${p#[\"\']}; p=${p%[\"\']}; p=${p%% }
    printf '%s' "${p/#\~/$HOME}"
}
pausa() { [ -n "$AUTO" ] && return 0; parar_pausa; read -r -p "${D}Enter pra voltar ao menu${N} " _; parar_volta; }
# pergunta_jogo -> JOGO, em maiusculas e conferido por game_id antes de qualquer passo longo.
# Em 2026-10-29 um "za" em minusculas so falhou no play-ios.sh, depois de 15 minutos de build
# escolhe_jogo -> JOGO (o title ID): um menu com os jogos base da pasta dos NSPs ($GAMES), pelo nome do arquivo, e os
# jogos de Switch 2 ja extraidos (sw2_ids de common.sh, 2026-11-16). O title ID diz depois se o jogo e de Switch 2.
# Um update (title ID que termina em 800) nao e um jogo: ele entra junto com o base (Fernando, 2026-10-30)
escolhe_jogo() {
    local nomes=() ids=() f n id
    while IFS= read -r f; do
        id=$(basename "$f" | sed -nE 's/.*\[(0[14][0-9A-Fa-f]{14})\].*/\1/p' | tr a-f A-F)
        case $id in *000) ;; *) continue ;; esac
        case " ${ids[*]:-} " in *" $id "*) continue ;; esac
        n=$(basename "$f" | sed -E 's/ *\[.*//')
        nomes+=("$n"); ids+=("$id")
    done <<< "$(find "$GAMES" -maxdepth 1 \( -iname '*.nsp' -o -iname '*.xci' \) | sort)"
    for id in $(sw2_ids); do
        case " ${ids[*]:-} " in *" $id "*) continue ;; esac
        nomes+=("$(sw2_nome "$id")"); ids+=("$id")
    done
    [ ${#ids[@]} -gt 0 ] || { erro "Nenhum NSP ou XCI em $GAMES, e nenhum jogo de Switch 2 extraido."; return 1; }
    menu "Qual jogo?" "${nomes[@]}" "Voltar"
    [ "$ESCOLHA" -le ${#ids[@]} ] || return 1
    JOGO=${ids[$((ESCOLHA - 1))]}
    info "${nomes[$((ESCOLHA - 1))]}: $JOGO"
    titulo_mais "$(jogo_curto "$JOGO" "${nomes[$((ESCOLHA - 1))]}")"
}
pergunta_jogo() {
    # sem o modo automatico, a lista da pasta dos NSPs
    if [ -z "$AUTO" ]; then escolhe_jogo; return; fi
    # M689: com AUTO o laco nunca repetia (o erro ja volta com return 1), entao e um if
    pergunta "Jogo (ZA, AC, SMB, TOTK, SILK, MK8, ODYSSEY, WONDER, POKOPIA ou um title ID)" "${AUTO_JOGO:-ZA}"
    JOGO=$(printf '%s' "$REPLY" | tr '[:lower:]' '[:upper:]')
    (game_id "$JOGO" >/dev/null 2>&1) && return 0
    erro "Jogo desconhecido: $REPLY"
    return 1
}

# ---- Ollama: sobe o serve se nao estiver no ar, e derruba na saida so se foi este script que subiu
SUBI_OLLAMA=
ollama_no_ar() { curl -s -o /dev/null http://127.0.0.1:11434/api/version; }
# solta_modelos: os modelos do Ollama saem da memoria. antes_de_pesar O_QUE: solta os modelos, e espera ate 2 min por
# 20% de memoria livre (memory_pressure) antes de um build, uma recompilacao ou o jogo. O Mac tem 36 GB, e um modelo
# sozinho ocupa 23 GB: o jogo ou um build com ele na memoria podem travar o Mac (Fernando, 2026-10-30)
solta_modelos() {
    local mo
    # a outra passada pode estar com um modelo no meio de uma resposta: um stop a interrompe (2026-10-30)
    if outra_passada_ativa; then info "A outra passada esta rodando: os modelos ficam, e espero memoria livre."; return 0; fi
    for mo in $(ollama ps 2>/dev/null | awk 'NR>1 {print $1}'); do ollama stop "$mo" >/dev/null 2>&1 || :; done
}
memoria_livre() { memory_pressure 2>/dev/null | awk -F': ' '/free percentage/ {gsub("%", "", $2); print $2 + 0}'; }
antes_de_pesar() {
    local e0
    e0=$(date +%s)
    # sem o lock de pesado.sh desde 2026-11-05 (Fernando): cada alvo tem as pastas dele, e so um modelo local grande
    # espera, na trava de memoria (memoria_mac.py). Um build pode rodar durante o jogo de outra passada
    solta_modelos
    local t=0 livre
    livre=$(memoria_livre)
    while [ "${livre:-100}" -lt 20 ] && [ $t -lt 120 ]; do
        [ $t -eq 0 ] && info "Memoria livre em ${livre}%: espero ate 2 min antes de $1."
        sleep 10
        t=$((t + 10))
        livre=$(memoria_livre)
    done
    [ "${livre:-100}" -lt 20 ] && aviso "Memoria livre ainda em ${livre}% depois de 2 min: sigo com $1."
    # tempos.tsv:762: a etapa 1 levou 277 s, e a mediana das ultimas 20 e 127 s. A espera do lock e da memoria livre
    # soma em ESPERA_PESADO (a etapa 1 do modo automatico a leva ao relatorio), e uma espera de mais de 60 s vira um aviso
    local e=$(( $(date +%s) - e0 ))
    ESPERA_PESADO=$(( ${ESPERA_PESADO:-0} + e ))
    [ "$e" -gt 60 ] && aviso "Espera de $e s antes de $1 (a memoria livre)."
    return 0
}
precisa_ollama() {
    ollama_no_ar && return 0
    info "Subindo ollama serve..."
    OLLAMA_FLASH_ATTENTION=1 OLLAMA_KV_CACHE_TYPE=q8_0 nohup ollama serve >> "$HOME/lab-ollama/serve.log" 2>&1 &
    SUBI_OLLAMA=$!
    for _ in $(seq 1 30); do ollama_no_ar && return 0; sleep 1; done
    erro "O ollama serve nao subiu. Veja ~/lab-ollama/serve.log"
    return 1
}
# Fernando, 2026-10-30: parar no meio de uma etapa (Ctrl+C, fechar a janela do Dock) devolve a maquina. Os processos
# filhos param (build, jogo, modelo, opencode), os modelos saem da memoria, a wt-test volta ao limpo e o runtime do
# jogo do Mac volta ao de antes. O codigo do jogo com o gancho da 6d volta no inicio da proxima passada (pendencias)
mata_filhos() {
    local f
    for f in $(pgrep -P "$1" 2>/dev/null); do
        mata_filhos "$f"
        kill "$f" 2>/dev/null
    done
}
# devolve_runtime: o runtime do jogo do Mac volta ao de antes da etapa 9 (sair, pendencias, a parada do Ctrl+Esc)
devolve_runtime() {
    local gt
    gt=$(cat "$RODADAS/.runtime-trocado" 2>/dev/null)
    if [ -n "$gt" ] && [ -f "$HOME/Documents/ScarletNX/lab/iphone/runtime-de-antes-$gt" ]; then
        # um arquivo novo e um mv, como o jogar_mac: um cp no mesmo inode deu "Killed: 9" na proxima run
        cp -p "$HOME/Documents/ScarletNX/lab/iphone/runtime-de-antes-$gt" "$DATA/recompiled/$gt/$gt.novo" &&
            mv -f "$DATA/recompiled/$gt/$gt.novo" "$DATA/recompiled/$gt/$gt" && rm -f "$RODADAS/.runtime-trocado"
    fi
    return 0
}
# sair [sinal | parar]: sinal = Ctrl+C, TERM ou HUP. parar = o Ctrl+Esc "no fim da etapa" num processo sem subshell
# (lib/historico.sh, painel): as duas limpam a wt-test
sair() {
    trap - INT TERM HUP
    if [ -n "${PARANDO:-}" ]; then exit 130; fi
    PARANDO=1
    parar_solta
    mata_filhos $$
    pesado_solta
    solta_modelos
    if [ -n "$SUBI_OLLAMA" ]; then kill "$SUBI_OLLAMA" 2>/dev/null && info "ollama serve parado."; fi
    # so quando a passada parou no meio (um sinal): a saida pelo menu deixa a wt-test como esta
    # e so quando esta passada mexeu na wt-test ($RODADAS/.mexeu-teste-$$, de limpa_teste e apply_base): o menu de fora
    # tem outro $$, e um Ctrl+C nele limpava a wt-test-ios de uma passada do iPhone em outro Terminal
    case ${1:-} in sinal | parar) [ -e "$RODADAS/.mexeu-teste-$$" ] && { limpa_teste 2>/dev/null || :; } ;; esac
    rm -f "$RODADAS/.mexeu-teste-$$"
    devolve_runtime
    [ -e "$RODADAS/.pcs-pendente" ] &&
        aviso "O codigo do jogo ficou com o gancho da etapa 6d. A proxima passada recompila o jogo sem ele antes de comecar."
    [ "${1:-}" = parar ] && { info "Parado pelo Ctrl+Esc no fim da etapa: os modelos sairam da memoria, e a $(basename "$TESTE") esta limpa."; exit 0; }
    [ "${1:-}" = sinal ] || exit 0
    info "Parado: os modelos sairam da memoria, e a $(basename "$TESTE") esta limpa."
    exit 130
}
trap 'sair sinal' INT TERM HUP
# pendencias de uma passada que parou no meio: o runtime do jogo do Mac e o codigo do jogo com o gancho da 6d
pendencias() {
    # o codigo e o ini da base, depois de uma teoria parada com kill -9 (etapas/teoria.sh)
    teo_restaura
    devolve_runtime
    [ -e "$RODADAS/.pcs-pendente" ] || return 0
    local alvo gp
    read -r alvo gp < "$RODADAS/.pcs-pendente"
    info "A passada de antes parou com o gancho da 6d no codigo de $gp ($alvo): recompilando sem ele..."
    antes_de_pesar "a recompilacao"
    if [ "$alvo" = macos ]; then
        (SRC=$TOOLS nice -n 10 "$HERE/recompila-mac.sh" "$gp") > "$RODADAS/pendencia-pcs.txt" 2>&1 < /dev/null
    else
        { (SRC=$TOOLS nice -n 10 "$HOME/Documents/ScarletNX/lab/iphone/recompile-ios.sh" "$gp") &&
          { [ "$alvo" != ios ] || "$HOME/Documents/ScarletNX/lab/iphone/push-game-ios.sh" "$gp" --code-only; }; } > "$RODADAS/pendencia-pcs.txt" 2>&1 < /dev/null
    fi && rm -f "$RODADAS/.pcs-pendente" || aviso "A recompilacao sem o gancho falhou ($RODADAS/pendencia-pcs.txt)."
}

# ---- rodada atual
RUN=$(ls -1d "$RODADAS"/*/ 2>/dev/null | tail -1)
RUN=${RUN%/}
nova_rodada() {
    RUN=$RODADAS/$(date +%Y-%m-%d_%H%M%S)
    mkdir -p "$RUN"
}
tem() { [ -n "$RUN" ] && [ -s "$RUN/$1" ]; }
marca() { if tem "$1"; then printf '%s[feito]%s %s' "$G" "$N" "$2"; else printf '%s[ -- ]%s %s' "$D" "$N" "$2"; fi; }

estado() {
    titulo "ScarletNX Etapas"
    if [ -z "$RUN" ]; then info "Nenhuma rodada ainda. Comece pela etapa 1."; return; fi
    info "Rodada: $RUN"
    if tem jogo.log; then
        # a idade do log: em 2026-10-29 a etapa 1 falhou (iPhone fora do alcance), o menu voltou na rodada antiga e
        # nada mostrava que o log era de horas antes
        local idade=$(( ($(date +%s) - $(stat -f %m "$RUN/jogo.log")) / 60 ))
        if [ "$idade" -ge 30 ]; then
            aviso "Log: $(cat "$RUN/fonte.txt" 2>/dev/null) (pego ha $idade min: e o de uma rodada antiga?)"
        else
            info "Log: $(cat "$RUN/fonte.txt" 2>/dev/null) (pego ha $idade min)"
        fi
    fi
    if tem scan.json; then
        python3 -I -c "
import json,sys
d=json.load(open(sys.argv[1]))
print('Resumo:', d.get('outcome'), '|', d.get('signature') or '-', '|', (d.get('build') or '')[:50])
" "$RUN/scan.json"
    fi
    if tem analysis.json; then
        python3 -I -c "
import json,sys
a=json.load(open(sys.argv[1]))
v=a.get('votes'); print('Analise:', a.get('category'), '| %s de %s modelos' % (a.get('agree','?'), a.get('answered','?')) if v else '', '|', (a.get('next_step') or '')[:90])
" "$RUN/analysis.json"
    fi
    tem teste.txt && info "Teste: $(head -1 "$RUN/teste.txt")"
    [ -x "$HERE/status.sh" ] && "$HERE/status.sh"
}


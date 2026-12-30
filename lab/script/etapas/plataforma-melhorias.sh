# snx-etapas-parte2.sh cuida do menu; este arquivo tem a opcao 6 (melhorias do pipeline), lido por ele (M1260).
# Funcoes de plataforma_melhorias: sem chamada direta aqui, sao chamadas por plataforma().

_plataforma_melhorias() {
    local abertas args=() cats=(Script iOS MacOS SW2 Simulador Mini) c contas=() nums=() nc
    abertas=$(grep -cE '^- \*\*M[0-9]+\*\*, aberta' "$HERE/MELHORIAS.md")
    info "$abertas entradas abertas em MELHORIAS.md. Cada uma leva de 2 a 10 min do modelo (opencode, depois o local), mais uns 2 min do teste."
    # a categoria de cada entrada (categoria.py, Fernando 2026-11-06): o script em si ou uma plataforma
    for c in "${cats[@]}"; do
        nc=$(awk -v c="$c" '/^- \*\*M[0-9]+\*\*, /{a=($0 ~ /, aberta/)} a && $0 == "  - categoria: " c {n++} END{print n+0}' "$HERE/MELHORIAS.md")
        nums+=("$nc"); contas+=("$c ($nc abertas)")
    done
    # as entradas "decidir" esperam o Fernando (MELHORIAS-DECIDIR.md, decidir.py, 2026-11-06)
    local decs=() dn dt sug
    # Fernando, 2026-11-13: cada uma recebe a primeira abordagem (a recomendada), sem pergunta. O modelo escreve as
    # abordagens das que nao tem (decidir.py auto, uns 1 a 5 min cada). Ficam aqui so as que ja falharam depois de uma
    # decisao e as que nenhum modelo respondeu
    info "Decidir melhorias: cada uma recebe a abordagem recomendada (uns 1 a 5 min por entrada sem abordagem)..."
    # cada entrada aparece na hora, no stderr ("# decidir [3 de 25] M170: decidida ...")
    python3 -I "$HERE/decidir.py" auto "$HERE/MELHORIAS.md" > /dev/null
    while IFS=$'\t' read -r dn dt; do [ -n "$dn" ] && decs+=("$dn: $dt"); done <<< "$(python3 -I "$HERE/decidir.py" lista "$HERE/MELHORIAS.md" | sort -t$'\t' -k1.2n)"
    # 99 = voltar (2026-11-13): "Quais aplicar?" volta para "Qual categoria?", e esta volta para o menu de cima
    local externa="" extra=()
    while true; do
    extra=("Decidir melhorias (${#decs[@]} a decidir)" "Fazer entradas fora do script, com uma IA externa (Gemini, ChatGPT)")
    [ -n "$externa" ] && extra=()
    menu "Qual categoria?${externa:+ (IA externa)}" "Todas" "${contas[@]}" ${extra[@]+"${extra[@]}"} "Voltar"
    args=()
    # Fernando, 2026-11-23: o script da o prompt, ele cola numa IA externa, e o script checa a resposta (externa.sh).
    # A IA externa tem as mesmas escolhas das categorias: a categoria, e depois 5, todas ou os numeros
    if [ -z "$externa" ] && [ "$ESCOLHA" = $(( ${#cats[@]} + 3 )) ]; then
        externa=1; continue
    fi
    if [ -z "$externa" ] && [ "$ESCOLHA" = $(( ${#cats[@]} + 2 )) ]; then
        _mel_decidir
        return 0
    fi
    # o Voltar da lista da IA externa volta para a lista de sempre
    if ! { [ "$ESCOLHA" -ge 1 ] 2>/dev/null && [ "$ESCOLHA" -le $(( ${#cats[@]} + 1 )) ]; }; then
        [ -n "$externa" ] && { externa=""; continue; }
        return 0
    fi
    nc=$abertas
    [ "$ESCOLHA" -gt 1 ] && { args=(--categoria "${cats[$((ESCOLHA - 2))]}"); nc=${nums[$((ESCOLHA - 2))]}; }
    # Fernando, 2026-11-07: com mais de 5, tambem a opcao de todas, na mesma ordem de prioridade. Com 5 ou menos, a
    # opcao 1 ja e todas
    local ordem="na ordem do aplica_melhoria.py (da prioridade 10 para a 0, depois as mais antigas)" ops_m=()
    if [ "$nc" -gt 5 ]; then
        ops_m=("5, $ordem" "Todas as $nc, $ordem (para em 10 seguidas com falha do sistema)")
    else
        ops_m=("Todas as $nc, $ordem")
    fi
    local volta="" escolhidos=""
    _mel_escolhe || continue
    break
    done
    _mel_rodar
    return 0
}

_mel_decidir() {
    [ ${#decs[@]} -gt 0 ] || { info "Nenhuma melhoria a decidir."; pausa; return 0; }
    # Fernando, 2026-11-09: por ordem numerica, uma depois da outra, ate ele cancelar
    local d mid ops=() op i=0
    for d in "${decs[@]}"; do
        i=$((i + 1)); mid=${d%%:*}; ops=()
        info "[$i de ${#decs[@]}] $d"
        info "$mid: as abordagens (a primeira vez, um modelo as escreve: uns 1 a 5 min)..."
        while IFS= read -r op; do [ -n "$op" ] && ops+=("$op"); done <<< "$(python3 -I "$HERE/decidir.py" opcoes "$HERE/MELHORIAS.md" "$mid")"
        [ ${#ops[@]} -gt 0 ] || { aviso "Nenhum modelo deu abordagens para $mid. Passo para a proxima."; continue; }
        menu "Qual abordagem para $mid? (a primeira e a recomendada)" "${ops[@]}" "Descartar a $mid" "Decidir depois (passa para a proxima)" "Cancelar"
        if [ "$ESCOLHA" -ge 1 ] 2>/dev/null && [ "$ESCOLHA" -le ${#ops[@]} ]; then
            info "$(python3 -I "$HERE/decidir.py" escolhe "$HERE/MELHORIAS.md" "$mid" "$ESCOLHA")"
        elif [ "$ESCOLHA" = $(( ${#ops[@]} + 1 )) ]; then
            info "$(python3 -I "$HERE/decidir.py" escolhe "$HERE/MELHORIAS.md" "$mid" descartar)"
        elif [ "$ESCOLHA" = $(( ${#ops[@]} + 2 )) ]; then
            :
        else
            break
        fi
    done
    pausa
}

_mel_escolhe() {
    while true; do
        menu "Quais aplicar?" "${ops_m[@]}" "Escolher os numeros (M150 M151 ...)" "Voltar"
        [ ${#ops_m[@]} -eq 1 ] && [ "$ESCOLHA" -ge 2 ] 2>/dev/null && ESCOLHA=$((ESCOLHA + 1))
        case $ESCOLHA in
        1) [ ${#ops_m[@]} -eq 2 ] && args+=(5); break ;;
        2) break ;;
        3) pergunta "Numeros das entradas, separados por espaco (M150 M151)" || continue
           # shellcheck disable=SC2206
           args=($REPLY); [ ${#args[@]} -gt 0 ] && { escolhidos=1; break; } ;;
        *) volta=1; break ;;
        esac
    done
    [ -n "$volta" ] && return 1
    return 0
}

_mel_rodar() {
    if [ -n "$externa" ]; then
        externa_varias "$nc" "$escolhidos" ${args[@]+"${args[@]}"}
        pausa; return 0
    fi
    # o Ollama no ar antes da primeira entrada, como a etapa 3 e o modo automatico (etapas/auto.sh:16). Sem ele, a
    # rodada segue: os modelos online ainda servem. O sair() para o ollama serve que este script ligou
    precisa_ollama || aviso "Sigo sem o modelo local: os modelos online ainda servem."
    # Fernando, 2026-11-19: todas as categorias no melhorias-paralelo.sh, com 1 worker desde 2026-11-21 (antes 3). Antes (2026-11-14) so as Script,
    # e iOS, MacOS e SW2 uma por vez. Os numeros escolhidos seguem no melhorias-todas.sh
    local m_cada=() k m_log=${SNX_MELHORIA_WT:-$HOME/Documents/ScarletNX/lab/script-wt}/wN/melhorias-todas.log
    case " ${args[*]-} " in *" 5 "*) m_cada=(--cada=2) ;; esac
    if [ -z "$escolhidos" ]; then   # uma categoria, ou Todas (sem --categoria): nos workers
        bash "$HERE/melhorias-paralelo.sh" ${args[1]:+"--categoria=${args[1]}"} ${m_cada[@]+"${m_cada[@]}"}
        info "O registro de cada worker: $m_log"
    else
        bash "$HERE/melhorias-todas.sh" ${args[@]+"${args[@]}"}
        info "O registro de cada uma: $HERE/melhorias-todas.log"
    fi
    pausa
}

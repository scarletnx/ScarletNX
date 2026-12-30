# externa.sh: one entry of MELHORIAS.md done with an external AI (Gemini, ChatGPT), Fernando 2026-11-23. The script
# writes the prompt of the entry and copies it, Fernando pastes it into the AI and copies its answer, and the script
# runs a real try with that answer (aplica_melhoria.py, SNX_MELHORIA_EXTERNA). snx-etapas.sh sources this file. The
# design: the .context/egm/melhoria-externa/design.md of the raleigh workspace.

# externa_segredo FILE: the lines that look like a key (32 hex digits, a key file) or a game dump (design R5). A SHA-1
# (40) or a SHA-256 (64) is no key. Nothing: the prompt can go out
externa_segredo() {
    grep -nE 'prod\.keys|title\.keys|(^|[^0-9a-fA-F])[0-9a-fA-F]{32}([^0-9a-fA-F]|$)|/[A-Za-z0-9 ._-]+\.(xci|nsp|nca)([^A-Za-z]|$)' "$1" | cut -c1-120 | head -3
}

# externa_resposta PROMPT -> REPLY: the answer on the clipboard, or return 1 when it is not an answer (empty, the
# prompt itself, or no FILE, SKIP, MOVE, NEED or DONE line)
externa_resposta() {
    REPLY=$(pbpaste)
    [ -n "$REPLY" ] || return 1
    [ "$REPLY" != "$(cat "$1")" ] || return 1
    printf '%s\n' "$REPLY" | grep -qE '^[[:space:]`]*(FILE|SKIP|MOVE|NEED|DONE):' || return 1
}

# externa_varias TOTAL ESCOLHIDOS ARGS...: the entries of "Quais aplicar?", one after the other, until Voltar (Fernando,
# 2026-11-23: the same choices as the categories). ESCOLHIDOS=1: ARGS are the numbers. Else ARGS are [--categoria X]
# [5], in the order of aplica_melhoria.py --escolhe, with each entry that it gave in --pula
externa_varias() {
    local total=$1 escolhidos=$2 cat=() max=0 ids=() pula="" mid i=0
    shift 2
    if [ -n "$escolhidos" ]; then
        ids=("$@"); total=${#ids[@]}
    else
        [ "${1-}" = --categoria ] && { cat=(--categoria "$2"); shift 2; }
        max=${1:-0}; [ "$max" -gt 0 ] && total=$max
    fi
    while true; do
        if [ -n "$escolhidos" ]; then
            [ "$i" -lt "${#ids[@]}" ] || break
            mid=${ids[$i]}
        else
            [ "$max" -gt 0 ] && [ "$i" -ge "$max" ] && break
            mid=$(python3 -I "$HERE/aplica_melhoria.py" "$HERE/MELHORIAS.md" --escolhe ${cat[@]+"${cat[@]}"} \
                ${pula:+--pula "$pula"} 2>/dev/null | awk 'NR==1 && $1 ~ /^M[0-9]+$/ {print $1}')
            [ -n "$mid" ] || { info "Nenhuma entrada aberta a mais."; break; }
            pula=${pula:+$pula,}${mid#M}
        fi
        i=$((i + 1))
        info "[$i de $total] $mid"
        melhoria_externa "$mid" || break
    done
}

# melhoria_externa MNNN: one entry. It returns 1 when Fernando picks Voltar, and externa_varias stops. After each 3
# external tries, Fernando picks 3 more or the next entry (2026-11-23)
melhoria_externa() {
    local mid dir prompt quem resp n linha log ap=$HERE/aplica_melhoria.py max=3
    mid=${1#[Mm]}
    case $mid in '' | *[!0-9]*) aviso "Numero invalido: $1"; return 0 ;; esac
    mid=$((10#$mid))
    dir=$(printf '%s/testes/externa/M%03d' "$HERE" "$mid")
    mkdir -p "$dir"
    log=$dir/etapas.log
    while true; do
        prompt=$dir/prompt.md
        rm -f "$prompt"
        linha=$(SNX_MELHORIA_EXTERNA_MAX=$max SNX_MELHORIA_EXTERNA_PROMPT=$prompt python3 -I "$ap" "$HERE/MELHORIAS.md" \
            --id "$mid" 2>>"$log" | tail -1)
        case $linha in *" tentativas externas"*)
            menu "M$mid: ${linha##*: }. E agora?" "Mais 3 tentativas" "Ir para a proxima melhoria" "Voltar"
            case $ESCOLHA in 1) max=$((max + 3)); continue ;; 2) return 0 ;; *) return 1 ;; esac ;;
        esac
        [ -s "$prompt" ] || { aviso "${linha:-o aplica_melhoria.py nao escreveu o prompt (veja $log)}"; return 0; }
        # Fernando, 2026-11-23: a copy of the rendered answer of Gemini lost the ======= line, the >>>>>>> NEW line and
        # the indentation (Markdown). The copy button of a code block gives the raw text
        printf '\n%s\n' 'Put your whole answer inside one single ```text code block. Put no text outside the block.' >> "$prompt"
        local seg
        seg=$(externa_segredo "$prompt")
        [ -z "$seg" ] || { aviso "O prompt tem algo que parece chave ou dump, e nao sai daqui:"; printf '%s\n' "$seg"; return 0; }
        pbcopy < "$prompt"
        info "M$mid: o prompt esta na area de transferencia (uns $(( $(wc -c < "$prompt") / 4 )) tokens): $prompt"
        info "Cole na IA externa. Copie a resposta pelo icone de copiar do bloco de codigo, e escolha a IA abaixo."
        info "Depois a checagem leva de 5 a 15 min (os testes e a revisao)."
        # Fernando, 2026-11-23: the folder of the prompt, before the question of the AI
        menu "Abrir a pasta do prompt?" "Sim" "Nao"
        if [ "$ESCOLHA" = 1 ]; then open "$dir"; fi
        while true; do
            menu "Qual IA respondeu?" "gemini" "chatgpt" "outra" "Copiar o prompt de novo" "Voltar"
            case $ESCOLHA in
            1) quem=gemini ;; 2) quem=chatgpt ;;
            3) pergunta "Nome da IA" || continue; quem=$(printf '%s' "$REPLY" | tr -cd 'A-Za-z0-9._-') ;;
            # Fernando, 2026-11-23: the prompt again, after the clipboard took something else
            4) pbcopy < "$prompt"; info "M$mid: o prompt esta de novo na area de transferencia"; continue ;;
            *) return 1 ;;
            esac
            [ -n "$quem" ] || continue
            externa_resposta "$prompt" && break
            aviso "A area de transferencia nao tem uma resposta (vazia, o proprio prompt, ou sem FILE, SKIP, MOVE, NEED ou DONE). Copie a resposta e escolha de novo."
        done
        n=$(( $(find "$dir" -name 'resposta-*.md' | wc -l) + 1 ))
        resp=$dir/resposta-$n.md
        printf '%s\n' "$REPLY" > "$resp"
        while true; do
            info "M$mid: checando a resposta de externo/$quem ($resp)..."
            # Fernando, 2026-11-23: no limit of online models for the review of an external answer (SNX_OC_MAX_TENTATIVAS
            # 0), and a local reviewer after them (aplica_melhoria.py dupla_revisao)
            linha=$(SNX_OC_MAX_TENTATIVAS=0 SNX_MELHORIA_EXTERNA_MAX=$max SNX_MELHORIA_EXTERNA=$resp SNX_MELHORIA_QUEM=externo/$quem python3 -I "$ap" "$HERE/MELHORIAS.md" \
                --id "$mid" 2>>"$log" | tail -1)
            info "${linha:-sem resultado (veja $log)}"
            case $linha in
            *" feita "*) return 0 ;;
            *"nenhum revisor respondeu"*)
                menu "E agora?" "Rodar a mesma resposta de novo" "Voltar"
                [ "$ESCOLHA" = 1 ] || return 0 ;;
            *"desfeito"* | *"sem patch"* | *"respondeu:"* | *"mudaram"*)
                menu "E agora?" "Gerar outro prompt (com o erro, se houver)" "Voltar"
                [ "$ESCOLHA" = 1 ] || return 0
                break ;;
            *) return 0 ;;
            esac
        done
    done
}

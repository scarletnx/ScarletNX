# snx-etapas-parte2.sh: o resto de snx-etapas.sh (M1260). snx-etapas.sh le este arquivo logo depois de escolhe_senha, dentro do seu { }. Nao roda sozinho.
# o app do Dock (ScarletNX Etapas) abre aqui: primeiro onde testar o Z-A, depois o script dessa plataforma (Fernando,
# 2026-10-30). Os scripts usam os modelos online e os locais, nunca o Claude Code (2026-11-21), e cada alvo espera o lock dele
plataforma() {
    while true; do
        titulo_zera
        titulo "ScarletNX Etapas"
        # Fernando, 2026-11-21: 6 alvos, sem o semi-automatico e sem as ideias. Nenhum alvo e de Switch 1 ou de Switch 2:
        # o jogo escolhido diz isso (is_sw2, o title ID). "evite rodar com": as opcoes sem trava entre si (2026-11-07).
        # A 6 muda os scripts que as outras leem, e duas 3 (dois jogos no Mac) dividem a GPU do Mac (o fps)
        menu "Onde testar?" "iPhone  -  automatico (evite rodar com 6)" "Simulador de iOS  -  automatico (evite rodar com 6)" \
            "macOS  -  automatico (evite rodar com outra 3 se o fps importa, 6)" \
            "Pull requests abertos  -  automatico (evite rodar com 6)" \
            "Issues abertas  -  automatico (evite rodar com 6)" \
            "Melhorias e pendencias  -  MELHORIAS.md (evite rodar com qualquer outra opcao)" \
            "Matriz: Mac e iPhone, Switch 1 e Switch 2, um alvo depois do outro  -  automatico (evite rodar com 1, 3 e 6)" \
            "Abrir pastas" "Sair"
        local onde=$ESCOLHA script
        # Fernando, 2026-11-12: a opcao "Abrir pastas" de todos os scripts do app Scripts
        if [ "$onde" = 8 ]; then sh ~/Downloads/02-Pessoal/scripts/lib/pastas.sh "Rodadas=$HERE/rodadas" "Testes=$HERE/testes" "Lab=$HERE"; continue; fi
        case $onde in 1) titulo_mais iOS ;; 2) titulo_mais Simulador ;; 3) titulo_mais MacOS ;;
        4) titulo_mais PRs ;; 5) titulo_mais Issues ;; 6) titulo_mais Melhorias ;; 7) titulo_mais Matriz ;; esac
        # 99 = voltar (2026-11-13): cada pergunta volta para a anterior, e a primeira volta para este menu
        SEM_SENHA="" SEM_JIT=""
        case $onde in
        1) passos escolhe_jogo escolhe_loop escolhe_senha || continue ;;
        2 | 3) passos escolhe_jogo escolhe_loop || continue ;;
        7) _plataforma_matriz; continue ;;
        esac
        if [ "$onde" = 4 ]; then _plataforma_prs; continue; fi
        if [ "$onde" = 5 ]; then _plataforma_issues; continue; fi
        if [ "$onde" = 6 ]; then _plataforma_melhorias; continue; fi
        case $onde in
        1) script=testar-iphone.sh ;;
        2) script=testar-simulador.sh ;;
        3) script=testar-macos.sh ;;
        *) sair ;;
        esac
        if [ ! -x "$HERE/$script" ]; then aviso "Falta o $script."; pausa; continue; fi
        SNX_MAX_RODADAS=${RODADAS:-} SNX_ATE_CORRIGIR=$LOOP SNX_EXPLORA=$EXPLORA SNX_MODO=$MODO SNX_MINUTOS=$MINUTOS SNX_IOS_SEM_SENHA=$SEM_SENHA SNX_IOS_SEM_JIT=${SEM_JIT:-} SNX_JOGA=${JOGA:-} bash "$HERE/$script" "$JOGO"
        pausa
    done
}
# M1301: um jogo de Switch 1 e um de Switch 2, nos 4 alvos da matriz (testar-matriz.sh)
_plataforma_matriz() {
    local m_sw1="" m_rod=3
    matriz_jogos() {
        while true; do
            info "Primeiro o jogo de Switch 1, depois o de Switch 2."
            escolhe_jogo || return 1
            is_sw2 "$JOGO" && { erro "Esse jogo e de Switch 2. Escolha primeiro um de Switch 1."; continue; }
            m_sw1=$JOGO
            escolhe_jogo || continue
            is_sw2 "$JOGO" || { erro "Esse jogo e de Switch 1. O segundo jogo e de Switch 2."; continue; }
            return 0
        done
    }
    matriz_rodadas() {
        while true; do
            pergunta "Quantas rodadas em cada alvo? (1 a 20)" 3 || return 1
            case $REPLY in '' | *[!0-9]*) ;; *) [ "$REPLY" -ge 1 ] && [ "$REPLY" -le 20 ] && { m_rod=$REPLY; return 0; } ;; esac
            erro "Um numero de 1 a 20."
        done
    }
    # escolhe_senha mostra o "Sem JIT" so para um jogo de Switch 1: o alvo de Switch 2 da matriz o ignora
    matriz_senha() { local j=$JOGO; JOGO=$m_sw1; escolhe_senha; local r=$?; JOGO=$j; return $r; }
    passos matriz_jogos escolhe_loop matriz_rodadas matriz_senha || return 0
    SNX_MAX_RODADAS=$m_rod SNX_ATE_CORRIGIR=$LOOP SNX_EXPLORA=$EXPLORA SNX_MODO=$MODO SNX_MINUTOS=$MINUTOS \
        SNX_IOS_SEM_SENHA=$SEM_SENHA SNX_IOS_SEM_JIT=${SEM_JIT:-} SNX_JOGA=${JOGA:-} bash "$HERE/testar-matriz.sh" "$m_sw1" "$JOGO"
    pausa
}

# Fernando, 2026-11-04: os PRs da galera, na plataforma que ele escolhe. O comentario fica para ele postar
_plataforma_prs() {
    # 99 = voltar (2026-11-13): os passos de passos(), cada um volta para o anterior
    local alvo lista=""
    pr_alvo() {
        menu "Onde testar os PRs?" "iPhone" "Simulador de iOS" "macOS" "mini-server (Debian, HD 520, so o Z-A)" "Voltar"
        case $ESCOLHA in 1) alvo=ios ;; 2) alvo=sim ;; 3) alvo=macos ;; 4) alvo=mini ;; *) return 1 ;; esac
        case $alvo in ios) titulo_mais iOS ;; sim) titulo_mais Simulador ;; macos) titulo_mais MacOS ;; mini) titulo_mais "mini-server · ZA" ;; esac
    }
    pr_jogo() {
        [ "$alvo" = mini ] || { escolhe_jogo; return; }
        # sem pedir OK (Fernando, 2026-11-04: "deixe ele rodar de forma automatizada")
        info "No mini-server: de 20 a 40 min por PR, e mais 40 min de recompilacao do Z-A quando a main muda o ABI."
        JOGO=0100F43008C44000
        return 2
    }
    pr_quais() {
        lista=""
        while true; do
            menu "Quais PRs?" "Todos os abertos (sem rascunho) que ainda nao testei neste commit" "Um ou mais PRs (digito os numeros)" "Voltar"
            case $ESCOLHA in 1) return 0 ;; 2) pergunta "Numeros dos PRs, separados por espaco" && { lista=$REPLY; return 0; } ;; *) return 1 ;; esac
        done
    }
    pr_senha() { SEM_SENHA="" SEM_JIT=""; [ "$alvo" = ios ] || return 2; escolhe_senha; }
    passos pr_alvo pr_jogo pr_quais pr_senha || return 0
    # shellcheck disable=SC2086
    SNX_IOS_SEM_SENHA=$SEM_SENHA SNX_IOS_SEM_JIT=${SEM_JIT:-} bash "$HERE/testar-prs.sh" "$alvo" "$JOGO" $lista
    pausa
}

_iss_cat() {
    while true; do
        menu "Qual categoria?" "${ilinhas[@]}" "Voltar"
        [ "$ESCOLHA" -le ${#icats[@]} ] || return 1
        i=$((ESCOLHA - 1))
        [ "${irodas[$i]}" = sim ] && break
        aviso "${icats[$i]}: uma plataforma desta categoria nao roda neste lab."
    done
    icat=${icats[$i]}
}

_iss_quais() {
    ilista=${inums[$i]}
    while true; do
        menu "Quais issues?" "Uma (escolho da lista)" "Todas da categoria (da mais nova para a mais velha)" "Voltar"
        case $ESCOLHA in 2) return 0 ;; 1) ;; *) return 1 ;; esac
        local ins2=() its=() itit n iab
        iab=$(python3 -I "$HERE/issues.py" abertas 2>/dev/null)
        for n in $ilista; do
            itit=$(printf '%s\n' "$iab" | awk -F'\t' -v n="$n" '$1 == n {print $4}')
            ins2+=("$n"); its+=("#$n ${itit:-?}")
        done
        menu "Qual issue?" "${its[@]}" "Voltar"
        [ "$ESCOLHA" -le ${#ins2[@]} ] && { ilista=${ins2[$((ESCOLHA - 1))]}; return 0; }
    done
}

_iss_modo() {
    menu "Como rodar?" "Automatico (todas em seguida)" "Confirmar cada uma (rodar, pular ou parar)" "Voltar"
    case $ESCOLHA in 1) imodo=auto ;; 2) imodo=confirma ;; *) return 1 ;; esac
}

_iss_onde() {
    iplats=()
    if [ "$icat" != Qualquer ]; then
        # Fernando, 2026-11-21: a categoria SW2 roda no macOS. O jogo escolhido diz se e de Switch 2
        local inome k
        for p in macos sim ios; do
            case $p in macos) inome="macOS SW2" ;; sim) inome=Simulador ;; ios) inome=iOS ;; esac
            for k in $inome; do
                case " + $icat + " in *" + $k + "*) iplats+=("$p"); break ;; esac
            done
        done
        return 2
    fi
    menu "Onde testar?" "macOS" "Simulador de iOS" "iPhone" "Voltar"
    case $ESCOLHA in 1) iplats=(macos) ;; 2) iplats=(sim) ;; 3) iplats=(ios) ;; *) return 1 ;; esac
}

# _iss_jogo N PLAT: o jogo da plataforma N da lista, no lugar N de iargs (a volta nao repete a entrada).
# Um jogo de Switch 2 no macOS vira a plataforma sw2 do testar-issues.sh
_iss_jogo() {
    info "O jogo para $2:"
    escolhe_jogo || return 1
    local p=$2
    [ "$p" = macos ] && is_sw2 "$JOGO" && p=sw2
    iargs[$1]="$p=$JOGO"
}

_iss_jogos() {
    local k=0 ps=()
    iargs=() SEM_SENHA="" SEM_JIT=""
    for p in "${iplats[@]}"; do
        ps+=("_iss_jogo $k $p"); k=$((k + 1))
        [ "$p" = ios ] && ps+=(escolhe_senha)
    done
    passos "${ps[@]}"
}

# Fernando, 2026-11-06: as issues abertas do GitHub, por categoria de plataforma (plano issues-option.md
# revisao 4). O menu le so o cache (issues_plataforma.py lista), e testar-issues.sh classifica as novas
_plataforma_issues() {
    local icats=() iconts=() irodas=() inums=() ic ik ir ins ilinhas=() i
    while IFS=$'\t' read -r ic ik ir ins; do [ -n "$ic" ] || continue; icats+=("$ic"); iconts+=("$ik"); irodas+=("$ir"); inums+=("$ins"); done \
        <<< "$(python3 -I "$HERE/issues_plataforma.py" lista)"
    [ ${#icats[@]} -gt 0 ] || { aviso "Nenhuma issue com categoria (issues/categorias.json)."; pausa; return 0; }
    for i in "${!icats[@]}"; do
        ilinhas+=("${icats[$i]} (${iconts[$i]} issues)$([ "${irodas[$i]}" = nao ] && printf ' (nao roda aqui)')")
    done
    # 99 = voltar (2026-11-13): os passos de passos(), cada um volta para o anterior
    # 99 = voltar (2026-11-13): os passos de passos(), cada um volta para o anterior
    local icat ilista iplats=() p imodo iargs=()
    passos _iss_cat _iss_quais _iss_modo _iss_onde _iss_jogos || return 0
    info "Cada issue leva de 1 a 3 h por plataforma (o desenho EGM, os passos nos 3 niveis, o build e o jogo). Limite: ${SNX_ISSUES_MAX:-10} issues ou ${SNX_ISSUES_HORAS:-8} h."
    # shellcheck disable=SC2086
    SNX_IOS_SEM_SENHA=$SEM_SENHA SNX_IOS_SEM_JIT=${SEM_JIT:-} bash "$HERE/testar-issues.sh" "$imodo" "${iargs[@]}" -- $ilista
    pausa
}

        # Fernando, 2026-11-06: o proprio script aplica as melhorias do pipeline (aplica_melhoria.py: opencode, depois o local), uma
        # por vez, cada uma com o testa-pipeline.sh e um commit. Para em 2 seguidas sem commit e espera outra sessao
. "$HERE/etapas/plataforma-melhorias.sh"

# os snx-etapas.sh sem pai (PPID 1) com mais de 1 h: os de uma passada que morreu sem matar os filhos (2026-11-09: 8
# subshells de uma teoria vivos por 27 h). O etime "hh:mm:ss" ou "dd-hh:mm:ss" e de 1 h ou mais
orfaos=$(ps -axo pid=,ppid=,etime=,command= | awk -v eu=$$ '$2 == 1 && $1 != eu && $3 ~ /-|:.*:/ && $0 ~ /snx-etapas\.sh/ {print $1}')
if [ -n "$orfaos" ]; then
    aviso "Processos do snx-etapas.sh sem pai (PPID 1) ha mais de 1 h, de uma passada que acabou:"
    # shellcheck disable=SC2086
    ps -o pid=,etime=,command= -p "$(echo $orfaos | tr ' ' ',')"
    if sim "Matar esses processos?"; then
        for p in $orfaos; do mata_filhos "$p"; kill "$p" 2>/dev/null; done
    fi
fi
# Fernando, 2026-11-21: sem o menu das etapas uma por uma. O plataforma() so sai pelo Sair
plataforma

#!/bin/bash
# etapas/auto/prepara.sh: preparacao da passada (inline)
    titulo "Tudo automatico (etapas 1 a 10, no $(alvo_nome))"
    pergunta_jogo || { rel "PAROU: sem jogo escolhido. escolha o jogo e tente de novo."; return 1; }
    # a branch do workspace de aceitos confere no comeco da rodada, e nao so na etapa 10, depois de uns 53 min de trabalho
    # (rodadas-ios/2026-11-05_070708/relatorio.md:33). Sem o worktree (aceitos_diff ja tolera isso), nao ha o que conferir
    if [ -n "${ACEITOS_BRANCH:-}" ] && [ -e "${ACEITOS_WT:-/nonexistent}/.git" ]; then
        local wtb
        wtb=$(git -C "$ACEITOS_WT" symbolic-ref -q --short HEAD)
        if [ "$wtb" != "$ACEITOS_BRANCH" ]; then
            rel "PAROU: $ACEITOS_WT nao esta na branch $ACEITOS_BRANCH (esta em ${wtb:-HEAD solto}). o commit da etapa 10 nao sai assim. troque para a branch e tente de novo."
            return 1
        fi
    fi
    local g=$JOGO gid
    gid=$(game_id "$g")
    case $TARGET in
    ios) info "Precisa: iPhone desbloqueado, no Wi-Fi, LocalDevVPN ligado, e nenhum aviso do iOS na tela." ;;
    sim) info "Precisa: o simulador do lab (~/Documents/ScarletNX/lab/sims). Nenhum aparelho." ;;
    *) info "O jogo roda neste Mac." ;;
    esac
    sim "Comecar?" || { rel "PAROU: o usuario nao confirmou o inicio. responda sim para comecar."; return 1; }
    pendencias
    base_suja_no_inicio "$SRC"
    precisa_ollama || { rel "PAROU: o Ollama nao esta pronto. inicie o Ollama e tente de novo."; pausa; return 1; }
    # M544: o Ctrl+Esc pergunta quando parar. So na opcao 0: sob um testar-*.sh, o leitor ja e o dele (PARAR_ARQ)
    parar_vigia etapa="no fim da etapa" rodada="no fim da rodada"
    # SNX_ATE_CORRIGIR=1 (Fernando, 2026-10-30): quando os 3 geradores nao mudam a falha, a rodada seguinte tenta de
    # novo com o historico das tentativas (status 4), ate o jogo passar da falha. Teto: SNX_MAX_RODADAS, 50 nesse modo
    local maxv=${SNX_MAX_RODADAS:-$([ -n "${SNX_ATE_CORRIGIR:-}" ] && echo 50 || echo 10)}
    # SNX_EXPLORA=1, o teste exploratorio (Fernando, 2026-10-31): sem teto. Cada patch aceito vira commit (logcls/aceitos)
    # e a base da rodada seguinte. Depois da falha, os avisos, depois o fps. Para com Ctrl+C, ou quando nada sobra
    [ -n "${SNX_EXPLORA:-}" ] && maxv=${SNX_MAX_RODADAS:-1000000}
    # o objetivo fps comeca de novo em cada passada exploratoria: o arquivo de fps_feito vale so para a passada que o fez
    [ -n "${SNX_EXPLORA:-}" ] && rm -f "$(fps_feito_arq "$gid")" "$(imagem_feito_arq "$gid")" "$(estavel_feito_arq "$gid")"
    if [ -n "${SNX_EXPLORA:-}" ]; then info "Teste exploratorio: $([ -n "${SNX_MAX_RODADAS:-}" ] && echo "ate $maxv rodada(s)" || echo "sem teto de rodadas"). Pare com Ctrl+Esc (no fim da etapa ou da rodada) ou Ctrl+C (agora)."
    elif [ -n "${SNX_ATE_CORRIGIR:-}" ]; then info "Modo ate corrigir: no maximo $maxv rodadas."; fi

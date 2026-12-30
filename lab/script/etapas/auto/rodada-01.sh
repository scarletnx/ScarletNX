# etapas/auto/rodada-01.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        AUTO=1; T0=$(date +%s); AUTO_JOGO=$gid; PROX_LOG=$prox; BASE_DIFF=$acum
        trap 'painel fim' EXIT   # o tempo da ultima etapa da rodada
        ESPERA_PESADO=0   # a espera de antes_de_pesar na etapa 1
        painel 1 "o jogo roda no $(alvo_nome) sem patch, e o log dessa execucao vira a entrada da rodada"
        # 1. reproduz a falha com o app que esta no iPhone e pega o log dessa execucao
        # a conferencia do iPhone antes da rodada (confere_iphone): sem log na etapa 1, o PAROU diz qual falhou
        local conf=""
        if [ "$TARGET" = ios ]; then
            conf=$(confere_iphone)
            local vazio
            vazio=$(mktemp)
            phone_put "$vazio" "Library/scarletnx/state/recompiled/$gid/$gid.log" || :
            rm -f "$vazio"
        fi

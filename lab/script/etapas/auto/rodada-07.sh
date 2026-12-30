# etapas/auto/rodada-07.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        # o nivel dos geradores sai do numero de tentativas do historico para o mesmo aviso (2026-11-09)
        if [ "$(cat "$RUN/objetivo.txt" 2>/dev/null)" = aviso ]; then
            local tent nivel_hist
            tent=$(grep -oE '[0-9]+ tentativas' "$RUN/relatorio.md" 2>/dev/null | head -1 | grep -oE '[0-9]+')
            tent=${tent:-0}
            nivel_hist=1
            [ "$tent" -ge 3 ] && nivel_hist=2
            [ "$tent" -ge 6 ] && nivel_hist=3
            if [ "$nivel_hist" -gt "${NIVEL:-1}" ]; then
                NIVEL=$nivel_hist
                rel "nivel dos geradores: $NIVEL, pelo historico do aviso ($tent tentativas, sem sucesso no nivel anterior)"
            fi
        fi
        # 7 a 9: ate 3 geradores. O teste e o jogo no iPhone julgam cada patch: uma falha igual passa para o proximo
        local tentativa modelo resultado=""
        local nger=3   # os geradores que faltam, para o painel
        local patches=0   # quantos devolveram patch (para a linha PROXIMA)
        local nojogo_n=0 nomes8n=""   # quantos chegaram ao jogo, e os nomes de cada 8n (para a linha PROXIMA: plano novo)
        local rodaram=""   # os numeros dos geradores chamados, uma vez cada (para a linha PROXIMA)
        local execs7=0   # as chamadas de gerador da etapa 7, com as variantes de temperatura (para a linha PROXIMA)
        local timeouts_geradores=0   # timeouts consecutivos de geradores (M715)
        # os geradores locais distintos que voltaram sem patch: com 3 e nenhum patch na rodada, o planejador revisa o
        # plano, e os geradores rodam de novo com o plano revisto, uma vez (rodadas-switch2/2026-11-06_202140/relatorio.md:18)
        local sem_patch="" replano=""
        # os numeros da lista MODELOS: nivel 1 kilo-free (kilo-auto), ovh-free Qwen3.5-397B e ovh-free gpt-oss-120b;
        # nivel 2 qwen3.8, gpt-oss, qwen3.6 (2026-11-15); nivel 3 o Claude Code, Sonnet e depois Opus
        local geradores
        geradores=$(geradores_do_nivel)
        # AUTO_PATCH=<diff> (Fernando, 2026-10-31): a rodada usa esse diff no lugar de um gerador, e segue da etapa 8. Para
        # o replay da rodada de 2026-10-30 23:38, que parou antes da etapa 8 com o patch certo do layout_for
        [ -n "${AUTO_PATCH:-}" ] && geradores="11"
        # 2 respostas de cada gerador local (2026-11-03, sem a de 0.8 desde 2026-11-10): a 1a, e uma variante a 0.5
        # (SNX_AMOSTRAS) so quando a de antes nao chegou ao jogo. Vai para o jogo so a 1a que aplica, compila e passa no
        # ctest. So o Ollama recebe a temperatura: o opencode e o Claude Code dao uma resposta
        local g lista="" temp no_jogo=""
        for g in $geradores; do
            lista="$lista $g"
            if [ -z "${AUTO_PATCH:-}" ] && ! remoto "${MODELOS[$((g - 1))]}"; then
                for temp in ${SNX_AMOSTRAS-0.5}; do lista="$lista $g@$temp"; done
            fi
        done
        geradores=${lista# }
        # a rodada de feature: a soma dos passos e o unico patch, sem a fila e sem geradores
        [ -n "${FEAT_DIFF:-}" ] && geradores="f:$FEAT_DIFF"
        local reais=$geradores filas cand_file="" feat_file="" feat_res="" cand_fila="" cand_assin=""
        filas=$(candidatos_da_falha)
        [ -n "$filas" ] && [ -z "${AUTO_PATCH:-}" ] && [ -z "${FEAT_DIFF:-}" ] && geradores="$filas$geradores" &&
            rel "7. fila: $(set -- $filas; echo $#) candidato(s) que passaram no ctest sem veredito do jogo vao antes dos geradores"
        nger=$(set -- $geradores; echo $#)

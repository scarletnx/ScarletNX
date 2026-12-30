# etapas/auto/rodada-11.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        # o estado da feature: feita (MELHOROU ou MUDOU), testada (IGUAL ou PIOROU), ou mais uma vez sem veredito
        # quantos geradores foram configurados e quantos de fato chamados, para a linha PROXIMA
        echo "$(set -- $(geradores_do_nivel); echo $#)" > "$HERE/geradores-configurados.txt"
        if [ -n "${FEAT_ISSUE:-}" ]; then
            python3 -I "$HERE/feature.py" marca "$FEAT_ISSUE" jogo "${feat_res:-sem veredito do jogo: $(tail -1 "$RUN/relatorio.md" | cut -c12-200)}" ||
                rel "feature: o estado da #$FEAT_ISSUE nao foi gravado"
            rel "feature #$FEAT_ISSUE: $(grep -m1 '^- estado:' "$HERE/features/estado/$FEAT_ISSUE.md" 2>/dev/null)"
        fi
        if [ -z "$resultado" ]; then
            # quantos geradores devolveram patch nesta rodada, para a conta de fora do subshell (patches-rodada.txt)
            printf '%s\n' "${patches:-0}" > "$RUN/patches-rodada.txt"
            # a linha PROXIMA conta os geradores que rodaram, e nao os 3 de antes: o nivel 3 tem so o Opus
            # (rodadas-ios/2026-11-05_083819/relatorio.md:18). Os geradores do nivel que nao rodaram vao na linha, com o motivo
            local nrod gfora="" gn2 porque quem=""
            nrod=$(set -- $rodaram; echo $#); [ -n "${FEAT_ISSUE:-}" ] && quem="a feature #$FEAT_ISSUE, estado: $(sed -n 's/^- estado: *//p' "$HERE/features/estado/$FEAT_ISSUE.md" 2>/dev/null | head -1)${feat_res:+, veredito da rodada: ${feat_res%%:*}}"
            if [ -n "${AUTO_PATCH:-}" ]; then porque="o patch de AUTO_PATCH tomou o lugar dos geradores"
            elif [ -n "${FEAT_DIFF:-}" ]; then porque="a rodada de feature nao chama geradores"
            else porque="a etapa 7 nao os chamou"; fi
            for gn2 in $(geradores_do_nivel); do
                case " $rodaram " in *" $gn2 "*) ;; *) gfora="${gfora:+$gfora, }${MODELOS_NOME[$((gn2 - 1))]}" ;; esac
            done
            [ -n "$gfora" ] && gfora=" Nao rodaram: $gfora ($porque)."
            # Fernando, 2026-10-31: um aviso passa pelos 3 niveis antes de ir para desistidos. Antes ia no nivel 1, o
            # status 3 zerava a contagem, e o opencode e o Claude Code nunca entravam (10 rodadas no nivel 1, 2026-10-31)
            if [ "$obj" = aviso ] && [ "${NIVEL:-1}" -lt 3 ]; then
                if [ "${patches:-0}" -eq 0 ]; then
                    if ! grep -q '[^[:space:]]' "$RUN/alvo.txt" 2>/dev/null; then
                        rel "FIM: nenhum gerador devolveu patch, e o aviso do objetivo e vazio. A rodada nao tem o que corrigir."; exit 1
                    fi
                    rel "PROXIMA: nenhum gerador devolveu patch no nivel ${NIVEL:-1}. Nenhum patch foi testado. A rodada seguinte tenta o mesmo aviso no nivel $(( ${NIVEL:-1} + 1 ))."; exit 4
                fi
                rel "PROXIMA: ${quem:+$quem: }o(s) $nrod gerador(es) do nivel ${NIVEL:-1} que rodaram ($execs7 chamada(s) na etapa 7, com as variantes de temperatura) nao tiraram o aviso.$gfora A rodada seguinte tenta o mesmo aviso no nivel $(( ${NIVEL:-1} + 1 ))."; exit 4
            fi
            if [ "$obj" = aviso ] && [ -n "$idnow" ] && grep -q '[^[:space:]]' "$RUN/alvo.txt" 2>/dev/null; then
                mkdir -p "$HERE/desistidos"
                printf '# %s, %s, %s de %s geradores\n' "$(date '+%Y-%m-%d %H:%M')" \
                    "$([ "${patches:-0}" -gt 0 ] && echo "com ${patches} patch(es)" || echo "sem patch")" \
                    "$nrod" "$(set -- $(geradores_do_nivel); echo $#)" >> "$DESISTIDOS"
                cat "$RUN/alvo.txt" >> "$DESISTIDOS"
                rel "PROXIMA: ${quem:+$quem: }o(s) $nrod gerador(es) que rodaram ($execs7 chamada(s) na etapa 7, com as variantes de temperatura) nao tiraram o aviso.$gfora Ele vai para desistidos/$idnow-$TARGET.txt (apague a linha para tentar de novo), e a rodada seguinte parte do aviso seguinte."; exit 3
            fi
            # nenhum patch chegou ao jogo, e os 8n repetem o mesmo nome (rodadas-switch2/2026-11-05_120131/relatorio.md:52):
            # a causa e o plano, nao os geradores. Os nomes vao para o diario da falha (tentativas.txt), e o nivel fica
            # (plano-novo.txt, lido depois da rodada)
            local repetidos
            repetidos=$(printf '%s' "$nomes8n" | grep . | sort | uniq -d | tr '\n' ' ')
            if [ "$obj" = falha ] && [ "$nojogo_n" -eq 0 ] && [ -n "$repetidos" ] &&
                { [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; }; then
                printf -- '- nomes que nao existem na arvore, que o plano desta rodada pediu (o build de mais de um patch falhou neles): %s\n\n' "$repetidos" >> "$RUN/tentativas.txt"
                printf '%s\n' "$repetidos" > "$RUN/plano-novo.txt"
                rel "PROXIMA: plano novo. Nenhum patch chegou ao jogo, e o build de mais de um patch falhou no(s) mesmo(s) nome(s) que nao existe(m) ($repetidos), pela mesma causa do plano. Os nomes vao para o diario da falha, e a rodada seguinte fica no nivel ${NIVEL:-1}."; exit 4
            fi
            if [ -n "${SNX_ATE_CORRIGIR:-}" ]; then
                if [ "$obj" = fps ]; then
                    local fpsb
                    fpsb=$(cat "$RUN/fps-antes.txt" 2>/dev/null)
                    if [ "${nojogo_n:-0}" -eq 0 ]; then
                        rel "PROXIMA: fps da base ${fpsb:-?} fps, nenhum patch para testar. Modo ate corrigir: a rodada seguinte tenta de novo, com estas tentativas no historico."; exit 4
                    fi
                    rel "PROXIMA: fps da base ${fpsb:-?} fps, $nojogo_n patch(es) testado(s) no jogo. Modo ate corrigir: a rodada seguinte tenta de novo, com estas tentativas no historico."; exit 4
                fi
                if [ "$obj" = falha ] && [ -n "${plano_obj:-}" ]; then
                    rel "PROXIMA: o plano tem objecoes nao resolvidas (4v deu PROBLEMA, 4v2: $plano_obj, valida-plan.txt). A falha nao mudou com este plano. Modo ate corrigir: a rodada seguinte pede um plano novo, com estas tentativas no historico."; exit 4
                fi
                rel "PROXIMA: ${quem:+$quem: }o(s) $nrod gerador(es) que rodaram ($execs7 chamada(s) na etapa 7, com as variantes de temperatura) nao mudaram a falha.$gfora Modo ate corrigir: a rodada seguinte tenta de novo, com estas tentativas no historico."; exit 4
            fi
            # a escala vale tambem fora do modo ate corrigir: os niveis 2 e 3 rodam so quando o de antes falhou
            if [ "${NIVEL:-1}" -lt 3 ]; then
                if [ "$obj" = falha ] && [ -n "${plano_obj:-}" ]; then
                    rel "PROXIMA: o plano tem objecoes nao resolvidas (4v deu PROBLEMA, 4v2: $plano_obj, valida-plan.txt). A falha nao mudou com este plano. A rodada seguinte pede um plano novo, no nivel $(( ${NIVEL:-1} + 1 ))."; exit 4
                fi
                rel "PROXIMA: ${quem:+$quem: }o(s) $nrod gerador(es) do nivel ${NIVEL:-1} que rodaram ($execs7 chamada(s) na etapa 7, com as variantes de temperatura) nao mudaram a falha.$gfora A rodada seguinte sobe para o nivel $(( ${NIVEL:-1} + 1 ))."; exit 4
            fi
            rel "FIM: nenhum dos 3 geradores mudou a falha. A investigacao e os valores ficam para uma pessoa."; exit 1
        fi
        printf '%s\n' "$RUN" > "$RODADAS/.ultima-aceita"
        registra_patch "$modelo" "$resultado"
        # Fernando, 2026-10-30: a patch that the judge and the opencode reviewer accept becomes a commit on the local
        # branch logcls/aceitos (~/Documents/ScarletNX/lab/wt-commits), for a PR that he opens with a person. Never a push
        # um candidato da fila (Fernando, 2026-11-07): so MELHOROU vira commit, nunca MUDOU, e a mensagem leva a
        # assinatura do .assin dele (SNX_COMMIT_ASSINATURA). Com MUDOU, o patch vai para $PENDENTES sem o .cmd
        local commit sem_cmd=""
        case ${cand_fila:+c}$resultado in
        cMELHOROU*) commit=$(SNX_COMMIT_ASSINATURA=$cand_assin python3 -I "$HERE/commit_patch.py" "$RUN" "$src0" "$modelo" "$resultado" "$(cat "$RUN/revisao.txt" 2>/dev/null)" "$TARGET" 2>> "$RUN/commit.err") ;;
        c*) commit="PENDENTE: o candidato da fila deu ${resultado%%:*}, e so MELHOROU de um candidato vira commit"; sem_cmd=1 ;;
        *) commit=$(python3 -I "$HERE/commit_patch.py" "$RUN" "$src0" "$modelo" "$resultado" "$(cat "$RUN/revisao.txt" 2>/dev/null)" "$TARGET" 2>> "$RUN/commit.err") ;;
        esac
        rel "10. commit: ${commit:-PENDENTE: commit_patch.py nao respondeu (commit.err)}"
        # um commit PENDENTE (o 1Password travado, 2026-10-31): o patch vai para $PENDENTES, e as passadas seguintes o
        # poem na base depois dos de $ACEITOS_BRANCH. commita-pendentes.sh faz os commits com o Fernando no Mac
        case $commit in COMMIT*) ;; *)
            mkdir -p "$PENDENTES"
            cp "$RUN/patch.diff" "$PENDENTES/$(basename "$RUN").diff"
            [ -n "$sem_cmd" ] ||
                printf '%q ' env SNX_COMMIT_BRANCH="$ACEITOS_BRANCH" SNX_COMMIT_WT="$ACEITOS_WT" SNX_COMMIT_ASSINATURA="$cand_assin" python3 -I "$HERE/commit_patch.py" "$RUN" "$src0" "$modelo" "$resultado" "$(cat "$RUN/revisao.txt" 2>/dev/null)" "$TARGET" > "$PENDENTES/$(basename "$RUN").cmd"
            rel "10. o patch fica em $PENDENTES/$(basename "$RUN").diff: as proximas passadas partem dele" ;;
        esac
        printf -- '- Commit: %s\n' "${commit:-PENDENTE}" >> "$HERE/PATCHES.md"
        case $resultado in
        # no Mac o objetivo e o proximo da lista (falha, aviso, fps): um aviso que sumiu leva ao aviso seguinte. Em
        # 2026-10-30 o Silksong parou no FIM depois do ssl:s, e o pedido e seguir ate o jogo rodar limpo
        MELHOROU*) if [ "$TARGET" != ios ] || [ -n "${SNX_EXPLORA:-}" ]; then
                rel "PROXIMA: $resultado com o patch de $modelo. A rodada seguinte parte deste patch."; exit 2
            fi
            rel "FIM: o jogo passou da falha com o patch de $modelo. Revise o patch antes de qualquer commit." ;;
        MUDOU*) rel "PROXIMA: a falha mudou com o patch de $modelo. A rodada seguinte parte deste patch."; exit 2 ;;
        esac

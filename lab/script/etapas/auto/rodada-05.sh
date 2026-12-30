# etapas/auto/rodada-05.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        painel 4 "onde mexer no codigo, e o plano (o planejador e 2 criticos)"
        # o modelo (plan.py grava "model") e os segundos da etapa 4 vao na linha e no plano.json: qual planejador volta
        # com 0 lugares para um aviso (rodadas/2026-11-05_135521/relatorio.md:10)
        # os valores do log da etapa 1 (probes sempre ligadas) vao ao planejador ja nesta chamada (Fernando, 2026-11-16):
        # o valores.txt tem teto de linhas (valores_da_medicao), e o plano 4b so roda se a 6c ou a 6d o mudar
        local pre4="" vmud="" vsum4=""
        if [ "$obj" = falha ] && grep -a -q 'probe:' "$RUN/jogo.log" 2>/dev/null; then
            cp "$RUN/jogo.log" "$RUN/medicao.log"
            if valores_da_medicao "$g" "$(git -C "$SRC" rev-parse HEAD)" "sempre:$(probes_sempre | tr '\n' ' ')"; then
                pre4=1
                rel "4. valores do log da etapa 1 antes do planejador: $(grep -c 'probe:' "$RUN/valores.txt") linhas probe"
            fi
        fi
        local t4a
        t4a=$(date +%s)
        AUTO_PICK=1 etapa_plano
        novo plano.json || { rel "PAROU: o planejador nao respondeu"; exit 1; }
        t4a=$(( $(date +%s) - t4a ))
        python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));d['seconds']=int(sys.argv[2]);json.dump(d,open(sys.argv[1],'w'),ensure_ascii=False,indent=1)" "$RUN/plano.json" "$t4a"
        # com 0 lugares, as primeiras 200 letras da hipotese (plan.py grava "hypothesis"): o planejador nao achou o
        # codigo, ou achou que nao ha nada a mudar (rodadas/2026-11-05_140034/relatorio.md:11)
        rel "4. plano $(plano_resumo "$RUN/plano.json")"
        # 4i: quais das issues parecidas da 3i o plano cita (issues.py usadas): os arquivos citados nas issues (a linha
        # "Cited code:") com o mesmo nome de um lugar do plano. O plano (plano.json) so tem arquivos e primeira linha nos
        # lugares, sem funcoes: a comparacao e por nome de arquivo. Em 2026-11-07 o plano foi para am.swipc e am.c,
        # fora das 3 issues da 3i (plano 4b)
        if [ -s "$RUN/issues.md" ] && [ -s "$RUN/plano.json" ]; then
            local issplano
            issplano=$(python3 -I "$HERE/issues.py" usadas "$RUN" 2>> "$RUN/issues.err")
            if [ -n "$issplano" ]; then
                rel "3i. issues usadas no plano: $issplano"
            else
                [ -s "$RUN/issues.md" ] && rel "3i. nenhuma das issues parecidas esta no plano"
            fi
        fi
        # 4r: a problem of the check (plan.py, no model) goes back to the planner one time, with the problem in the
        # prompt (rodadas-ios/2026-11-05_080332: "evidence that is not an id of the list: S1", and 9 generators on that
        # plan). Before the guard of the plan with no place, so the guard sees the revised plan. In a failure too, before
        # the steps 5, 6, 5b and 4b, which use this plan (rodadas-switch2/2026-11-07_011753/relatorio.md:7: 2 problems,
        # and the investigation and the measurement ran on the plan that was not revised)
        if python3 -I -c "import json,sys;c=json.load(open(sys.argv[1])).get('check') or [];print('The check of the plan found these problems:\n'+'\n'.join('- %s' % x for x in c));sys.exit(0 if c else 1)" "$RUN/plano.json" > "$RUN/checagem-plano.txt"; then
            export SNX_REVISAO=$RUN/checagem-plano.txt
            AUTO_PICK=1 etapa_plano
            unset SNX_REVISAO
            rel "4r. plano revisto com os problemas da checagem: $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));c=d.get('check') or [];print(len(d.get('places',[])),'lugares,',len(c),'problemas na checagem'+(': '+' | '.join(str(x)[:160] for x in c) if c else ''))" "$RUN/plano.json")"
        fi
        # um plano sem lugar no codigo que recebeu nao da patch: em 2026-10-30 os 3 geradores do Z-A gastaram 20 min
        # num lugar que um fato tinha tirado
        # so sem medicao (aviso, fps): numa falha o plano 4b, com os valores, decide. Em 2026-10-30 esta parada cortou
        # o Z-A antes da probe nova fs-reads rodar
        if [ "$obj" != falha ] &&
            [ "$(python3 -I -c "import json,sys;print(len(json.load(open(sys.argv[1])).get('places',[])))" "$RUN/plano.json")" = 0 ]; then
            # 2026-11-03: um plano sem lugar e uma resposta ruim do planejador, nao uma falha do lab. A rodada seguinte
            # sobe de nivel, como num aviso que os geradores nao tiram. O aviso vai para desistidos so quando o historico
            # tem uma tentativa de plano em cada nivel (rodadas/2026-11-05_140034/relatorio.md:12: uma so chamada do
            # plan.py, com um so modelo, e a linha dizia "nos 3 niveis"). O nivel desta tentativa fica em nivel-plano.txt
            # o planejador diz que o aviso e esperado (veredito_aviso de plan.py: dado_do_jogo ou limite_da_plataforma):
            # um "format 0" pode ser uma textura nula do jogo (rodadas/2026-11-05_140034/relatorio.md:11). O aviso vai
            # para desistidos como esperado, com o motivo, e nao conta como falha do plano
            local vav vmot
            vav=$(python3 -I -c "import json,sys;print(str(json.load(open(sys.argv[1])).get('veredito_aviso') or '').strip())" "$RUN/plano.json" 2>/dev/null)
            if [ "$obj" = aviso ] && [ -n "$idnow" ] && { [ "$vav" = dado_do_jogo ] || [ "$vav" = limite_da_plataforma ]; } &&
                grep -q '[^[:space:]]' "$RUN/alvo.txt" 2>/dev/null; then
                vmot=$(python3 -I -c "import json,sys;print(' '.join(str(json.load(open(sys.argv[1])).get('veredito_motivo') or 'sem motivo').split())[:200])" "$RUN/plano.json" 2>/dev/null)
                mkdir -p "$HERE/desistidos"
                printf '# %s, aviso esperado (%s): %s\n' "$(date '+%Y-%m-%d %H:%M')" "$vav" "${vmot:-sem motivo}" >> "$DESISTIDOS"
                cat "$RUN/alvo.txt" >> "$DESISTIDOS"
                rel "PROXIMA: o planejador diz que o aviso e esperado ($vav: ${vmot:-sem motivo}), sem lugar no codigo. O aviso vai para desistidos/$idnow-$TARGET.txt como esperado, e a rodada seguinte parte do aviso seguinte."; exit 3
            fi
            local ptxt="" pniv="" pmod="" pn=0 pvr pm nv todos=""
            if [ "$obj" = aviso ] && [ -n "$idnow" ] && grep -q '[^[:space:]]' "$RUN/alvo.txt" 2>/dev/null; then
                printf '%s\n' "${NIVEL:-1}" > "$RUN/nivel-plano.txt"
                for pvr in "$RODADAS"/*/; do
                    pvr=${pvr%/}
                    [ -s "$pvr/nivel-plano.txt" ] && mesma_plat "$pvr" || continue
                    [ "$(grep -m1 -oE '0[14][0-9A-F]{11}000' "$pvr/jogo.log" 2>/dev/null | head -1)" = "$idnow" ] || continue
                    [ "$(cat "$pvr/alvo.txt" 2>/dev/null)" = "$(cat "$RUN/alvo.txt")" ] || continue
                    pn=$((pn + 1))
                    pniv="$pniv $(cat "$pvr/nivel-plano.txt")"
                    pm=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('model') or '?')" "$pvr/plano.json" 2>/dev/null)
                    case ", $pmod, " in *", ${pm:-?}, "*) ;; *) pmod="${pmod:+$pmod, }${pm:-?}" ;; esac
                done
                todos=1
                for nv in 1 2 3; do case " $pniv " in *" $nv "*) ;; *) todos="" ;; esac; done
                ptxt=" em $pn tentativa(s) de plano deste aviso (niveis$pniv, modelos: $pmod)"
            fi
            if [ -n "$todos" ]; then
                mkdir -p "$HERE/desistidos"
                printf '# %s, sem lugar no plano, 0 de %s geradores\n' "$(date '+%Y-%m-%d %H:%M')" \
                    "$(set -- $(geradores_do_nivel); echo $#)" >> "$DESISTIDOS"
                cat "$RUN/alvo.txt" >> "$DESISTIDOS"
                rel "PROXIMA: $(lugar_fora "$RUN/plano.json")$ptxt. O aviso vai para desistidos/$idnow-$TARGET.txt, e a rodada seguinte parte do aviso seguinte."; exit 3
            fi
            # um aviso sem uma tentativa de plano em cada nivel tenta de novo, tambem no nivel 3
            if [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ] || [ -n "$ptxt" ]; then
                rel "PROXIMA: $(lugar_fora "$RUN/plano.json")$ptxt. A rodada seguinte tenta de novo (nivel $(( ${NIVEL:-1} % 3 + 1 )))."; exit 4
            fi
            rel "PAROU: $(lugar_fora "$RUN/plano.json")"; exit 1
        fi

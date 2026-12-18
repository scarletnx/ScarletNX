# etapas/auto/rodada-09.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
            if grep -q '^FALHOU (o build falhou)' "$RUN/teste.txt" && [ ! -e "$RUN/lab-build-falhou" ] &&
                python3 -I "$HERE/build_names.py" "$RUN/build.txt" "$SRC" > "$RUN/nomes.txt" 2>> "$RUN/nomes.err"; then
                rel "8n. $modelo: nome que nao existe ($(grep -E '^- ' "$RUN/nomes.txt" | cut -d' ' -f2 | tr '\n' ' ')): o gerador escreve de novo"
                nomes8n="$nomes8n$(grep -E '^- ' "$RUN/nomes.txt" | cut -d' ' -f2 | sort -u)"$'\n'
                mv "$RUN/patch.diff" "$RUN/patch-nome-errado-$modelo.diff"
                export SNX_REVISAO=$RUN/nomes.txt
                AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                unset SNX_REVISAO
                if novo patch.diff && git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2> "$RUN/patch-check.txt"; then
                    cp "$RUN/patch.diff" "$RUN/patch-$modelo.diff"; cp "$RUN/patch-reply.md" "$RUN/patch-reply-$modelo.md"
                    : > "$RUN/teste.txt"
                    painel 8 "o build e o ctest com o patch do $modelo, com os nomes da arvore" "$nger"
                    AUTO_REPLY=$(filtro_do_patch "$RUN/patch.diff") etapa_teste
                    rel "8n. $modelo: teste $(head -1 "$RUN/teste.txt" 2>/dev/null)"
                else
                    rel "8n. $modelo: sem patch novo que aplique"
                    printf 'FALHOU (o build falhou)\n' > "$RUN/teste.txt"
                fi
            fi
            if [ -e "$RUN/lab-build-falhou" ]; then
                rel "PAROU: o build do lab falhou numa biblioteca de fora, sem relacao com o patch ($RUN/build.txt)"; exit 1
            fi
            if ! grep -q '^PASSOU' "$RUN/teste.txt" 2>/dev/null; then
                { printf '## %s, %s: o teste falhou (%s)\n' "$(date '+%H:%M')" "$modelo" "$(head -1 "$RUN/teste.txt")"
                  python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; grep -E '^[-+][^-+]' "$RUN/patch.diff" | head -20; printf '\n'; } >> "$RUN/tentativas.txt"
                continue
            fi
            # 7v final: o revisor confere uma vez o patch.diff que passou no build e no ctest, depois de 8a, 8t e 8n, que
            # podem ter trocado o patch que o 7v de antes viu. Um PROBLEMA nao vai ao jogo
            if [ -n "${VALIDA_OC:-}" ] && [ -z "$feat_file" ] && { [ -z "$cand_file" ] || [ -s "${cand_file%.diff}.plano.json" ]; }; then
                if [ -n "$cand_file" ]; then export SNX_PLANO=${cand_file%.diff}.plano.json; else unset SNX_PLANO; fi
                painel 7 "o revisor (nivel $NIVEL) confere o patch final do $modelo" "$nger"
                [ "$NIVEL" = 2 ] && solta_modelos   # o gerador sai da memoria antes do revisor local (nivel 2 desde 2026-11-15)
                v=$(SNX_NIVEL=$NIVEL python3 -I "$HERE/validate_step.py" patch "$RUN" "$SRC" 2>> "$RUN/valida.err")
                rel "7v final. revisor nivel $NIVEL, patch final do $modelo: $v"
                case $v in PROBLEMA*)
                    rel "8. $modelo: recusado pelo revisor (7v final)"; continue ;;
                esac
            fi
            # passou no ctest: entra na fila ate o jogo dar um veredito (um candidato ja esta nela)
            [ -z "$cand_file" ] && no_jogo="$no_jogo $tentativa"   # as outras respostas dele ficam de fora
            [ -z "$cand_file" ] && cand_file=$(candidato_guarda "$modelo")
            painel 9 "o jogo no $(alvo_nome) com o patch do $modelo: o objetivo mudou?" "$nger"
            rm -f "$RUN/jogo.txt" "$RUN/jogo-sem-log"   # o veredito de um patch de antes nao vale para este
            nojogo_n=$((nojogo_n + 1))
            AUTO_PROBES=$(lista_probes "$cat") etapa_jogo
            resultado=$(cat "$RUN/jogo.txt" 2>/dev/null)
            [ -n "$feat_file" ] && feat_res=$resultado
            rel "9. $modelo: ${resultado:-sem resultado do jogo}"
            # INVALIDA (veredito.py): a run que nao testou o patch para a rodada com o motivo, e o patch fica na fila de
            # candidatos. Em 2026-11-11 quatro runs assim viraram IGUAL, e o historico marcou os lugares como refutados
            case $resultado in INVALIDA*)
                rel "PAROU: a run com o patch de $modelo nao vale: ${resultado#INVALIDA: }"
                exit 1 ;;
            esac
            # M833 (2026-11-11): um patch que so adiciona log vira fato, com as vezes que a linha nova veio no jogo com o
            # patch. Sem isto, o "0 vezes em 379854 pulos" do render.c:3761 sumiu, e a rodada seguinte pediu o mesmo
            # (Fernando, 2026-11-16, revisao das descartadas): quando o log_patch_facts.py da saida, o patch e so
            # diagnostico. Ele nao vira commit (a etapa 10 fica de fora), e vira uma probe nova em probes/
            local fp
            fp=$(python3 -I "$HERE/log_patch_facts.py" "$RUN/patch.diff" "$RUN/jogo-com-patch.log" "$modelo" \
                "$(git -C "$SRC" rev-parse --short=8 HEAD 2>/dev/null)" 2>/dev/null)
            if [ -n "$fp" ]; then
                printf '%s\n' "$fp" >> "$RUN/fatos-patch.txt"; printf '%s\n' "$fp" >> "$RUN/fatos.txt"
                rel "9f. $fp"
                # o patch e so log: ele nao e um fix. Guarda como probe e nao chama a etapa 10
                local probe_nome
                probe_nome=$(printf '%s' "$modelo" | tr -c 'a-zA-Z0-9' '-' | sed 's/^-*//; s/-*$//')
                [ -z "$probe_nome" ] && probe_nome="probe-$(date +%s)"
                cp "$RUN/patch.diff" "$HERE/probes/${probe_nome}.patch"
                printf '%s\n' "$fp" > "$HERE/probes/${probe_nome}.txt"
                rel "9f. o patch e so log: guardado como probe probes/${probe_nome}.patch, sem commit"
                resultado=""
                continue
            fi
            # as linhas probe: do jogo com o patch viram fatos tambem (probe_facts.py): em 2026-11-11 o present-targets
            # mostrou para onde a cena ia, e as 2 rodadas seguintes nao receberam isso
            fp=$(python3 -I "$HERE/probe_facts.py" "$RUN/jogo-com-patch.log" "$(git -C "$SRC" rev-parse --short=8 HEAD 2>/dev/null)" 2>/dev/null)
            if [ -n "$fp" ]; then
                printf '%s\n' "$fp" >> "$RUN/fatos-patch.txt"; printf '%s\n' "$fp" >> "$RUN/fatos.txt"
                rel "9p. $(printf '%s\n' "$fp" | wc -l | tr -d ' ') resumo(s) de probe viraram fatos: $(printf '%s\n' "$fp" | cut -d' ' -f2 | tr '\n' ' ')"
            fi
            if [ -n "$resultado" ]; then candidato_tira "$cand_file"
            else rel "9. $modelo: sem veredito, o patch fica na fila de candidatos ($(cand_dir))"; fi
            # M113: o jogo com o patch sem log e a mesma causa da etapa 1 sem log (a conexao com o iPhone, ou o log do
            # app), e nao um veredito do patch. Conta como parada: em 2026-11-04, de 20:32 a 21:21, dois patches ficaram
            # sem log, a rodada seguiu, e o teste exploratorio so parou na 3a parada seguida, as 22:15
            if [ -e "$RUN/jogo-sem-log" ]; then
                rel "PAROU: a etapa 9 nao pegou o log do jogo com o patch de $modelo (a conexao com o iPhone, ou o log do app)"
                exit 1
            fi
            {   # o historico que o proximo gerador le (gen_patch.py): o que ja foi tentado e o que o jogo disse. O
                # "where: arquivo:linha, in funcao()" de cada hunk (onde_patch.py): em 2026-10-30 o qwen3.8 achou que
                # os patches refutados eram no svc_signal_addr, e eram no codigo da variavel de condicao
                printf '## %s, %s: %s\n' "$(date '+%H:%M')" "$modelo" "${resultado:-sem resultado}"
                [ -s "$RUN/tela.txt" ] && cat "$RUN/tela.txt"   # as bibliotecas de shader, os pipelines e o brilho da tela
                python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; grep -E '^[-+][^-+]' "$RUN/patch.diff" | head -20
                if [ -s "$RUN/jogo-com-patch.log" ] && grep -q 'probe:' "$RUN/jogo-com-patch.log"; then
                    printf 'What the game saw with this patch (probe lines that changed against the run without it):\n'
                    diff <(grep -oE 'probe: svcGetInfo.*' "$RUN/medicao.log" | sort -u) \
                         <(grep -oE 'probe: svcGetInfo.*' "$RUN/jogo-com-patch.log" | sort -u) | grep '^>' | grep -v RandomEntropy | head -12
                fi
                printf '\n'
            } >> "$RUN/tentativas.txt"
            # a segunda opiniao, de um modelo gratis do opencode (pedido do Fernando, 2026-10-30): o juiz ve so o log.
            # Na mesma noite, o juiz aceitou um patch do Galaxy que fazia um cabecalho comer a palavra seguinte
            case $resultado in MELHOROU* | MUDOU*)
                local revisao
                painel 10 "3 modelos online gratis revisam o patch do $modelo, cada um sem ver os outros. Se nenhum recusar, vira commit local" "$nger"
                revisao=$(python3 -I "$HERE/review_patch.py" "$RUN" "$SRC" 2>> "$RUN/revisao.err")
                printf '%s\n' "$revisao" > "$RUN/revisao.txt"
                rel "9b. revisao: $revisao"
                case $revisao in
                RECUSA*)
                    { printf '## %s, %s: o revisor recusou: %s\n' "$(date '+%H:%M')" "$modelo" "${revisao#RECUSA: }"
                      python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; grep -E '^[-+][^-+]' "$RUN/patch.diff" | head -20; printf '\n'; } >> "$RUN/tentativas.txt"
                    resultado=""; continue ;;
                APROVA*) ;;
                *) registra_patch "$modelo" "$resultado (sem revisao)"
                   rel "PAROU: nenhum modelo do opencode revisou o patch de $modelo. Ele esta em PATCHES.md, sem revisao"; exit 1 ;;
                esac
                break ;;
            esac
            resultado=""

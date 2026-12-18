# etapas/auto/rodada-06.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        if [ "$(cat "$RUN/objetivo.txt")" = falha ]; then
        # as condicoes que as tentativas de antes com a mesma falha nao mediram (diario_junta): o investigador nao as pede
        # de novo. Em um arquivo a parte: o fatos.txt so tem fatos medidos, e o investigate.py descarta o que ele cobre
        grep -h '^- nao medido: ' "$RUN/tentativas.txt" 2>/dev/null | tail -5 > "$RUN/nao-medido.txt"
        painel 5 "o que o codigo do jogo confere antes da falha (tools/disasm.py)"
        local t5=$(date +%s); AUTO_MODELO=$([ "${NIVEL:-1}" -ge 2 ] && echo claude/claude-sonnet-5-5) AUTO_PICK=1 etapa_investigar   # M1229
        t5=$(( $(date +%s) - t5 )); novo investigacao.json || { rel "PAROU: o investigador nao respondeu (a etapa 5 levou $t5 s)"; exit 1; }
        rel "5. investigacao ($t5 s): $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(len(d.get('conditions',[])),'condicoes, faltam:',', '.join(d.get('values_needed',[])[:4]) or 'nada')" "$RUN/investigacao.json")"
        # faltam: nada (Fernando, 2026-11-16): a lista vazia pula a 5b e a 4b quando a etapa 6 nao grava um valores.txt novo
        local nada5="" vsum5="" pula5b=""
        python3 -I -c "import json,sys;sys.exit(1 if json.load(open(sys.argv[1])).get('values_needed') else 0)" "$RUN/investigacao.json" && nada5=1
        vsum5=$(cksum < "$RUN/valores.txt" 2>/dev/null)
        # M739: se condicoes == 0 e faltam vazio, pula medicao da etapa 6
        local sem_condicoes=""
        if [ -n "$nada5" ] && python3 -I -c "import json,sys;sys.exit(0 if len(json.load(open(sys.argv[1])).get('conditions',[])) == 0 else 1)" "$RUN/investigacao.json" 2>/dev/null; then
            sem_condicoes=1
            rel "6. investigacao sem condicoes e faltam vazio: etapa 6 de medicao pulada"
        fi

        # 6. todos os diagnosticos cuja descricao cita a categoria, juntos
        local i=0 pick=0 f probes=""
        if [ -z "$sem_condicoes" ]; then
        for f in "$HERE"/probes/*.patch; do
            case $(basename "$f") in _*) continue ;; esac
            i=$((i + 1))
            if grep -q "$cat" "${f%.patch}.txt" 2>/dev/null; then
                [ $pick -eq 0 ] && pick=$i
                probes="$probes $(basename "$f" .patch)"
            fi
        done
        # o build da etapa 1 ja tem as probes sempre ligadas (probes_sempre): o log dela e a medicao, e a etapa 6 nao
        # compila nem roda nada (Fernando, 2026-11-01). Sem linhas probe: (o Mac roda a wt-main pura), a etapa 6 de antes
        if grep -a -q 'probe:' "$RUN/jogo.log" 2>/dev/null; then
            cp "$RUN/jogo.log" "$RUN/medicao.log"
            valores_da_medicao "$g" "$(git -C "$SRC" rev-parse HEAD)" "sempre:$(probes_sempre | tr '\n' ' ')" ||
                { rel "PAROU: o log da etapa 1 tem linhas probe:, mas o valores.txt saiu vazio"; exit 1; }
            rel "6. valores do log da etapa 1 (probes sempre ligadas): $(grep -c 'probe:' "$RUN/valores.txt") linhas probe"
            probes=" $(probes_sempre | tr '\n' ' ')"
            [ $pick -eq 0 ] && pick=1
        else
        # uma categoria nova nao tem probe ainda (GUEST_HANG, 2026-10-30): a etapa 6 fica de fora, e a 6b (que escreve
        # uma probe) e a 6d medem
        if [ $pick -eq 0 ]; then
            rel "6. nenhum diagnostico em probes/ cita $cat: a etapa 6 fica de fora, e a 6b e a 6d medem"
        else
        painel 6 "os valores que faltam, com os diagnosticos de probes/ no jogo"
        AUTO_PROBE=$(set -- $probes; echo "$1") AUTO_PROBES=$probes etapa_medir
        # uma medicao sem valores e uma falha do lab, nao do jogo: em 2026-11-03 17:40 e 2026-11-04 23:23 (macos) o
        # _probe-ns.patch nao aplicou na base, as probes que usam o probe_ns() nao compilaram (check_compile.py), e a rodada
        # parou depois de 2237 s de plano e investigacao. A rodada segue sem os valores, como na 6c e na 6d
        if novo valores.txt; then
            rel "6. medicao com$probes: $(grep -c 'probe:' "$RUN/valores.txt") linhas probe, $(grep -c 'probe: entry' "$RUN/valores.txt") argumentos lidos da pilha"
        else
            rel "6. a medicao nao gravou valores (um diagnostico que nao aplica ou nao compila na base, ou o jogo que nao abriu: veja a saida da etapa 6). A rodada segue sem eles"
        fi
        fi
        fi
        fi
        vsum4=$(cksum < "$RUN/valores.txt" 2>/dev/null)   # os valores que a etapa 4 recebeu: a 6c e a 6d so contam se mudarem
        # 5 de novo: o investigador relê o codigo com os valores medidos, e a lista do que falta encolhe
        if [ -n "$nada5" ] && [ "$vsum4" = "$vsum5" ]; then
            pula5b=1
            rel "5b. investigacao de antes: a etapa 5 nao pediu valores, e a etapa 6 nao gravou um valores.txt novo"
        else
        painel 5 "o que o codigo do jogo confere antes da falha (tools/disasm.py)"
        AUTO_MODELO=$([ "${NIVEL:-1}" -ge 2 ] && echo claude/claude-sonnet-5-5) AUTO_PICK=1 etapa_investigar
        rel "5b. investigacao com os valores: faltam: $(python3 -I -c "import json,sys;print(', '.join(json.load(open(sys.argv[1])).get('values_needed',[])[:4]) or 'nada')" "$RUN/investigacao.json")"
        fi
        # 6b: o que a investigacao ainda pede vira uma probe nova, escrita por um modelo gratis do opencode
        # (write_probe.py, opcao C do Fernando, 2026-10-30). Uma probe nova por rodada, e a medicao roda de novo com ela
        # 2026-11-07: tambem quando o investigador nao pede nada, mas o "missing" do plano pede uma medicao. Em 29
        # rodadas de um loading stuck a 6b nunca rodou, e os geradores escreveram fixes para um palpite
        if [ ! -e "$RUN/probe-auto.txt" ] && python3 -I -c "import json,os,sys;p=os.path.join(sys.argv[2],'plano.json');sys.exit(0 if json.load(open(sys.argv[1])).get('values_needed') or (os.path.exists(p) and str(json.load(open(p)).get('missing') or '').strip()) else 1)" "$RUN/investigacao.json" "$RUN"; then
            local nova rc
            nova=$(python3 -I "$HERE/write_probe.py" "$RUN" "$SRC" "$cat" 2>> "$RUN/probe-auto.err"); rc=$?
            printf '%s\n' "$nova" > "$RUN/probe-auto.txt"
            if [ $rc -eq 0 ]; then
                rel "6b. probe nova: $nova ($(head -1 "$HERE/probes/$nova.txt" | cut -c1-120))"
                local t6b
                t6b=$(date +%s)
                AUTO_PROBE=$nova AUTO_PROBES="$probes $nova" etapa_medir
                [ "$(cksum < "$RUN/valores.txt" 2>/dev/null)" != "$vsum4" ] && vmud=1
                novo valores.txt && rel "6c. medicao com$probes $nova: $(grep -c 'probe:' "$RUN/valores.txt") linhas probe"
                # uma probe da 6b que nao registra nada na run dela sai da categoria: na rodada seguinte a etapa 6 a
                # pegava de novo, e ela de novo nao registrava nada (2026-10-30, uma probe de crash.c para um travamento)
                if [ -s "$RUN/medicao.log" ] && [ "$(stat -f %m "$RUN/medicao.log")" -ge "$t6b" ] &&
                    ! python3 -I "$HERE/write_probe.py" --logou "$HERE/probes/$nova" "$RUN/medicao.log" "$cat" "$(basename "$RUN")"; then
                    rel "6c. a probe $nova nao registrou nada na primeira run: ela sai da categoria $cat (probes/$nova.txt)"
                fi
                painel 5 "o que o codigo do jogo confere antes da falha (tools/disasm.py)"
        AUTO_MODELO=$([ "${NIVEL:-1}" -ge 2 ] && echo claude/claude-sonnet-5-5) AUTO_PICK=1 etapa_investigar
                rel "5c. investigacao com os valores novos: faltam: $(python3 -I -c "import json,sys;print(', '.join(json.load(open(sys.argv[1])).get('values_needed',[])[:4]) or 'nada')" "$RUN/investigacao.json")"
            else
                rel "6b. sem probe nova: $(printf '%s' "$nova" | cut -c1-200)"
            fi
        fi
        # 6d: um registrador num endereco do codigo do jogo ("w9 at e2b6164"), que nenhuma probe do runtime le. O
        # pcs-at.patch poe um gancho antes de cada endereco, e o jogo e recompilado com ele (Fernando, 2026-10-30)
        local pcs
        pcs=$(python3 -I "$HERE/pcs_needed.py" "$RUN/investigacao.json" 2>> "$RUN/pcs-at.err")
        # o Switch 2 no iOS nao recompila o jogo: o codigo de iOS tem 434 MB, e a passada do Switch 2 no Mac mede o
        # mesmo codigo do jogo (revisao EGM, 2026-11-06)
        if [ -n "$pcs" ] && [ "$TARGET" = ios ] && [ "${SNX_SW2:-0}" = 1 ]; then
            rel "6d. pulada no Switch 2 no iOS: os enderecos $pcs ficam para a passada do Switch 2 no Mac (opcao 4)"
            pcs=""
        fi
        if [ -n "$pcs" ] && [ ! -e "$RUN/pcs-at.txt" ]; then
            printf '%s\n' "$pcs" > "$RUN/pcs-at.txt"
            painel 6 "os registradores do jogo antes de $(printf '%s' "$pcs" | tr ',' '\n' | wc -l | tr -d ' ') enderecos (o jogo recompilado com o gancho)"
            AUTO_PROBE=pcs-at AUTO_PROBES="$probes pcs-at" PROBE_PCS=$pcs etapa_medir
            [ "$(cksum < "$RUN/valores.txt" 2>/dev/null)" != "$vsum4" ] && vmud=1
            if novo valores.txt; then
                rel "6d. registradores em enderecos ($pcs): $(grep -c -E '^- (these listed addresses|the instruction at|registers before)' "$RUN/valores.txt") fatos do caminho"
                painel 5 "o que o codigo do jogo confere antes da falha (tools/disasm.py)"
                AUTO_MODELO=$([ "${NIVEL:-1}" -ge 2 ] && echo claude/claude-sonnet-5-5) AUTO_PICK=1 etapa_investigar
                rel "5d. investigacao com os registradores: faltam: $(python3 -I -c "import json,sys;print(', '.join(json.load(open(sys.argv[1])).get('values_needed',[])[:4]) or 'nada')" "$RUN/investigacao.json")"
            else
                rel "6d. a medicao com o gancho nao gravou valores (veja recompile-pcs.txt e medicao.log)"
            fi
        fi
        # 4b: o plano de novo, com os valores: uma chamada que falhou na medicao vira lugar e evidencia
        if [ -n "$pre4" ] && [ -z "$vmud" ]; then
            rel "4b. plano de antes: a etapa 4 ja recebeu os valores, e a 6c e a 6d nao mudaram o valores.txt"
        elif [ -n "$pula5b" ] && [ -z "$vmud" ]; then
            rel "4b. plano de antes: a etapa 5 nao pediu valores, e a etapa 6, a 6c e a 6d nao gravaram um valores.txt novo"
        else
        painel 4 "onde mexer no codigo, e o plano (o planejador e 2 criticos)"
        t4b=$(date +%s); AUTO_PICK=1 etapa_plano; t4b=$(( $(date +%s) - t4b ))
        rel "4b. plano com os valores $(plano_resumo "$RUN/plano.json" "$t4b")"
        fi
        # 4v: o opencode confere o plano. Um PROBLEMA faz o planejador rodar mais uma vez, com o problema no prompt
        # plano_obj: o 4v deu PROBLEMA e o 4v2 nao deu OK (sem resposta, SEM PROVA): a linha PROXIMA culpa o plano, e nao
        # os geradores (rodadas-switch2/2026-11-07_030020/relatorio.md:20)
        local v plano_obj=""
        if [ -n "${VALIDA_OC:-}" ]; then
            painel 4 "o revisor (nivel $NIVEL) confere o plano"
            [ "$NIVEL" = 2 ] && solta_modelos   # o gerador sai da memoria antes do revisor local (nivel 2 desde 2026-11-15)
            v=$(SNX_NIVEL=$NIVEL python3 -I "$HERE/validate_step.py" plan "$RUN" "$SRC" 2>> "$RUN/valida.err")
            rel "4v. revisor nivel $NIVEL, plano: $v"
            case $v in PROBLEMA*)
                export SNX_REVISAO=$RUN/valida-plan.txt
                AUTO_PICK=1 etapa_plano
                unset SNX_REVISAO
                rel "4c. plano revisto: $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(', '.join('%s:%d' % (x['file'].split('/')[-1], x['first']) for x in d.get('places',[])))" "$RUN/plano.json") hipotese: $(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('hypothesis','')[:300])" "$RUN/plano.json")"
                # o plano do 4c com problemas na checagem nao vai para os geradores: a etapa 7 so roda com um plano
                # revisto com 0 problemas (rodadas-ios-switch2/2026-11-07_030037/relatorio.md:19)
                if python3 -I -c "import json,sys;c=json.load(open(sys.argv[1])).get('check') or [];print('The check of the plan found these problems:\n'+'\n'.join('- %s' % x for x in c));sys.exit(0 if c else 1)" "$RUN/plano.json" > "$RUN/checagem-plano.txt"; then
                    if [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; then
                        : > "$RUN/checagem-parou.txt"   # nenhum gerador rodou: a rodada seguinte fica no mesmo nivel
                        rel "PROXIMA: o 4v deu PROBLEMA, e o plano revisto (4c) ainda tem $(grep -c '^- ' "$RUN/checagem-plano.txt") problema(s) na checagem (checagem-plano.txt). Os geradores ficam de fora. A rodada seguinte tenta de novo (nivel ${NIVEL:-1})."; exit 4
                    fi
                    rel "PAROU: o 4v deu PROBLEMA, e o plano revisto (4c) ainda tem problemas na checagem (checagem-plano.txt)"; exit 1
                fi
                v=$(SNX_NIVEL=$NIVEL python3 -I "$HERE/validate_step.py" plan "$RUN" "$SRC" 2>> "$RUN/valida.err")
                rel "4v2. revisor nivel $NIVEL, plano: $v"
                case $v in OK*) ;; *) plano_obj=$(printf '%s' "${v:-sem resposta do revisor}" | cut -c1-120) ;; esac
                case $v in PROBLEMA*)
                    if [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; then
                        rel "PROXIMA: o revisor recusou o plano revisto (4v2). A rodada seguinte tenta de novo (nivel $(( ${NIVEL:-1} % 3 + 1 )))."; exit 4
                    fi
                    rel "PAROU: o revisor recusou o plano revisto (4v2)"; exit 1 ;;
                esac ;;
            esac
            # M227: um SEM PROVA que duvida que um objeto do runtime exista. validate_step.py procurou os nomes em src/
            # (valida-plan-busca.txt). Um nome que existe: o planejador revisa com a busca (4c). Nenhum existe: os
            # geradores ficam de fora. Sem o arquivo, o SEM PROVA segue como antes
            case $v in SEM\ PROVA*) if [ -s "$RUN/valida-plan-busca.txt" ]; then
                local nomes4c
                nomes4c=$(sed -n 's/^- `\([^`]*\)`.*/\1/p' "$RUN/valida-plan-busca.txt" | tr '\n' ' ')
                if grep -q '`: in src/ (' "$RUN/valida-plan-busca.txt"; then
                    export SNX_REVISAO=$RUN/valida-plan-busca.txt
                    AUTO_PICK=1 etapa_plano
                    unset SNX_REVISAO
                    rel "4c. plano revisto com a busca em src/ ($nomes4c): $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(', '.join('%s:%d' % (x['file'].split('/')[-1], x['first']) for x in d.get('places',[])))" "$RUN/plano.json") hipotese: $(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('hypothesis','')[:300])" "$RUN/plano.json")"
                elif [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; then
                    rel "PROXIMA: o revisor do plano duvida que $nomes4c exista(m), e nenhum arquivo de src/ tem esse nome (valida-plan-busca.txt). Os geradores ficam de fora. A rodada seguinte tenta de novo (nivel $(( ${NIVEL:-1} % 3 + 1 )))."; exit 4
                else
                    rel "PAROU: o revisor do plano duvida que $nomes4c exista(m), e nenhum arquivo de src/ tem esse nome (valida-plan-busca.txt)"; exit 1
                fi
            else
                # um SEM PROVA sem busca em src/ tambem bloqueia (rodadas/2026-11-10_213025/relatorio.md:19: 7 geradores
                # rodaram sobre um plano cuja premissa central o 4v contestou): o planejador revisa o plano com a objecao
                export SNX_REVISAO=$RUN/valida-plan.txt
                AUTO_PICK=1 etapa_plano
                unset SNX_REVISAO
                rel "4c. plano revisto com a objecao do 4v (SEM PROVA): $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(', '.join('%s:%d' % (x['file'].split('/')[-1], x['first']) for x in d.get('places',[])))" "$RUN/plano.json") hipotese: $(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('hypothesis','')[:300])" "$RUN/plano.json")"
            fi
            # o plano do 4c passa de novo pela checagem e pelo 4v antes dos geradores, como depois de um PROBLEMA
            if python3 -I -c "import json,sys;c=json.load(open(sys.argv[1])).get('check') or [];print('The check of the plan found these problems:\n'+'\n'.join('- %s' % x for x in c));sys.exit(0 if c else 1)" "$RUN/plano.json" > "$RUN/checagem-plano.txt"; then
                if [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; then
                    : > "$RUN/checagem-parou.txt"   # nenhum gerador rodou: a rodada seguinte fica no mesmo nivel
                    rel "PROXIMA: o 4v deu SEM PROVA, e o plano revisto (4c) ainda tem $(grep -c '^- ' "$RUN/checagem-plano.txt") problema(s) na checagem (checagem-plano.txt). Os geradores ficam de fora. A rodada seguinte tenta de novo (nivel ${NIVEL:-1})."; exit 4
                fi
                rel "PAROU: o 4v deu SEM PROVA, e o plano revisto (4c) ainda tem problemas na checagem (checagem-plano.txt)"; exit 1
            fi
            v=$(SNX_NIVEL=$NIVEL python3 -I "$HERE/validate_step.py" plan "$RUN" "$SRC" 2>> "$RUN/valida.err")
            rel "4v2. revisor nivel $NIVEL, plano: $v"
            case $v in OK*) ;; *) plano_obj=$(printf '%s' "${v:-sem resposta do revisor}" | cut -c1-120) ;; esac
            case $v in PROBLEMA* | SEM\ PROVA*)
                if [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; then
                    rel "PROXIMA: o revisor nao aprovou o plano revisto depois do SEM PROVA (4v2). Os geradores ficam de fora. A rodada seguinte tenta de novo (nivel $(( ${NIVEL:-1} % 3 + 1 )))."; exit 4
                fi
                rel "PAROU: o revisor nao aprovou o plano revisto depois do SEM PROVA (4v2)"; exit 1 ;;
            esac ;; esac
        fi
        if [ "$(python3 -I -c "import json,sys;print(len(json.load(open(sys.argv[1])).get('places',[])))" "$RUN/plano.json")" = 0 ]; then
            # no modo ate corrigir, um plano sem lugar e uma tentativa que falhou, nao o fim
            if [ -n "${SNX_ATE_CORRIGIR:-}" ] || [ "${NIVEL:-1}" -lt 3 ]; then
                rel "PROXIMA: o plano com os valores: $(lugar_fora "$RUN/plano.json"). A rodada seguinte tenta de novo (nivel $(( ${NIVEL:-1} % 3 + 1 )))."; exit 4
            fi
            rel "PAROU: o plano com os valores: $(lugar_fora "$RUN/plano.json")"; exit 1
        fi
        else
            rel "5 e 6: sem falha, sem investigacao nem medicao (o objetivo e $(cat "$RUN/objetivo.txt"))"
        fi

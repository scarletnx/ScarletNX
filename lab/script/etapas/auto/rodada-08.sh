# etapas/auto/rodada-08.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
            cand_file="" temp="" feat_file="" cand_fila="" cand_assin=""
            case $tentativa in
            # a assinatura do candidato da fila (o .assin), antes do candidato_tira: o commit leva ela, e nao a da falha
            # de agora (candidatos_da_falha tambem da os candidatos de outra falha do mesmo jogo)
            c:*) cand_file=${tentativa#c:}; tentativa=${reais%% *}
                 cand_fila=1 cand_assin=$(cat "${cand_file%.diff}.assin" 2>/dev/null) ;;
            f:*) feat_file=${tentativa#f:}; tentativa=14 ;;
            *@*) temp=${tentativa#*@}; tentativa=${tentativa%@*}
                 case " $no_jogo " in *" $tentativa "*) continue ;; esac ;;   # outra resposta dele ja foi ao jogo
            esac
            if [ -n "$temp" ]; then export SNX_TEMPERATURA=$temp; else unset SNX_TEMPERATURA; fi
            modelo=$(printf '%s' "${MODELOS[$((tentativa - 1))]}" | sed -E 's|.*/||; s|:.*||'); modelo_completo=${MODELOS[$((tentativa - 1))]}
            [ -n "$temp" ] && modelo="$modelo-t$temp"
            [ -n "$cand_file" ] && modelo="cand-$(basename "$cand_file" .diff | cut -c1-40)"
            [ -n "$feat_file" ] && modelo="feature-$FEAT_ISSUE"
            rm -f "$RUN/patch.diff"
            nger=$((nger - 1))
            painel 7 "o $modelo escreve um patch para o objetivo" "$nger"
            local tger
            tger=$(date +%s)   # the time of the call, for the 'sem patch' line
            if [ -n "$feat_file" ]; then
                cp "$feat_file" "$RUN/patch.diff"; touch "$RUN/patch.diff"; : > "$RUN/patch-reply.md"
                rel "7. $modelo: a soma dos passos da feature #$FEAT_ISSUE, sem gerador"
            elif [ -n "$cand_file" ]; then
                cp "$cand_file" "$RUN/patch.diff"; touch "$RUN/patch.diff"; : > "$RUN/patch-reply.md"
                rel "7. $modelo: o candidato da fila, sem gerador"
            elif [ -n "${AUTO_PATCH:-}" ]; then
                cp "$AUTO_PATCH" "$RUN/patch.diff"; touch "$RUN/patch.diff" "$RUN/patch-reply.md"
                rel "7. $modelo: o patch de AUTO_PATCH ($AUTO_PATCH), sem gerador"
            else
                AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                # um gerador conta uma vez: as respostas dele em outras temperaturas sao o mesmo gerador
                case " $rodaram " in *" $tentativa "*) ;; *) rodaram="$rodaram $tentativa" ;; esac
                # cada chamada conta aqui, depois do continue de uma variante cujo gerador ja foi ao jogo
                execs7=$((execs7 + 1))
            fi
            # o tamanho do prompt e o codigo que o gerador recebeu (prompt-gerador.txt, gen_patch.py), na linha dele:
            # em rodadas-switch2/2026-11-06_204008 tres modelos grandes voltaram sem patch em 13 a 37 s
            local pinfo=""
            [ "$(stat -f %m "$RUN/prompt-gerador.txt" 2>/dev/null || echo 0)" -ge "$tger" ] &&
                pinfo=", $(head -1 "$RUN/prompt-gerador.txt")"
            # Fernando, 2026-10-31: 106 respostas sem diff, muitas com o mecanismo em texto. O mesmo gerador recebe a
            # resposta dele e escreve so o diff, uma vez. O texto vai para tentativas.txt, para o gerador seguinte
            # M217: a generator that reached its time limit gets no second call, and the line says so
            local limite_txt
            [ "$(stat -f %m "$RUN/patch-reply.md" 2>/dev/null || echo 0)" -ge "$T0" ] &&
                limite_txt=$(grep -m1 '^no answer: the generator time limit' "$RUN/patch-reply.md" 2>/dev/null) || limite_txt=""
            if [ -n "$limite_txt" ] && ! novo patch.diff; then
                timeouts_geradores=$((timeouts_geradores + 1))
                rel "7. $modelo ($modelo_completo): sem patch (tempo esgotado: ${limite_txt#no answer: }$pinfo)"
                if [ "$timeouts_geradores" -ge 3 ]; then
                    rel "PAROU: geradores timeout"
                    exit 1
                fi
                case " $sem_patch " in *" $tentativa "*) ;; *) remoto "${MODELOS[$((tentativa - 1))]}" || sem_patch="$sem_patch $tentativa" ;; esac
                [ -z "$replano" ] && [ "${patches:-0}" -eq 0 ] && [ "$(set -- $sem_patch; echo $#)" -ge 3 ] && { replano=1; break; }
                continue
            fi
            if ! novo patch.diff && [ -s "$RUN/patch-reply.md" ] && [ "$(stat -f %m "$RUN/patch-reply.md")" -ge "$T0" ]; then
                { printf '## %s, %s: sem diff. A analise que ele escreveu:\n' "$(date '+%H:%M')" "$modelo"
                  grep -v '^[[:space:]]*$' "$RUN/patch-reply.md" | head -25; printf '\n'; } >> "$RUN/tentativas.txt"
                { printf 'Your last answer had no change in the form of the rules. Here is your answer:\n\n'; head -c 6000 "$RUN/patch-reply.md"
                  printf '\n\nWrite the change that this answer describes. Give only the change as blocks of old and new text (FILE:, <<<<<<< OLD, =======, >>>>>>> NEW), with no prose.\n'
                } > "$RUN/sem-diff.txt"
                export SNX_REVISAO=$RUN/sem-diff.txt
                AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                unset SNX_REVISAO
                novo patch.diff && rel "7d. $modelo: sem diff na 1a resposta, diff na 2a"
            fi
            # the answer of each generator in its own file: the next generator writes patch-reply.md again
            if ! novo patch.diff; then
                cp "$RUN/patch-reply.md" "$RUN/patch-reply-$modelo.md" 2>/dev/null
                # the cause of 'sem patch' (rodadas-ios/2026-11-05_082855/relatorio.md:19): gen_patch.py writes "no answer ..."
                # when the API fails or the time ends (gen_patch.py:20, 356, 404). A reply older than the call is an error
                # too: gen_patch.py stopped before it wrote one. A refusal has no block and says so (the SYSTEM rules)
                local causa
                if [ "$(stat -f %m "$RUN/patch-reply.md" 2>/dev/null || echo 0)" -lt "$tger" ]; then
                    causa="erro da chamada: o gerador nao gravou resposta"
                elif grep -q '^no answer' "$RUN/patch-reply.md"; then
                    causa="erro da chamada: $(head -1 "$RUN/patch-reply.md" | cut -c1-100)"
                elif ! grep -q '[^[:space:]]' "$RUN/patch-reply.md"; then
                    causa="resposta vazia"
                elif ! grep -q '^<<<<<<< OLD' "$RUN/patch-reply.md" &&
                    grep -qiE 'give no (diff|change)|no (diff|change) (is|can be) (given|needed)|do not show the cause|nothing to change' "$RUN/patch-reply.md"; then
                    causa="recusa do modelo"
                else
                    causa="resposta sem diff"
                fi
                rel "7. $modelo ($modelo_completo): sem patch ($causa, $(( $(date +%s) - tger ))s, $(wc -c < "$RUN/patch-reply.md" | tr -d ' ') bytes, patch-reply-$modelo.md$pinfo)"
                # M557: o 1o gerador diz que os arquivos nao mostram a causa. Os outros recebem os mesmos arquivos e recusam
                # igual (2026-11-07: 239 'sem patch' em 25 rodadas). Os geradores da rodada param, e a rodada segue sem patch
                if [ "$causa" = "recusa do modelo" ] && [ "${execs7:-0}" -eq 1 ] && grep -qi 'do not show the cause' "$RUN/patch-reply.md"; then
                    rel "7. M557: o 1o gerador recusou por falta de causa nos arquivos (patch-reply-$modelo.md): os outros geradores da rodada ficam de fora"
                    break
                fi
                case " $sem_patch " in *" $tentativa "*) ;; *) remoto "${MODELOS[$((tentativa - 1))]}" || sem_patch="$sem_patch $tentativa" ;; esac
                [ -z "$replano" ] && [ "${patches:-0}" -eq 0 ] && [ "$(set -- $sem_patch; echo $#)" -ge 3 ] && { replano=1; break; }
                continue
            fi
            # um caminho que nao existe na arvore (src/nx/hle/kernel/svc_mem.c, 2 vezes): o certo vai ao mesmo gerador
            local faltam
            faltam=$(grep -E '^--- a/' "$RUN/patch.diff" | sed -E 's|^--- a/||; s|[[:space:]].*||' | sort -u |
                while IFS= read -r f; do [ -e "$SRC/$f" ] || printf '%s\n' "$f"; done)
            if [ -n "$faltam" ]; then
                { printf 'Your diff changes files that do not exist in the tree:\n'
                  while IFS= read -r f; do
                      printf -- '- %s. Files with that name: %s\n' "$f" \
                          "$(git -C "$SRC" ls-files | grep -E "(^|/)$(basename "$f")\$" | head -3 | tr '\n' ' ')"
                  done <<< "$faltam"
                  printf 'Write the change again with the correct paths, as blocks of old and new text (FILE:, <<<<<<< OLD, =======, >>>>>>> NEW).\n'; } > "$RUN/caminho.txt"
                rel "7p. $modelo: caminho que nao existe ($(printf '%s' "$faltam" | tr '\n' ' ')): o gerador escreve de novo"
                mv "$RUN/patch.diff" "$RUN/patch-caminho-errado-$modelo.diff"
                export SNX_REVISAO=$RUN/caminho.txt
                AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                unset SNX_REVISAO
                if ! novo patch.diff; then rel "7p. $modelo: sem patch com o caminho certo"; continue; fi
            fi
            # 7r (2026-11-02): regras.py confere no diff as hard rules do AGENTS.md (title ID, sleep, retry, SPDX, dado de
            # jogo), sem modelo. Uma falta volta ao mesmo gerador uma vez. A etapa_teste confere de novo antes do build
            if ! python3 -I "$HERE/regras.py" "$RUN/patch.diff" > "$RUN/regras.txt"; then
                rel "7r. $modelo: $(head -1 "$RUN/regras.txt" | cut -c1-140)"
                { cat "$RUN/regras.txt"; printf 'Write the change again without these faults, as blocks of old and new text (FILE:, <<<<<<< OLD, =======, >>>>>>> NEW).\n'; } > "$RUN/regras-prompt.txt"
                mv "$RUN/patch.diff" "$RUN/patch-regra-$modelo.diff"
                export SNX_REVISAO=$RUN/regras-prompt.txt
                AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                unset SNX_REVISAO
                if ! novo patch.diff || ! python3 -I "$HERE/regras.py" "$RUN/patch.diff" > "$RUN/regras.txt"; then
                    rel "7r. $modelo: o patch ainda quebra uma regra (regras.txt)"; continue
                fi
            fi
            cp "$RUN/patch.diff" "$RUN/patch-$modelo.diff"; cp "$RUN/patch-reply.md" "$RUN/patch-reply-$modelo.md"
            patches=$((patches + 1))
            timeouts_geradores=0
            rel "7. $modelo ($modelo_completo): patch de $(git -C "$SRC" apply --numstat --recount "$RUN/patch.diff" 2>/dev/null | awk '{a+=$1;d+=$2} END{print a"+ "d"-"}') linhas$pinfo"
            # 7v: o opencode confere o patch. Um PROBLEMA faz o mesmo gerador escrever de novo, com o problema no prompt.
            # Uma feature nao tem plano nesta rodada, e cada passo passou no proprio teste: o jogo e a revisao 9b decidem
            # um candidato da fila e julgado pelo plano da rodada que o gerou (.plano.json): sem ele, o 7v fica de fora
            if [ -n "${VALIDA_OC:-}" ] && [ -z "$feat_file" ] && { [ -z "$cand_file" ] || [ -s "${cand_file%.diff}.plano.json" ]; }; then
                if [ -n "$cand_file" ]; then export SNX_PLANO=${cand_file%.diff}.plano.json; else unset SNX_PLANO; fi
                painel 7 "o revisor (nivel $NIVEL) confere o patch do $modelo" "$nger"
                [ "$NIVEL" = 2 ] && solta_modelos   # o gerador sai da memoria antes do revisor local (nivel 2 desde 2026-11-15)
                v=$(SNX_NIVEL=$NIVEL python3 -I "$HERE/validate_step.py" patch "$RUN" "$SRC" 2>> "$RUN/valida.err")
                rel "7v. revisor nivel $NIVEL, patch do $modelo: $v"
                # SEM PROVA (Fernando, 2026-11-01): o patch segue a dica de outro emulador, e so o jogo prova esse passo.
                # Ele vai para o teste e para o jogo, que decidem
                case $v in SEM\ PROVA*) rel "7w. $modelo: patch sem prova medida, da dica de outro emulador: o teste e o jogo decidem" ;; esac
                # a candidate of the queue that the reviewer refuses leaves the queue: it has no generator to write it
                # again. In pass 3 of 2026-11-02 the same refused candidate came back in each round
                case $v in PROBLEMA*) if [ -n "$cand_file" ]; then
                    rel "7c. $modelo: o revisor recusou o candidato, que sai da fila"
                    candidato_tira "$cand_file"; continue
                fi ;; esac
                case $v in PROBLEMA*)
                    export SNX_REVISAO=$RUN/valida-patch.txt
                    mv "$RUN/patch.diff" "$RUN/patch-antes-da-revisao-$modelo.diff"   # sem diff novo, nada fica de antes
                    AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                    unset SNX_REVISAO
                    if ! novo patch.diff; then
                        # sem patch revisto, o patch original (so a recusa pelo credito) segue para o teste
                        mv "$RUN/patch-antes-da-revisao-$modelo.diff" "$RUN/patch.diff"
                        rel "7c. $modelo: sem patch revisto, o patch original vai para o teste sem a correção pedida pelo revisor"
                    else
                        cp "$RUN/patch.diff" "$RUN/patch-$modelo.diff"; cp "$RUN/patch-reply.md" "$RUN/patch-reply-$modelo.md"
                        rel "7c. $modelo: patch revisto de $(git -C "$SRC" apply --numstat --recount "$RUN/patch.diff" 2>/dev/null | awk '{a+=$1;d+=$2} END{print a"+ "d"-"}') linhas"
                        # 7v de novo com o patch revisto e com a objeção anterior: so segue para a etapa 8 se responder OK
                        [ "$NIVEL" = 2 ] && solta_modelos   # o gerador sai da memoria antes do revisor local (nivel 2 desde 2026-11-15)
                        v=$(SNX_NIVEL=$NIVEL SNX_REVISAO_ANTERIOR=$RUN/valida-patch.txt python3 -I "$HERE/validate_step.py" patch "$RUN" "$SRC" 2>> "$RUN/valida.err")
                        rel "7v. revisor nivel $NIVEL, patch revisto do $modelo: $v"
                        case $v in PROBLEMA*)
                            { printf '## %s, %s: o revisor recusou o patch revisto (7v): %s\n' "$(date '+%H:%M')" "$modelo" "${v#PROBLEMA*: }"
                              printf 'O patch novo tem de tratar o que a objeção diz que faltou.\n'
                              python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; grep -E '^[-+][^-+]' "$RUN/patch.diff" | head -20; printf '\n'; } >> "$RUN/tentativas.txt"
                            rel "7v. $modelo: o revisor recusou o patch revisto"; continue ;;
                        esac
                    fi ;;
                esac
            fi
            : > "$RUN/teste.txt"   # o resultado de um modelo antes nao vale para este
            # um plano de diagnostico so mede: um patch que tira ou muda uma linha nao vai para o teste. Em 2026-11-11 o
            # plano pediu LOGs no present, e 3 geradores mudaram as condicoes dele (IGUAL cada vez)
            if python3 -I -c "import json,sys;sys.exit(0 if json.load(open(sys.argv[1])).get('diagnostic') is True else 1)" "$RUN/plano.json" 2>/dev/null &&
                grep -qE '^-([^-]|$)' "$RUN/patch.diff"; then
                rel "7d. $modelo: o plano e de diagnostico e o patch muda $(grep -cE '^-([^-]|$)' "$RUN/patch.diff") linha(s): ele nao vai para o teste"
                { printf '## %s, %s: recusado, o plano e de diagnostico e o patch muda linhas (so LOG e permitido)\n' "$(date '+%H:%M')" "$modelo"
                  python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; printf '\n'; } >> "$RUN/tentativas.txt"
                candidato_tira "$cand_file"
                continue
            fi
            # um patch que nao aplica no codigo nao vai para o build: em 2026-10-30 o teste rodou um assim, e deu vazio
            # Fernando, 2026-11-01: 2 de 3 patches do nivel 2 morreram aqui. O do qwen-3.8-max tinha como contexto linhas
            # que ele queria pôr, sem o "+". O erro e as linhas de verdade voltam ao mesmo gerador, uma vez
            # Fernando, 2026-11-01: um patch com o contexto deslocado (as linhas certas, em outro lugar) aplica com
            # menos contexto. ajusta_contexto o reescreve com o contexto real, sem mexer na base, antes de pedir outro
            if ! git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2> /dev/null && ajusta_contexto "$RUN/patch.diff" "$SRC"; then
                rel "8a. $modelo: o patch nao aplicava (sem as linhas diff --git, ou com o contexto deslocado): ajustado, agora aplica"
            fi
            if ! git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2> "$RUN/patch-check.txt"; then
                local pf pl
                pf=$(grep -m1 -oE 'patch failed: [^:]+:[0-9]+' "$RUN/patch-check.txt" | head -1 | sed 's/patch failed: //')
                pl=${pf##*:}; pf=${pf%:*}
                if [ -n "$pf" ] && [ -f "$SRC/$pf" ]; then
                    { printf 'Your diff does not apply: %s\n' "$(head -1 "$RUN/patch-check.txt")"
                      printf 'These are the real lines of %s from %d to %d. Each line starts with its number:\n' "$pf" $((pl > 15 ? pl - 15 : 1)) $((pl + 25))
                      awk -v a=$((pl > 15 ? pl - 15 : 1)) -v z=$((pl + 25)) 'NR>=a && NR<=z {printf "%d: %s\n", NR, $0}' "$SRC/$pf"
                      printf 'Write the change again from these lines, as blocks of old and new text (FILE:, <<<<<<< OLD, =======, >>>>>>> NEW). Copy each OLD text exactly, without the line numbers.\n'
                    } > "$RUN/nao-aplica.txt"
                    rel "8a. $modelo: o patch nao aplica em $pf:$pl: o gerador escreve de novo com as linhas reais"
                    mv "$RUN/patch.diff" "$RUN/patch-nao-aplica-$modelo.diff"
                    export SNX_REVISAO=$RUN/nao-aplica.txt
                    AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                    unset SNX_REVISAO
                fi
            fi
            if ! novo patch.diff || ! git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2> "$RUN/patch-check.txt"; then
                [ -s "$RUN/patch.diff" ] || { rel "8a. $modelo: sem patch novo"; continue; }
                rel "8. $modelo: teste FALHOU (o patch nao aplica: $(head -1 "$RUN/patch-check.txt" | cut -c1-80))"
                candidato_tira "$cand_file"
                { printf '## %s, %s: o patch nao aplica\n' "$(date '+%H:%M')" "$modelo"
                  python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; grep -E '^[-+][^-+]' "$RUN/patch.diff" | head -20; printf '\n'; } >> "$RUN/tentativas.txt"
                continue
            fi
            painel 8 "o build e o ctest com o patch do $modelo" "$nger"
            local t8
            t8=$(date +%s)
            AUTO_REPLY=$(filtro_do_patch "$RUN/patch.diff") etapa_teste
            t8=$(( $(date +%s) - t8 ))
            rel "8. $modelo: teste $(head -1 "$RUN/teste.txt" 2>/dev/null) (${t8}s)"
            [ $t8 -gt 60 ] && aviso "etapa 8 levou ${t8}s (mediana ~15s): build ou ctest lento; veja $RUN/build.txt e $RUN/teste.txt"
            [ -s "$RUN/teste-novo.txt" ] && rel "8t. $modelo: $(head -1 "$RUN/teste-novo.txt" | cut -c1-140)"
            # 8t (M080): o teste novo falha com o patch. O mesmo gerador recebe a saida e o teste, uma vez, e o mesmo
            # teste roda de novo (SNX_TESTADOR_REUSA)
            if grep -q '^FALHOU (o teste novo falha com o patch)' "$RUN/teste.txt"; then
                mv "$RUN/patch.diff" "$RUN/patch-teste-novo-$modelo.diff"
                export SNX_REVISAO=$RUN/teste-novo-revisao.txt
                AUTO_MODELO=${MODELOS[$((tentativa - 1))]} etapa_patch
                unset SNX_REVISAO
                if novo patch.diff && git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2> "$RUN/patch-check.txt"; then
                    cp "$RUN/patch.diff" "$RUN/patch-$modelo.diff"; cp "$RUN/patch-reply.md" "$RUN/patch-reply-$modelo.md"
                    : > "$RUN/teste.txt"
                    painel 8 "o build e o ctest com o patch do $modelo, depois do teste novo" "$nger"
                    SNX_TESTADOR_REUSA=1 AUTO_REPLY=$(filtro_do_patch "$RUN/patch.diff") etapa_teste
                    rel "8t. $modelo: teste $(head -1 "$RUN/teste.txt" 2>/dev/null), $(head -1 "$RUN/teste-novo.txt" 2>/dev/null | cut -c1-100)"
                else
                    rel "8t. $modelo: sem patch novo que aplique"
                    printf 'FALHOU (o teste novo falha com o patch)\n' > "$RUN/teste.txt"
                fi
            fi
            # um build que falha num nome que nao existe (THREAD_MAX sem o include, g_thread_stack_mb no lugar de
            # g_settings.thread_stack_mb, 2026-10-31): o mesmo gerador recebe o erro e os nomes da arvore, uma vez

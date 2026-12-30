# etapas/auto/avalia.sh: fase da etapa_auto (M1253)
    status=$?
    # no teste exploratorio, um PAROU (a VPN, um modelo que nao respondeu, o iPhone bloqueado) tenta de novo, ate 3
    # seguidos: a passada roda a noite inteira. A 4a parada seguida encerra, porque a causa e fixa
    if [ -n "${SNX_EXPLORA:-}" ] && [ $status -eq 1 ]; then
        paradas=$((${paradas:-0} + 1))
        # 2026-11-07: uma queda do Wi-Fi as 03:16 deu 3 paradas em 20 min, e a passada acabou ate as 09:35. A espera
        # cresce (2, 10 e 30 min), e so a 4a parada seguida encerra
        if [ $paradas -lt 4 ]; then
            local espera=30
            # sem case dentro de $(...): o bash 3.2 do macOS nao le o ")" do padrao ali (syntax error, 2026-11-07)
            [ $paradas -eq 1 ] && espera=2
            [ $paradas -eq 2 ] && espera=10
            aviso "Teste exploratorio: a rodada parou ($paradas seguida(s)). Tento de novo em $espera min."
            sleep $((espera * 60))
            # o app do iPhone pode ser o da etapa 9 de antes (sem o autorun, 2026-11-01 00:46): o da base vai de novo
            if [ "$TARGET" = ios ]; then
                instala_base_ios "$SRC" "$acum" || aviso "O app da base nao instalou de novo ($RODADAS/base-instalada.txt)."
            fi
            status=3
        else
            erro "Teste exploratorio: 4 paradas seguidas. Encerro a passada (veja o relatorio.md da ultima rodada)."
        fi
    else
        paradas=0
    fi
    if [ $status -eq 4 ]; then falhas=$((falhas + 1)); else falhas=0; fi
    RUN=$(ls -1d "$RODADAS"/*/ 2>/dev/null | tail -1); RUN=${RUN%/}
    # M258: o objetivo fps nao tem falha para corrigir, e o modo ate corrigir repetia a mesma rodada sem fim. A conta fica
    # aqui, fora do subshell da rodada: um patch aceito ou outro objetivo a zera
    if [ "$(cat "$RUN/objetivo.txt" 2>/dev/null)" != fps ] || [ $status -eq 2 ]; then fps_sem=0
    elif [ $status -eq 4 ]; then fps_sem=$((fps_sem + 1)); fi
    if [ ! -s "$RUN/objetivo-imagem.txt" ] || [ $status -eq 2 ]; then img_sem=0
    elif [ $status -eq 4 ]; then img_sem=$((img_sem + 1)); fi
    # a mesma falha sem nenhum patch dos geradores (patches-rodada.txt com 0) e com a mesma assinatura do scan.json: a conta
    # sobe. Outro resultado a zera (rodadas-switch2/2026-11-07_015033/relatorio.md:20)
    sig_agora=""
    if [ $status -eq 4 ] && [ "$(cat "$RUN/objetivo.txt" 2>/dev/null)" = falha ] && [ "$(cat "$RUN/patches-rodada.txt" 2>/dev/null)" = 0 ]; then
        sig_agora=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('signature') or '')" "$RUN/scan.json" 2>/dev/null)
    fi
    if [ -n "$sig_agora" ] && [ "$sig_agora" = "$sig_sem" ]; then sem_ger=$((sem_ger + 1))
    elif [ -n "$sig_agora" ]; then sem_ger=1
    else sem_ger=0; fi
    sig_sem=$sig_agora
    # M497 (Fernando, 2026-11-07): a mesma falha em rodadas seguidas sem nenhum patch que chegou ao jogo (sem
    # jogo-com-patch.log), tambem quando os geradores escreveram patches que o revisor, o build ou o 7d recusaram.
    # Em 2026-11-11/12 o Z-A no Mac fez 13 rodadas assim numa noite
    local sj=""
    if [ $status -eq 4 ] && [ "$(cat "$RUN/objetivo.txt" 2>/dev/null)" = falha ] && [ ! -s "$RUN/jogo-com-patch.log" ]; then
        sj=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('signature') or '')" "$RUN/scan.json" 2>/dev/null)
    fi
    if [ -n "$sj" ] && [ "$sj" = "$sig_jogo" ]; then sem_jogo=$((sem_jogo + 1)); runs_jogo+=("$RUN")
    elif [ -n "$sj" ]; then sem_jogo=1; runs_jogo=("$RUN")
    else sem_jogo=0; runs_jogo=(); fi
    sig_jogo=$sj
    # Fernando, 2026-11-21: a mesma falha em rodadas seguidas, cada uma com patch no jogo (jogo-com-patch.log) e o veredito
    # IGUAL. Subir de nivel so gastava mais rodadas: 83 dos 116 veredictos de novembro foram IGUAL
    local si=""
    if [ $status -eq 4 ] && [ "$(cat "$RUN/objetivo.txt" 2>/dev/null)" = falha ] && [ -s "$RUN/jogo-com-patch.log" ] &&
        grep -q '^IGUAL' "$RUN/jogo.txt" 2>/dev/null; then
        si=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('signature') or '')" "$RUN/scan.json" 2>/dev/null)
    fi
    if [ -n "$si" ] && [ "$si" = "$sig_igual" ]; then sem_igual=$((sem_igual + 1)); runs_igual+=("$RUN")
    elif [ -n "$si" ]; then sem_igual=1; runs_igual=("$RUN")
    else sem_igual=0; runs_igual=(); fi
    sig_igual=$si
    # a linha PROXIMA: plano novo (plano-novo.txt): a rodada seguinte pede um plano novo no mesmo nivel dos geradores
    # a parada por problema na checagem do plano revisto (checagem-parou.txt, sem gerador) tambem nao sobe o nivel
    [ $status -eq 4 ] && [ -n "$RUN" ] && { [ -s "$RUN/plano-novo.txt" ] || [ -e "$RUN/checagem-parou.txt" ]; } && falhas=$((falhas - 1))
    # uma morte por memoria vai ao nivel 3 (o Opus) em cada rodada sem mudanca (2026-11-04, Fernando: "faca todas as
    # melhorias"): os geradores dos niveis 1 e 2 escrevem patches pequenos, nomes que nao existem e codigo que nao compila,
    # e o jogo precisa de centenas de MiB a menos. Antes era so depois de uma rodada, e a pasta simbolos em RODADAS fazia
    # este teste ler a rodada errada, e nenhuma rodada da noite de 2026-11-04 chegou ao Opus
    if [ $status -eq 4 ] && [ -n "$RUN" ] &&
        grep -qsE '"category": *"(GPU_OOM|KILLED_BY_SYSTEM|HOST_ABORT_OOM_OR_DRIVER)"' "$RUN/analysis.json"; then
        falhas=2   # NIVEL=$((falhas % 3 + 1)) da 3
        info "Morte por memoria: a rodada seguinte usa o nivel 3."
    fi
    diario_junta   # as tentativas desta rodada entram no diario da falha
    # a etapa das melhorias (2026-11-02): o melhorias.py escreve em MELHORIAS.md as melhorias possiveis do pipeline, pelas
    # regras e por um modelo local. O aplica_melhoria.py implementa uma delas. Nunca param a rodada: um erro vira uma linha
    if [ -n "$RUN" ] && [ -d "$RUN" ]; then
        python3 -I "$HERE/melhorias.py" "$RUN" "$HERE/MELHORIAS.md" "$RODADAS" "${TEMPOS0:-}" > "$RUN/melhorias.txt" 2>&1 ||
            rel "melhorias: $(grep -m1 '^melhorias: erro' "$RUN/melhorias.txt" || tail -1 "$RUN/melhorias.txt" | cut -c1-200)"
        [ -s "$RUN/melhorias.txt" ] && ! grep -q '^melhorias: erro' "$RUN/melhorias.txt" &&
            rel "melhorias: $(grep -c '^M[0-9]' "$RUN/melhorias.txt") entrada(s) nova(s) em MELHORIAS.md"

    fi
    # o plano da sessao automatica, parte C (decisao D4, 2026-11-15): no exploratorio, o aplicador roda no fim de cada
    # rodada, no maximo 30 minutos (SNX_MELHORIA_ATE) ou 3 entradas, o que vier antes, num worker de melhorias-paralelo.sh.
    # O commit vai ao main da arvore principal do logcls (a primeira de git worktree list), tambem quando a passada roda de
    # outra worktree. Antes, nenhuma etapa da rodada chamava o aplicador. Um erro vira uma linha, e a rodada segue
    if [ -n "${SNX_EXPLORA:-}" ] && [ -n "$RUN" ] && [ -d "$RUN" ]; then
        local mprinc mfim
        mprinc=$(git -C "$HERE" worktree list --porcelain 2>/dev/null | sed -n '1s/^worktree //p')
        # --prazo=30: o melhorias-paralelo.sh conta os 30 minutos antes da espera pela maquina livre, e a espera para no prazo
        "${mprinc:-$HERE}/melhorias-paralelo.sh" 1 --cada=3 --todas --prazo=30 > "$RUN/aplicador.txt" 2>&1 < /dev/null || :
        mfim=$(grep -E '^w1 [0-9:]+ (fim|parou):' "$RUN/aplicador.txt" | tail -1 | cut -d' ' -f3-)
        rel "aplicador: $(grep -c ' feita pelo pipeline' "$RUN/aplicador.txt") entrada(s) feita(s), $(printf '%s' "${mfim:-$(tail -1 "$RUN/aplicador.txt")}" | cut -c1-160) (aplicador.txt)"
    fi
    # depois de SNX_FPS_RODADAS (SNX_SEM_PATCH, 5) rodadas de fps seguidas sem patch aceito, a passada deste jogo acaba (status 0), e o
    # testar-macos.sh passa ao jogo seguinte, em vez de outra rodada igual
    # No exploratorio, o fps fica feito e a passada segue para a imagem (status 3)
    if [ $status -eq 4 ] && [ "$fps_sem" -ge "${SNX_FPS_RODADAS:-${SNX_SEM_PATCH:-5}}" ] && [ -n "${SNX_EXPLORA:-}" ]; then
        fps_feito "$gid" "$fps_sem rodadas de fps seguidas sem patch aceito (SNX_FPS_RODADAS, ${SNX_FPS_RODADAS:-${SNX_SEM_PATCH:-5}})"
        # as quedas que ficaram vao para o Fernando decidir (plano explora-60fps, o 3 do "depois")
        rel "fps: $fps_sem rodadas sem patch aceito, e a imagem ja estava feita: a rodada seguinte acaba o jogo. Para o Fernando decidir: $(python3 -I "$HERE/decidir_sem_jogo.py" "$HERE/MELHORIAS.md" --tipo fps "$RUN" 2>&1 | tail -1) em MELHORIAS.md."
        fps_sem=0 status=3
    elif [ $status -eq 4 ] && [ "$fps_sem" -ge "${SNX_FPS_RODADAS:-${SNX_SEM_PATCH:-5}}" ]; then
        rel "FIM: $fps_sem rodadas de fps seguidas sem patch aceito (SNX_FPS_RODADAS, ${SNX_FPS_RODADAS:-${SNX_SEM_PATCH:-5}}). A passada deste jogo acaba, e a passada segue para o jogo seguinte."
        status=0
    fi
    # SNX_SEM_PATCH (5): as rodadas seguidas sem patch aceito antes de a passada desistir de um objetivo e deixar uma
    # entrada em MELHORIAS.md para o Fernando (Fernando, 2026-11-13: 5 rodadas, de modo geral; antes eram 3)
    # o objetivo imagem: SNX_SEM_PATCH rodadas seguidas sem patch aceito, e a cena vai para o Fernando decidir (plano explora-60fps 1.1)
    # no exploratorio (2026-11-18), a imagem fica feita e a passada segue para o fps (status 3), como o fps fazia antes
    if [ $status -eq 4 ] && [ "$img_sem" -ge "${SNX_SEM_PATCH:-5}" ]; then
        local dimg
        dimg=$(python3 -I "$HERE/decidir_sem_jogo.py" "$HERE/MELHORIAS.md" --tipo imagem "$RUN" 2>&1 | tail -1)
        if [ -n "${SNX_EXPLORA:-}" ]; then
            imagem_feito "$gid" "$img_sem rodadas da imagem seguidas sem patch aceito (SNX_SEM_PATCH)"
            rel "imagem: $img_sem rodadas sem patch aceito, a passada segue para o fps. Para o Fernando decidir: $dimg em MELHORIAS.md."
            img_sem=0 status=3
        else
            rel "FIM: $img_sem rodadas da imagem seguidas sem patch aceito. A passada deste jogo acaba. Para o Fernando decidir: $dimg em MELHORIAS.md."
            img_sem=0 status=0
        fi
    fi
    # depois de SNX_SEM_PATCH (5) rodadas seguidas sem patch de nenhum gerador para a mesma falha, a passada deste jogo acaba (status 0),
    # como no fps, em vez de outra rodada igual
    if [ $status -eq 4 ] && [ "$sem_ger" -ge "${SNX_SEM_PATCH:-5}" ]; then
        rel "FIM: $sem_ger rodadas seguidas sem patch de nenhum gerador para a mesma falha ($sig_sem). A passada deste jogo acaba, e a passada segue para o jogo seguinte. Para o Fernando decidir: $(python3 -I "$HERE/decidir_sem_jogo.py" "$HERE/MELHORIAS.md" "$RUN" 2>&1 | tail -1) em MELHORIAS.md."
        status=0
    fi
    if [ $status -eq 4 ] && [ "$sem_jogo" -ge "${SNX_SEM_JOGO:-5}" ]; then
        local dec
        dec=$(python3 -I "$HERE/decidir_sem_jogo.py" "$HERE/MELHORIAS.md" "${runs_jogo[@]}" 2>&1 | tail -1)
        rel "FIM: $sem_jogo rodadas seguidas da mesma falha sem patch testado no jogo ($sig_jogo, M497). A passada deste jogo acaba, e a passada segue para o jogo seguinte. Para o Fernando decidir: $dec em MELHORIAS.md."
        status=0
    fi
    # SNX_SEM_IGUAL (3): a falha fica para uma sessao, com os arquivos dos patches que o jogo refutou (decidir_sem_jogo.py)
    if [ $status -eq 4 ] && [ "$sem_igual" -ge "${SNX_SEM_IGUAL:-3}" ]; then
        local deci
        deci=$(python3 -I "$HERE/decidir_sem_jogo.py" "$HERE/MELHORIAS.md" --tipo igual "${runs_igual[@]}" 2>&1 | tail -1)
        rel "FIM: $sem_igual rodadas seguidas da mesma falha com patch no jogo e veredito IGUAL ($sig_igual, SNX_SEM_IGUAL). A passada deste jogo acaba, e a passada segue para o jogo seguinte. Para uma sessao decidir: $deci em MELHORIAS.md."
        status=0
    fi
    tem relatorio.md && { printf '\n'; cat "$RUN/relatorio.md"; }
    if [ $status -eq 2 ]; then
        # o patch aceito entra na base: wt-acum = main + os patches aceitos, e o proximo gerador le o codigo dela
        cat "$RUN/patch.diff" >> "$acum"
        local acu=$ACUM
        [ -e "$acu/.git" ] || git -C "$src0" worktree add --detach "$acu" "$(git -C "$src0" rev-parse HEAD)" >/dev/null
        git -C "$acu" checkout -q --detach "$(git -C "$src0" rev-parse HEAD)"
        git -C "$acu" checkout -q -- .
        # --recount como o testador: o hunk do ssl:s (2026-10-30) dizia 7 linhas e tinha 6
        git -C "$acu" apply --recount "$acum" || { erro "Os patches aceitos nao aplicam juntos: parei."; break; }
        SRC=$acu
        prox=$RUN/jogo-com-patch.log
        printf -- '- base da proxima rodada: %s (%s)\n' "$acum" "$acu" >> "$RUN/relatorio.md"
    fi
    volta=$((volta + 1))
    unset AUTO_PATCH AUTO_FROM   # so a 1a rodada: as seguintes partem do log com o patch, com geradores

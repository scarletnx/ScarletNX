# etapas/jogo.sh: steps 9 to 11: the install, the game with the patch and the evaluation. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# ---- etapas 9 e 10: instalar o build do teste (so no iPhone) e rodar o jogo com ele
# Fernando, 2026-10-30: a etapa 9 se divide em duas. 9: instalar no iPhone o build do teste (com o patch e os
# diagnosticos). 10: rodar o jogo, com o script ou a mao, e comparar com a rodada sem o patch. O modo automatico faz as
# duas em seguida (etapa_jogo)
etapa_jogo() {
    # tempos.tsv:953: a etapa 9 levou 1017 s, e a mediana das ultimas 16 e 386 s. O tempo da instalacao (com a espera
    # de antes_de_pesar), o do jogo e o das 2 runs a mais de um veredito de uma run so (repete_tarde) vao para
    # tempo-jogo.txt, e uma etapa de mais de 800 s vira um aviso
    local t9 t9i t9f
    t9=$(date +%s)
    ESPERA_PESADO=0 T9_REPETE=0
    etapa_instalar_teste || return 0
    t9i=$(date +%s)
    etapa_jogar_teste
    t9f=$(date +%s)
    printf '%s s na instalacao (%s s de espera em antes_de_pesar), %s s no jogo, %s s nas runs a mais (repete_tarde)\n' \
        $((t9i - t9)) "${ESPERA_PESADO:-0}" $((t9f - t9i - T9_REPETE)) "$T9_REPETE" > "$RUN/tempo-jogo.txt"
    if [ $((t9f - t9)) -gt 800 ]; then
        aviso "A etapa 9 levou $((t9f - t9)) s: $(cat "$RUN/tempo-jogo.txt")"
        [ -n "$AUTO" ] && rel "9. etapa lenta, $((t9f - t9)) s: $(cat "$RUN/tempo-jogo.txt") (tempo-jogo.txt)"
    fi
    return 0
}
etapa_instalar_teste() {
    titulo "Etapa 9: instalar o build do teste ($(alvo_nome))"
    tem teste.txt && grep -q '^PASSOU' "$RUN/teste.txt" || { aviso "Faca a etapa 8 com PASSOU antes."; pausa; return 1; }
    if [ "$TARGET" != ios ]; then
        info "No $(alvo_nome) nao ha o que instalar: a etapa 10 roda o build da wt-test, com o patch."
        return 0
    fi
    info "Isto compila o app de $TESTE (com o patch e os diagnosticos) e o instala no iPhone. O jogo nao abre."
    info "Precisa: iPhone desbloqueado, no Wi-Fi, sem cabo."
    sim "Instalar agora?" || return 1
    # os diagnosticos vao junto: o log com o patch mostra o que o jogo passou a ver (em 2026-10-29 um IGUAL nao
    # dizia se o patch tinha chegado ao ponto certo). Eles saem da worktree depois da instalacao
    # no modo semi-automatico, os diagnosticos da categoria tambem, como no automatico (lista_probes)
    local d2 aplicados="" probes=${AUTO_PROBES:-}
    if [ -z "$probes" ] && tem analysis.json; then
        probes=$(lista_probes "$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('category') or '')" "$RUN/analysis.json")")
    fi
    # os patches de lab (_autorun-ios, _vkcaps) tambem: sem o _autorun, o modo sem senha deixou o app no menu, e a
    # etapa 9 e as 3 rodadas seguintes de 2026-11-01 00:46 nao tiveram log
    local lab
    for lab in "$HERE"/probes/_*.patch; do
        [ -f "$lab" ] || continue
        git -C "$TESTE" apply "$(probe_patch "$lab")" 2>/dev/null && aplicados="$aplicados $(basename "$lab" .patch)"
    done
    # no fps, um build sem o _frame-time nao conta as quedas: o veredito da INVALIDA (plano explora-60fps 1.3)
    rm -f "$RUN/probes-jogo-falhou.txt"
    [ "$(cat "$RUN/objetivo.txt" 2>/dev/null)" = fps ] && case " $aplicados " in *" _frame-time "*) ;; *)
        printf '_frame-time (nao aplicou no build do iPhone)\n' > "$RUN/probes-jogo-falhou.txt" ;; esac
    for d2 in $(probes_sempre) $probes; do
        case " $aplicados " in *" $d2 "*) continue ;; esac
        { git -C "$TESTE" apply "$(probe_patch "$d2")" 2>/dev/null || git -C "$TESTE" apply -C1 "$(probe_patch "$d2")" 2>/dev/null; } && aplicados="$aplicados $d2"
    done
    [ -n "$aplicados" ] && info "Diagnosticos no build:$aplicados"
    local ok=0
    echo desconhecido > "$RODADAS/.app-ios"
    { antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/ios"; antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/macos"
      instala_app_ios teste; } || ok=1
    [ $ok -eq 0 ] && echo teste > "$RODADAS/.app-ios"
    for d2 in $aplicados; do tira_lab "$TESTE" "$(probe_patch "$d2")" || :; done
    if [ $ok -ne 0 ]; then erro "A instalacao falhou."; pausa; return 1; fi
    printf '%s\n' "$(date +%s)" > "$RUN/.instalado"
    ok "O build do teste esta no iPhone. A etapa 10 roda o jogo."
}
etapa_jogar_teste() {
    titulo "Etapa 10: rodar o jogo com o build do teste ($(alvo_nome))"
    tem teste.txt && grep -q '^PASSOU' "$RUN/teste.txt" || { aviso "Faca a etapa 8 com PASSOU antes."; pausa; return; }
    [ "$TARGET" != ios ] || tem .instalado || { aviso "Faca a etapa 9 (instalar) antes."; pausa; return; }
    pergunta_jogo || return
    local g=$JOGO gid antes d obj
    gid=$(game_id "$g")
    obj=$(cat "$RUN/objetivo.txt" 2>/dev/null || echo falha)
    if [ "$TARGET" != ios ]; then
        # o runtime da wt-test (o build da etapa 8, com o patch) roda o jogo neste Mac. Os diagnosticos vao junto (um
        # build a mais, de 1 a 3 minutos): em 2026-10-29 um IGUAL so se explicou pela linha de memoria. No fps, so o
        # _frame-time, que conta as quedas (plano explora-60fps 1.3), e com os diagnosticos tambem (os draws de cada frame)
        local d2 aplicados="" pedidos
        pedidos="${AUTO_PROBES:+_probe-ns _frame-time} ${AUTO_PROBES:-}"
        [ "$obj" = fps ] && pedidos="_probe-ns _frame-time"
        # o _probe-ns primeiro: ele declara o probe_ns() das probes. Em 2026-11-11 o build sem ele falhou, e o jogo
        # rodou com o build da etapa 8, sem nenhuma linha de probe e sem aviso
        for d2 in $pedidos; do { git -C "$TESTE" apply "$(probe_patch "$d2")" 2>/dev/null || git -C "$TESTE" apply -C1 "$(probe_patch "$d2")" 2>/dev/null; } && aplicados="$aplicados $d2"; done
        # probes-jogo.txt e probes-jogo-falhou.txt: o veredito da INVALIDA a uma run sem as probes (veredito.py)
        rm -f "$RUN/probes-jogo.txt" "$RUN/probes-jogo-falhou.txt"
        # no fps, um build sem o _frame-time nao conta as quedas: a run e INVALIDA
        [ "$obj" = fps ] && [ "$aplicados" != " _probe-ns _frame-time" ] && printf '%s (nao aplicou)\n' "$pedidos" > "$RUN/probes-jogo-falhou.txt"
        if [ -n "$aplicados" ] && [ "$TARGET" = macos ] && antes_de_pesar "o build"; then
            if (cd "$TESTE" && nice -n 10 cmake --build --preset macos --parallel "$JOBS") > "$RUN/build-jogo.txt" 2>&1 < /dev/null; then
                printf '%s\n' "${aplicados/ _probe-ns/}" > "$RUN/probes-jogo.txt"
            else
                aviso "O build com os diagnosticos ($aplicados) falhou: o jogo roda sem eles ($RUN/build-jogo.txt)."
                printf '%s\n' "$aplicados" > "$RUN/probes-jogo-falhou.txt"
            fi
        fi
        antes=$(date +%s)
        # o fps: 3 runs de 600 s com o roteiro, como a base da etapa 2f (plano explora-60fps 1.4). JOGO_DIR fica o da 3a
        if [ "$obj" = fps ]; then
            fps_runs "$RUN/fps-patch" "$(fps_piso "$gid")" 'fps_jogo "$gid" "$TESTE"'
        # a imagem: a run com o patch e a da base da imagem (etapa 2, fps_jogo imagem), para as mesmas cenas
        elif [ -e "$RUN/objetivo-imagem.txt" ]; then fps_jogo "$gid" "$TESTE" imagem
        else jogar_local "$gid" $(secs_do_teste "$RUN/jogo.log") "$TESTE" --fps_limit=15; fi
        for d2 in $aplicados; do tira_lab "$TESTE" "$(probe_patch "$d2")" || :; done
    else
        local vazio
        vazio=$(mktemp)
        phone_put "$vazio" "Library/scarletnx/state/recompiled/$gid/$gid.log" || :
        rm -f "$vazio"
        antes=$(date +%s)
        # o jogo com o patch roda pelo menos o dobro do tempo em que a base falhou: em 2026-11-02 dois patches deram
        # MELHOROU em 71 e 77 s de jogo, e a base caia aos 70 s. Um veredito antes da hora da falha nao prova nada
        local secs_t
        secs_t=$(secs_do_teste "$RUN/jogo.log")
        [ "$secs_t" -gt 60 ] && info "O jogo com o patch roda $secs_t s: a base falhou aos $(t_falha "$RUN/jogo.log") s."
        # o fps: as 3 runs de 600 s, como a base da etapa 2f (fps_jogo, plano explora-60fps 1.2)
        if [ "$obj" = fps ]; then fps_runs "$RUN/fps-patch" "$(fps_piso "$gid")" 'fps_jogo "$gid" "$TESTE"'
        elif [ -e "$RUN/objetivo-imagem.txt" ]; then fps_jogo "$gid" "$TESTE" imagem
        else
            # um jogar_com_toques que falhou (o .parou diz por que) nao tem log desta run: sem isto, o veredito lia o
            # game.log de uma falha do laboratorio
            local rc
            jogar_com_toques "$gid" "$secs_t"; rc=$?
            if [ $rc -ne 0 ]; then
                erro "O jogo nao rodou no iPhone: $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null)"
                rel "9. o jogo com o patch nao rodou no iPhone: $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null)"
                : > "$RUN/jogo-sem-log"   # etapa_auto conta isto como uma parada (M113)
                pausa; return
            fi
        fi
    fi
    # a pasta da run que o jogar_* criou (JOGO_DIR, lib/jogar.sh), e nao a mais nova de runs/
    d=${JOGO_DIR:-}
    if [ ! -s "${d%/}/game.log" ] || [ "$(stat -f %m "${d%/}/game.log")" -lt "$antes" ]; then
        erro "O jogo nao abriu ou o log e antigo: sem resultado."
        : > "$RUN/jogo-sem-log"   # etapa_auto conta isto como uma parada (M113)
        pausa; return
    fi
    cp "${d%/}/game.log" "$RUN/jogo-com-patch.log"
    "$SCAN_BIN" --scan-log "$RUN/jogo-com-patch.log" > "$RUN/jogo-com-patch.scan.json" 2>/dev/null
    python3 -I "$HERE/travamento.py" "$RUN/jogo-com-patch.scan.json" "$RUN/jogo-com-patch.log" "${d%/}" > /dev/null 2>&1 || :
    # um patch que ainda trava nao e "no failure logged": sem isto, o juiz dizia MELHOROU (2026-10-30)
    python3 -I "$HERE/hang_scan.py" "$RUN/jogo-com-patch.scan.json" "$RUN/jogo-com-patch.log" > /dev/null 2>&1 || :
    python3 -I "$HERE/classify.py" --morte "$RUN/jogo-com-patch.scan.json" "$RUN/jogo-com-patch.log" "${d%/}" > /dev/null 2>&1 || :
    # 2026-11-11 (white scene): the image checks of step 2 (etapas/log-scan.sh) on the captures of this run. Without them a
    # patch had no image failure to lose: each Z-A patch for "image differs" was judged by its time alone
    python3 -I "$HERE/imagem.py" "$RUN/jogo-com-patch.scan.json" "${d%/}" > /dev/null 2>&1 || :
    local tid9
    tid9=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("title_id", ""))' "$RUN/jogo-com-patch.scan.json" 2>/dev/null)
    if [ -n "${SNX_EXPLORA:-}" ] && [ -n "$tid9" ] && [ -s "$HERE/referencias/$tid9/index.json" ]; then
        # o juiz de imagem na run com o patch de uma rodada de imagem: sem ele, veredito.py da INVALIDA a um patch que a
        # base reprovou pelo juiz
        local jz=""
        [ -e "$RUN/objetivo-imagem.txt" ] && { jz=--juiz; precisa_ollama || :; }
        python3 -I "$HERE/referencia.py" compara "$RUN/jogo-com-patch.scan.json" "${d%/}" "$HERE/referencias/$tid9" \
            "$RUN/referencia-com-patch.png" $jz > /dev/null 2>&1 || :
        # a imagem espera o objetivo dela (objetivo): fora dele, o "image differs" da run com o patch nao e uma falha nova
        [ -e "$RUN/objetivo-imagem.txt" ] || imagem_adia "$RUN/jogo-com-patch.scan.json"
    fi
    # o veredito (veredito.py, 2026-11-02): o mesmo de antes, e um MELHOROU com a tela preta ou com muitos pipelines que
    # falharam vira MUDOU, com o motivo. As contagens e o brilho vao para tela.txt
    rm -f "$RUN/tela.txt"
    # no fps, as medianas das 3 runs de cada lado: a media e as quedas (fps_runs, plano explora-60fps 1.4)
    local fpsb qb="" extra=""
    fpsb=$(fps_do "$RUN/jogo-com-patch.log")
    if [ "$obj" = fps ]; then
        fpsb=${FPS_MEDIA:-} qb=${FPS_QUEDAS:-}
        extra=$(ls "$RUN"/fps-patch-[0-9].log 2>/dev/null | tr '\n' ' ')
        rel "9f. quedas abaixo de $(fps_piso "$gid") fps em cada run com o patch: ${FPS_QUEDAS_RUNS:-?} (fps-patch-quedas.txt), medias ${FPS_MEDIAS:-?} fps"
    fi
    SNX_REPETE=1 SNX_RESOLUCAO=$([ "$obj" = fps ] && echo 1) SNX_LOGS_EXTRA=$extra HERE="$HERE" TARGET="$TARGET" python3 -I "$HERE/veredito.py" "$RUN" "$obj" "$(cat "$RUN/alvo.txt" 2>/dev/null)" \
        "$(cat "$RUN/fps-antes.txt" 2>/dev/null)" "$fpsb" "${d%/}" "$(cat "$RUN/fps-quedas-antes.txt" 2>/dev/null)" "$qb" > "$RUN/jogo.txt"
    # um MUDOU so por tempo vem de uma run so (2026-11-03): o jogo com o patch roda mais 2 vezes, e o veredito leva as 3
    # vezes (jogo.txt, e dele o diario). MUDOU so se 2 de 3 runs passam de 1,5 vezes o tempo da base
    if uma_run < "$RUN/jogo.txt"; then
        T9_REPETE=$(date +%s)
        info "$(cut -d: -f1 "$RUN/jogo.txt") de uma run so: o jogo com o patch roda mais 2 vezes. 2 de 3 runs tem de concordar."
        if [ "$TARGET" = ios ]; then
            repete_tarde 2 "$RUN/jogo-com-patch" "$gid" 'jogar_com_toques "$gid" "$secs_t"'
        else
            repete_tarde 2 "$RUN/jogo-com-patch" "$gid" 'jogar_local "$gid" 60 "$TESTE" --fps_limit=15'
        fi
        SNX_TEMPOS_EXTRA=$REPETE_TEMPOS SNX_LOGS_EXTRA=$REPETE_LOGS SNX_RESOLUCAO=$([ "$obj" = fps ] && echo 1) HERE="$HERE" TARGET="$TARGET" python3 -I "$HERE/veredito.py" "$RUN" "$obj" "$(cat "$RUN/alvo.txt" 2>/dev/null)" \
            "$(cat "$RUN/fps-antes.txt" 2>/dev/null)" "$(fps_do "$RUN/jogo-com-patch.log")" "${d%/}" > "$RUN/jogo.txt"
        T9_REPETE=$(( $(date +%s) - T9_REPETE ))
    fi
    [ -s "$RUN/tela.txt" ] && info "$(cat "$RUN/tela.txt")"
    cat "$RUN/jogo.txt"
    if [ -z "$AUTO" ] && [ -s "$RUN/jogo.txt" ]; then
        candidato_tira "$(cat "$RUN/.candidato" 2>/dev/null)"; rm -f "$RUN/.candidato"
        { printf '## %s, semi-automatico: %s\n' "$(date '+%H:%M')" "$(head -1 "$RUN/jogo.txt")"
          python3 -I "$HERE/onde_patch.py" "$RUN/patch.diff" "$SRC" 2>/dev/null; grep -E '^[-+][^-+]' "$RUN/patch.diff" | head -20; printf '\n'; } >> "$RUN/tentativas.txt"
        diario_junta
        stat -f %z "$RUN/tentativas.txt" > "$RUN/.herdado"   # a proxima junta so o que vier depois
        info "O veredito entrou no diario da falha ($(cat "$RUN/.diario" 2>/dev/null))."
    fi
    pausa
}

# ---- etapa 11: comparar os modelos pequenos no conjunto rotulado
etapa_avaliar() {
    titulo "Etapa 11: avaliar os modelos do analista (24 logs rotulados)"
    precisa_ollama || { pausa; return; }
    local m
    for m in hermes3:8b huihui_ai/qwen3.5-abliterated:9b granite4:1b; do
        (cd "$HERE" && python3 -I eval.py "$m")
    done
    pausa
}

trocar_rodada() {
    titulo "Rodadas"
    local lista=() d
    while IFS= read -r d; do [ -n "$d" ] && lista+=("$(basename "$d")"); done <<< "$(ls -1d "$RODADAS"/*/ 2>/dev/null | tail -8)"
    [ ${#lista[@]} -eq 0 ] && { info "Nenhuma rodada."; pausa; return; }
    menu "Qual rodada?" "${lista[@]}" "Voltar"
    [ "$ESCOLHA" -le ${#lista[@]} ] && RUN=$RODADAS/${lista[$((ESCOLHA - 1))]}
}


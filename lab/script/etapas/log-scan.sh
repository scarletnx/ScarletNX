# etapas/log-scan.sh: steps 1 and 2: the log of the game and its summary. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# ---- etapa 1: pegar o log
etapa_log() {
    titulo "Etapa 1: pegar o log"
    menu "De onde vem o log?" \
        "Do iPhone agora (logs-ios.sh: copia pro Mac e APAGA no iPhone)" \
        "Da ultima execucao no $(alvo_nome) (~/Documents/ScarletNX/lab/iphone/runs)" \
        "De um arquivo (arraste pro Terminal)" \
        "Voltar"
    local f=
    case $ESCOLHA in
    1)
        # 99 = voltar (2026-11-13): de novo "De onde vem o log?"
        pergunta_jogo || { [ -z "$AUTO" ] && etapa_log; return; }
        local g=$JOGO id
        id=$(game_id "$g") || return
        sim "O logs-ios.sh apaga os logs no iPhone depois de copiar. Continuar?" || return
        "$HOME/Documents/ScarletNX/lab/iphone/logs-ios.sh" "$g" ||
            { erro "logs-ios.sh falhou (veja a mensagem acima). Nenhuma rodada nova: o menu continua na anterior."; pausa; return; }
        local d
        d=$(ls -1dt "$HOME/Documents/ScarletNX/lab/iphone/logs"/*/ 2>/dev/null | head -1)
        f=$(find "${d%/}" -name "$id.log" 2>/dev/null | head -1)
        ;;
    2)
        local d
        # a ultima execucao desta plataforma: runs/ e de todas as passadas. Em 2026-10-30 a passada do iPhone pegou o log
        # de uma execucao no Mac da outra passada (-mac), e a rodada viu "sem falha"
        if [ "$TARGET" = ios ]; then
            d=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*/ 2>/dev/null | grep -vE -- '-(mac|sim)/$' | head -1)
        else
            d=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*-$RUNSUF/ 2>/dev/null | head -1)
        fi
        f=${d%/}/game.log
        ;;
    3)
        pergunta "Caminho do log" || { etapa_log; return; }
        f=$(limpa_caminho "$REPLY")
        ;;
    *) return ;;
    esac
    if [ -z "$f" ] || [ ! -s "$f" ]; then erro "Nao achei o log (${f:-nenhum})."; pausa; return; fi
    nova_rodada
    cp "$f" "$RUN/jogo.log"
    printf '%s\n' "$f" > "$RUN/fonte.txt"
    ok "Log copiado pra rodada: $(wc -c < "$RUN/jogo.log" | tr -d ' ') bytes."
    sim "Seguir pra etapa 2 (resumo)?" && etapa_scan
}

# ---- etapa 2: resumo deterministico (scarletnx --scan-log)
etapa_scan() {
    titulo "Etapa 2: resumo do log (--scan-log)"
    tem jogo.log || { aviso "Faca a etapa 1 antes."; pausa; return; }
    [ -x "$SCAN_BIN" ] || { erro "Sem $SCAN_BIN. Rode ~/Documents/ScarletNX/lab/iphone/install-scarletnx.sh antes."; pausa; return; }
    "$SCAN_BIN" --scan-log "$RUN/jogo.log" > "$RUN/scan.json" 2>/dev/null
    # o modo "Ate o erro" (plano modos-de-teste): o vigia parou o jogo no primeiro problema (vigia.txt na pasta da
    # execucao). O log cortado nao e um travamento nem uma morte: as 3 checagens disso nao rodam
    local vg=""
    if [ -s "$(dirname "$(cat "$RUN/fonte.txt" 2>/dev/null)")/vigia.txt" ]; then
        cp "$(dirname "$(cat "$RUN/fonte.txt")")/vigia.txt" "$RUN/vigia.txt"; vg=1
        info "O vigia parou o jogo: $(cat "$RUN/vigia.txt")"
    fi
    # um travamento (sem frame ate o fim, threads esperando) e falha: o resumo so conhece crash e fatal (2026-11-02)
    local trav
    [ -z "$vg" ] && trav=$(python3 -I "$HERE/travamento.py" "$RUN/scan.json" "$RUN/jogo.log" "$(dirname "$(cat "$RUN/fonte.txt" 2>/dev/null)")" 2>/dev/null)
    [ -n "$trav" ] && aviso "Travamento: $trav (o scan.json o tem como a falha)"
    # o relatorio das threads do guest ("No new frame for 15 seconds", 2026-10-30): o travamento com as esperas, a
    # assinatura estavel, os frames de uma thread que espera e os fatos (hang_scan.py)
    trav=""; [ -z "$vg" ] && trav=$(python3 -I "$HERE/hang_scan.py" "$RUN/scan.json" "$RUN/jogo.log" "$RUN/fatos.txt" 2>/dev/null)
    [ -n "$trav" ] && aviso "Travamento do guest: $trav (o scan.json o tem como a falha, e os fatos em fatos.txt)"
    # a imagem quase toda branca ou preta por muitas capturas e falha (M697, 2026-11-10): as capturas da execucao ficam na
    # pasta do log de fonte.txt (--shot_every)
    local img
    img=$(python3 -I "$HERE/imagem.py" "$RUN/scan.json" "$(dirname "$(cat "$RUN/fonte.txt" 2>/dev/null)")" 2>/dev/null)
    [ -n "$img" ] && aviso "Imagem errada: $img (o scan.json o tem como a falha)"
    # o exploratorio compara as capturas com um video de gameplay (Fernando, 2026-11-10): referencias/<title ID>/ tem os
    # frames do video (referencia.py prepara). Os fatos vao para o scan.json, e uma diferenca longa e a falha
    local tid
    tid=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("title_id", ""))' "$RUN/scan.json" 2>/dev/null)
    if [ -n "${SNX_EXPLORA:-}" ] && [ -n "$tid" ] && [ -s "$HERE/referencias/$tid/index.json" ]; then
        # o juiz de imagem (referencia.py --juiz, plano juiz-imagem v2): so no objetivo imagem (SNX_JUIZ=1 em auto.sh).
        # Fora dele, objetivo() adia cada "image differs", e o juiz gastaria ate 13 min por nada
        [ -n "${SNX_JUIZ:-}" ] && { precisa_ollama || :; }
        img=$(python3 -I "$HERE/referencia.py" compara "$RUN/scan.json" "$(dirname "$(cat "$RUN/fonte.txt" 2>/dev/null)")" \
            "$HERE/referencias/$tid" "$RUN/referencia.png" ${SNX_JUIZ:+--juiz} 2>/dev/null)
        [ -n "$img" ] && aviso "Diferente do video de referencia: $img (lado a lado em $RUN/referencia.png)"
    fi
    # um log que para antes do fim da execucao, sem FATAL, crash nem shutdown: o iOS fechou o app (jetsam, 2026-11-02)
    local morte
    [ -z "$vg" ] && morte=$(python3 -I "$HERE/classify.py" --morte "$RUN/scan.json" "$RUN/jogo.log" "$(dirname "$(cat "$RUN/fonte.txt" 2>/dev/null)")" 2>/dev/null)
    [ -n "$morte" ] && aviso "Morto pelo sistema: $morte (o scan.json o tem como a falha)"
    # o log do jogo com o patch da rodada de antes (PROX_LOG): a morte silenciosa vem da duracao da run no iPhone, e a
    # pasta de fonte.txt e a da rodada, sem o duracao.txt. O scan dessa run ja tem a marca (etapas/jogo.sh): sem ele, a
    # rodada 10 de 2026-11-05 viu "no failure logged" num jogo morto aos 119 s, e a passada acabou num aviso vazio
    local fonte; fonte=$(cat "$RUN/fonte.txt" 2>/dev/null)
    if [ -z "$morte" ] && [ "${fonte##*/}" = jogo-com-patch.log ] && [ -s "${fonte%/*}/jogo-com-patch.scan.json" ] &&
        python3 -I -c 'import json,sys; sys.exit(0 if json.load(open(sys.argv[1])).get("outcome") == "killed by system" else 1)' \
            "${fonte%/*}/jogo-com-patch.scan.json" 2>/dev/null; then
        cp "${fonte%/*}/jogo-com-patch.scan.json" "$RUN/scan.json"
        aviso "Morto pelo sistema: o scan da run com o patch da rodada de antes ($(python3 -I -c 'import json,sys;print(json.load(open(sys.argv[1]))["signature"])' "$RUN/scan.json"))"
    fi
    "$SCAN_BIN" --scan-log "$RUN/jogo.log" --format markdown > "$RUN/scan.md" 2>/dev/null
    tem scan.json || { erro "O --scan-log nao gerou nada."; pausa; return; }
    head -40 "$RUN/scan.md"
    info "(resumo inteiro em $RUN/scan.md)"
    sim "Seguir pra etapa 3 (analista)?" && etapa_analista
}

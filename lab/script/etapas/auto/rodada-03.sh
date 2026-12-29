# etapas/auto/rodada-03.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        # um log de outra rodada ou com nome de patch nao vale como base desta (2026-11-05): a etapa 1 roda o jogo
        if [ -n "${PROX_LOG:-}" ]; then
            case $PROX_LOG in "$RUN"/*) ;; *) PROX_LOG="" ;; esac
            [ "${PROX_LOG##*/}" = jogo-com-patch.log ] && PROX_LOG=""
        fi
        local trun=""
        if [ -n "${PROX_LOG:-}" ]; then
            AUTO_PICK="De um arquivo" AUTO_REPLY=$PROX_LOG etapa_log   # o log do jogo com o patch da rodada anterior
        elif [ "$TARGET" != ios ]; then
            # duas vezes: no Mac o crash do Z-A mudou de lugar entre duas execucoes sem patch (2026-10-29). Com a
            # assinatura instavel, a comparacao da etapa 9 usa so o tipo e o modulo (estavel.txt)
            # a estabilidade da base uma vez por passada (Fernando, 2026-11-07): as rodadas seguintes rodam uma vez, com
            # o resultado das 2 execucoes da primeira (<acumulado>.estavel)
            local est=${BASE_DIFF%.diff}.estavel
            # the base with the accepted patches (base_rt): the wt-main or the wt-macos, or the wt-test with the patches
            base_rt || { erro "auto: a base com os patches aceitos nao montou ou nao compilou ($RODADAS/build-base.txt)."; limpa_teste; exit 1; }
            local _ef=() _bm; _bm=$(base_modo "$volta")
            [ "$_bm" = erro ] && [ "$TARGET" = macos ] && _ef=(--fps_limit=0 --resolution=1) || _ef=(--fps_limit=15)
            if [ -s "$est" ]; then
            trun=$(date +%s)
            SNX_BASE_MODO=$_bm jogar_local "$gid" "$(secs_base 60)" "$BASE_RT" "${_ef[@]}" || { erro "auto: o jogo nao rodou no Mac."; exit 1; }
            trun=$(( $(date +%s) - trun ))
            AUTO_PICK="Da ultima execucao" etapa_log
            if [ "$(cat "$est")" = 1 ]; then
                printf '1\n' > "$RUN/instavel.txt"
                rel "a falha muda de lugar sem patch (as 2 execucoes da 1a rodada desta passada, $est): a etapa 9 compara so o tipo e o modulo"
            fi
            else
            trun=$(date +%s)
            SNX_BASE_MODO=$_bm jogar_local "$gid" "$(secs_base 60)" "$BASE_RT" "${_ef[@]}" || { erro "auto: o jogo nao rodou no Mac."; exit 1; }
            local primeiro
            primeiro=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*-$RUNSUF/ | head -1)
            # o modo "Eu jogo": a pessoa joga uma vez so, e a 2a execucao seria outra partida
            [ "$_bm" = manual ] ||
            SNX_BASE_MODO=$_bm jogar_local "$gid" "$(secs_base 60)" "$BASE_RT" "${_ef[@]}" || { erro "auto: o jogo nao rodou no Mac."; exit 1; }
            trun=$(( $(date +%s) - trun ))
            # a 2a execucao sem log (o jogo morto antes de escrever, "Killed: 9"): a etapa 1 usa a 1a, e nao para
            local segundo unico=""
            segundo=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*-$RUNSUF/ | head -1)
            if [ "$segundo" != "$primeiro" ] && [ ! -s "${segundo}game.log" ] && [ -s "${primeiro}game.log" ]; then
                aviso "A 2a execucao nao deu log ($segundo): a rodada usa a 1a."
                rm -rf "$segundo"; unico=1
            fi
            AUTO_PICK="Da ultima execucao" etapa_log
            local s1 s2
            s1=$("$SCAN_BIN" --scan-log "${primeiro}game.log" 2>/dev/null | python3 -I -c "import json,sys;print(json.load(sys.stdin).get('signature') or '')")
            s2=$("$SCAN_BIN" --scan-log "$RUN/jogo.log" 2>/dev/null | python3 -I -c "import json,sys;print(json.load(sys.stdin).get('signature') or '')")
            if [ "$s1" != "$s2" ]; then
                printf '1\n' > "$RUN/instavel.txt"
                rel "a falha muda de lugar sem patch ($s1 / $s2): a etapa 9 compara so o tipo e o modulo"
            fi
            # so com as 2 execucoes com log: sem a 2a, a rodada seguinte mede de novo
            [ -z "$unico" ] && { [ -s "$RUN/instavel.txt" ] && echo 1 || echo 0; } > "$est"
            fi
            [ "$BASE_RT" = "$TESTE" ] && limpa_teste
        else
            # o jogo nao rodou no iPhone (a VPN, o JIT, o aparelho): a rodada para, e nao le um log velho
            trun=$(date +%s)
            local _ibm _ifps="" _ires=""
            _ibm=$(base_modo "$volta")
            [ "$_ibm" = erro ] && [ "$TARGET" = ios ] && _ifps=0 _ires=1
            SNX_IOS_FPS=${_ifps:-${SNX_IOS_FPS:-}} SNX_IOS_RES=${_ires:-${SNX_IOS_RES:-}} SNX_BASE_MODO=$_ibm jogar_com_toques "$gid" "$(secs_base "${SNX_IOS_SECS:-60}")" ||
                { rodada_nova_sem_log "$g"; rel "PAROU: o jogo nao rodou no iPhone: $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null)${conf:+ Conferencia do iPhone antes da rodada: $conf.}"; exit 1; }
            trun=$(( $(date +%s) - trun ))
            AUTO_PICK="Da ultima execucao" etapa_log
        fi
        novo jogo.log || { lnd=$(log_novo_diz jogo.log); rodada_nova_sem_log "$g"; rel "PAROU: a etapa 1 nao pegou um log novo. $lnd $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null)${conf:+ Conferencia do iPhone antes da rodada: $conf.}"; exit 1; }
        # o nome do jogo ao lado do id, como nos menus: o Switch 2 por sw2_nome, o resto pelo nome do NSP em $GAMES
        local gnome=""
        if is_sw2 "$gid" 2>/dev/null; then gnome=$(sw2_nome "$gid" 2>/dev/null)
        else gnome=$(ls "$GAMES" 2>/dev/null | grep -i -m1 "\[$gid\]" | sed -E 's/ *\[.*//'); fi
        [ "$gnome" = "$gid" ] && gnome=""
        printf '# Rodada automatica %s, %s (%s), %s, base %s, nivel %s\n\n' "$(date '+%Y-%m-%d %H:%M')" "$g" "${gnome:-sem nome}" "$TARGET" "$(git -C "$SRC" rev-parse --short HEAD)" "$((falhas % 3 + 1))" > "$RUN/relatorio.md"
        rel "1. log da execucao de agora: $(cat "$RUN/fonte.txt")"
        [ -n "$trun" ] && rel "1. o jogo rodou ${trun}s nesta rodada (o app da base)"
        # a espera da etapa 1 (tempos.tsv:762): o iPhone antes do jogo (espera.txt), e o lock e a memoria livre
        local esp1
        esp1=$(cat "$(dirname "$(cat "$RUN/fonte.txt")")/espera.txt" 2>/dev/null)
        [ "${esp1:-0}" -gt 60 ] && rel "1. espera de $esp1 s antes do jogo no iPhone (os inis, a VPN, o JIT e o menu: espera.txt da execucao)"
        [ "${ESPERA_PESADO:-0}" -gt 60 ] && rel "1. espera de $ESPERA_PESADO s pela memoria livre (antes_de_pesar)"
        [ -n "${BASE_NOVA:-}" ] && rel "base: $BASE_NOVA"
        painel 2 "o resumo do log (--scan-log): se o jogo falhou, os avisos e o fps"
        etapa_scan
        novo scan.json || { rel "PAROU: a etapa 2 nao fez o resumo"; exit 1; }
        rel "2. resumo: $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));o=d.get('outcome') or '';s=d.get('signature') or '';print(o + (' | ' + s if s else ''))" "$RUN/scan.json")"
        # M1302: a base run of each cell (alvo e Switch 1 ou 2) goes to problemas.tsv, the one record of the problems
        python3 -I "$HERE/problemas.py" registra "$RUN" "$TARGET" "${SNX_SW2:-0}" "$gid" "$SRC" 2>> "$RUN/problemas.err" || :
        local obj=falha
        # no iPhone o objetivo e so a falha, menos no teste exploratorio: depois dela vem os avisos
        { [ "$TARGET" != ios ] || [ -n "${SNX_EXPLORA:-}" ]; } && obj=$(objetivo)
        [ "$obj" = fim ] && { rel "FIM: sem falha e sem aviso, e os objetivos imagem, fps e estabilidade estao feitos ($(cat "$(imagem_feito_arq "$gid")" 2>/dev/null); $(cat "$(fps_feito_arq "$gid")" 2>/dev/null); $(cat "$(estavel_feito_arq "$gid")" 2>/dev/null)). Nada mais a corrigir neste jogo."; exit 0; }
        # M1239: objetivo estabilidade depois do fps: N runs seguidas (padrao 8) sem falha, aviso novo ou imagem errada
        if [ "$obj" = estavel ]; then
            local _n=${SNX_ESTAVEL_RUNS:-8} _i _o2
            rel "1d. estabilidade: $_n runs seguidas com a base para provar que nao ha crash intermitente"
            for ((_i = 1; _i <= _n; _i++)); do
                if [ "$TARGET" = ios ]; then
                    SNX_BASE_MODO=$(base_modo "$volta") jogar_com_toques "$gid" "$(secs_base "${SNX_IOS_SECS:-60}")" || { rel "FIM adiado: estabilidade $_i/$_n falhou ao abrir"; exit 1; }
                else
                    { base_rt && SNX_BASE_MODO=$(base_modo "$volta") jogar_local "$gid" "$(secs_base 60)" "$BASE_RT" --fps_limit=15; } || { rel "FIM adiado: estabilidade $_i/$_n falhou ao abrir"; exit 1; }
                    [ "$BASE_RT" = "$TESTE" ] && limpa_teste
                fi
                AUTO_PICK="Da ultima execucao" etapa_log
                etapa_scan
                _o2=$(objetivo)
                if [ "$_o2" = falha ] || [ "$_o2" = aviso ] || [ "$_o2" = imagem ]; then
                    rel "estabilidade $_i/$_n pegou $_o2: volta para corrigir"
                    obj=$_o2; break
                fi
            done
            if [ "$obj" = estavel ]; then
                estavel_feito "$gid" "$_n runs seguidas sem falha, sem aviso novo e com a imagem certa"; exit 3
            fi
        fi
        # o fps do simulador nao e o de um aparelho: sem falha nem aviso, a rodada acaba. No iPhone o fps e objetivo desde
        # 2026-11-13 (plano explora-60fps 1.2, as runs por jogar_com_toques), mas a decisao tambem vem da base desta rodada
        if { [ "$TARGET" = sim ] || [ "$TARGET" = ios ]; } && [ "$obj" = fps ]; then
            # a decisao tem de vir de uma run do app da base desta rodada, nao de um log de outra rodada (2026-11-05: 070708)
            local _fonte
            _fonte=$(cat "$RUN/fonte.txt" 2>/dev/null)
            if [ "${_fonte##*/}" = jogo-com-patch.log ] || { [ -n "$_fonte" ] && case $_fonte in "$RODADAS"/*) [ "$(printf '%s' "$_fonte" | sed "s|$RODADAS/||; s|/.*||")" != "$(basename "$RUN")" ] ;; *) false ;; esac; }; then
                rel "1b. o log da etapa 1 ($_fonte) nao e de uma run do app da base desta rodada: o jogo roda com a base e o resumo e refeita"
                if [ "$TARGET" = ios ]; then
                    local _ibm2 _if2="" _ir2=""
                    _ibm2=$(base_modo "$volta")
                    [ "$_ibm2" = erro ] && [ "$TARGET" = ios ] && _if2=0 _ir2=1
                    SNX_IOS_FPS=${_if2:-${SNX_IOS_FPS:-}} SNX_IOS_RES=${_ir2:-${SNX_IOS_RES:-}} SNX_BASE_MODO=$_ibm2 jogar_com_toques "$gid" "$(secs_base "${SNX_IOS_SECS:-60}")" || { rel "FIM adiado: o jogo nao rodou com a base ($(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null))"; exit 1; }
                else
                    local _ef2=() _bm2; _bm2=$(base_modo "$volta")
                    [ "$_bm2" = erro ] && [ "$TARGET" = macos ] && _ef2=(--fps_limit=0 --resolution=1) || _ef2=(--fps_limit=15)
                    { base_rt && SNX_BASE_MODO=$_bm2 jogar_local "$gid" "$(secs_base 60)" "$BASE_RT" "${_ef2[@]}"; } || { rel "FIM adiado: o jogo nao rodou com a base"; exit 1; }
                    [ "$BASE_RT" = "$TESTE" ] && limpa_teste
                fi
                AUTO_PICK="Da ultima execucao" etapa_log
                etapa_scan
                obj=$(objetivo)
                printf '%s\n' "$obj" > "$RUN/objetivo.txt"
                [ "$obj" = fim ] && { rel "FIM: sem falha e sem aviso, e os objetivos imagem e fps estao feitos. Nada mais a corrigir neste jogo."; exit 0; }
            fi
            if [ "$obj" = fps ] && [ "$TARGET" = sim ]; then
                # o FIM diz o que ficou de fora (2026-10-31: "sem falha nem aviso" com 3 avisos desistidos e um patch na base)
                local nd=0 nb=0 dav=""
                [ -s "$DESISTIDOS" ] && nd=$(grep -v '^#' "$DESISTIDOS" | grep -c .)
                [ -s "${BASE_DIFF:-}" ] && nb=$(grep -c '^diff --git' "$BASE_DIFF")
                if [ -s "$DESISTIDOS" ]; then
                    while IFS= read -r l || [ -n "$l" ]; do
                        case "$l" in \#*) continue ;; esac
                        if [ -z "$(printf '%s' "$l" | tr -d '[:space:]')" ]; then dav="${dav:+$dav, }\"(aviso vazio)\""
                        else dav="${dav:+$dav, }\"$l\""; fi
                    done < "$DESISTIDOS"
                fi
                rel "FIM: nenhum aviso para tentar ($TARGET). $nd aviso(s) em desistidos/$idnow-$TARGET.txt${dav:+: $dav}, $nb patch(es) aceito(s) na base desta passada. O fps de $TARGET ainda nao e objetivo. Decisao com o log $(cat "$RUN/fonte.txt" 2>/dev/null) ($(date -r "$(stat -f %m "$(cat "$RUN/fonte.txt" 2>/dev/null)" 2>/dev/null || echo 0)" '+%Y-%m-%d %H:%M' 2>/dev/null || echo '?'))."; exit 0
            fi
        fi
        # o objetivo imagem (plano explora-60fps 1.1): antes do fps desde 2026-11-18. A rodada corre como a de uma falha, com o
        # veredito da imagem de veredito.py, e objetivo-imagem.txt diz que a falha e a da imagem (o fim da rodada a conta)
        if [ "$obj" = imagem ]; then
            # a base da imagem: 600 s com o roteiro, a resolution 1, o teto do alvo e uma captura por segundo. A run da
            # etapa 1 (60 s, sem roteiro) nao tem capturas bastantes para alinhar as cenas com o video
            rel "1c. a imagem: a base roda 600 s com o roteiro e uma captura por segundo (fps_jogo imagem)"
            { base_rt && fps_jogo "$gid" "$BASE_RT" imagem; } || { rel "FIM adiado: o jogo nao rodou com a base para a imagem"; exit 1; }
            [ "$BASE_RT" = "$TESTE" ] && limpa_teste
            AUTO_PICK="Da ultima execucao" etapa_log
            SNX_JUIZ=1 etapa_scan
            # o juiz de imagem nao rodou (sem memoria, sem o Ollama, sem o modelo, sem ancoras de texto): a imagem nao foi
            # julgada, e nao esta feita (Fernando, 2026-11-18). A proxima passada tenta de novo
            local semjuiz
            semjuiz=$(imagem_sem_juiz "$RUN/scan.json")
            [ -n "$semjuiz" ] && { rel "FIM adiado: a imagem nao foi julgada ($semjuiz)"; exit 1; }
            # "image differs" (referencia.py) e "image wrong" (imagem.py, a tela branca ou preta) sao os dois a imagem
            if ! python3 -I -c "import json,sys;sys.exit(json.load(open(sys.argv[1])).get('outcome') not in ('image differs', 'image wrong', 'indeterminado'))" "$RUN/scan.json"; then
                imagem_feito "$gid" "a imagem de 600 s nao difere do video de referencia e nao fica branca nem preta (ou o jogo nao tem referencias/<id>/)" "$(imagem_numeros "$RUN/scan.json")"; exit 3
            fi
            printf 'imagem\n' > "$RUN/objetivo-imagem.txt"
            rel "objetivo ($TARGET): a imagem, $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print((d.get('failure') or {}).get('fatal') or d.get('signature') or '')" "$RUN/scan.json" 2>/dev/null)"
            obj=falha
        fi
        # o historico de tentativas da ultima rodada com a mesma falha: o que o jogo ja refutou nao se tenta de novo
        historico
        diario_herda
        printf '%s\n' "$obj" > "$RUN/objetivo.txt"
        # as capacidades do device (probe _vkcaps) vao para os fatos: em 2026-10-31 o Opus disse que o fix do
        # "derivative convergence" dependia de supportedStages, que ninguem tinha medido. O log de agora, ou o mais novo
        # da mesma plataforma (o Mac roda sem as probes de lab, e so o build de teste as tem)
        local caps="" lv
        caps=$(grep -a -m1 -oE 'probe: vkcaps .*' "$RUN/jogo.log" 2>/dev/null)
        if [ -z "$caps" ]; then
            for lv in $(ls -1dt "$RODADAS"/*/ 2>/dev/null | sed 1d | head -20); do
                [ "$(cat "${lv}plataforma.txt" 2>/dev/null)" = "$TARGET" ] || continue
                caps=$(grep -a -h -m1 -oE 'probe: vkcaps .*' "${lv}jogo.log" "${lv}jogo-com-patch.log" 2>/dev/null | head -1)
                [ -n "$caps" ] && break
            done
        fi
        if [ -n "$caps" ] && ! grep -qF "probe: vkcaps" "$RUN/fatos.txt" 2>/dev/null; then
            printf '%s (the Vulkan device of this platform)\n' "$caps" >> "$RUN/fatos.txt"
            rel "historico: as capacidades do Vulkan entram nos fatos (probe _vkcaps): ${caps:0:300}"
        fi

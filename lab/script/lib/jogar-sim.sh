# jogar-sim.sh (parte 2)
# ini_chaves INI SECAO.CHAVE=VALOR...: troca a linha de cada chave no INI, ou poe a secao e a chave no fim
ini_chaves() {
    local f=$1 kv s k v
    shift
    for kv; do
        s=${kv%%.*} kv=${kv#*.} k=${kv%%=*} v=${kv#*=}
        if grep -q "^$k=" "$f" 2>/dev/null; then sed -i '' "s/^$k=.*/$k=$v/" "$f"; else printf '\n[%s]\n%s=%s\n' "$s" "$k" "$v" >> "$f"; fi
    done
}
jogar_sim() {
    local gid=$1 secs=$2 raiz=$3 dir app cont head mo d2 lpid tipo=""
    export JOGO_DIR=""
    # com roteiros/<id>.toques, um jogador toca na tela (XCUITest) no simulador do conjunto padrao, sem script= e sem a
    # probe do nome (Fernando, 2026-11-01: "clicar na tela e fazer tudo como se tivesse jogando")
    local toques=$HERE/roteiros/$gid.toques upid="" SIMSET=$SIMSET SIMDEV=$SIMDEV
    [ "${SNX_JOGA:-}" = 0 ] && toques=/nenhum   # o exploratorio sem jogar sozinho: sem os toques do roteiro
    [ "${SNX_BASE_MODO:-}" = manual ] && toques=/nenhum   # o modo "Eu jogo": a pessoa joga no simulador
    if [ -s "$toques" ]; then
        SIMSET=""; SIMDEV=$SIMPLAY_DEV
        xcrun simctl --set "$HOME/Documents/ScarletNX/lab/sims" shutdown all >/dev/null 2>&1   # um simulador ligado so: o Mac divide com os modelos
    else toques=""; fi
    head=$(git -C "$raiz" rev-parse HEAD) || { erro "$raiz nao e um checkout."; return 1; }
    # 1. o app: wt-sim no commit da raiz, com o diff dela e o autorun do lab
    if [ ! -e "$WTSIM/.git" ]; then
        git -C "$TOOLS" worktree add --detach "$WTSIM" "$head" > "$RODADAS/wt-sim.txt" 2>&1 ||
            { erro "Nao consegui criar a $WTSIM ($RODADAS/wt-sim.txt)."; return 1; }
    fi
    git -C "$WTSIM" checkout -q -- . && git -C "$WTSIM" checkout -q --detach "$head" ||
        { erro "Nao consegui por a $WTSIM no commit $head."; return 1; }
    git -C "$raiz" diff HEAD > "$RODADAS/.sim.diff"
    # o build do simulador so com uma chave nova (Fernando, 2026-11-07): o commit, o diff da raiz e o probes_hash. Com a
    # mesma chave, o app do build de antes serve
    local chave
    chave="$head $(shasum -a 256 < "$RODADAS/.sim.diff" | cut -c1-16) $(probes_hash)"
    if [ -d "$WTSIM/build/stage-sim/scarletnx.app" ] && [ "$(cat "$WTSIM/build/.sim-chave" 2>/dev/null)" = "$chave" ]; then
        info "O app do simulador ja e do commit ${head:0:8}, do mesmo diff e das mesmas probes: sem build."
    else
    rm -f "$WTSIM/build/.sim-chave"
    if [ -s "$RODADAS/.sim.diff" ] && ! git -C "$WTSIM" apply --recount "$RODADAS/.sim.diff"; then
        erro "O diff de $raiz nao aplica na $WTSIM."; return 1
    fi
    # aplica_lab (etapas/medir.sh) tenta de novo com -C1: numa base nova, 8 probes so aplicam assim (singapore, 2026-11-06)
    aplica_lab "$WTSIM" "$HERE/probes/_autorun-ios.patch" || { erro "O _autorun-ios.patch nao aplica na $WTSIM."; return 1; }
    # as outras probes de lab com "_" (o _vkcaps, 2026-10-31): sem uma delas, a rodada segue
    local pl postas=""   # as probes aplicadas, menos o _autorun-ios: as que podem sair se nao compilam
    for pl in "$HERE"/probes/_*.patch; do
        case $(basename "$pl") in _autorun-ios.patch) continue ;; esac
        if aplica_lab "$WTSIM" "$pl"; then postas="$postas $pl"
        else aviso "$(basename "$pl") nao aplica na $WTSIM: ficou de fora"; fi
    done
    # as probes sempre ligadas tambem no simulador (Fernando, 2026-11-01): o log da etapa 1 ja traz os valores. Nenhuma
    # mensagem delas tem as palavras que o resumo conta como aviso (warning_word do logscan.c), conferido no mesmo dia
    for pl in $(probes_sempre); do
        if aplica_lab "$WTSIM" "$(probe_patch "$pl")"; then postas="$postas $(probe_patch "$pl")"
        else aviso "$pl (sempre ligada) nao aplica na $WTSIM: ficou de fora"; fi
    done
    # uma probe que aplica mas nao compila nesta base sai sozinha, como no instala_base_ios (M967, 2026-11-13: as probes
    # de memoria usavam VmaBudget e vmaGetHeapBudgets, que a main trocou pelo devmem, e o build quebrava)
    local cc f p ruins=""
    if ! cc=$(python3 -I "$HERE/check_compile.py" "$WTSIM" 2>&1); then
        printf '%s\n' "$cc" > "$RODADAS/sim-compila.txt"
        for f in $(printf '%s\n' "$cc" | sed -n 's/^\(src\/[^ ]*\) .*does not compile.*/\1/p' | sort -u); do
            for p in $postas; do
                grep -q "^+++ b/$f\$" "$p" 2>/dev/null && case " $ruins " in *" $p "*) ;; *) ruins="$ruins $p" ;; esac
            done
        done
        for p in $ruins; do tira_lab "$WTSIM" "$p"; done
        [ -n "$ruins" ] && aviso "Nao compilam na $WTSIM, ficaram de fora:$(for p in $ruins; do printf ' %s' "$(basename "$p")"; done) ($RODADAS/sim-compila.txt)"
    fi
    info "Compilando o app do simulador (a primeira vez demora mais)..."
    if ! (cd "$WTSIM" && antes_de_pesar "o build" && stale_sdk_fix "$WTSIM/build/ios-simulator" &&
          cmake --preset ios-simulator -DLLVM_DIR="$L/apple-llvm/iossim/lib/cmake/llvm" >/dev/null &&
          log_cmd build_sim_ios nice -n 10 cmake --build --preset ios-simulator --parallel "$JOBS" &&
          rm -rf build/stage-sim && cmake --install build/ios-simulator --prefix build/stage-sim >/dev/null) \
          > "$RODADAS/build-sim.txt" 2>&1 < /dev/null; then
        git -C "$WTSIM" checkout -q -- .
        erro "O build do simulador falhou ($RODADAS/build-sim.txt)."; return 1
    fi
    git -C "$WTSIM" checkout -q -- .
    printf '%s\n' "$chave" > "$WTSIM/build/.sim-chave"
    fi
    app=$WTSIM/build/stage-sim/scarletnx.app
    # o MoltenVK do simulador (lab/mvk-sim-framework, do build-mvk-sim.sh): o do pacote e o do aparelho
    mkdir -p "$app/Frameworks" && rm -rf "$app/Frameworks/MoltenVK.framework" &&
        cp -R "$L/lab/mvk-sim-framework/MoltenVK.framework" "$app/Frameworks/" &&
        codesign -f -s - "$app/Frameworks/MoltenVK.framework" >/dev/null 2>&1 &&
        codesign -f -s - "$app" >/dev/null 2>&1 || { erro "Nao consegui por o MoltenVK do simulador no app."; return 1; }
    # 2. o jogo: o pack de iOS do mesmo commit (o app recusa um pack de outra versao)
    if [ ! -f "$PACKS/$gid/${gid}_code.snxobj" ] || [ "$(cat "$PACKS/$gid/built-from.txt" 2>/dev/null)" != "$head" ]; then
        info "Sem o pack de iOS de $gid do commit ${head:0:8}: recompilando do NSP (de 4 a 60 minutos)..."
        SRC=$TOOLS nice -n 10 "$HOME/Documents/ScarletNX/lab/iphone/recompile-ios.sh" "$gid" > "$RODADAS/recompile-ios-$gid.txt" 2>&1 ||
            { erro "A recompilacao de iOS falhou ($RODADAS/recompile-ios-$gid.txt)."; return 1; }
    fi
    # 3. o simulador: ligado, com o app novo e o jogo
    simlab boot "$SIMDEV" >/dev/null 2>&1 || :
    limite 180 simlab bootstatus "$SIMDEV" -b >/dev/null 2>&1 || { erro "O simulador $SIMDEV nao ligou."; printf '%s\n' "o simulador $SIMDEV nao ligou em 180 s" > "$RUNS_DIR/.parou"; return 1; }
    simlab terminate "$SIMDEV" "$SIMAPP_ID" >/dev/null 2>&1 || :
    simlab install "$SIMDEV" "$app" > "$RODADAS/sim-install.txt" 2>&1 ||
        { erro "Nao consegui instalar o app no simulador ($RODADAS/sim-install.txt)."; return 1; }
    cont=$(simlab get_app_container "$SIMDEV" "$SIMAPP_ID" data) && [ -d "$cont" ] ||
        { erro "O app do simulador nao tem pasta de dados."; return 1; }
    mkdir -p "$cont/Documents/recompiled/$gid" "$cont/Library/scarletnx/state/recompiled/$gid"
    info "Copiando o pack de $gid para o simulador ($(du -sh "$PACKS/$gid" | cut -f1))..."
    rsync -a --delete --exclude built-from.txt "$PACKS/$gid/" "$cont/Documents/recompiled/$gid/" ||
        { erro "Nao consegui copiar o pack para o simulador."; return 1; }
    : > "$cont/Library/scarletnx/state/recompiled/$gid/$gid.log"
    # 15 fps no simulador, como no iPhone e no Mac: o simulador e os modelos locais dividem o Mac (2026-10-30)
    # os dois inis do jogo: o de Documents/recompiled/<id>/ (o do pack) e o de Library/scarletnx/config/recompiled/<id>/
    # (SNX_USER_CONFIG de snx_game_files, o que o runtime le e reescreve 3 s depois de abrir). Em 2026-11-01 o roteiro
    # so no de Documents nao chegou ao jogo: o Z-A ficou na escolha de idioma. Depois do rsync --delete
    local rot=$HERE/roteiros/$gid.ini sini
    [ "${SNX_BASE_MODO:-}" = manual ] && rot=/nenhum
    for sini in "$cont/Documents/recompiled/$gid/$gid.ini" "$cont/Library/scarletnx/config/recompiled/$gid/$gid.ini"; do
        mkdir -p "${sini%/*}"
        ini_chaves "$sini" Performance.fps_limit=15 $(chaves_apple)
        # o roteiro do jogo (roteiros/<id>.ini, Fernando 2026-11-01): script= e press_len= no topo, fora de secao, como
        # o runtime le as chaves da execucao sem pessoa
        if [ -s "$rot" ]; then
            { grep -vE '^[[:space:]]*(#|$)|^tipo=' "$rot"
              grep -vE '^(script|press_len|swkbd_text)=' "$sini"; } > "$sini.tmp" && mv "$sini.tmp" "$sini"
        fi
    done
    info "Simulador: fps_limit=15, volume=${SNX_VOLUME:-0} e metal_renderer=${SNX_METAL:-1} nos dois inis de $gid"
    if [ -n "$toques" ] || [ "${SNX_BASE_MODO:-}" = manual ]; then
        # os toques no lugar do script=, ou o modo "Eu jogo": os inis ficam sem ele
        for sini in "$cont/Documents/recompiled/$gid/$gid.ini" "$cont/Library/scarletnx/config/recompiled/$gid/$gid.ini"; do
            grep -vE '^(script|press_len|swkbd_text)=' "$sini" > "$sini.tmp" && mv "$sini.tmp" "$sini"
        done
        [ -n "$toques" ] && [ "$secs" -lt "${SNX_SIM_TOQUES_SECS:-180}" ] && secs=${SNX_SIM_TOQUES_SECS:-180}
        [ -n "$toques" ] && info "Simulador: os toques de $(basename "$toques") no $SIMDEV, $secs s de jogo"
    elif [ -s "$rot" ]; then
        # o roteiro passa dos 60 s (o za-bench vai a 87 s): a execucao dura SNX_SIM_ROTEIRO_SECS, 130 s por padrao. No modo
        # "Ate o erro", o roteiro todo (secs_roteiro, a 15 fps), e o vigia para o jogo antes
        [ "$secs" -lt "${SNX_SIM_ROTEIRO_SECS:-130}" ] && secs=${SNX_SIM_ROTEIRO_SECS:-130}
        [ "${SNX_BASE_MODO:-}" = erro ] && secs=$(secs_roteiro "$(sed -n 's/^script=//p' "$rot" | head -1)" "$secs" 15)
        # tipo=: o nome que a probe _lab-type digita na caixa de texto do runtime e confirma, como um jogador (2026-11-01)
        tipo=$(sed -n 's/^tipo=//p' "$rot" | head -1)
        info "Simulador: o roteiro $(basename "$rot") nos dois inis de $gid ($(grep -cE '^[a-z_]+=' "$rot") chaves), $secs s de jogo"
    fi
    [ "${SNX_BASE_MODO:-}" = minutos ] && secs=$2   # o modo "Por X minutos": o tempo que a pessoa deu, sem os pisos
    for d2 in Documents Library/scarletnx Library/scarletnx/state; do printf '%s' "$gid" > "$cont/$d2/autorun.txt"; done
    # 4. o jogo roda SEGUNDOS, com um print no fim
    antes_de_pesar "o jogo"
    dir=$RUNS_DIR/$(date +%Y-%m-%d_%H%M%S)-$gid-sim
    mkdir -p "$dir"
    export JOGO_DIR=$dir
    info "Rodando $gid no simulador por $secs s com o app de $raiz..."
    SIMCTL_CHILD_SNX_LAB_TYPE=$tipo simlab launch --console-pty --terminate-running-process "$SIMDEV" "$SIMAPP_ID" --no-setup > "$dir/run.log" 2>&1 &
    lpid=$!
    if [ -n "$toques" ]; then
        # a sessao de toques, junto com o jogo: um passo por linha do arquivo, "s" e o app
        local steps xt
        steps=$(grep -vE '^[[:space:]]*(#|$)' "$toques" | sed "s/|s|/|$SIMAPP_ID|/" | paste -sd ';' -)
        xt=$(ls -t "$UITEST"/build-sim/Build/Products/*.xctestrun 2>/dev/null | head -1)
        if [ -n "$xt" ]; then
            (cd "$UITEST" && TEST_RUNNER_STEPS="$steps" log_cmd ui_sim_xcodebuild xcodebuild test-without-building -xctestrun "$xt" \
                -destination "platform=iOS Simulator,id=$SIMDEV" -only-testing:Driver/Driver/testSession) > "$dir/toques.log" 2>&1 &
            upid=$!
        else
            aviso "Sem o executor de toques ($UITEST/build-sim): o jogo roda sem toques"
        fi
    fi
    # o modo "Eu jogo": ate o Enter, com uma captura a cada 5 s (shots/, como no iPhone). O modo "Ate o erro": o vigia le o
    # log a cada 10 s, e o primeiro problema acaba a execucao. Os outros: SECS
    local glog=$cont/Library/scarletnx/state/recompiled/$gid/$gid.log motivo t0=$SECONDS
    if [ "${SNX_BASE_MODO:-}" = manual ]; then
        espera_enter "Jogue no simulador. Aperte Enter quando terminar." \
            'simlab io "$SIMDEV" screenshot "$dir/shots/$(printf %03d $n)-$((SECONDS - t0))s.png"'
    else
        while [ $((SECONDS - t0)) -lt "$secs" ]; do
            sleep $(( secs - (SECONDS - t0) < 10 ? secs - (SECONDS - t0) : 10 ))
            [ "${SNX_BASE_MODO:-}" = erro ] || continue
            motivo=$(vigia_jogo "$dir" "$glog") && continue
            vigia_para "$motivo" "$dir"
            break
        done
    fi
    simlab io "$SIMDEV" screenshot "$dir/shot.png" >/dev/null 2>&1 || :
    simlab terminate "$SIMDEV" "$SIMAPP_ID" >/dev/null 2>&1 || :
    wait "$lpid" 2>/dev/null || :
    if [ -n "$upid" ]; then
        kill "$upid" 2>/dev/null; wait "$upid" 2>/dev/null
        info "Simulador: $(grep -c '^SESSION' "$dir/toques.log") passos de toque feitos ($dir/toques.log)"
    fi
    cp "$cont/Library/scarletnx/state/recompiled/$gid/$gid.log" "$dir/game.log" 2>/dev/null || :
    [ -s "$dir/game.log" ] || cp "$dir/run.log" "$dir/game.log"
    info "Resultado no simulador: $(grep -c . "$dir/game.log") linhas de log (pasta $dir)"
    # os marcos dos toques (roteiros/<id>.marcos, 2026-11-01): os toques sao por tempo, e um A cedo demais deixa o jogo
    # num menu sem que a rodada saiba. A rodada diz ate qual marco o jogo chegou
    local marcos=$HERE/roteiros/$gid.marcos mn mr ok="" falta=""
    if [ -n "$toques" ] && [ -s "$marcos" ]; then
        while IFS='|' read -r mn mr; do
            case $mn in '#'* | '') continue ;; esac
            if [ -z "$falta" ] && grep -aqE "$mr" "$dir/game.log"; then ok=$mn; else falta=${falta:-$mn}; fi
        done < "$marcos"
        printf 'chegou: %s\nfaltou: %s\n' "${ok:-nenhum}" "${falta:-nenhum}" > "$dir/marcos.txt"
        if [ -n "$falta" ]; then aviso "Simulador: os toques nao chegaram em \"$falta\" (o ultimo marco: ${ok:-nenhum})"
        else info "Simulador: os toques chegaram ao ultimo marco (\"$ok\")"; fi
        [ -n "${RUN:-}" ] && [ -d "$RUN" ] && type rel >/dev/null 2>&1 && [ -n "$falta" ] &&
            rel "AVISO: os toques nao chegaram em \"$falta\" ($dir/marcos.txt). O log desta execucao pode ser de um menu"
    fi
    return 0
}
# base_modo VOLTA: o SNX_BASE_MODO da run da base na rodada VOLTA (plano modos-de-teste). O modo "Eu jogo" so na 1a
# rodada: nas outras, a base toca a entrada gravada (Mac) ou o roteiro (iPhone, simulador), sem pedir outra partida

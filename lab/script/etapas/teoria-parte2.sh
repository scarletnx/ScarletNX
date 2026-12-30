# etapa_teoria NOME JOGO RES
etapa_teoria() {
    local nome=$1 gid res=$3 i r kv pasta rd dir t0 t_ini tam abi_src abi g="" packs secs lim rt_patch="" rt_pcs="" rt pcs
    local args=() extra=() TEO_SCREENSHOTS=""
    gid=$(game_id "$2") || { erro "Jogo desconhecido: $2"; return 1; }
    eval "$(python3 -I "$HERE/teorias.py" le "$nome")" || return 1
    case $TARGET in ios | macos) ;; *) erro "Teoria: so iPhone ou macOS, nao $TARGET."; return 1 ;; esac
    _teo_prepara || return 1
    _teo_recompila
    _teo_runtime
    # 2. as corridas, alternadas entre as variantes. O tipo app vai e volta (v0 v1 v2, v2 v1 v0): na virada o mesmo
    # modo roda duas vezes, e o app nao muda. Com corridas par (teorias.py), a posicao media de cada variante e a mesma
    local ordem
    for ((r = 1; r <= TEO_CORRIDAS; r++)); do
        ordem=("${!TEO_VARIANTES[@]}")
        if { [ "$TEO_TIPO" = app ] || { [ "$TEO_TIPO" = runtime ] && [ "$TARGET" = ios ]; }; } && [ $((r % 2)) -eq 0 ]; then
            ordem=(); for ((i = ${#TEO_VARIANTES[@]} - 1; i >= 0; i--)); do ordem+=("$i"); done
        fi
        for i in "${ordem[@]}"; do
            _teo_corrida "$r" "$i"
            case $? in 0) ;; 2) break 2 ;; *) return 1 ;; esac
        done
    done
    teo_restaura
    python3 -I "$HERE/teorias.py" relatorio "$res"
}

_teo_prepara() {
# o Switch 2 (2026-11-16): no Mac e no iPhone, com a base, o home e a trava dele (SNX_SW2=1 do testar-teorias.sh, lib/config.sh)
is_sw2 "$gid" && [ "${SNX_SW2:-0}" != 1 ] && { erro "Teoria: um jogo de Switch 2 pede SNX_SW2=1 (rode pelo testar-teorias.sh)."; return 1; }
if [ "$TEO_TIPO" = runtime ] && [ "$TARGET" = ios ]; then
    # the iPhone (2026-11-06): base, settings and patch:. No env: (the app has no environment of its own) and no
    # pcs: (the hook needs a recompile of the game with it)
    for kv in "${TEO_VARIANTES[@]}"; do
        case " $kv " in *" env:"* | *" pcs:"*) erro "Teoria: no iPhone, o tipo runtime nao tem env: nem pcs: ($kv)."; return 1 ;; esac
    done
fi
[ "$TEO_TIPO" = app ] && [ "$TARGET" != ios ] && { erro "Teoria: o tipo app roda so no iPhone, nao em $TARGET."; return 1; }
TEO_RES=$res
mkdir -p "$res"
cp "$HERE/teorias/$nome.txt" "$res/teoria.txt"
teo_restaura   # o que uma passada parada deixou
# these traps replace the one of lib/menu.sh (sair, mata_filhos). So they also stop the background processes of
# the pass (the carga.txt loop, the game, a build): on 2026-11-09, 8 of them lived 27 h with PPID 1. TEO_PASSADA is
# the pid of snx-etapas.sh --teoria (the block at the end of this file), empty when testa-pipeline.sh evals this
trap '[ -n "${TEO_PASSADA:-}" ] && mata_filhos "$TEO_PASSADA"; teo_restaura; exit 130' INT TERM HUP
trap '[ -n "${TEO_PASSADA:-}" ] && mata_filhos "$TEO_PASSADA"; teo_restaura' EXIT
secs=60 lim=15
# SNX_TEO_FPS: the limit of a speed theory, 0 (none) by default. The roteiro counts frames, so with no limit the
# loading screens pass more frames than at 10 to 30 fps, and its presses land early: on 2026-11-05 the Z-A
# stayed in the hair menu. 30 is the iOS goal, and the roteiro holds at 10, 15 and 30
[ "$TEO_DESEMPENHO" = 1 ] && secs=90 lim=${SNX_TEO_FPS:-0}
[ -n "${TEO_SEGUNDOS:-}" ] && secs=$TEO_SEGUNDOS
export SNX_JOGA=1
# roteiro: NAME and save: novo (2026-11-06, worcester): the theory's own input, and runs with no save on the Mac
if [ -n "${TEO_ROTEIRO:-}" ]; then export SNX_ROTEIRO=$HERE/roteiros/$TEO_ROTEIRO.ini; else unset SNX_ROTEIRO; fi
abi_src=$(sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p' "$TOOLS/src/common/cpu/aarch64/cpu.h")
info "Teoria $nome ($TEO_TITULO): $TARGET, $gid, ${#TEO_VARIANTES[@]} variantes x $TEO_CORRIDAS corridas de $secs s"
if [ "$TARGET" = ios ]; then
    export SNX_IOS_FPS=10
    [ "$TEO_DESEMPENHO" = 1 ] && SNX_IOS_FPS=$lim
    if [ "$TEO_TIPO" != runtime ] && [ "$(cat "$RODADAS/.app-ios" 2>/dev/null)" != base ]; then
        erro "Teoria: o app do iPhone nao e o da base ($(cat "$RODADAS/.app-ios" 2>/dev/null || echo 'sem marca')). Rode uma passada do iPhone antes."
        return 1
    fi
    if [ "$TEO_TIPO" = recompile ]; then
        mkdir -p "$res/base-iphone"
        phone_get "Documents/recompiled/$gid/${gid}_code.snxobj" "$res/base-iphone/code.snxobj" &&
            phone_get "Documents/recompiled/$gid/$gid.ini" "$res/base-iphone/game.ini" ||
            { erro "Teoria: nao li o codigo ou o ini de $gid no iPhone."; return 1; }
        printf '%s %s\n' "$gid" "$res/base-iphone" > "$TEO_IOS_MARCA"
    fi
    if [ "$TEO_TIPO" = app ]; then
        teo_app_checa "$gid" "$secs" || return 1
        teo_marca_app "$TEO_APP_BASE" "$TEO_APP_BASE"
    fi
elif [ "$TEO_TIPO" = recompile ]; then
    g=$DATA/recompiled/$gid
    [ -f "$g/${gid}_code.so" ] || { erro "Teoria: sem o jogo de macOS em $g. Rode o jogo uma vez no Mac antes."; return 1; }
    rm -rf "$g.teoria-base"
    cp -cR "$g" "$g.teoria-base" || { erro "Teoria: nao copiei a base de $g."; return 1; }
    printf '%s %s\n' "$gid" "$g.teoria-base" > "$TEO_MAC_MARCA"
fi
    return 0
}

_teo_recompila() {
# 1. o recompile de cada variante, a base tambem (o mesmo commit para todas)
if [ "$TEO_TIPO" = recompile ]; then
    for i in "${!TEO_VARIANTES[@]}"; do
        parar_pedido corrida && break   # Ctrl+Esc (M544): a corrida seguinte para, antes de comecar
        pasta=$res/${TEO_PASTAS[$i]}; mkdir -p "$pasta"
        args=(); for kv in ${TEO_VARIANTES[$i]}; do args+=("--$kv"); done
        wait_machine_free; antes_de_pesar "a recompilacao"
        info "Teoria: recompilando a variante ${TEO_VARIANTES[$i]} (de 4 a 60 minutos)..."
        t0=$(date +%s)
        if [ "$TARGET" = ios ]; then
            packs=$L/packs-ios-teorias/$nome/${TEO_PASTAS[$i]}
            (PACKS=$packs SRC=$TOOLS nice -n 10 "$L/iphone/recompile-ios.sh" "$gid" "${args[@]}") > "$pasta/recompile.txt" 2>&1 < /dev/null ||
                { erro "Teoria: o recompile de ${TEO_VARIANTES[$i]} falhou ($pasta/recompile.txt)."; return 1; }
            tam=$(du -k "$packs/$gid/${gid}_code.snxobj" | cut -f1)
        else
            (SRC=$TOOLS nice -n 10 "$HERE/recompila-mac.sh" "$gid" "${args[@]}") > "$pasta/recompile.txt" 2>&1 < /dev/null ||
                { erro "Teoria: o recompile de ${TEO_VARIANTES[$i]} falhou ($pasta/recompile.txt)."; return 1; }
            tam=$(du -k "$g/${gid}_code.so" | cut -f1)
            rm -rf "$pasta/code"; cp -cR "$g" "$pasta/code" || { erro "Teoria: nao guardei o codigo de ${TEO_VARIANTES[$i]}."; return 1; }
        fi
        printf '{"recompile_s": %d, "tamanho_mib": %s}\n' $(( $(date +%s) - t0 )) "$(awk -v k="$tam" 'BEGIN{printf "%.1f", k/1024}')" > "$pasta/variante.json"
    done
fi
    return 0
}

_teo_runtime() {
# 1b. tipo runtime: um build de cada variante, a base tambem, quando uma variante tem um patch: ou um pcs:. Um pcs:
# tambem recompila o jogo com o gancho, e as outras variantes rodam com o codigo da base
if [ "$TEO_TIPO" = runtime ]; then
    for i in "${!TEO_VARIANTES[@]}"; do
        case " ${TEO_VARIANTES[$i]} " in *" patch:"* | *" pcs:"*) rt_patch=1 ;; esac
        case " ${TEO_VARIANTES[$i]} " in *" pcs:"*) rt_pcs=1 ;; esac
    done
    # base: (2026-11-06): each variant builds on that commit, also a variant with no patch. Without this, a theory of
    # settings or env: only ran the runtime of SRC, and the base: field changed nothing
    [ -n "${TEO_BASE:-}" ] && rt_patch=1
    [ -n "$rt_pcs" ] && g=$DATA/recompiled/$gid
    if [ "$TARGET" = ios ]; then
        # one diff for each variant, the base too. The apps come in the runs, one install when the variant changes
        export SNX_IOS_SEM_JIT=1 SNX_IOS_SEM_SENHA=1
        TEO_RT_NOREC="" TEO_RT_ATUAL=""
        for i in "${!TEO_VARIANTES[@]}"; do
            pasta=$res/${TEO_PASTAS[$i]}; mkdir -p "$pasta"
            # shellcheck disable=SC2086
            teo_diff_ios "$pasta" ${TEO_VARIANTES[$i]} || return 1
        done
        [ -n "${TEO_TESTE_SUJO:-}" ] && limpa_teste && TEO_TESTE_SUJO=""
    elif [ -n "$rt_patch" ]; then
        for i in "${!TEO_VARIANTES[@]}"; do
            parar_pedido corrida && break
            pasta=$res/${TEO_PASTAS[$i]}; mkdir -p "$pasta"
            info "Teoria: o runtime da variante ${TEO_VARIANTES[$i]} (de 2 a 20 minutos)..."
            t0=$(date +%s)
            # shellcheck disable=SC2086
            teo_build_runtime "$pasta" ${TEO_VARIANTES[$i]} || return 1
            pcs=""; for kv in ${TEO_VARIANTES[$i]}; do case $kv in pcs:*) pcs=${pcs:+$pcs,}${kv#pcs:} ;; esac; done
            [ -z "$pcs" ] || teo_recompila_pcs "$pasta" "$gid" "$pcs" || return 1
            printf '{"recompile_s": "build %d"}\n' $(( $(date +%s) - t0 )) > "$pasta/variante.json"
        done
        [ -n "${TEO_TESTE_SUJO:-}" ] && limpa_teste && TEO_TESTE_SUJO=""
    fi
fi
    return 0
}

_teo_corrida() {
    local r=$1 i=$2
    # Ctrl+Esc (M544): as corridas param aqui, e o relatorio sai com as que ja rodaram
    if parar_pedido corrida; then aviso "Ctrl+Esc: paro antes da corrida $r de ${TEO_VARIANTES[$i]}. O relatorio tem as corridas de antes."; return 2; fi
    pasta=$res/${TEO_PASTAS[$i]}; rd=$pasta/r$r; mkdir -p "$rd"
    wait_machine_free
    info "Teoria $nome: corrida $r de $TEO_CORRIDAS, variante ${TEO_VARIANTES[$i]}"
    t_ini=$(date +%s); dir=""
    if [ "$TARGET" = macos ] && [ "${TEO_SAVE:-}" = novo ]; then
        # the lab's save goes aside one time for the pass (teo_restaura puts it back), and each run's own is removed
        case $teo_save_sv in */scarletnx/save) ;; *) erro "Teoria: o caminho do save e estranho: $teo_save_sv"; return 1 ;; esac
        if [ -d "$teo_save_sv" ] && [ ! -e "$teo_save_sv.teoria-guardado" ]; then mv "$teo_save_sv" "$teo_save_sv.teoria-guardado"
        else rm -rf "$teo_save_sv"; fi
    fi
    # carga.txt (off with SNX_TEO_CARGA=0, as testa-pipeline does): the time, the load and the GPU's use in % (IOAccelerator, Apple) every 5 s of the run. It stops with the script: on 2026-11-11 four samplers outlived the sw2-shadows pass by 2 hours
    [ "${SNX_TEO_CARGA:-1}" = 0 ] || ( while kill -0 $$ 2>/dev/null; do echo "$(date +%s) $(sysctl -n vm.loadavg | awk '{print $2}') $(ioreg -r -d 1 -c IOAccelerator 2>/dev/null | grep -o '"Device Utilization %"=[0-9]*' | head -1 | cut -d= -f2)"; sleep 5; done ) > "$rd/carga.txt" 2>/dev/null &
    teo_carga_pid=$!
    _teo_lanca "$r" "$i" || return 1
    _teo_pos "$r" "$i"
    return 0
}

_teo_lanca() {
    local r=$1 i=$2
    if [ "$TARGET" = macos ]; then
        _teo_lanca_mac "$r" "$i" || return 1
    else
        _teo_lanca_ios "$r" "$i" || return 1
    fi
    return 0
}

_teo_lanca_mac() {
    local r=$1 i=$2
    extra=(--fps_limit=$lim)
    # screenshots: N (2026-11-14): a capture every N presents, in the folder of the run (jogar_mac --shot)
    [ -n "${TEO_SCREENSHOTS:-}" ] && extra+=(--shot_every="$TEO_SCREENSHOTS")
    if [ "$TEO_TIPO" = recompile ]; then
        rm -rf "$g"; cp -cR "$pasta/code" "$g" || { erro "Teoria: nao pus o codigo de ${TEO_VARIANTES[$i]} no lugar."; return 1; }
        # jogar_mac recompila a base por cima de um codigo de outro ABI: a variante nunca roda assim
        abi=$(head -1 "$g/$gid.abi" 2>/dev/null)
        [ "$abi" = "$abi_src" ] || { erro "Teoria: o codigo de ${TEO_VARIANTES[$i]} e do ABI ${abi:-?}, o runtime do $abi_src."; return 1; }
        jogar_local "$gid" "$secs" "$TOOLS" "${extra[@]}"
    elif [ "$TEO_TIPO" = runtime ]; then
        # base nada, env:K=V no ambiente desta corrida so (o subshell), patch: no runtime do build 1b
        local envs=()
        for kv in ${TEO_VARIANTES[$i]}; do
            case $kv in base | patch:* | pcs:*) ;; env:*) envs+=("${kv#env:}") ;; *) extra+=("--$kv") ;; esac
        done
        if [ -n "$rt_pcs" ]; then   # o codigo com o gancho, ou o da base
            rm -rf "$g"
            if [ -d "$pasta/code" ]; then cp -cR "$pasta/code" "$g"; else cp -cR "$g.teoria-base" "$g"; fi ||
                { erro "Teoria: nao pus o codigo de ${TEO_VARIANTES[$i]} no lugar."; return 1; }
        fi
        rt=$TOOLS/build/macos/scarletnx
        [ -n "$rt_patch" ] && rt=$pasta/scarletnx
        ( [ ${#envs[@]} -gt 0 ] && export "${envs[@]}"; jogar_mac "$gid" "$secs" "$rt" "${extra[@]}" )
    else
        for kv in ${TEO_VARIANTES[$i]}; do extra+=("--$kv"); done
        jogar_local "$gid" "$secs" "$TOOLS" "${extra[@]}"
    fi
    dir=$(ultima_run mac)
    return 0
}

_teo_lanca_ios() {
    local r=$1 i=$2
    if [ "$TEO_TIPO" = recompile ]; then
        (PACKS=$L/packs-ios-teorias/$nome/${TEO_PASTAS[$i]} "$L/iphone/push-game-ios.sh" "$gid" --code-only) > "$rd/push.txt" 2>&1 < /dev/null ||
            { erro "Teoria: o codigo de ${TEO_VARIANTES[$i]} nao foi para o iPhone ($rd/push.txt)."; return 1; }
        jogar_com_toques "$gid" "$secs"
    elif [ "$TEO_TIPO" = runtime ]; then
        if [ "$TEO_RT_ATUAL" != "$i" ]; then
            info "Teoria: o app da variante ${TEO_VARIANTES[$i]} no iPhone (de 3 a 15 minutos)..."
            teo_app_runtime "$pasta" "$rd/instalacao.txt" ||
                { erro "Teoria: o app de ${TEO_VARIANTES[$i]} nao foi para o iPhone ($rd/instalacao.txt)."; return 1; }
            TEO_RT_ATUAL=$i
            t_ini=$(date +%s)   # the run starts after the install
        fi
        local sets=()
        for kv in ${TEO_VARIANTES[$i]}; do case $kv in base | patch:*) ;; *) sets+=("$kv") ;; esac; done
        if [ ${#sets[@]} -gt 0 ]; then teo_ini_ios "$gid" "$secs" "${sets[@]}"; else jogar_com_toques "$gid" "$secs"; fi
    elif [ "$TEO_TIPO" = app ]; then
        teo_app_poe "${TEO_MODOS[$i]}" ||
            { erro "Teoria: o app do modo ${TEO_MODOS[$i]} nao foi para o iPhone ($res/instalacoes.txt)."; return 1; }
        jogar_com_toques "$gid" "$secs"
        # os inis que a run usou (o hospede do LiveContainer tem os dele): o relatorio avisa quando diferem
        phone_get "Library/scarletnx/config/recompiled/$gid/$gid.ini" "$rd/game.ini" > /dev/null 2>&1 || :
        phone_get "Library/scarletnx/config/settings.ini" "$rd/settings.ini" > /dev/null 2>&1 || :
        teo_lc_solta
    else
        # shellcheck disable=SC2086
        teo_ini_ios "$gid" "$secs" ${TEO_VARIANTES[$i]}
    fi
    dir=$(ultima_run iphone)
    return 0
}

_teo_pos() {
    local r=$1 i=$2
    dir=${dir%/}
    if [ -n "$dir" ] && [ -s "$dir/game.log" ] && [ "$(stat -f %m "$dir/game.log")" -ge "$t_ini" ]; then
        cp "$dir/game.log" "$rd/game.log"
        printf '%s\n' "$dir" > "$rd/pasta-da-run.txt"   # as capturas ficam la
        # screenshots: N: as capturas desta corrida tambem em rN (um clone do APFS, sem espaco a mais)
        [ -n "${TEO_SCREENSHOTS:-}" ] && [ "$TARGET" = macos ] && { cp -c "$dir"/shot_*.ppm "$rd/" 2>/dev/null || :; }
        # o log inteiro do iPhone: o trecho desta corrida no log de console do dia (teorias.py medidas)
        if [ -s "$dir/console.log" ]; then
            n=$(grep -n '^===== ScarletNX starts' "$dir/console.log" | tail -1 | cut -d: -f1)
            tail -n +"${n:-1}" "$dir/console.log" > "$rd/console-run.log"
        fi
        grep -m1 'memorystatus: kill' "$dir/syslog.txt" 2>/dev/null > "$rd/morte.txt"
        "$SCAN_BIN" --scan-log "$rd/game.log" > "$rd/game.scan.json" 2>/dev/null
        python3 -I "$HERE/travamento.py" "$rd/game.scan.json" "$rd/game.log" "$dir" > /dev/null 2>&1 || :
        # M836 (2026-11-11): as checagens de imagem da etapa 2 nas capturas desta execucao
        python3 -I "$HERE/imagem.py" "$rd/game.scan.json" "$dir" > /dev/null 2>&1 || :
        python3 -I "$HERE/classify.py" --morte "$rd/game.scan.json" "$rd/game.log" "$dir" > /dev/null 2>&1 || :
    else
        aviso "Teoria: a corrida $r de ${TEO_VARIANTES[$i]} nao deu log novo. Ela conta como sem valor."
    fi
    kill "$teo_carga_pid" 2>/dev/null; wait "$teo_carga_pid" 2>/dev/null
    python3 -I "$HERE/teorias.py" medidas "$rd" "$TEO_DESEMPENHO" "${TEO_SINAL:-}" > /dev/null
    return 0
}


# snx-etapas.sh --teoria NOME JOGO RES: a passada de uma teoria, sem pergunta (o testar-teorias.sh chama assim)
if [ "${1:-}" = --teoria ]; then
    AUTO=1
    TEO_PASSADA=$$   # the EXIT trap of etapa_teoria stops the children of this process
    etapa_teoria "$2" "$3" "$4"
    exit $?
fi

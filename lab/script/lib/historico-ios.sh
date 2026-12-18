# lib/historico-ios.sh: instalacao no iOS (parte 4 de 5)
instala_app_ios() {
    # o iPhone e um so: o app novo tira o da outra passada do iPhone (Switch 1 em rodadas-ios, Switch 2 em
    # rodadas-ios-switch2). Ela le "desconhecido" e instala a base dela de novo (revisao EGM, 2026-11-06)
    local outra=$HERE/rodadas-ios-switch2
    [ "${SNX_SW2:-0}" = 1 ] && outra=$HERE/rodadas-ios
    [ "$outra" != "$RODADAS" ] && [ -d "$outra" ] && echo desconhecido > "$outra/.app-ios"
    if [ -z "${SNX_IOS_SEM_JIT:-}" ]; then
        SRC=$TESTE nice -n 10 "$HOME/Documents/ScarletNX/lab/iphone/install-scarletnx.sh" --no-pull || return
        guarda_simbolos "$TESTE/build/ios/scarletnx.app/scarletnx"
        return
    fi
    local g=${AUTO_JOGO:-$(grep -a -m1 -oE '0[14][0-9A-F]{11}000' "$RUN/jogo.log" 2>/dev/null)} rec=--no-recompile
    [ -n "$g" ] || g=$(game_id "${JOGO:-ZA}")
    { [ "$1" = base ] || { [ "$1" = medida ] && [ -n "${PROBE_PCS:-}" ]; }; } && rec=""
    # SNX_IOS_NO_RECOMPILE=1 (2026-11-06): the game code of the last base install stays. The tipo runtime of a theory
    # installs one app for each variant, and its patches never change the game code (the ABI check)
    [ -n "${SNX_IOS_NO_RECOMPILE:-}" ] && rec=--no-recompile
    SNX_PROBE_PCS=${PROBE_PCS:-} nice -n 10 "$HERE/ios_sem_jit.sh" "$g" --tree "$TESTE" --keep $rec || return
    guarda_simbolos "$TESTE/build/ios-static/scarletnx.app/scarletnx"
}
# guarda_simbolos BIN: the functions of the app that went to the iPhone, by its UUID, for sistema_ios.py: a MetricKit
# report gives each frame as the binary's UUID and an offset in its __TEXT, and the report of a crash comes at the next
# start, often of a later build (2026-11-03: the CPU exception's frames were of an older app). The list of symbols,
# compressed (about 8 MB), not the binary (565 MB). The newest 20 stay. Beside RODADAS, not in it: each reader of
# "$RODADAS"/*/ took the folder for the newest round (2026-11-04: melhorias.py wrote 7 entries on rodadas-ios/simbolos)
guarda_simbolos() {
    local bin=$1 dir=$RODADAS-simbolos uuid
    [ -f "$bin" ] || return 0
    uuid=$(dwarfdump --uuid "$bin" 2>/dev/null | awk '/arm64/ {print $2; exit}')
    [ -n "$uuid" ] || return 0
    mkdir -p "$dir"
    [ -s "$dir/$uuid.txt.gz" ] && return 0
    { otool -l "$bin" | awk '/segname __TEXT$/ {f=1} f && /vmaddr/ {print "text", $2; exit}'
      nm -n --defined-only "$bin" | grep -E '^[0-9a-f]+ [tT] '; } | gzip -6 > "$dir/$uuid.txt.gz" || rm -f "$dir/$uuid.txt.gz"
    ls -t "$dir"/*.txt.gz 2>/dev/null | tail -n +21 | while read -r f; do rm -f "$f"; done
    return 0
}
# codigo_ios_abi: o codigo do jogo no iPhone tem de ser do SNX_ABI do app da base, ou o app sai antes do log ("The
# recompiled code is from another ScarletNX version"). Em 2026-11-13 o pack era de 269ce0d21 (ABI 17), o app da
# branch iphone era do 18, e o pre-voo parou sem log. Com outro ABI: recompile-ios.sh com o build de macOS da $TESTE
# e push-game-ios.sh --code-only. O ABI do codigo no iPhone vem do commit gravado em pushed-from.txt (se faltar, ou
# se for de outro ABI, o codigo e enviado de novo; o built-from.txt do pack so diz se precisa recompilar). Um jogo de
# Switch 2 nao tem NSP em $GAMES: ele recompila a pasta extraida $DATA/cache/work/<ID>, como o recompila-mac.sh (M1060)
# container_ios_pronto: o afcclient le a pasta Documents do app. Em 2026-11-18, logo depois do install, o afcclient e o
# devicectl falharam por menos de 1 min, e o push-game-ios.sh saiu sem mensagem (o phone_put manda a saida do devicectl
# para /dev/null, e o iphone/ e so leitura). Espera ate 180 s pelo container
container_ios_pronto() {
    local i
    for i in $(seq 1 18); do
        limite 20 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- ls Documents >/dev/null 2>&1 && return 0
        sleep 10
    done
    return 1
}
# diagnostico_ios: o que o afcclient e o devicectl dizem agora, para o log nomear a causa de um envio que falhou
diagnostico_ios() {
    aviso "afcclient ls Documents: $(limite 20 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- ls Documents 2>&1 | tail -2 | tr '\n' ' ')"
    aviso "devicectl: $(limite 30 xcrun devicectl device info details --device "$UDID" 2>&1 | grep -E 'Transport Type|Device State|ERROR|rror' | head -3 | tr '\n' ' ')"
    aviso "app no iPhone: $(limite 30 xcrun devicectl device info apps --device "$UDID" --bundle-id "$BUNDLE" 2>&1 | grep -E "$BUNDLE|ERROR|rror" | head -2 | tr '\n' ' ')"
}
# envia_codigo_ios ID: o push-game-ios.sh --code-only, depois que o container do app responde. Se o envio falha, o log
# recebe o diagnostico, e o envio roda mais uma vez quando o container responde de novo
envia_codigo_ios() {
    container_ios_pronto || { erro "O container do app no iPhone não respondeu em 180 s."; diagnostico_ios; return 1; }
    "$HOME/Documents/ScarletNX/lab/iphone/push-game-ios.sh" "$1" --code-only < /dev/null && return 0
    aviso "O envio do código de $1 falhou."
    diagnostico_ios
    container_ios_pronto && "$HOME/Documents/ScarletNX/lab/iphone/push-game-ios.sh" "$1" --code-only < /dev/null
}
# codigo_ja_no_iphone LOCAL ID: o arquivo LOCAL esta em Documents/recompiled/ID/ do app, com o mesmo tamanho e uma
# data mais nova que a do LOCAL (a copia foi feita depois do build). O ls -l do afcclient da "14 Nov 2026 16:43:40"
codigo_ja_no_iphone() {
    local o
    o=$(limite 20 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- ls -l "Documents/recompiled/$2/${1##*/}" 2>/dev/null) ||
        return 1
    printf '%s\n' "$o" | awk -v n="$(wc -c < "$1" | tr -d ' ')" -v l="$(stat -f %m "$1")" '
        BEGIN { split("Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec", m, " "); for (i in m) mi[m[i]] = i }
        $5 == n && ($7 in mi) {
            cmd = "date -j -f \"%Y %m %d %H:%M:%S\" \"" $8 " " mi[$7] " " $6 " " $9 "\" +%s 2>/dev/null"
            t = ""; cmd | getline t; close(cmd); if (t != "" && t + 0 >= l + 0) f = 1 }
        END { exit !f }'
}
codigo_ios_abi() {
    local g=${AUTO_JOGO:-$(game_id "${JOGO:-ZA}")} pack from abi_pack abi_app pushed abi_pushed= abi_velho=
    pack=${PACKS:-$HOME/Documents/ScarletNX/lab/packs-ios}/$g
    from=$(cat "$pack/built-from.txt" 2>/dev/null)
    # If the pack does not exist or the code object is missing, treat the ABI as unknown
    # (abi_pack empty) so the function will trigger a recompile.
    if [ -z "$from" ] || [ ! -f "$pack/${g}_code.snxobj" ]; then
        abi_pack=
    else
        abi_pack=$(git -C "$TESTE" show "$from:src/common/cpu/aarch64/cpu.h" 2>/dev/null |
            sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p')
    fi
    abi_app=$(sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p' "$TESTE/src/common/cpu/aarch64/cpu.h")
    # M1305: o mesmo SNX_ABI nao basta. Os arquivos do ABI que mudaram desde o pack tornam o pack velho (codigo_velho)
    if [ -n "$abi_pack" ] && [ "$abi_pack" = "$abi_app" ] && codigo_velho "$pack" "$TESTE"; then
        aviso "O pack de $g e do ABI $abi_app, mas os arquivos do ABI mudaram desde ${from:0:9}: recompilando e enviando (4 a 60 min)."
        abi_pack= abi_velho=1
    fi
    # pushed-from.txt: o commit do codigo que o push-game-ios.sh levou ao iPhone (gravado so depois de um push que deu
    # certo). Sem ele, ou com outro ABI, o codigo e enviado de novo
    pushed=$(cat "$pack/pushed-from.txt" 2>/dev/null)
    [ -z "$pushed" ] || abi_pushed=$(git -C "$TESTE" show "$pushed:src/common/cpu/aarch64/cpu.h" 2>/dev/null |
        sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p')

    # Sempre registrar os ABIs no log, mesmo quando são iguais.
    if [ -n "${abi_velho:-}" ]; then
        :   # o aviso de cima ja disse por que
    elif [ -z "$abi_pack" ]; then
        aviso "O pack de $g não contém informação de ABI (ABI desconhecido). Recompilando para garantir compatibilidade."
    elif [ "$abi_pack" = "$abi_app" ]; then
        info "ABI do pack ($abi_pack) coincide com o ABI do app ($abi_app)."
    else
        aviso "O código de $g no iPhone é do ABI $abi_pack e o app é do ABI $abi_app: recompilando e enviando (4 a 60 min)."
    fi

    # Se o código que está no iPhone é do ABI do app, não é necessário recompilar nem enviar.
    [ -z "${abi_velho:-}" ] && [ -n "$abi_pushed" ] && [ "$abi_pushed" = "$abi_app" ] && [ "$pushed" = "$from" ] && return 0

    # o pack ja e do ABI do app, e o iPhone ja tem o codigo dele (o mesmo tamanho, e uma copia mais nova que o pack):
    # so grava o pushed-from.txt. Em 2026-11-18, logo depois do install, o afcclient e o devicectl falharam por um
    # minuto, e o envio de 430 MB que ja estavam no iPhone parou a passada duas vezes. O pack de 2026-11-14 foi enviado
    # sem gravar o pushed-from.txt, e cada passada enviava o codigo de novo
    if [ -n "$abi_pack" ] && [ "$abi_pack" = "$abi_app" ] && codigo_ja_no_iphone "$pack/${g}_code.snxobj" "$g"; then
        info "O código de $g no iPhone já é o do pack ($from): não envia de novo."
        cp "$pack/built-from.txt" "$pack/pushed-from.txt"
        return 0
    fi

    if [ -n "$abi_pack" ] && [ "$abi_pack" = "$abi_app" ]; then
        :   # o pack já é do ABI do app, mas não chegou ao iPhone: só envia
    elif is_sw2 "$g"; then
        # num subshell: o usa_home_do_jogo muda LAB_HOME e DATA so para esta recompilacao
        ( usa_home_do_jogo "$g"
          HOME=$LAB_HOME nice -n 10 "$TESTE/build/macos/scarletnx" -r --target ios --outdir "$PACKS" -- "$DATA/cache/work/$g" < /dev/null &&
              codigo_carimba "$pack" "$TESTE" )
    else
        SRC=$TESTE nice -n 10 "$HOME/Documents/ScarletNX/lab/iphone/recompile-ios.sh" "$g" < /dev/null && codigo_carimba "$pack" "$TESTE"
    fi &&
        { info "Enviando o código ($(( $(wc -c < "$pack/${g}_code.snxobj") / 1048576 )) MB) pelo Wi‑Fi: uns $(( $(wc -c < "$pack/${g}_code.snxobj") / 1048576 / 42 + 1 )) min a 0,7 MB/s"
          envia_codigo_ios "$g" &&
              cp "$pack/built-from.txt" "$pack/pushed-from.txt"; } ||
        { erro "O código de $g não foi recompilado ou enviado para o ABI $abi_app."; return 1; }
}
instala_base_ios() {
    local src=$1 diff=$2 extra rc=0 hash
    echo desconhecido > "$RODADAS/.app-ios"   # o app do iPhone: base, teste ou desconhecido (os experimentos de ini)
    hash=$(probes_hash)   # antes do build: uma probe que muda durante o build vale para a proxima base
    limpa_teste && git -C "$TESTE" checkout -q --detach "$(git -C "$src" rev-parse HEAD)" || return 1
    if [ -s "$diff" ]; then git -C "$TESTE" apply --recount "$diff" || { limpa_teste; return 1; }; fi
    local postas=""   # as probes aplicadas, menos o _autorun: as que podem sair se nao compilam
    for extra in "$HERE"/probes/_*.patch; do
        [ -f "$extra" ] || continue
        case $(basename "$extra") in
        _autorun*) # 2026-12-18: main has the autorun code (886fbd8e4), so a patch that is already in the base is skipped
           git -C "$TESTE" apply --check -R "$(probe_patch "$extra")" 2> /dev/null ||
           git -C "$TESTE" apply "$(probe_patch "$extra")" || { erro "$(basename "$extra") nao aplica na base."; limpa_teste; return 1; } ;;
        *) if aplica_lab "$TESTE" "$(probe_patch "$extra")"; then postas="$postas $extra"
           else aviso "$(basename "$extra") nao aplica na base: ficou de fora"; fi ;;
        esac
    done
    for extra in $(probes_sempre); do
        if aplica_lab "$TESTE" "$(probe_patch "$extra")"; then postas="$postas $extra"
        else aviso "$extra (sempre ligada) nao aplica na base: ficou de fora"; fi
    done
    # o que vai no app, no comeco do log: em 2026-10-31 o app da base saiu "d22bbab" sem -dirty e sem o autorun, e o log
    # nao dizia o que a wt-test tinha na hora do build
    { printf 'base: %s, probes %s\n' "$(git -C "$TESTE" describe --always --dirty --abbrev=8)" "$hash"; git -C "$TESTE" diff --stat; } > "$RODADAS/base-instalada.txt"
    andamento "$RODADAS/base-instalada.txt"
    # uma probe que aplica mas nao compila nesta base sai sozinha, como na etapa 6 (medir.sh). Em 2026-11-13 a
    # vma-heaps chamava a VMA, que a branch iphone trocou pelo alocador proprio, e a base inteira nao instalou
    local cc f p ruins=""
    if ! cc=$(python3 -I "$HERE/check_compile.py" "$TESTE" 2>&1); then
        printf '%s\n' "$cc" >> "$RODADAS/base-instalada.txt"
        for f in $(printf '%s\n' "$cc" | sed -n 's/^\(src\/[^ ]*\) .*does not compile.*/\1/p' | sort -u); do
            for p in $postas; do
                grep -q "^+++ b/$f\$" "$(probe_patch "$p")" 2>/dev/null && case " $ruins " in *" $p "*) ;; *) ruins="$ruins $p" ;; esac
            done
        done
        for p in $ruins; do tira_lab "$TESTE" "$(probe_patch "$p")"; done
        if [ -n "$ruins" ] && python3 -I "$HERE/check_compile.py" "$TESTE" >> "$RODADAS/base-instalada.txt" 2>&1; then
            aviso "Nao compilam na base, ficaram de fora:$(for p in $ruins; do printf ' %s' "$(basename "$p")"; done)"
        else
            erro "A base nao compila ($RODADAS/base-instalada.txt)."; limpa_teste; return 1
        fi
    else
        printf '%s\n' "$cc" >> "$RODADAS/base-instalada.txt"
    fi
    { antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/ios"; stale_sdk_fix "$TESTE/build/macos"
      instala_app_ios base; } >> "$RODADAS/base-instalada.txt" 2>&1 || rc=1
    # uma probe que compila mas nao linka sai, e o build roda mais uma vez. Em 2026-11-13 a render-enable chamava
    # plat_ns() em nvn_draw.c, e o teste snx-test-nvn-draw-banks linka nvn_draw.c sem a plataforma: o check_compile.py
    # passou, e o build de macOS parou no link. O ld nomeia o objeto ("in nvn_draw.c.o"), e a probe que muda esse
    # arquivo e a culpada
    if [ $rc -ne 0 ]; then
        local o ruins_ld=""
        for o in $(grep -oE ' in [A-Za-z0-9_]+\.c\.o' "$RODADAS/base-instalada.txt" | grep -oE '[A-Za-z0-9_]+\.c' | sort -u); do
            for p in $postas; do
                case " $ruins $ruins_ld " in *" $p "*) continue ;; esac
                grep -qE "^\+\+\+ b/(.*/)?$o\$" "$(probe_patch "$p")" 2>/dev/null && ruins_ld="$ruins_ld $p"
            done
        done
        if [ -n "$ruins_ld" ]; then
            for p in $ruins_ld; do tira_lab "$TESTE" "$(probe_patch "$p")"; done
            aviso "Nao linkam na base, ficaram de fora:$(for p in $ruins_ld; do printf ' %s' "$(basename "$p")"; done). O build roda de novo"
            rc=0
            { instala_app_ios base; } >> "$RODADAS/base-instalada.txt" 2>&1 || rc=1
        fi
    fi
    [ $rc -eq 0 ] && [ -z "${SNX_IOS_SEM_JIT:-}" ] && { codigo_ios_abi >> "$RODADAS/base-instalada.txt" 2>&1 || rc=1; }
    andamento
    limpa_teste
    # o app instalado tem de ser o da arvore com os patches: o carimbo do commit leva -dirty
    # grep -c, nao -q: com pipefail, o -q fecha o pipe, o strings leva SIGPIPE, e um app certo dava "sem os patches"
    local app
    app=$(ls -1dt "$HOME"/Documents/ScarletNX/lab/ios-signed$([ -n "${SNX_IOS_SEM_JIT:-}" ] && echo -static)/*/scarletnx.app | head -1)
    if [ $rc -eq 0 ] && [ "$(strings "$app/scarletnx" | grep -c -- '-dirty (clang')" -eq 0 ]; then
        erro "O app da base saiu sem os patches (sem -dirty no carimbo): veja $RODADAS/base-instalada.txt."
        rc=1
    fi
    # .app-ios-pasta: o app da base que foi para o iPhone, que uma teoria tipo app devolve no fim (2026-11-06)
    [ $rc -eq 0 ] && { echo base > "$RODADAS/.app-ios"; printf '%s\n' "$hash" > "$RODADAS/.probes-base"; printf '%s\n' "$app" > "$RODADAS/.app-ios-pasta"; }
    return $rc
}
# t_falha LOG: o segundo da falha (FATAL, crash ou abort) no log, sem a fracao. Nada sem falha

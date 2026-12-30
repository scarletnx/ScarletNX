# jogar-ios.sh (parte 6)
ini_le() {
    local lista
    phone_get "$1" "$2" && return 0
    lista=$(limite 60 xcrun devicectl device info files --device "$UDID" --domain-type appDataContainer \
        --domain-identifier "$BUNDLE" --subdirectory "$(dirname "$1")" 2>/dev/null) || lista=""
    if [ -n "$lista" ] && ! printf '%s\n' "$lista" | grep -q "^$(basename "$1") "; then
        : > "$2"; return 0
    fi
    aviso "iPhone: nao li $1, e ele existe (ou o iPhone nao respondeu): o ini fica como esta"
    return 1
}
ios_roteiro() {
    # SNX_ROTEIRO (a theory's roteiro: field, as in jogar_mac): that file in place of the game's own
    local id=$1 r=${SNX_ROTEIRO:-$HERE/roteiros/$1.ini} remoto tmp sc nome press
    [ -s "$r" ] || return 0
    sc=$(grep -m1 '^script=' "$r" | cut -d= -f2-)
    # press= do roteiro (ms): 300, como um dedo. Com 1000, a caixa "Are you OK with this look?" do Z-A ignorava o A
    press=$(grep -m1 '^press=' "$r" | cut -d= -f2-)
    nome=$(grep -m1 '^tipo=' "$r" | cut -d= -f2-)
    # SNX_JOGA=0 (o exploratorio sem jogar sozinho): o roteiro sai dos inis, senao os botoes de antes continuam la
    [ "${SNX_JOGA:-}" = 0 ] && sc="" nome=""
    if [ -z "$sc" ]; then
        tmp=$(mktemp -d)
        for remoto in "Library/scarletnx/config/recompiled/$id/$id.ini" "Documents/recompiled/$id/$id.ini"; do
            phone_get "$remoto" "$tmp/ini" || continue
            grep -v -E '^(script|press_len|swkbd_text)=' "$tmp/ini" > "$tmp/novo"
            cmp -s "$tmp/ini" "$tmp/novo" || phone_put "$tmp/novo" "$remoto" || :
        done
        rm -rf "$tmp"
        return 0
    fi
    tmp=$(mktemp -d)
    for remoto in "Library/scarletnx/config/recompiled/$id/$id.ini" "Documents/recompiled/$id/$id.ini"; do
        ini_le "$remoto" "$tmp/ini" || continue
        { printf 'script=%s\npress_len=%s\n' "$sc" "${press:-300}"; [ -n "$nome" ] && printf 'swkbd_text=%s\n' "$nome"
          grep -v -E '^(script|press_len|swkbd_text)=' "$tmp/ini"; } > "$tmp/novo"
        phone_put "$tmp/novo" "$remoto" || :
    done
    rm -rf "$tmp"
    info "iPhone: o roteiro de $id nos inis (os botoes ate $(printf '%s' "$sc" | tr ',' '\n' | tail -1 | cut -d: -f1) ms${nome:+, o nome $nome})"
}
ios_fps() {
    # os dois inis do jogo, como o jogar_sim: o runtime le o de Library/scarletnx/config/recompiled/<id>/ (snx_game_files
    # da ao .ini o tipo SNX_USER_CONFIG). Em 2026-10-31 so o de Documents/ recebia o limite, e as rodadas do iPhone
    # rodaram com fps_limit=30 (probe settings de 00:16 e 00:18 de 11-01). O seattle achou isso no simulador
    local lim=$1 id=$2 res=${3:-} remoto tmp ok="" kv k v sec sw2kv=($(chaves_apple)) jogo_ok=1
    # um jogo de Switch 2 (Fernando, 2026-11-06): memory_fit_mode=1 (com 0 o jogo sai aos 3 s) e log=2, como no Mac
    # (jogar_mac). O resto e a regra do Switch 1 (2026-11-16). O settings.ini global so troca uma chave que ele ja tem
    if is_sw2 "$id"; then
        sw2kv=(Performance.memory_fit_mode=1 Debug.log=2 "${sw2kv[@]}")
        jogo_ok=""
    fi
    # com a resolution do objetivo fps, vsync=0: com ela, a tela de 60 Hz seria o teto, e a meta e 120 (2026-11-13)
    [ -n "$res" ] && sw2kv+=("Graphics.resolution=$res" "Graphics.vsync=0")
    # the keys of a diagnostic pass (SNX_IOS_*), only when the variable is set. They go to the game ini, like the others
    [ "${SNX_IOS_STATS:-0}" = 1 ] && sw2kv+=(Overlay.stats=1)
    [ -n "${SNX_IOS_DT+x}" ] && sw2kv+=("Graphics.draw_timing=$SNX_IOS_DT")
    [ -n "${SNX_IOS_VKREC+x}" ] && sw2kv+=("Graphics.vk_record=$SNX_IOS_VKREC")
    [ -n "${SNX_IOS_GPUPROF+x}" ] && sw2kv+=("Graphics.vk_gpu_profile=$SNX_IOS_GPUPROF")
    [ -n "${SNX_IOS_ASYNC+x}" ] && sw2kv+=("Graphics.async_pipelines=$SNX_IOS_ASYNC")
    # the data of the game is on the iPhone (ios_garante_dados): the game reads it, not the dump in the Files app
    [ -n "${IOS_SEM_SOURCE:-}" ] && sw2kv+=("Game.source=")
    tmp=$(mktemp -d)
    mkdir -p "$HOME/Documents/ScarletNX/lab/iphone/ini-backups"
    # e o settings.ini global, que vence o ini do jogo: em 2026-11-02 ele tinha fps_limit=30, e o do jogo 15
    for remoto in "Library/scarletnx/config/settings.ini" "Library/scarletnx/config/recompiled/$id/$id.ini" "Documents/recompiled/$id/$id.ini"; do
        ini_le "$remoto" "$tmp/ini" || continue
        # replace '/' with '_' in the remote path for backup filename
        safe_remoto="${remoto//\//_}"
        cp "$tmp/ini" "$HOME/Documents/ScarletNX/lab/iphone/ini-backups/$(date +%Y-%m-%d_%H%M%S)-$id-${safe_remoto}.ini"
        if grep -q '^fps_limit=' "$tmp/ini"; then
            sed -i '' "s/^fps_limit=.*/fps_limit=$lim/" "$tmp/ini"
        else
            printf '\n[Performance]\nfps_limit=%s\n' "$lim" >> "$tmp/ini"
        fi
        for kv in ${sw2kv[@]+"${sw2kv[@]}"}; do
            sec=${kv%%.*} kv=${kv#*.} k=${kv%%=*} v=${kv#*=}
            # o settings.ini global fica como esta: ele vale tambem para o Switch 1, e uma chave do Switch 2 la mudaria
            # as passadas dele (revisao EGM do pipeline, 2026-11-06). So o aviso, porque ele vence o ini do jogo
            # A resolution e o vsync pedidos sao a excecao: eles saem do global, e o ini do jogo vale
            if [ "$remoto" = Library/scarletnx/config/settings.ini ] && { [ "$k" = resolution ] || [ "$k" = vsync ]; } && [ -n "$res" ]; then
                sed -i '' -E "/^[[:space:]]*resolution[[:space:]]*=/d" "$tmp/ini"
            elif [ "$remoto" = Library/scarletnx/config/settings.ini ]; then
                grep -qE "^[[:space:]]*$k[[:space:]]*=" "$tmp/ini" &&
                    aviso "iPhone: o settings.ini global tem $k, que vence o $k=$v do ini do jogo"
            elif grep -qE "^[[:space:]]*$k[[:space:]]*=" "$tmp/ini"; then
                sed -i '' -E "s/^[[:space:]]*$k[[:space:]]*=.*/$k=$v/" "$tmp/ini"
            else
                printf '\n[%s]\n%s=%s\n' "$sec" "$k" "$v" >> "$tmp/ini"
            fi
        done
        if phone_put "$tmp/ini" "$remoto"; then
            ok="$ok $safe_remoto"
            [ "$remoto" = "Library/scarletnx/config/recompiled/$id/$id.ini" ] && jogo_ok=1
        fi
    done
    [ -n "$ok" ] && info "iPhone: fps_limit=$lim${sw2kv[*]:+ e ${sw2kv[*]}} no ini de $id ($ok)"
    rm -rf "$tmp"
    # sem o ini do jogo com memory_fit_mode=1, a run de um jogo de Switch 2 nao vale: o jogo sai aos 3 s
    [ -n "$jogo_ok" ]
}

# ios_vpn: o LocalDevVPN ligado, antes do StikDebug (pedido do Fernando, 2026-10-30). Sem a VPN, o StikDebug da
# "Connection Error ... 10.7.0.1 ... Failed to create tunnel", e a rodada nao pega log. A barra de status nao mostra a
# VPN ao teste de UI: o app da VPN mostra "Connected to 10.7.1.1/32" e o botao "Disconnect" quando ela esta ligada.
# Desligada, o passo toca em "Connect" (o tapif compara o rotulo inteiro, nunca toca em "Disconnect") e confere de novo.
# 0 = ligada, 1 = desligada, 2 = o runner de UI nao instala
# sem_last_run_ios: apaga o registro da run anterior (state/last-run.ini e last-run-N.ini, src/gui/last_run.c). Com
# ele, o menu abre com o aviso "Last Run" por cima, o toque no jogo cai no aviso, e o jogo nao abre (2026-11-19 11:38:
# a rodada esperou 5 min na tela e saiu sem log). Cada run que o iOS encerra (jetsam) deixa esse registro
sem_last_run_ios() {
    local f
    for f in last-run.ini last-run-2.ini last-run-3.ini last-run-4.ini last-run-5.ini last-run-6.ini last-run-7.ini last-run-8.ini; do   # GUI_RUN_LOGS 8
        limite 20 afcclient $(rede) -u "$UDID" --container "$BUNDLE" -- rm "Library/scarletnx/state/$f" >/dev/null 2>&1 || :
    done
}
LDV=com.jkcoxson.LocalDevVPN
ios_vpn() {
    local out t="$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" log="$HOME/Documents/ScarletNX/lab/lab/ios-ui/device/last.log"
    out=$(UDID=$UDID limite 180 "$t" "has|$LDV|Connected to|5" 2>&1)
    if grep -qiE 'Unable to Install|profile has expired|Missing test product' "$log" 2>/dev/null; then
        if grep -q 'profile has expired' "$log"; then
            IOS_PAROU="o runner de UI nao instala no iPhone: o perfil de provisionamento expirou (assine o runner de novo)"
        elif grep -q 'Missing test product' "$log"; then
            IOS_PAROU="o runner de UI nao esta no Mac (falta o Driver-Runner.app em lab/ios-ui/device/build-out): refaca o build-for-testing, ou use o modo 2 (sem senha)"
        else
            IOS_PAROU="o runner de UI nao instala no iPhone (veja $log)"
        fi
        return 2
    fi
    case $out in *"has Connected to yes"*) return 0 ;; esac
    # o pior Connect das 5 medicoes de 2026-10-30 levou 12 s: 6 s de espera e ate 10 s de checagem
    local tentativas=1
    while [ $tentativas -le 3 ]; do
        out=$(UDID=$UDID limite 180 "$t" "tapif|$LDV|Connect|3;wait|6;has|$LDV|Connected to|10" 2>&1)
        case $out in *"has Connected to yes"*) info "iPhone: o LocalDevVPN estava desligado, e o pipeline o ligou (tentativa $tentativas de 3)"; return 0 ;; esac
        [ $tentativas -lt 3 ] && info "iPhone: o LocalDevVPN nao conectou na tentativa $tentativas, tentando de novo..."
        tentativas=$((tentativas + 1))
    done
    IOS_PAROU="o LocalDevVPN esta desligado no iPhone, e o toque em Connect nao o ligou apos 3 tentativas. Ligue o LocalDevVPN e rode de novo"
    return 1
}

# confere_stikdebug: confere a validade do ultimo StikDebug assinado e reassina/instala se vencer antes de 1 dia (M1235)
confere_stikdebug() {
    [ -n "${_STIK_CONFERIDO:-}" ] && return 0
    [ -n "${SNX_IOS_LC:-}" ] || [ -n "${SNX_IOS_SEM_JIT:-}" ] && return 0
    local raiz="$HOME/Documents/ScarletNX/lab/lab/stikdebug-nightly-17b1e1d" app e t lim=$(( $(date +%s) + 86400 ))
    app=$(ls -1dt "$raiz"/signed-*/StikDebug.app 2>/dev/null | head -1)
    if [ -n "$app" ] && [ -f "$app/embedded.mobileprovision" ]; then
        e=$(security cms -D -i "$app/embedded.mobileprovision" 2>/dev/null | plutil -extract ExpirationDate raw -o - - 2>/dev/null)
        t=$(date -j -u -f '%Y-%m-%dT%H:%M:%SZ' "$e" +%s 2>/dev/null || echo 0)
        [ "$t" -ge "$lim" ] && { _STIK_CONFERIDO=1; return 0; }
    fi
    info "StikDebug ausente ou vencendo (${e:-sem perfil}); reassinando e instalando no iPhone..."
    sh "$HOME/Documents/ScarletNX/lab/iphone/reassina-stikdebug.sh" </dev/null || {
        erro "StikDebug: falha ao reassinar."
        [ -n "${RUNS_DIR:-}" ] && { mkdir -p "$RUNS_DIR"; printf '%s\n' "StikDebug: falha ao reassinar" > "$RUNS_DIR/.parou"; }
        return 1
    }
    app=$(ls -1dt "$raiz"/signed-*/StikDebug.app 2>/dev/null | head -1)
    [ -d "$app" ] && limite 300 xcrun devicectl device install app --device "$UDID" "$app" >/dev/null 2>&1 &&
        limite 60 xcrun devicectl device info apps --device "$UDID" --bundle-id "$STIK" 2>/dev/null | grep -q "$STIK" || {
        erro "StikDebug: falha ao instalar ou confirmar $STIK no iPhone."
        [ -n "${RUNS_DIR:-}" ] && { mkdir -p "$RUNS_DIR"; printf '%s\n' "StikDebug: falha ao instalar no iPhone" > "$RUNS_DIR/.parou"; }
        return 1
    }
    _STIK_CONFERIDO=1
    return 0
}
# confere_iphone: a conferencia do iPhone que falhou antes da rodada, ou nada. Como o testar-iphone.sh (2026-10-30): o
# erro 4016 do CoreDevice e um iPhone bloqueado, com a tela apagada ou fora do Wi-Fi, e a lista de apps sem o ScarletNX
# e um iPhone sem o app. O .app-ios diz se o app e o da base. Nunca para a rodada: o relatorio diz a conferencia
confere_iphone() {
    local apps espera tent=0
    # ate 3 tentativas, com esperas de 30 e 60 s entre elas: um iPhone bloqueado ou um Wi-Fi que acorda pode
    # perder uma so chamada (rodadas-ios/2026-11-12_231028). Sem info aqui: a saida da funcao e o texto da conferencia
    for espera in 30 60 120; do
        tent=$((tent + 1))
        apps=$(limite 30 xcrun devicectl device info apps --device "$UDID" 2>&1)
        [ -n "$apps" ] && break
        [ "$espera" -lt 120 ] && sleep "$espera"
    done
    if [ -z "$apps" ]; then
        echo "o iPhone nao respondeu ao devicectl em 30 s ($tent tentativas, com esperas de 30 e 60 s entre elas)"
    elif printf '%s' "$apps" | grep -qE 'error 4016|usage assertion|not connected|unavailable'; then
        echo "o iPhone nao responde (bloqueado, tela apagada ou fora do Wi-Fi)"
    elif ! printf '%s' "$apps" | grep -q "$BUNDLE"; then
        echo "o ScarletNX nao esta no iPhone"
    elif [ "$(cat "$RODADAS/.app-ios" 2>/dev/null)" != base ]; then
        echo "o app do iPhone nao e o da base ($(cat "$RODADAS/.app-ios" 2>/dev/null || echo 'sem marca'))"
    fi
    return 0
}
# espera_menu DIR SEGUNDOS: uma captura da tela do iPhone por segundo (DIR/shots), ate o menu do ScarletNX aparecer.
# O menu e bege (brilho medio acima de 150 numa reducao a 8x8), o StikDebug e preto (abaixo de 100). 0 quando apareceu
espera_menu() {
    local dir=$1 lim=$2 t0 n=0 f b ok_menu=0
    t0=$(date +%s)
    mkdir -p "$dir/shots"
    while [ $(( $(date +%s) - t0 )) -lt "$lim" ]; do
        n=$((n + 1))
        f=$dir/shots/menu-$(printf %03d $n).png
        if limite 60 xcrun devicectl device capture screenshot --device "$UDID" --destination "$f" >/dev/null 2>&1; then
            b=$(sips -z 8 8 -s format bmp "$f" --out "$f.bmp" >/dev/null 2>&1 && python3 -I -c "import sys
d=open(sys.argv[1],'rb').read();o=int.from_bytes(d[10:14],'little');p=d[o:];print(sum(p)//max(1,len(p)))" "$f.bmp")
            rm -f "$f.bmp"
            # duas capturas seguidas: em 2026-10-30 uma captura do meio da troca de app deu 164 (o menu deu 202)
            if [ "${b:-0}" -gt 150 ]; then
                ok_menu=$((ok_menu + 1))
                [ $ok_menu -ge 2 ] && { info "O menu do ScarletNX apareceu em $(( $(date +%s) - t0 )) s."; return 0; }
                continue
            fi
            ok_menu=0
        fi
        sleep 1
    done
    return 1
}
# sistema_da_run DIR: what iOS said about the run, as a [system] block at the end of DIR/game.log (sistema_ios.py), where
# the scan, memoria.py and the planner read it (Fernando, 2026-11-03: "atualize nosso script para pegar todos esses logs
# e dados"). It takes the MetricKit reports that the app wrote since the run started (crashes, hangs, CPU and disk
# exceptions with the call stack: iOS gives a crash at the next start of the app), and the app's error log. The system
# log (syslog.txt) and the JetsamEvent reports (jetsam/) come from jogar_com_toques
sistema_da_run() {
    local dir=$1 f desde
    # from 3 min before the run (.inicio comes after the launch, and the report of an earlier crash comes at the launch)
    desde=$(date -r $(( $(stat -f %m "$dir/.inicio" 2>/dev/null || date +%s) - 180 )) +%Y-%m-%d_%H%M%S)
    # o hospede do LiveContainer (teorias tipo app): a pasta dele no container do LiveContainer. O phone_get ja vai la
    local cont=$BUNDLE pre=""
    [ -n "${SNX_IOS_LC:-}" ] && cont=$LC_BUNDLE pre=$SNX_IOS_LC_DADOS/
    limite 60 afcclient $(rede) -u "$UDID" --container "$cont" -- ls "${pre}Documents/logs" 2>/dev/null | grep -E '^metrickit-[0-9_-]+\.json$' |
        while read -r f; do
            [[ "${f#metrickit-}" > "$desde" ]] || continue
            mkdir -p "$dir/metrickit"
            phone_get "Documents/logs/$f" "$dir/metrickit/$f" || :
        done
    phone_get Documents/logs/scarletnx-error.log "$dir/error.log" || :
    # SNX_PROC_NOME: the name of the game's process in the system log, the local nome of jogar_com_toques (scarletnx,
    # or livecontainer when the game runs in the LiveContainer)
    SNX_SIMBOLOS=$RODADAS-simbolos SNX_PROC_NOME=${nome:-scarletnx} python3 -I "$HERE/sistema_ios.py" "$dir" > "$dir/sistema.txt" 2> "$dir/sistema.err" || :
    [ -s "$dir/sistema.txt" ] && cat "$dir/sistema.txt" >> "$dir/game.log"
    return 0
}
# para_apps_ios: fecha o ScarletNX, o LiveContainer (o app estatico como hospede, teorias tipo app, 2026-11-06) e o
# StikDebug antes de uma run, e confere por ate 30 s que nenhum app do jogo ficou vivo. Dois apps do jogo juntos dividem
# a memoria e o calor do iPhone, e a run media os dois. Volta 1 com um app do jogo vivo. Uma lista vazia e um devicectl
# que nao respondeu, nao um app vivo
para_apps_ios() {
    local lista p pid i vivo
    for i in 1 2 3 4 5 6; do
        [ "$i" -gt 1 ] && sleep 5
        lista=$(limite 30 xcrun devicectl device info processes --device "$UDID" 2>/dev/null)
        [ -n "$lista" ] || return 0
        vivo=""; printf '%s' "$lista" | grep -qi -E 'scarletnx\.app/scarletnx|livecontainer\.app/' && vivo=1
        [ "$i" -gt 1 ] && [ -z "$vivo" ] && return 0
        # a primeira volta fecha tambem o StikDebug antes do ScarletNX (se o StikDebug estiver segurando o JIT/debugserver,
        # o devicectl nao consegue matar o ScarletNX enquanto o StikDebug nao sair)
        for p in 'StikDebug.app' 'ScarletNX.app/scarletnx' 'LiveContainer.app/'; do
            pid=$(printf '%s' "$lista" | awk -v p="$p" 'index(tolower($0), tolower(p)) {print $1; exit}')
            [ -n "$pid" ] && limite 30 xcrun devicectl device process terminate --device "$UDID" --pid "$pid" >/dev/null 2>&1 || :
        done
        [ -z "$vivo" ] && return 0
    done
    return 1
}

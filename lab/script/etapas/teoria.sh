# etapas/teoria.sh: the theory pass of option 7 (Fernando, 2026-11-05). snx-etapas.sh sources this file after
# etapas/pr.sh. It is not a program: run testar-teorias.sh, which takes the pass lock and calls
#   snx-etapas.sh --teoria NOME JOGO RES
# Each variant of teorias/NOME.txt (teorias.py) runs on TARGET (ios or macos), with the runs alternated (v0 v1 v2 v0 v1
# v2...), so that the heat and the battery do not favor the first variants. Each run gets RES/<variant>/rN/medidas.json,
# and the end writes RES/RELATORIO.md. A recompile theory recompiles each variant one time, the base too, at the start.
# The base state (the game code of the Mac, the code and the ini of the game on the iPhone) always comes back: the EXIT
# and signal traps here, and pendencias() at the start of the next pass after a kill -9 (the markers below).
# M669: o SNX_ABI de uma arvore. Um so lugar para a conta, usado pelas duas checagens do patch (teo_app_runtime e a base).
abi_de() { sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p' "$1/src/common/cpu/aarch64/cpu.h"; }

TEO_MAC_MARCA=$HERE/testes/.teoria-mac           # "<id> <the copy of the base folder>"
TEO_IOS_MARCA=$HERE/rodadas-ios/.teoria-pendente # "<id> <the folder with the code and the ini of the phone>"
TEO_IOS_RT_MARCA=$HERE/rodadas-ios/.teoria-runtime # tipo runtime on the iPhone: the app of a variant is on the phone
# tipo app (2026-11-06): line 1 the base app (rodadas-ios/.app-ios-pasta), line 2 the app on the iPhone now
TEO_APP_MARCA=$HERE/rodadas-ios/.teoria-app
teo_save_sv="${LAB_HOME:-$HOME/Documents/ScarletNX/lab/home}/Library/Application Support/scarletnx/save"
LC_BUNDLE=com.kdt.livecontainer.${TEAM:-}        # LiveContainer, which runs the static app as a guest

# teo_lc_liga GUEST: phone_put and phone_get go to the guest folder GUEST in the container of LiveContainer, for the
# runs of modo=livecontainer. ~/Documents/ScarletNX/lab/iphone is read-only, so the two functions get a wrapper here. A read that
# fails takes the HTTP copy of the log (sink_copy), whose name has no guest folder. Nothing when it is already on
teo_lc_liga() {
    declare -F teo_put_orig > /dev/null && return 0
    eval "teo_put_orig() $(declare -f phone_put | tail -n +2)"
    eval "teo_get_orig() $(declare -f phone_get | tail -n +2)"
    TEO_LC_DADOS=$1
    phone_put() { BUNDLE=$LC_BUNDLE teo_put_orig "$1" "$TEO_LC_DADOS/$2"; }
    phone_get() { BUNDLE=$LC_BUNDLE teo_get_orig "$TEO_LC_DADOS/$1" "$2" || sink_copy "$1" "$2"; }
    export SNX_IOS_LC=1 SNX_IOS_LC_DADOS=$1
}
# teo_lc_solta: the two functions of before. Nothing when the redirect is off (also in a new shell after a kill -9)
teo_lc_solta() {
    declare -F teo_put_orig > /dev/null || return 0
    eval "phone_put() $(declare -f teo_put_orig | tail -n +2)"
    eval "phone_get() $(declare -f teo_get_orig | tail -n +2)"
    unset -f teo_put_orig teo_get_orig
    unset SNX_IOS_LC SNX_IOS_LC_DADOS TEO_LC_DADOS
}
# teo_lc_guest: the data folder of the ScarletNX guest in LiveContainer (Documents/Data/Application/<UUID>), the one
# folder there that has Library/scarletnx. Nothing and 1 when there is no such folder or more than one
teo_lc_guest() {
    local d n=0 g=""
    for d in $(limite 60 afcclient $(rede) -u "$UDID" --container "$LC_BUNDLE" -- ls Documents/Data/Application 2> /dev/null |
        grep -E '^[0-9A-Fa-f-]{36}$'); do
        limite 60 afcclient $(rede) -u "$UDID" --container "$LC_BUNDLE" -- ls "Documents/Data/Application/$d/Library/scarletnx" 2> /dev/null |
            grep -q -x -E 'config|state' && { n=$((n + 1)); g=Documents/Data/Application/$d; }
    done
    [ "$n" = 1 ] && printf '%s\n' "$g"
}
teo_marca_app() { printf '%s\n%s\n' "$1" "$2" > "$TEO_APP_MARCA.tmp" && mv "$TEO_APP_MARCA.tmp" "$TEO_APP_MARCA"; }
# teo_instala APP: the signed app folder APP on the iPhone, 300 s at most. The output goes to the pass folder
teo_instala() {
    info "Teoria: instalando $1 no iPhone..."
    printf '== %s %s\n' "$(date +%H:%M:%S)" "$1" >> "${TEO_RES:-$HERE/rodadas-ios}/instalacoes.txt"
    limite 300 xcrun devicectl device install app --device "$UDID" "$1" >> "${TEO_RES:-$HERE/rodadas-ios}/instalacoes.txt" 2>&1
}
# teo_validade APP FIM: 1 when the profile of the signed app folder APP ends before the epoch FIM (a free profile
# lasts 7 days)
teo_validade() {
    local e t
    e=$(security cms -D -i "$1/embedded.mobileprovision" 2> /dev/null | plutil -extract ExpirationDate raw -o - - 2> /dev/null)
    t=$(date -j -u -f '%Y-%m-%dT%H:%M:%SZ' "$e" +%s 2> /dev/null) || { erro "Teoria: nao li a validade de $1."; return 1; }
    [ "$t" -ge "$2" ] || { erro "Teoria: a assinatura de $1 vence em $e, antes do fim da passada. Assine o app de novo."; return 1; }
}
# teo_app_checa GID SEGUNDOS: the checks of a tipo app pass, before the first run. It sets TEO_APP_BASE, TEO_APP_JIT,
# TEO_APP_EST and TEO_LC_GUEST
teo_app_checa() {
    local gid=$1 fim m f
    [ "$TARGET" = ios ] || { erro "Teoria: o tipo app roda so no iPhone, nao em $TARGET."; return 1; }
    TEO_APP_BASE=$(cat "$RODADAS/.app-ios-pasta" 2> /dev/null)
    [ -d "$TEO_APP_BASE" ] || {
        erro "Teoria: nao sei qual app e o da base ($RODADAS/.app-ios-pasta). Uma passada do iPhone escreve o arquivo. Se o app do iPhone e o de JIT mais novo, rode:"
        erro "  ls -1dt ~/Documents/ScarletNX/lab/ios-signed/*/scarletnx.app | head -1 > $RODADAS/.app-ios-pasta"
        return 1; }
    TEO_APP_JIT=$(ls -1dt "$HOME"/Documents/ScarletNX/lab/ios-signed/*/scarletnx.app 2> /dev/null | head -1)
    TEO_APP_EST=$(ls -1dt "$HOME"/Documents/ScarletNX/lab/ios-signed-static/*/scarletnx.app 2> /dev/null | head -1)
    fim=$(( $(date +%s) + ${#TEO_MODOS[@]} * TEO_CORRIDAS * ($2 + 150) + 1800 ))   # the runs, their waits, the installs
    teo_validade "$TEO_APP_BASE" "$fim" || return 1
    for m in "${TEO_MODOS[@]}"; do
        case $m in
        jit) f=$TEO_APP_JIT ;;
        estatico) f=$TEO_APP_EST ;;
        *) continue ;;
        esac
        [ -n "$f" ] && [ -d "$f" ] || { erro "Teoria: sem o app do modo $m (~/Documents/ScarletNX/lab/ios-signed$([ "$m" = estatico ] && echo -static)/*/scarletnx.app)."; return 1; }
        teo_validade "$f" "$fim" || return 1
    done
    case " ${TEO_MODOS[*]} " in *" livecontainer "*) ;; *) return 0 ;; esac
    limite 60 xcrun devicectl device info apps --device "$UDID" --bundle-id "$LC_BUNDLE" 2> /dev/null | grep -q "$LC_BUNDLE" ||
        { erro "Teoria: o LiveContainer ($LC_BUNDLE) nao esta no iPhone."; return 1; }
    TEO_LC_GUEST=$(teo_lc_guest) ||
        { erro "Teoria: nao achei uma pasta so do ScarletNX dentro do LiveContainer (Documents/Data/Application/*/Library/scarletnx)."; return 1; }
    limite 60 afcclient $(rede) -u "$UDID" --container "$LC_BUNDLE" -- ls "$TEO_LC_GUEST/Documents/recompiled/$gid" 2> /dev/null | grep -q -x "$gid.ini" ||
        { erro "Teoria: o jogo $gid nao esta no ScarletNX do LiveContainer ($TEO_LC_GUEST/Documents/recompiled/$gid)."; return 1; }
}
# teo_app_poe MODO: the app of the mode on the iPhone, and the variables of jogar_com_toques. All modes open with no
# UI driver: with LiveContainer installed, the free profile has no slot for it. The guest is a static app, so it gets
# SNX_IOS_SEM_JIT too (the missed code goes to the hints). 1 when an install fails
teo_app_poe() {
    local app
    unset SNX_IOS_SEM_JIT
    export SNX_IOS_SEM_SENHA=1
    case $1 in
    livecontainer) export SNX_IOS_SEM_JIT=1; teo_lc_liga "$TEO_LC_GUEST"; return 0 ;;
    estatico) export SNX_IOS_SEM_JIT=1; app=$TEO_APP_EST ;;
    *) app=$TEO_APP_JIT ;;
    esac
    [ "$app" = "$(sed -n 2p "$TEO_APP_MARCA" 2> /dev/null)" ] && return 0
    echo teste > "$RODADAS/.app-ios"
    # "?" during the install: after a kill -9 in it, the restore does not know the app, and installs the base
    teo_marca_app "$(sed -n 1p "$TEO_APP_MARCA")" "?"
    teo_instala "$app" || return 1
    teo_marca_app "$(sed -n 1p "$TEO_APP_MARCA")" "$app"
}

# teo_restaura: the base state back, from the markers. The Mac marker on any target (it is local), the iPhone marker
# only on an iPhone pass (it needs the phone)
teo_restaura() {
    local id bk g base atual
    # save: novo puts the lab's save back (the runs' own saves go)
    if [ -n "${teo_save_sv:-}" ] && [ -d "$teo_save_sv.teoria-guardado" ]; then
        rm -rf "$teo_save_sv" && mv "$teo_save_sv.teoria-guardado" "$teo_save_sv"
    fi
    teo_lc_solta   # first: the restores below write to the normal app
    if [ -s "$TEO_MAC_MARCA" ]; then
        read -r id bk < "$TEO_MAC_MARCA"
        g=$DATA/recompiled/$id
        if [ -d "$bk" ]; then
            rm -rf "$g.teoria-variante"
            { [ ! -d "$g" ] || mv "$g" "$g.teoria-variante"; } && mv "$bk" "$g" && rm -f "$TEO_MAC_MARCA" &&
                rm -rf "$g.teoria-variante" && info "Teoria: o codigo de $id no Mac voltou ao da base."
        else
            erro "Teoria: a copia da base de $id ($bk) sumiu. O codigo do Mac pode ser o de uma variante: recompile o jogo."
            rm -f "$TEO_MAC_MARCA"
        fi
    fi
    if [ "$TARGET" = ios ] && [ -s "$TEO_IOS_MARCA" ]; then
        read -r id bk < "$TEO_IOS_MARCA"
        if phone_put "$bk/code.snxobj" "Documents/recompiled/$id/${id}_code.snxobj" &&
            phone_put "$bk/game.ini" "Documents/recompiled/$id/$id.ini"; then
            rm -f "$TEO_IOS_MARCA"; info "Teoria: o codigo e o ini de $id no iPhone voltaram aos de antes."
        else
            erro "Teoria: o codigo de $id no iPhone ainda e o de uma variante. A proxima passada do iPhone tenta de novo ($bk)."
        fi
    fi
    # tipo app: the base app back. With .app-ios = base, a later pass of the pipeline installed its own base, and the
    # marker is old. A failed install keeps the marker for the next iPhone pass
    if [ "$TARGET" = ios ] && [ -s "$TEO_APP_MARCA" ]; then
        base=$(sed -n 1p "$TEO_APP_MARCA") atual=$(sed -n 2p "$TEO_APP_MARCA")
        if [ "$(cat "$RODADAS/.app-ios" 2> /dev/null)" = base ]; then
            rm -f "$TEO_APP_MARCA"
        elif [ "$atual" = "$base" ] || teo_instala "$base"; then
            echo base > "$RODADAS/.app-ios"; rm -f "$TEO_APP_MARCA"; info "Teoria: o app da base voltou ao iPhone ($base)."
        else
            teo_marca_app "$base" "?"
            erro "Teoria: o app da base nao voltou ao iPhone ($base). A proxima passada do iPhone tenta de novo."
        fi
    fi
    [ "$TARGET" = ios ] && exp_restaura
    # tipo runtime on the iPhone: the app of the last variant stays on the phone. The mark tells the next pass of the
    # iPhone to install the app of its base (confere_iphone, testar-iphone.sh)
    if [ "$TARGET" = ios ] && [ -n "${TEO_IOS_RT_MARCA:-}" ] && [ -e "$TEO_IOS_RT_MARCA" ]; then
        echo desconhecido > "$RODADAS/.app-ios"
        rm -f "$TEO_IOS_RT_MARCA"
        info "Teoria: o app de uma variante ficou no iPhone. A proxima passada do iPhone instala o da base."
    fi
    # tipo runtime: a wt-test volta limpa, na base (a proxima passada faz o checkout dela)
    [ -n "${TEO_TESTE_SUJO:-}" ] && limpa_teste && TEO_TESTE_SUJO=""
    return 0
}

# teo_build_runtime PASTA ITENS...: tipo runtime, o runtime de macOS da base (SRC) mais os patch:NOME dos ITENS, na
# wt-test desta plataforma (a trava da teoria e a das passadas, entao nenhuma passada usa a wt-test agora). O binario fica
# em PASTA/scarletnx. O ABI do patch tem de ser o do jogo. So um pcs:ENDERECOS recompila o jogo (teo_recompila_pcs)
teo_build_runtime() {
    local pasta=$1 kv abi
    shift
    TEO_TESTE_SUJO=1
    limpa_teste && git -C "$TESTE" checkout -q --detach "${TEO_BASE:-$(git -C "$SRC" rev-parse HEAD)}" ||
        { erro "Teoria: nao pus a wt-test ($TESTE) na base."; return 1; }
    for kv in "$@"; do
        case $kv in
        patch:*)
            git -C "$TESTE" apply --recount "$HERE/teorias/patches/${kv#patch:}.patch" 2>> "$pasta/patch.txt" ||
                { erro "Teoria: o ${kv#patch:}.patch nao aplica na base ($pasta/patch.txt)."; return 1; } ;;
        pcs:*)   # o gancho da etapa 6d: o runtime loga os registradores antes de cada endereco (o recompile vem depois)
            git -C "$TESTE" apply --recount "$(probe_patch pcs-at)" 2>> "$pasta/patch.txt" ||
                { erro "Teoria: o pcs-at.patch nao aplica na base ($pasta/patch.txt)."; return 1; } ;;
        esac
    done
    abi=$(abi_de "$TESTE")
    [ "$abi" = "$abi_src" ] || { erro "Teoria: o patch muda o SNX_ABI ($abi_src para $abi). Isso pede o tipo recompile."; return 1; }
    wait_machine_free
    (cd "$TESTE" && antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/macos" && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" > /dev/null &&
        nice -n 10 cmake --build --preset macos --parallel "$JOBS") > "$pasta/build.txt" 2>&1 < /dev/null ||
        { erro "Teoria: o build de $* falhou ($pasta/build.txt)."; return 1; }
    cp -c "$TESTE/build/macos/scarletnx" "$pasta/scarletnx" || { erro "Teoria: nao guardei o runtime de $*."; return 1; }
}

# teo_diff_ios PASTA ITENS...: tipo runtime on the iPhone (2026-11-06), the patch:NOME of the ITENS on the base
# (TEO_BASE, or the HEAD of SRC), as one diff in PASTA/variante.diff. No build here: each install builds the no-JIT app
# of the diff (teo_app_runtime). A patch that changes the SNX_ABI is refused, because all variants run the same game code
teo_diff_ios() {
    local pasta=$1 kv abi
    shift
    TEO_TESTE_SUJO=1
    limpa_teste && git -C "$TESTE" checkout -q --detach "${TEO_BASE:-$(git -C "$SRC" rev-parse HEAD)}" ||
        { erro "Teoria: nao pus a wt-test ($TESTE) na base."; return 1; }
    abi_src=$(abi_de "$TESTE")
    for kv in "$@"; do
        case $kv in
        patch:*)
            git -C "$TESTE" apply --recount "$HERE/teorias/patches/${kv#patch:}.patch" 2>> "$pasta/patch.txt" ||
                { erro "Teoria: o ${kv#patch:}.patch nao aplica na base ($pasta/patch.txt)."; return 1; } ;;
        esac
    done
    abi=$(abi_de "$TESTE")
    [ "$abi" = "$abi_src" ] || { erro "Teoria: o patch muda o SNX_ABI ($abi_src para $abi). Isso pede o tipo recompile."; return 1; }
    git -C "$TESTE" diff > "$pasta/variante.diff"
    limpa_teste
}
# teo_app_runtime PASTA LOG: the no-JIT app of PASTA/variante.diff on the base, with the probes of the passes, on the
# iPhone (instala_base_ios). The first install recompiles the game with the base, the next ones keep that code
teo_app_runtime() {
    local pasta=$1 log=$2 rc=0
    limpa_teste && git -C "$TESTE" checkout -q --detach "${TEO_BASE:-$(git -C "$SRC" rev-parse HEAD)}" ||
        { erro "Teoria: nao pus a wt-test ($TESTE) na base."; return 1; }
    wait_machine_free
    # SRC=TESTE: check_compile.py reads the generated headers of SRC, and a base newer than the wt-main has other ones
    SNX_IOS_SEM_JIT=1 SNX_IOS_NO_RECOMPILE=${TEO_RT_NOREC:-} SRC=$TESTE instala_base_ios "$TESTE" "$pasta/variante.diff" \
        > "$log" 2>&1 || rc=1
    cp "$RODADAS/base-instalada.txt" "${log%.txt}-base.txt" 2>/dev/null
    : > "$TEO_IOS_RT_MARCA"
    echo desconhecido > "$RODADAS/.app-ios"
    [ $rc -eq 0 ] && TEO_RT_NOREC=1
    return $rc
}

# teo_ini_ios GID SEGUNDOS KV...: one iPhone run with the keys in the game ini, and the ini of before after it
# (exp_joga_ios). The dated backup and the warning about the global settings.ini, as experimentos_da_falha does
teo_ini_ios() {
    local gid=$1 secs=$2 remoto tmp bk kv filtro="" chave
    shift 2
    remoto="Library/scarletnx/config/recompiled/$gid/$gid.ini"
    tmp=$(mktemp -d)
    phone_get "$remoto" "$tmp/orig" || { erro "Nao li o ini do jogo no iPhone ($remoto)."; rm -rf "$tmp"; return 1; }
    mkdir -p "$HOME/Documents/ScarletNX/lab/iphone/ini-backups"
    bk=$HOME/Documents/ScarletNX/lab/iphone/ini-backups/$(date +%Y-%m-%d_%H%M%S)-$gid-teoria.ini
    cp "$tmp/orig" "$bk"
    for kv in "$@"; do filtro="$filtro|${kv%%=*}"; done
    { grep -v -E "^[[:space:]]*(${filtro#|})[[:space:]]*=" "$tmp/orig"; printf '%s\n' "$@"; } > "$tmp/novo"
    if phone_get "Library/scarletnx/config/settings.ini" "$tmp/global" 2>/dev/null; then
        for kv in "$@"; do
            chave=${kv%%=*}
            grep -qE "^[[:space:]]*$chave[[:space:]]*=" "$tmp/global" &&
                printf -- '- o settings.ini global tambem tem %s, e ele vence o ini do jogo\n' "$chave" >> "$TEO_RES/avisos.txt"
        done
    fi
    exp_joga_ios "$remoto" "$tmp/novo" "$bk" "$gid" "$secs"
    rm -rf "$tmp"
}

# teo_guarda_base_mac GID: copia a pasta do jogo de macOS ($g) para $g.teoria-base, uma vez, e grava a marca. Usa $g.
# M669: antes estava dentro de teo_recompila_pcs
teo_guarda_base_mac() {
    local gid=$1
    if [ ! -s "$TEO_MAC_MARCA" ]; then
        [ -f "$g/${gid}_code.so" ] || { erro "Teoria: sem o jogo de macOS em $g. Rode o jogo uma vez no Mac antes."; return 1; }
        rm -rf "$g.teoria-base"
        cp -cR "$g" "$g.teoria-base" || { erro "Teoria: nao copiei a base de $g."; return 1; }
        printf '%s %s\n' "$gid" "$g.teoria-base" > "$TEO_MAC_MARCA"
    fi
}

# teo_recompila_pcs PASTA GID ENDERECOS: tipo runtime com pcs: (2026-11-06), o jogo recompilado com o gancho da etapa
# 6d (SNX_PROBE_PCS) a partir da wt-test, que ja tem o pcs-at.patch. O codigo fica em PASTA/code. A base do Mac fica
# antes em $g.teoria-base, com a marca TEO_MAC_MARCA: teo_restaura devolve o codigo sem o gancho no fim
teo_recompila_pcs() {
    local pasta=$1 gid=$2 pcs=$3
    teo_guarda_base_mac "$gid" || return 1
    wait_machine_free; antes_de_pesar "a recompilacao"
    info "Teoria: recompilando $gid com o gancho em $pcs (de 4 a 60 minutos)..."
    (SRC=$TESTE SNX_PROBE_PCS=$pcs nice -n 10 "$HERE/recompila-mac.sh" "$gid") > "$pasta/recompile.txt" 2>&1 < /dev/null ||
        { erro "Teoria: o recompile com o gancho falhou ($pasta/recompile.txt)."; return 1; }
    grep -q 'SNX_PROBE_PCS has' "$pasta/recompile.txt" || { erro "Teoria: o recompilador nao leu o SNX_PROBE_PCS ($pasta/recompile.txt)."; return 1; }
    rm -rf "$pasta/code"; cp -cR "$g" "$pasta/code" || { erro "Teoria: nao guardei o codigo com o gancho."; return 1; }
}


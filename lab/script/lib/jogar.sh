# jogar-core.sh (parte 1)
# lib/jogar.sh: the game runs on the iPhone, the simulator and the Mac, with the touches. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# jogar_mac TITLE_ID SEGUNDOS RUNTIME [--k=v...]: roda o jogo neste Mac com o runtime RUNTIME (o build/macos/scarletnx
# do main ou da wt-test) e devolve o runtime de antes no fim. Um codigo de jogo de outro SNX_ABI e recompilado antes
# (recompile-macos.sh). O log vai para uma pasta nova de ~/Documents/ScarletNX/lab/iphone/runs/<data>-<id>-mac/game.log.
# chaves_apple: as chaves de toda run no Mac, no iPhone e no simulador, uma "Secao.chave=valor" por linha. Fernando,
# 2026-12-17: sem audio (SNX_VOLUME, 0) e so o renderer Metal (SNX_METAL, 1; 0 volta ao Vulkan)
chaves_apple() { printf '%s\n' "Audio.volume=${SNX_VOLUME:-0}" "Performance.metal_renderer=${SNX_METAL:-1}"; }
# Sem relacao com desempenho: fps_limit=15, porque o jogo e o LLM local juntos travam o Mac (Fernando, 2026-10-30). O alvo de desempenho roda sem limite, --fps_limit=0 (Fernando, 2026-10-30).
# jogar_local TITLE_ID SEGUNDOS RAIZ [--k=v...]: o jogo neste Mac (TARGET=macos, o runtime RAIZ/build/macos) ou no
# simulador de iOS (TARGET=sim, o app compilado da RAIZ)
# JOGO_DIR: jogar_mac, jogar_sim e jogar_com_toques exportam a pasta da run que criaram, ou vazio quando pararam antes
# dela. Quem chama le a pasta dali, e nao pela mais nova de runs/ (o macOS e o Switch 2 usam o mesmo sufixo -mac)
# M1305 (Fernando, 2026-11-25: "sempre rode com o ABI mais recente"): o codigo do jogo e velho quando os arquivos do
# ABI mudaram desde o commit de onde ele saiu, tambem com o mesmo SNX_ABI. O CLAUDE.md diz que o runtime roda esse
# codigo velho sem aviso. Os arquivos sao os do CLAUDE.md (codegen.c, o decoder, loader.c, o backend e aarch64/), e
# as mudancas sem commit neles contam (os patches da base): o sha delas fica em built-diff.txt, ao lado do
# built-from.txt, que outros scripts leem como uma linha so
CODIGO_ARQS=(src/common/cpu src/nx/loader)
# codigo_carimba PASTA ARVORE: grava em PASTA de qual commit e de quais mudancas sem commit da ARVORE o codigo saiu
codigo_carimba() {
    git -C "$2" rev-parse HEAD > "$1/built-from.txt" &&
        git -C "$2" diff HEAD -- "${CODIGO_ARQS[@]}" | shasum | cut -c1-40 > "$1/built-diff.txt"
}
# codigo_velho PASTA ARVORE: 0 quando o codigo de PASTA nao e o dos arquivos do ABI da ARVORE agora (sem carimbo, um
# commit que o git nao conhece, ou um arquivo do ABI diferente)
codigo_velho() {
    local from dif
    from=$(head -1 "$1/built-from.txt" 2>/dev/null)
    [ -n "$from" ] || return 0
    git -C "$2" diff --quiet "$from" HEAD -- "${CODIGO_ARQS[@]}" 2>/dev/null || return 0
    dif=$(git -C "$2" diff HEAD -- "${CODIGO_ARQS[@]}" | shasum | cut -c1-40)
    # sem built-diff.txt (um pack do recompile-ios.sh, que grava so o commit): o codigo saiu de uma arvore sem mudancas
    [ "$dif" = "$(cat "$1/built-diff.txt" 2>/dev/null || printf '' | shasum | cut -c1-40)" ] && return 1
    return 0
}
# sem_save ID: o exploratorio comeca sempre sem save (Fernando, 2026-11-10). Os saves do jogo na pasta de dados (o
# layout global, save/user.*/ID, e o de cada jogo, recompiled/ID/ID_data/save) vao para save-explora/ID/<data e hora>/.
# Ficam o primeiro guardado (o save de antes do exploratorio) e os 3 mais novos. Os outros sao saves do proprio
# exploratorio, e saem
sem_save() {
    local id=$1 base=$DATA/save-explora/$1 dest s n=0 d keep
    dest=$base/$(date +%Y-%m-%d_%H%M%S)
    while [ -e "$dest" ]; do n=$((n + 1)); dest=$base/$(date +%Y-%m-%d_%H%M%S)_$n; done   # 2 execucoes num segundo
    n=0
    for s in "$DATA"/save/user.*/"$id" "$DATA"/save/user.*/"$id".version "$DATA/recompiled/$id/${id}_data/save"; do
        [ -e "$s" ] || continue
        [ -d "$s" ] && [ -z "$(ls -A "$s" 2>/dev/null)" ] && continue   # uma pasta vazia nao e save
        mkdir -p "$dest/$(basename "$(dirname "$s")")" && mv "$s" "$dest/$(basename "$(dirname "$s")")/" && n=$((n + 1))
    done
    [ "$n" -gt 0 ] && info "Exploratorio: o jogo comeca sem save. Os saves de $id foram para $dest"
    [ -d "$base" ] || return 0
    keep=" $(ls -1 "$base" | head -1) $(ls -1 "$base" | tail -3 | tr '\n' ' ')"
    for d in $(ls -1 "$base"); do
        case $keep in *" $d "*) ;; *) [ -n "$d" ] && rm -rf "${base:?}/$d" ;; esac
    done
}
jogar_local() {
    local gid=$1 secs=$2 raiz=$3
    shift 3
    if [ "$TARGET" = sim ]; then jogar_sim "$gid" "$secs" "$raiz"
    else jogar_mac "$gid" "$secs" "$raiz/build/macos/scarletnx" "$@"; fi
}
# jogar_sim TITLE_ID SEGUNDOS RAIZ: o jogo no simulador de iOS do lab (~/Documents/ScarletNX/lab/sims, um iPhone 14 Pro), com o app
# compilado do commit da RAIZ mais o diff dela (wt-main, ou a wt-test com o patch e os diagnosticos). O app e
# compilado em ~/Documents/ScarletNX/lab/wt-sim, com o _autorun-ios.patch: o jogo abre sozinho. O jogo vem do pack de iOS
# (recompile-ios.sh, em ~/Documents/ScarletNX/lab/packs-ios), copiado para o app do simulador. Limites do simulador (2026-10): o Metal
# nao desenha drawIndexed com base vertex diferente de 0 (tela preta) e os_proc_available_memory() devolve 0. O log
# vale para falhas e avisos, nao para a imagem nem para o fps
SIMSET=$HOME/Documents/ScarletNX/lab/sims
SIMDEV=${SIMDEV:-FD136049-3EC7-4BED-8B54-58D0ECD39AD7}
SIMAPP_ID=org.scarletnx
WTSIM=$HOME/Documents/ScarletNX/lab/wt-sim
simlab() { xcrun simctl ${SIMSET:+--set "$SIMSET"} "$@"; }
# o simulador dos toques (2026-11-01): o snx-iPhone14Pro do conjunto padrao do Xcode. O xcodebuild (e o XCUITest que
# toca na tela) nao enxerga o conjunto do lab (~/Documents/ScarletNX/lab/sims)
SIMPLAY_DEV=${SIMPLAY_DEV:-18ECF6D7-933C-4C6A-A5F6-C45FE19CC16D}
UITEST=$HOME/Documents/ScarletNX/lab/lab/ios-ui
# espera_enter TEXTO CAPTURA: o modo "Eu jogo" espera o Enter da pessoa. A cada 5 s roda CAPTURA (um comando com eval,
# que ve $n, o numero da captura, e $dir/shots). O Ctrl+Esc nao le este Enter (parar_pausa)
espera_enter() {
    local n=0 rc
    mkdir -p "$dir/shots"
    { : < /dev/tty; } 2>/dev/null || { aviso "Sem terminal para o Enter: a execucao acaba agora."; return 0; }
    info "$1"
    parar_pausa
    while true; do
        read -r -t 5 _ < /dev/tty; rc=$?
        [ "$rc" -gt 128 ] || break   # mais de 128: os 5 s passaram. 0 e o Enter, 1 e o fim da entrada (Ctrl+D)
        eval "$2" >/dev/null 2>&1 || :
        n=$((n + 1))
    done
    parar_volta
}

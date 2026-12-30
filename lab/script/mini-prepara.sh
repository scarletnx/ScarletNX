# mini-prepara.sh: mini-pr.sh sources this file on the mini-server before a test. It makes again what a test needs, when
# it is missing (Fernando, 2026-12-17: the lab of the mini-server was gone): the image snx-play (mini/Dockerfile),
# prod.keys in the data folder, and the extracted Z-A. The repo src/main comes from pr_mini (git init and a push of the
# main of the Mac). Each step is skipped when its result is there. It writes the steps to $R/prepara.log
prepara() {
    local dumps=$HOME/media/downloads/Switch z base upd
    mkdir -p "$R/data/.switch" "$P"
    if ! docker image inspect snx-play > /dev/null 2>&1; then
        echo "== $(date +%H:%M) a imagem snx-play (mini/Dockerfile)" >> "$R/prepara.log"
        docker build -t snx-play "$R/docker" >> "$R/prepara.log" 2>&1 || return 1
    fi
    [ -s "$R/data/.switch/prod.keys" ] || { cp "$dumps/prod.keys" "$R/data/.switch/prod.keys" && chmod 600 "$R/data/.switch/prod.keys"; } || return 1
    [ -d "$WORK/exefs" ] && return 0
    z=$(ls -d "$dumps"/*Z-A*/ 2>/dev/null | head -1)
    base=$(ls "$z"*"[${ID}][v0]"*.nsp 2>/dev/null | head -1)
    upd=$(ls "$z"*"[${ID%000}800]"*.nsp 2>/dev/null | sort -V | tail -1)
    [ -f "$base" ] || { echo "sem o dump base do $ID em $z" >> "$R/prepara.log"; return 1; }
    echo "== $(date +%H:%M) o build e a extracao do $ID (${upd:+com a atualizacao})" >> "$R/prepara.log"
    build "$R/prepara-build.txt" || return 1
    DUMPS=$z box "$T" "./build/scarletnx -x '/dumps/${base##*/}' ${upd:+--update '/dumps/${upd##*/}'} --out $WORK" >> "$R/prepara.log" 2>&1
}

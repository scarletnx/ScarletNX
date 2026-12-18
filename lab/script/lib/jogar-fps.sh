# jogar-fps.sh (parte 5)
fps_do() { grep -aoE 'perf: [0-9.]+' "$1" 2>/dev/null | awk '{s+=$2; n++} END{if(n) printf "%.1f", s/n}'; }
# fps_quedas LOG PISO [ARQ]: as quedas do log, das linhas da probe _frame-time (uma por janela de 1 s, plano
# explora-60fps 1.3). Uma janela abaixo de PISO fps conta round(segundos da janela) quedas: uma parada de 3 s sao 3. Os
# primeiros 60 s ficam de fora (o boot e o menu). ARQ recebe uma linha por janela com queda: o segundo, o tamanho e o
# frame mais lento com as esperas dele. Sem linha da probe, a saida e vazia: o log nao mede as quedas
fps_quedas() {
    awk -v piso="$2" -v arq="${3:-/dev/null}" '
        /\] probe: frame-time .* In the last [0-9.]+ ms: [0-9]+ frames/ {
            t = $0; sub(/^\[ */, "", t); sub(/\].*/, "", t)
            w = $0; sub(/.* In the last /, "", w); f = w; sub(/ ms:.*/, "", w); sub(/^[0-9.]+ ms: /, "", f); sub(/ frames.*/, "", f)
            n++; ws = w / 1000
            if (ws <= 0 || t - ws < 60 || f / ws >= piso) next
            q = int(ws + 0.5); tot += q
            s = $0; sub(/^.*probe: frame-time /, "", s); sub(/\. In the last .*/, "", s)
            printf "at %.0f s: %d s under %s fps (%d frames in %.0f ms), the slowest frame %s\n", t - ws, q, piso, f, w, s > arq
        }
        END { if (n) print tot + 0 }' "$1" 2>/dev/null
}
# fps_piso ID: o piso do fps: 60 fps nos alvos do Mac e do iPhone. A meta e 120, e uma queda abaixo de 60 conta (Fernando, 2026-11-13; antes 45 e 25). fps-alvo/<id>-<alvo>.txt
# (um numero) da outro piso a um jogo
fps_piso() {
    local p=""
    [ -s "$HERE/fps-alvo/$1-$TARGET.txt" ] && p=$(grep -m1 -oE '^[0-9]+(\.[0-9]+)?' "$HERE/fps-alvo/$1-$TARGET.txt")
    printf '%s\n' "${p:-60}"
}
# mediana N...: a mediana dos numeros (o do meio, o menor dos dois do meio), ou vazio sem numero
mediana() { printf '%s\n' "$@" | grep -E '^[0-9.]+$' | sort -n | awk '{a[NR] = $1} END {if (NR) print a[int((NR + 1) / 2)]}'; }
# fps_runs PREFIXO PISO COMANDO: as 3 runs de uma medida do fps (plano explora-60fps 1.4). COMANDO (por eval) roda o jogo
# e deixa a pasta da run em JOGO_DIR. O log de cada run vai para PREFIXO-<n>.log, e as quedas para PREFIXO-quedas.txt.
# FPS_MEDIAS e FPS_QUEDAS_RUNS: a media e as quedas de cada run ("?" numa run sem a probe). FPS_MEDIA e FPS_QUEDAS: as
# medianas, vazias sem medida
fps_runs() {
    local pre=$1 piso=$2 cmd=$3 n l q
    FPS_MEDIAS="" FPS_QUEDAS_RUNS=""
    : > "$pre-quedas.txt"
    for n in 1 2 3; do
        JOGO_DIR=""
        eval "$cmd"
        l=${JOGO_DIR:+$JOGO_DIR/game.log}
        { [ -n "$l" ] && [ -s "$l" ]; } || { FPS_QUEDAS_RUNS="$FPS_QUEDAS_RUNS ?"; continue; }
        cp "$l" "$pre-$n.log"
        FPS_MEDIAS="$FPS_MEDIAS $(fps_do "$pre-$n.log")"
        printf '== run %s\n' "$n" >> "$pre-quedas.txt"
        q=$(fps_quedas "$pre-$n.log" "$piso" "$pre-quedas.run")
        cat "$pre-quedas.run" >> "$pre-quedas.txt" 2>/dev/null; rm -f "$pre-quedas.run"
        FPS_QUEDAS_RUNS="$FPS_QUEDAS_RUNS ${q:-?}"
    done
    FPS_MEDIAS=${FPS_MEDIAS# } FPS_QUEDAS_RUNS=${FPS_QUEDAS_RUNS# }
    FPS_MEDIA=$(mediana $FPS_MEDIAS) FPS_QUEDAS=$(mediana $FPS_QUEDAS_RUNS)
}
# fps_jogo ID RAIZ: uma run do objetivo fps (plano explora-60fps 1.2): 600 s com o roteiro, a resolution 1 e o teto do
# alvo, sem capturas e com o Mac livre (Q1: o Mac faz os patches tambem para o iPhone). No Mac, o runtime de RAIZ. No
# iPhone, o app que esta nele, com o log do jogo vazio antes
# fps_jogo ID RAIZ imagem: a run do objetivo imagem (plano explora-60fps 1.1), a mesma com uma captura por segundo para
# referencia.py: no Mac --shot_every no teto do alvo, no iPhone o print a cada 1 s. O Switch 2 segue a regra do Switch 1
fps_jogo() {
    local sem=1 passo=10 shot=()
    if [ "${3:-}" = imagem ]; then
        sem="" passo=1 shot=(--shot_every="${SNX_FPS_ALVO:-120}")
    fi
    if [ "$TARGET" = ios ]; then
        local vazio
        vazio=$(mktemp); phone_put "$vazio" "Library/scarletnx/state/recompiled/$1/$1.log" || :; rm -f "$vazio"
        wait_machine_free; antes_de_pesar "o jogo"
        SNX_SEM_CAPTURAS=$sem SNX_IOS_SHOT_S=$passo SNX_IOS_FPS=${SNX_FPS_ALVO:-120} SNX_IOS_RES=1 SNX_JOGA=${SNX_JOGA:-1} \
            jogar_com_toques "$1" 600
    else
        SNX_SEM_CAPTURAS=$sem SNX_JOGA=${SNX_JOGA:-1} jogar_local "$1" 600 "$2" --fps_limit=0 --resolution=1 ${shot[@]+"${shot[@]}"}
    fi
}
# fps_base_build: a base desta rodada na $TESTE com _probe-ns e _frame-time, compilada, para as runs do fps no Mac
# contarem as quedas (plano explora-60fps 1.3). O build vai para RUN/build-fps.txt. 1 quando a probe nao aplica ou o
# build falha: a medida da base nao vale
fps_base_build() {
    local p f="$RUN/build-fps.txt"
    mkdir -p "$RUN"; : > "$f"
    limpa_teste >> "$f" 2>&1 || { printf 'FALHOU: limpa_teste\n' >> "$f"; return 1; }
    git -C "$TESTE" checkout -q --detach "$(git -C "$SRC" rev-parse HEAD)" >> "$f" 2>&1 || { printf 'FALHOU: checkout\n' >> "$f"; return 1; }
    apply_base >> "$f" 2>&1 || { printf 'FALHOU: apply_base\n' >> "$f"; return 1; }
    for p in _probe-ns _frame-time; do
        aplica_lab "$TESTE" "$(probe_patch "$p")" >> "$f" 2>&1 || { printf 'FALHOU: aplica_lab %s\n' "$p" >> "$f"; return 1; }
    done
    wait_machine_free
    antes_de_pesar "o build" || return 1
    (cd "$TESTE" && stale_sdk_fix "$TESTE/build/macos" && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" > /dev/null &&
        log_cmd build_fps_macos nice -n 10 cmake --build --preset macos --parallel "$JOBS") >> "$f" 2>&1 < /dev/null || { printf 'FALHOU: build\n' >> "$f"; return 1; }
}

# jogar_com_toques TITLE_ID SEGUNDOS: abre o ScarletNX com JIT e o jogo, sem um toque da pessoa. Numa sessao de UI
# so (o JIT so vale assim): o StikDebug liga o JIT, e o mesmo testSession toca na aba Games e no primeiro jogo da lista.
# Em 2026-10-29 o play-ios.sh deixava o app no Menu, e o autorun nao dispara porque a lista de jogos so carrega em
# Games. As posicoes sao normalizadas, da tela em paisagem (2556x1179), tiradas de um print do app:
#   Games (aba)        0,1405  0,053
#   primeiro jogo      0,25    0,281
# Em 2026-11-19 a lista ganhou o titulo "Recompiled" no alto, e o primeiro jogo desceu de 0,196 para 0,281 (o centro
# da linha no print 1179 px de altura: 331 px). O toque antigo caia no titulo, e o jogo nao abria.
# Le o log do jogo a cada 10 s e tira um print a cada 10 s, numa pasta nova de ~/Documents/ScarletNX/lab/iphone/runs.
TOQUE_GAMES="0.1405|0.053"
TOQUE_JOGO="0.25|0.281"
# o OK do aviso "Last Run" (0,837 0,677). Em 2026-11-19 14:17 o aviso apareceu mesmo depois do sem_last_run_ios (o
# registro de uma run de 14:08:59), e os toques cairam nele. Sem o aviso, o ponto cai no quadro Status do Menu, que
# nao faz nada
TOQUE_OK_LAST_RUN="0.837|0.677"
# ios_fps LIMITE TITLE_ID [RESOLUCAO]: o fps_limit do ini do jogo no iPhone, e a resolution quando RESOLUCAO vem (o
# objetivo fps, 1: plano explora-60fps 1.2). A resolution vai nos inis do jogo, e sai do settings.ini global (que vence o ini do jogo), com a copia de antes em ini-backups/. Teste sem relacao com desempenho = 15 (regra do
# Fernando, 2026-10-27: pesa menos e esquenta menos). Guarda uma copia com data do ini de antes
# ios_roteiro ID: o roteiro de roteiros/<id>.ini (script= e tipo=) nos dois inis do jogo no iPhone: script=, press_len
# e swkbd_text no comeco, fora das secoes. Em 2026-11-02 o Z-A passou sozinho da criacao do personagem assim ("am: swkbd
# accepted" aos 30 s), sem driver de UI e sem senha. Em 10-31 o swkbd_text estava so no ini de Documents/, e o runtime
# le o de Library/. Sem roteiro, nada muda
# ini_le REMOTE LOCAL: an ini of the phone into LOCAL. 0 with the file, or 0 with an empty LOCAL when the phone has no
# such file. 1 when the read failed and the file is there (or the phone gave no list): the caller must not write it
# back. On 2026-11-06 a failed Wi-Fi read let ios_fps write the global settings.ini and the 27 KB game ini again
# with only fps_limit, and the game lost its settings and the roteiro

# etapas/pr.sh: the test of a pull request. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# ---- o teste de um pull request aberto (Fernando, 2026-11-04: "testar os pull requests da galera e montar relatorios")
# O diff do PR e o patch, e a base e a main de agora, sem os patches aceitos do lab. As etapas 8 a 10 de sempre: o build
# e todos os testes, o jogo com o PR e o veredito contra a base. A execucao da base vale para todos os PRs da mesma main,
# do mesmo jogo e da mesma plataforma (prs/<TARGET>/base-<main>-<jogo>). O relatorio e o rascunho do comentario em
# ingles ficam em prs/<TARGET>/<data>-pr<N>-<jogo>/ (pr_relatorio.py). Nada vai ao GitHub: o Fernando le e posta
# M669: o PR nao roda (pulado.txt, em MENSAGEM) e o relatorio sai. Quem chama decide o que vem depois (return, break).
pr_pula() { echo "$1" > "$RUN/pulado.txt"; python3 -I "$HERE/pr_relatorio.py" "$RUN" "$TARGET"; }

ghx() { GH_CONFIG_DIR=$HOME/.config/gh-odntht gh "$@"; }
# pr_mini PR MAIN: o mesmo teste no mini-server (Debian, HD 520), so com o Z-A, o unico jogo de la. mini-pr.sh faz o
# build, o ctest e o jogo la (nohup, com DONE no fim), e o veredito e o relatorio saem aqui, dos logs que voltam
pr_mini() {
    local pr=$1 main=$2 rr=lab/scarletnx/results/prs o n=0
    o=$rr/pr$pr-$main
    # o lado do Mac de um teste pode parar (janela fechada), e o nohup de la segue: nao comecar outro por cima
    if ssh -o BatchMode=yes mini-server "test -e lab/scarletnx/mini-pr.lock && ! flock -n lab/scarletnx/mini-pr.lock true"; then
        pr_pula "um teste anterior ainda roda no mini-server (mini-pr.sh)"; return
    fi
    # a main daqui tem commits que a origin/main nao tem (Fernando, 2026-12-17: a main e a base de todo alvo). Ela vai
    # por ssh para o repo do mini-server, como ref de leitura (refs/remotes/mac/main), sem branch nova la
    ssh -o BatchMode=yes mini-server "mkdir -p lab/scarletnx/src/main lab/scarletnx/docker && git -C lab/scarletnx/src/main init -q &&
        { git -C lab/scarletnx/src/main remote get-url origin > /dev/null 2>&1 || git -C lab/scarletnx/src/main remote add origin https://github.com/scarletnx/ScarletNX.git; }" &&
        scp -q "$HERE/mini-prepara.sh" mini-server:lab/scarletnx/mini-prepara.sh && scp -q "$HERE/mini/Dockerfile" mini-server:lab/scarletnx/docker/Dockerfile &&
        git -C "$SRC" push -q mini-server:lab/scarletnx/src/main "$main:refs/remotes/mac/main" 2>> "$RUN/pulado.txt" ||
        { pr_pula "a main nao chegou ao mini-server (o ssh, o git init ou o git push)"; return; }
    ssh -o BatchMode=yes mini-server "mkdir -p $rr/inbox" && scp -q "$HERE/mini-pr.sh" mini-server:$rr/mini-pr.sh &&
        scp -q "$RUN/patch.diff" "mini-server:$rr/inbox/pr$pr.diff" &&
        ssh -o BatchMode=yes mini-server "nohup bash $rr/mini-pr.sh $pr $main > $rr/pr$pr.out 2>&1 < /dev/null &" ||
        { pr_pula "o mini-server nao respondeu ao ssh"; return; }
    info "PR #$pr no mini-server: o build, o ctest e o jogo (de 20 a 40 min, mais 40 min se o jogo tiver de ser recompilado)..."
    # um teto de 4 h: uma recompilacao, dois builds e duas execucoes cabem com folga
    until ssh -o BatchMode=yes mini-server "test -e $o/DONE" 2>/dev/null; do
        n=$((n + 1)); [ $n -gt 480 ] && { echo "o mini-server nao terminou em 4 h ($o)" > "$RUN/pulado.txt"; break; }
        sleep 30
    done
    local f
    # um arquivo por vez: o scp de agora usa o SFTP, que nao expande {a,b}
    for f in teste.txt build.txt ctest.txt run.log run2.log run3.log pulado.txt; do scp -q "mini-server:$o/$f" "$RUN/" 2>/dev/null; done
    scp -q "mini-server:$rr/base-$main/run.log" "$RUN/jogo.log" 2>/dev/null
    local k
    for k in 2 3; do scp -q "mini-server:$rr/base-$main/run$k.log" "$RUN/jogo-$k.log" 2>/dev/null; done
    [ -s "$RUN/teste.txt" ] && head -1 "$RUN/teste.txt"
    if [ -s "$RUN/jogo.log" ] && [ -s "$RUN/run.log" ]; then
        mv "$RUN/run.log" "$RUN/jogo-com-patch.log"
        "$SCAN_BIN" --scan-log "$RUN/jogo.log" > "$RUN/scan.json" 2>/dev/null
        "$SCAN_BIN" --scan-log "$RUN/jogo-com-patch.log" > "$RUN/jogo-com-patch.scan.json" 2>/dev/null
        python3 -I "$HERE/travamento.py" "$RUN/scan.json" "$RUN/jogo.log" > /dev/null 2>&1 || :
        python3 -I "$HERE/travamento.py" "$RUN/jogo-com-patch.scan.json" "$RUN/jogo-com-patch.log" > /dev/null 2>&1 || :
        fps_do "$RUN/jogo.log" > "$RUN/fps-antes.txt"; fps_do "$RUN/jogo-com-patch.log" > "$RUN/fps-depois.txt"
        # M102: 3 runs de cada lado. Com falha so em parte das runs de um lado, a falha e intermitente na maquina e
        # nenhum veredito vale (2026-11-04: o #1143, que so muda .github/, saiu "The game does better")
        local fa=0 fb=0 na=0 nb=0 l s
        for l in "$RUN/jogo.log" "$RUN/jogo-2.log" "$RUN/jogo-3.log" "$RUN/jogo-com-patch.log" "$RUN/run2.log" "$RUN/run3.log"; do
            [ -s "$l" ] || continue
            s=$("$SCAN_BIN" --scan-log "$l" 2>/dev/null | python3 -I -c 'import json,sys;print(json.load(sys.stdin).get("outcome"))' 2>/dev/null)
            case $l in "$RUN"/jogo.log | "$RUN"/jogo-[23].log) na=$((na + 1)); [ "$s" = "no failure logged" ] || fa=$((fa + 1)) ;;
            *) nb=$((nb + 1)); [ "$s" = "no failure logged" ] || fb=$((fb + 1)) ;; esac
        done
        if { [ $fa -gt 0 ] && [ $fa -lt $na ]; } || { [ $fb -gt 0 ] && [ $fb -lt $nb ]; }; then
            echo "INCERTO: a falha e intermitente nesta maquina (main $fa/$na, PR $fb/$nb runs com falha)" > "$RUN/jogo.txt"
        else
            HERE="$HERE" TARGET=mini python3 -I "$HERE/veredito.py" "$RUN" falha "" "$(cat "$RUN/fps-antes.txt")" "$(cat "$RUN/fps-depois.txt")" > "$RUN/jogo.txt"
            [ $na -gt 1 ] && sed -i '' "1s|\$| (main $fa/$na, PR $fb/$nb runs com falha)|" "$RUN/jogo.txt"
        fi
        cat "$RUN/jogo.txt"
    elif [ -s "$RUN/jogo.log" ]; then
        "$SCAN_BIN" --scan-log "$RUN/jogo.log" > "$RUN/scan.json" 2>/dev/null
    fi
    python3 -I "$HERE/pr_relatorio.py" "$RUN" "$TARGET"
}
# base_run RUN_DIR: the game with no change on the base of now, into RUN_DIR (jogo.log, fonte.txt, scan.json and
# fps-antes.txt). One base run for each base commit, game and platform (prs/<TARGET>/base-<sha>-<gid>), shared by the PRs
# and the issues (etapas/issue.sh). SNX_SEM_CACHE_BASE=1 runs the base again, into RUN_DIR/base. Returns 0, or 1 with
# the reason in RUN_DIR/base-falhou.txt. Each caller writes its own report. The mini-server is not supported here
base_run() {
    local r=$1 gid sha base d
    gid=$(game_id "$AUTO_JOGO") || { echo "jogo desconhecido: $AUTO_JOGO" > "$r/base-falhou.txt"; return 1; }
    sha=$(git -C "$SRC" rev-parse --short=8 HEAD)
    base=$HERE/prs/$TARGET/base-$sha-$gid
    [ "${SNX_SEM_CACHE_BASE:-}" = 1 ] && base=$r/base && rm -rf "$base"
    if [ ! -s "$base/scan.json" ]; then
        info "A base: o jogo na base $sha, sem a mudanca (uma vez para todos os PRs e issues desta base)..."
        mkdir -p "$base"
        if [ "$TARGET" = ios ]; then
            instala_base_ios "$SRC" "" && jogar_com_toques "$gid" 60 ||
                { echo "a base nao rodou no iPhone: $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null)" > "$r/base-falhou.txt"; return 1; }
            d=$(ultima_run iphone)
        else
            jogar_local "$gid" 60 "$SRC" --fps_limit=15 ||
                { echo "a base nao rodou no $TARGET" > "$r/base-falhou.txt"; return 1; }
            d=$(ultima_run "$RUNSUF")
        fi
        cp "${d%/}/game.log" "$base/jogo.log" && printf '%s\n' "${d%/}/game.log" > "$base/fonte.txt"
        (RUN=$base; etapa_scan) > "$base/scan.txt" 2>&1
        [ -s "$base/scan.json" ] || { rm -rf "$base"; echo "a base nao deu log" > "$r/base-falhou.txt"; return 1; }
    fi
    cp "$base"/jogo.log "$base"/fonte.txt "$base"/scan.json "$r/"
    fps_do "$r/jogo.log" > "$r/fps-antes.txt"
    return 0
}
etapa_pr() {
    local pr=$1 gid sha
    gid=$(game_id "$AUTO_JOGO") || { erro "Jogo desconhecido: $AUTO_JOGO"; return 1; }
    sha=$(git -C "$SRC" rev-parse --short=8 HEAD)
    RUN=$HERE/prs/$TARGET/$(date +%Y-%m-%d_%H%M%S)-pr$pr-$gid
    mkdir -p "$RUN"
    T0=$(date +%s)
    printf '%s\n' "$sha" > "$RUN/base-sha.txt"
    ghx pr view "$pr" -R scarletnx/ScarletNX --json number,title,author,headRefOid,isDraft,url > "$RUN/pr.json" &&
        ghx pr diff "$pr" -R scarletnx/ScarletNX > "$RUN/patch.diff" && [ -s "$RUN/patch.diff" ] ||
        { pr_pula "o gh nao deu o PR ou o diff dele"; return 1; }
    titulo "PR #$pr: $(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1]))['title'])" "$RUN/pr.json")"
    TITULO_RODADA="PR #$pr"; titulo_janela
    if [ "$TARGET" = mini ]; then pr_mini "$pr" "$(git -C "$SRC" rev-parse HEAD)"; return 0; fi
    base_run "$RUN" || { cp "$RUN/base-falhou.txt" "$RUN/pulado.txt"; python3 -I "$HERE/pr_relatorio.py" "$RUN" "$TARGET"; return 1; }
    # o veredito de um PR: a falha da base, ou nenhuma falha nova (veredito.py com obj falha)
    echo falha > "$RUN/objetivo.txt"
    : > "$RUN/alvo.txt"
    SNX_PR=1 AUTO_REPLY="" etapa_teste
    if grep -q '^PASSOU' "$RUN/teste.txt" 2>/dev/null; then
        # um PR que muda o SNX_ABI precisa do codigo do jogo recompilado com ele: o runtime recusaria o modulo de agora
        if grep -qE '^[-+].*#define SNX_ABI\b' "$RUN/patch.diff"; then
            echo "o PR muda o SNX_ABI, e o jogo precisa ser recompilado com ele (o jogo com o PR ficou de fora)" > "$RUN/pulado.txt"
        else
            etapa_jogo
            fps_do "$RUN/jogo-com-patch.log" > "$RUN/fps-depois.txt"
        fi
    fi
    limpa_teste
    python3 -I "$HERE/pr_relatorio.py" "$RUN" "$TARGET"
    return 0
}

# snx-etapas.sh --pr PR JOGO: o teste de um pull request, sem pergunta (o testar-prs.sh chama assim)
if [ "${1:-}" = --pr ]; then
    AUTO=1 AUTO_JOGO=${3:-ZA}
    etapa_pr "$2"
    exit $?
fi
# snx-etapas.sh --auto JOGO: a opcao 0 sem nenhuma pergunta, e sai no fim (o testar-macos.sh chama assim)
if [ "${1:-}" = --auto ]; then
    AUTO=1 AUTO_JOGO=${2:-ZA}
    etapa_auto
    exit $?
fi

# lib/historico-final.sh: t_falha, repete (parte 5 de 5)
t_falha() {
    local t s
    t=$(grep -a -m1 -E 'FATAL|Crash \(signal|Shutdown: abort' "$1" 2>/dev/null | grep -o '^\[ *[0-9]*' | tr -d '[ ')
    # sem linha de falha: o app morto pelo sistema (classify.py --morte) falhou na ultima linha do log, o "seconds" do
    # resumo ao lado (jogo.log -> scan.json, X.log -> X.scan.json)
    if [ -z "$t" ]; then
        case $1 in */jogo.log) s=${1%/jogo.log}/scan.json ;; *.log) s=${1%.log}.scan.json ;; *) s="" ;; esac
        [ -n "$s" ] && t=$(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(int(d['seconds']) if d.get('outcome')=='killed by system' else '')" "$s" 2>/dev/null)
    fi
    [ -n "$t" ] && printf '%s\n' "$t"
    return 0
}
# secs_do_teste LOG: o tempo do jogo na etapa 10 do iPhone, pelo menos o dobro do tempo da falha de LOG (60 a 600 s). Em
# 2026-11-02 dois patches deram MELHOROU em 71 e 77 s de jogo, e a base caia aos 70 s
secs_do_teste() {
    local tb s=${SNX_IOS_SECS:-60}   # 240 no Switch 2 no iOS (lib/config.sh)
    tb=$(t_falha "$1")
    [ -n "$tb" ] && [ $((tb * 2)) -gt $s ] && s=$((tb * 2))
    [ $s -gt 600 ] && s=600
    printf '%s\n' "$s"
}
# repete_tarde N PREFIXO TITLE_ID COMANDO (2026-11-03): um MUDOU por "a mesma falha bem mais tarde" vem de uma run so, e a
# margem de memoria da rajada varia de run para run (o vk_descriptors viveu 141 s numa run e 78 s em outra). COMANDO (uma
# execucao do jogo, por eval) roda N vezes mais. O log de cada uma vai para PREFIXO-<i>.log, e REPETE_TEMPOS recebe o
# "seconds" de cada uma, separados por espaco ("?" quando o jogo nao abriu ou o log e antigo). veredito.py le esses tempos,
# e os logs de REPETE_LOGS (SNX_LOGS_EXTRA) para o pico do footprint
# ultima_run iphone|SUF: a pasta mais nova de iphone/runs/ (com a "/" no fim). iphone: uma run do iPhone (sem -mac nem
# -sim no fim do nome). SUF: uma run neste Mac (-mac ou -sim, o RUNSUF). Nada quando nao ha nenhuma
ultima_run() {
    if [ "$1" = iphone ]; then
        ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*/ 2>/dev/null | grep -vE -- '-(mac|sim)/$' | head -1
    else
        ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*-"$1"/ 2>/dev/null | head -1
    fi
}
repete_tarde() {
    local n=$1 pre=$2 gid=$3 cmd=$4 i antes dir vazio s
    REPETE_TEMPOS="" REPETE_LOGS=""
    for ((i = 1; i <= n; i++)); do
        if [ "$TARGET" = ios ]; then
            vazio=$(mktemp)
            phone_put "$vazio" "Library/scarletnx/state/recompiled/$gid/$gid.log" || :
            rm -f "$vazio"
        fi
        antes=$(date +%s)
        eval "$cmd"
        if [ "$TARGET" = ios ]; then
            dir=$(ultima_run iphone)
        else
            dir=$(ultima_run "$RUNSUF")
        fi
        s=""
        if [ -n "$dir" ] && [ -s "${dir%/}/game.log" ] && [ "$(stat -f %m "${dir%/}/game.log")" -ge "$antes" ]; then
            cp "${dir%/}/game.log" "$pre-$i.log"
            "$SCAN_BIN" --scan-log "$pre-$i.log" > "$pre-$i.scan.json" 2>/dev/null
            python3 -I "$HERE/travamento.py" "$pre-$i.scan.json" "$pre-$i.log" "${dir%/}" > /dev/null 2>&1 || :
            # M836 (2026-11-11): as checagens de imagem da etapa 2 nas capturas desta repeticao
            python3 -I "$HERE/imagem.py" "$pre-$i.scan.json" "${dir%/}" > /dev/null 2>&1 || :
            python3 -I "$HERE/classify.py" --morte "$pre-$i.scan.json" "$pre-$i.log" "${dir%/}" > /dev/null 2>&1 || :
            s=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('seconds') or '')" "$pre-$i.scan.json" 2>/dev/null)
        fi
        REPETE_TEMPOS="$REPETE_TEMPOS ${s:-?}"
        if [ -n "$s" ]; then REPETE_LOGS="$REPETE_LOGS $pre-$i.log"; else REPETE_LOGS="$REPETE_LOGS ?"; fi
    done
    REPETE_TEMPOS=${REPETE_TEMPOS# } REPETE_LOGS=${REPETE_LOGS# }
}
# uma_run: o veredito na entrada vem de uma run so e precisa de mais 2 (M032): a mesma falha bem mais tarde, ou o pico do
# footprint que caiu ou subiu 100 MiB (2026-11-03)
uma_run() { grep -qE '^MUDOU: a mesma falha bem mais tarde|o pico do footprint.*numa run|^MUDOU: na cena.*numa run'; }

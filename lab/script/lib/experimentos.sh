# lib/experimentos.sh: the experiments of the failure and the rounds of a feature. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# exp_joga_ios REMOTO INI COPIA TITLE_ID SEGUNDOS: uma execucao do jogo no iPhone com o ini do experimento, e o ini de
# antes volta depois (exp_restaura)
exp_joga_ios() {
    printf '%s %s\n' "$1" "$3" > "$RODADAS/.exp-ini"
    phone_put "$2" "$1" || { rm -f "$RODADAS/.exp-ini"; return 1; }
    jogar_com_toques "$4" "$5"
    exp_restaura
}
# memoria_nos_fatos: a linha do tempo da memoria antes da falha (memoria.py) vai para os fatos do planejador e, uma vez
# por rodada, para o diario da falha. Em 2026-11-02 o Z-A falhou 5 rodadas seguidas numa falta de memoria da GPU, e o
# que achou a causa foi ler o que cresceu antes da falha: os descriptor pools de 5 para 15 em 0,3 s
memoria_nos_fatos() {
    local mem sis
    [ -s "$RUN/jogo.log" ] || return 0
    # what iOS said about the run (sistema_da_run): the kill, the memory report, MetricKit, the launcher's lines
    # without the lines that every run has the same (the address space of the start) and with the last 2 "threads:"
    # lines alone: on 2026-11-04 the 40 lines had 9 of the start and 7 of threads, and no line on the GPU memory
    sis=$( { grep -a '^\[system\] ' "$RUN/jogo.log" | grep -a -v -E "\] (memory: (the task's address space|[0-9]+ [GK]iB of address space|[0-9]+ KiB host pages|no traps)|metrickit: subscribed|threads:)"
             grep -a '^\[system\] threads:' "$RUN/jogo.log" | tail -2; } | head -40)
    if [ -n "$sis" ] && ! grep -qF '[system] ' "$RUN/fatos.txt" 2>/dev/null; then
        printf '%s\n' "$sis" >> "$RUN/fatos.txt"
        [ -n "${AUTO:-}" ] && rel "historico: o que o iOS disse da run entra nos fatos ($(printf '%s\n' "$sis" | grep -c .) linhas [system])"
    fi
    mem=$(python3 -I "$HERE/memoria.py" "$RUN/jogo.log" 2>> "$RUN/memoria.err")
    [ -n "$mem" ] || return 0
    printf '%s\n' "$mem" > "$RUN/memoria.txt"
    grep -qF "memory: the window is" "$RUN/fatos.txt" 2>/dev/null ||
        { printf '%s\n' "$mem" >> "$RUN/fatos.txt"
          [ -n "${AUTO:-}" ] && rel "historico: a memoria antes da falha entra nos fatos ($(grep -c . "$RUN/memoria.txt") linhas, memoria.txt)"; }
    if [ ! -e "$RUN/.memoria" ]; then
        { printf '## %s, memoria antes da falha (memoria.py, o log sem patch desta rodada)\n' "$(date '+%H:%M')"
          printf '%s\n\n' "$mem"; } >> "$RUN/tentativas.txt"
        : > "$RUN/.memoria"
    fi
}
# exp_restaura: devolve ao iPhone o ini do jogo de antes de um experimento ($RODADAS/.exp-ini: "REMOTO COPIA"). Tambem
# na rodada seguinte, se um experimento parou no meio (Ctrl+C) e deixou a chave no ini
exp_restaura() {
    local remoto bk
    [ -s "$RODADAS/.exp-ini" ] || return 0
    read -r remoto bk < "$RODADAS/.exp-ini"
    if [ -f "$bk" ] && phone_put "$bk" "$remoto"; then rm -f "$RODADAS/.exp-ini"; return 0; fi
    erro "Nao consegui devolver o ini do jogo ao iPhone ($remoto, copia em $bk)."
    return 1
}
# experimentos_da_falha CATEGORIA TITLE_ID (2026-11-02): o jogo sem patch roda uma vez com cada chave de ini de
# experimentos/<CATEGORIA>.txt ("chave=valor | motivo") que o diario da falha ainda nao mostra como feita, antes dos
# geradores. O Z-A falhou 5 rodadas seguidas numa falta de memoria da GPU, e um teste de chaves de ini, sem patch, mostrou
# o mecanismo. No iPhone a chave vai para o ini do jogo, que volta ao de antes depois da execucao. No Mac ela vai na linha
# de comando. O simulador fica de fora. O tempo e a execucao sao os da etapa 10. O veredito (veredito.py) compara com o
# log sem a chave, e cada resultado entra no diario ("## ..., experimento CHAVE=VALOR: ...") e nos fatos ("fact: ...")
experimentos_da_falha() {
    local gid=$2 f=$HERE/experimentos/$1.txt d linha kv chave motivo secs tb t1 antes dir rc v tmp remoto bk global
    [ -s "$f" ] || return 0
    if [ "$TARGET" = sim ]; then rel "3e. experimentos: o simulador nao recebe chaves de ini (so o iPhone e o Mac)"; return 0; fi
    d=$(cat "$RUN/.diario" 2>/dev/null)
    tb=$(t_falha "$RUN/jogo.log")
    secs=60
    [ "$TARGET" = ios ] && secs=$(secs_do_teste "$RUN/jogo.log")
            if [ "$TARGET" = ios ]; then
            exp_restaura || { rel "3e. experimentos: PAROU, o ini de um experimento de antes nao voltou ao iPhone ($RODADAS/.exp-ini)"; return 1; }
            if [ "$(cat "$RODADAS/.app-ios" 2>/dev/null)" != base ]; then
                rel "3e. experimentos: o app do iPhone nao e o da base ($(cat "$RODADAS/.app-ios" 2>/dev/null || echo 'sem marca')): ficam para a rodada que comeca com o app da base"
                return 0
            fi
        fi
    # e os tentativas.txt das rodadas de antes do mesmo jogo e plataforma: uma rodada que parou no meio nao chega ao
    # diario (diario_junta), e o resolution=0.5 rodou de novo com o mesmo IGUAL (2026-11-02_202808/tentativas.txt:24)
    local velhas=""
    for v in "$RODADAS"/*/; do
        [ "${v%/}" = "$RUN" ] && continue
        [ -s "${v}tentativas.txt" ] && mesma_plat "${v%/}" &&
            [ "$(grep -m1 -oE '0[14][0-9A-F]{11}000' "${v}jogo.log" 2>/dev/null | head -1)" = "${idnow:-$gid}" ] &&
            velhas="$velhas ${v}tentativas.txt"
    done
    exec 3< "$f"
    while IFS= read -r -u 3 linha; do
        case $linha in '#'* | '') continue ;; esac
        kv=${linha%% | *}; motivo=""
        [ "$kv" != "$linha" ] && motivo=${linha#* | }
        chave=${kv%%=*}
        # e nos diarios das outras assinaturas do mesmo jogo e plataforma: em 2026-11-02 o vk_budget_mb=1024 rodou de
        # novo com outra assinatura da mesma falta de memoria, e deu IGUAL outra vez
        # o title ID da rodada (gid) tambem: sem idnow, os diarios das outras assinaturas ficavam de fora, e o
        # async_pipelines=1 rodou de novo com o mesmo IGUAL (rodadas-ios/2026-11-02_220758/tentativas.txt:109)
        # e os diarios gravados sem idnow (progresso/jogo-<plataforma>/, diario_de): o vk_max_allocation_mb=64 rodou de
        # novo com o mesmo MUDOU (rodadas-ios/2026-11-02_220758/tentativas.txt:115)
        # e as pastas de diario com o title ID duas vezes no nome (o idnow de duas linhas, antes do grep -o de 2026-11-03):
        # o moltenvk_config=MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=0 rodou de novo com o mesmo MUDOU
        # (rodadas-ios/2026-11-03_011918/tentativas.txt:192)
        # shellcheck disable=SC2086
        if grep -qsF "experimento $kv:" "$d" "$RUN/tentativas.txt" "$HERE/progresso/${idnow:-jogo}-$TARGET"/*.md \
            "$HERE/progresso/$gid-$TARGET"/*.md "$HERE/progresso/jogo-$TARGET"/*.md \
            "$HERE/progresso/"*"$gid"*"-$TARGET"/*.md $velhas; then
            info "Experimento $kv: ja feito (diario da falha, de outra assinatura do jogo ou de uma rodada de antes)."; continue
        fi
        rel "3e. experimento $kv: o jogo sem patch, $secs s"
        antes=$(date +%s); global=""
        if [ "$TARGET" = ios ]; then
            remoto="Library/scarletnx/config/recompiled/$gid/$gid.ini"
            tmp=$(mktemp -d)
            if ! phone_get "$remoto" "$tmp/orig"; then
                rel "3e. experimentos: PAROU, nao li o ini do jogo no iPhone ($remoto)"; rm -rf "$tmp"; break
            fi
            mkdir -p "$HOME/Documents/ScarletNX/lab/iphone/ini-backups"
            bk=$HOME/Documents/ScarletNX/lab/iphone/ini-backups/$(date +%Y-%m-%d_%H%M%S)-$gid-experimento.ini
            cp "$tmp/orig" "$bk"
            printf '%s %s\n' "$remoto" "$bk" > "$RODADAS/.exp-ini"
            { grep -v -E "^[[:space:]]*$chave[[:space:]]*=" "$tmp/orig"; printf '%s\n' "$kv"; } > "$tmp/novo"
            # o settings.ini global vence o ini do jogo (o fps_limit=30 de 2026-11-02): uma chave la e um aviso no diario
            phone_get "Library/scarletnx/config/settings.ini" "$tmp/global" 2>/dev/null &&
                grep -qE "^[[:space:]]*$chave[[:space:]]*=" "$tmp/global" &&
                global="o settings.ini global tambem tem $chave ($(grep -m1 -E "^[[:space:]]*$chave[[:space:]]*=" "$tmp/global")), e ele pode vencer"
            if ! phone_put "$tmp/novo" "$remoto"; then
                rel "3e. experimentos: PAROU, a chave $kv nao foi para o ini do iPhone"; rm -f "$RODADAS/.exp-ini"; rm -rf "$tmp"; break
            fi
            cp "$tmp/novo" "$RUN/experimento-$chave.ini"   # para as runs a mais de um MUDOU por tempo (repete_tarde)
            rm -rf "$tmp"
            jogar_com_toques "$gid" "$secs"; rc=$?
            exp_restaura || { rel "3e. experimentos: PAROU, o ini do jogo nao voltou ao de antes ($RODADAS/.exp-ini)"; return 1; }
            dir=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*/ 2>/dev/null | grep -vE -- '-(mac|sim)/$' | head -1)
        else
            jogar_local "$gid" "$secs" "$TOOLS" --fps_limit=15 "--$kv"; rc=0   # a idade do log decide, como na etapa 10
            dir=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*-$RUNSUF/ 2>/dev/null | head -1)
        fi
        if [ $rc -ne 0 ] || [ -z "$dir" ] || [ ! -s "${dir%/}/game.log" ] || [ "$(stat -f %m "${dir%/}/game.log")" -lt "$antes" ]; then
            rel "3e. experimento $kv: sem resultado (o jogo nao abriu ou o log e antigo). $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null)"
            printf '## %s, experimento %s sem resultado: o jogo nao abriu ou o log e antigo\n\n' "$(date '+%H:%M')" "$kv" >> "$RUN/tentativas.txt"
            continue
        fi
        # o veredito da etapa 10, numa pasta com o log sem a chave como "sem patch" e o log com a chave como "com patch"
        tmp=$(mktemp -d)
        ln -s "$RUN/scan.json" "$tmp/scan.json"; ln -s "$RUN/jogo.log" "$tmp/jogo.log"
        [ -e "$RUN/instavel.txt" ] && ln -s "$RUN/instavel.txt" "$tmp/instavel.txt"
        cp "${dir%/}/game.log" "$RUN/experimento-$chave.log"
        cp "$RUN/experimento-$chave.log" "$tmp/jogo-com-patch.log"
        "$SCAN_BIN" --scan-log "$tmp/jogo-com-patch.log" > "$tmp/jogo-com-patch.scan.json" 2>/dev/null
        python3 -I "$HERE/travamento.py" "$tmp/jogo-com-patch.scan.json" "$tmp/jogo-com-patch.log" "${dir%/}" > /dev/null 2>&1 || :
        # M836 (2026-11-11): as checagens de imagem da etapa 2 nas capturas desta execucao
        python3 -I "$HERE/imagem.py" "$tmp/jogo-com-patch.scan.json" "${dir%/}" > /dev/null 2>&1 || :
        python3 -I "$HERE/classify.py" --morte "$tmp/jogo-com-patch.scan.json" "$tmp/jogo-com-patch.log" "${dir%/}" > /dev/null 2>&1 || :
        cp "$tmp/jogo-com-patch.scan.json" "$RUN/experimento-$chave.scan.json"
        v=$(SNX_REPETE=1 HERE="$HERE" TARGET="$TARGET" python3 -I "$HERE/veredito.py" "$tmp" falha "" "" "" "${dir%/}" 2>> "$RUN/experimentos.err" |
            sed 's/com o patch/com a chave/g; s/sem o patch/sem a chave/g')
        # um veredito de uma run (o tempo ou o pico do footprint): mais 2 runs com a mesma chave, e o veredito com as 3
        # vezes (2 de 3 tem de passar)
        if printf '%s\n' "$v" | uma_run; then
            rel "3e. experimento $kv: $(printf '%s' "$v" | cut -d: -f1) de uma run so, o jogo roda mais 2 vezes com a chave"
            if [ "$TARGET" = ios ]; then
                repete_tarde 2 "$RUN/experimento-$chave" "$gid" 'exp_joga_ios "$remoto" "$RUN/experimento-$chave.ini" "$bk" "$gid" "$secs"'
            else
                repete_tarde 2 "$RUN/experimento-$chave" "$gid" 'jogar_local "$gid" "$secs" "$TOOLS" --fps_limit=15 "--$kv"'
            fi
            v=$(SNX_TEMPOS_EXTRA=$REPETE_TEMPOS SNX_LOGS_EXTRA=$REPETE_LOGS HERE="$HERE" TARGET="$TARGET" python3 -I "$HERE/veredito.py" "$tmp" falha "" "" "" "${dir%/}" 2>> "$RUN/experimentos.err" |
                sed 's/com o patch/com a chave/g; s/sem o patch/sem a chave/g')
        fi
        [ -s "$tmp/tela.txt" ] && cp "$tmp/tela.txt" "$RUN/experimento-$chave.tela.txt"
        t1=$(t_falha "$RUN/experimento-$chave.log")
        local com="nenhuma falha"
        [ -n "$t1" ] && com="a falha aos $t1 s"
        rel "3e. experimento $kv: ${v:-sem veredito} (sem a chave a falha aos ${tb:-?} s, com a chave $com)"
        {   printf '## %s, experimento %s: %s\n' "$(date '+%H:%M')" "$kv" "${v:-sem veredito}"
            printf -- '- sem a chave, a falha aos %s s. Com a chave: %s, numa execucao de %s s (pasta %s)\n' "${tb:-?}" \
                "$com" "$secs" "$(basename "${dir%/}")"
            [ -n "$motivo" ] && printf -- '- motivo da chave: %s\n' "$motivo"
            [ -n "$global" ] && printf -- '- cuidado: %s\n' "$global"
            [ -s "$tmp/tela.txt" ] && cat "$tmp/tela.txt"
            python3 -I - "$kv" "${v:-}" "${tb:-}" "${t1:-}" "$secs" "$RUN/experimento-$chave.scan.json" "$tmp/tela.txt" <<'PY'
import json, os, sys
kv, v, tb, t1, secs, scan, tela = sys.argv[1:8]
s = json.load(open(scan)) if os.path.exists(scan) and os.path.getsize(scan) else {}
word = v.split(":", 1)[0]
what = {"IGUAL": "the same failure", "MELHOROU": "no failure in %s s of play" % (s.get("seconds") or secs),
        "MUDOU": "the failure changed", "PIOROU": "a new failure"}.get(word, "no verdict")
if "pico do footprint" in v:   # the measure (2026-11-03): the game can still die
    what = "the peak footprint %s by 100 MiB or more" % ("fell" if word == "MELHOROU" else "rose")
out = "fact: ini experiment %s, no patch (the base build): %s." % (kv, what)
out += " Without the key, the failure at %s s." % (tb or "?")
if t1:
    out += " With the key: %s at %s s." % (s.get("signature") or s.get("outcome") or "a failure", t1)
if word == "MUDOU" and not t1:
    out += " The run passed the old failure, but the screen was black or many pipelines failed, so the game may draw nothing."
if os.path.exists(tela) and os.path.getsize(tela):
    out += " " + " ".join((lambda x: x[:1].upper() + x[1:])(l.strip("- \n").rstrip(".")) + "." for l in open(tela) if l.strip())
print(out)
PY
            printf '\n'; } >> "$RUN/tentativas.txt"
        rm -rf "$tmp"
    done
    exec 3<&-
    # os resultados desta rodada e das de antes (o diario) vao para os fatos do planejador
    local fatos
    fatos=$(grep -h '^fact: ini experiment' "$d" "$RUN/tentativas.txt" 2>/dev/null | sort -u | sed 's/^fact: //')
    if [ -n "$fatos" ]; then
        printf '%s\n' "$fatos" | while IFS= read -r linha; do
            grep -qxF "$linha" "$RUN/fatos.txt" 2>/dev/null || printf '%s\n' "$linha" >> "$RUN/fatos.txt"
        done
        rel "3e. experimentos: $(printf '%s\n' "$fatos" | grep -c .) resultado(s) nos fatos do planejador"
    fi
    return 0
}
# os geradores do nivel da rodada, pelos numeros da lista MODELOS: nivel 1 kilo-free (kilo-auto), ovh-free
# Qwen3.5-397B e ovh-free gpt-oss-120b, os online que mais respondem certo (Fernando, 2026-11-10: o nemotron-3-ultra, o
# kimi-k3 e o qwen-3.8-max deram uns 1% de MUDOU ou MELHOROU); nivel 2 qwen3.8, gpt-oss, qwen3.6 locais; nivel 3 o
# Claude Code, Sonnet 5.5 e depois Opus 5.5. Online antes de local desde 2026-11-15 (o plano da sessao automatica,
# decisao D1: online, local, Sonnet, Opus)
# numbers in MODELOS (analista-plano.sh): 32dd0e7 removed 6 apinex models and moved kilo-free and ovh-free from 22-24 to 16-18
geradores_do_nivel() { case ${NIVEL:-1} in 2) echo "5 6 4" ;; 3) echo 14 ;; *) echo "16 17 18" ;; esac; }
# geradores_da_feature: os geradores do nivel para um passo da feature. O nivel 3 tem so o Claude (14), e um build que
# falhava nele terminava a rodada com um unico modelo (rodadas-ios/2026-11-05_063921/relatorio.md:13). Ali o 22
# (kilo-free) e o segundo modelo, com o mesmo passo e o erro do compilador. Os niveis 1 e 2 ficam como estao
geradores_da_feature() { case ${NIVEL:-1} in 3) echo "14 16" ;; *) geradores_do_nivel ;; esac; }
# feature_prepara ESTADO: a worktree da feature ($FEATWT) com a base desta rodada no indice (o HEAD do SRC e os patches
# aceitos) e os passos feitos (ESTADO.diff) por cima, sem build. git diff nela da so a feature

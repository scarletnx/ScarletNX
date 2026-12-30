# etapas/medir.sh: step 6: the probes and the measure. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# aplica_lab TREE PATCH: a lab patch, or the same with less context (-C1) when a new main moved the lines around it.
# On 2026-11-02 two probes fell out of the base in one day (sdl-events, fs-reads) for one changed line next to them
aplica_lab() {
    git -C "$1" apply --recount "$2" 2>/dev/null && return 0
    git -C "$1" apply --recount -C1 "$2" 2>/dev/null && { aviso "$(basename "$2"): aplicou com menos contexto (-C1)"; return 0; }
    return 1
}
# tira_lab TREE PATCH: the reverse of a patch, or the same with less context (-C1). A probe that went in with -C1 did not
# come out with a plain apply -R, and stayed in the wt-test. snx-etapas.sh sources this file before etapas/jogo.sh
tira_lab() {
    git -C "$1" apply -R "$2" 2>/dev/null || git -C "$1" apply -R -C1 "$2" 2>/dev/null && return 0
    aviso "$(basename "$2"): nao saiu da $1 (apply -R e apply -R -C1 falharam)"
    return 1
}
probes_sempre() {
    local f n
    for f in "$HERE"/probes/*.patch; do
        n=$(basename "$f" .patch)
        case $n in _* | pcs-at | auto-*) continue ;; esac
        printf '%s\n' "$n"
    done
}
# probes_hash: o hash dos patches que vao no app da base (os _*.patch e as probes_sempre), pelo nome e pelo conteudo.
# instala_base_ios o grava em $RODADAS/.probes-base, e cada rodada depois da 1a o compara (2026-11-02: a rodada 3 nao
# teve a probe nova, porque o app da base era mais velho que ela). So o iPhone guarda um app da base: o simulador aplica
# as probes em cada build (jogar_sim), e o Mac roda a base da wt-main sem probes
probes_hash() {
    local p
    (   cd "$HERE/probes" || exit 1
        { for p in _*.patch; do [ -f "$p" ] && printf '%s\n' "$p"; done
          for p in $(probes_sempre); do printf '%s.patch\n' "$p"; done; } | sort -u | while IFS= read -r p; do shasum -a 256 "$p"; done
    ) | shasum -a 256 | cut -c1-16
}

# ---- etapa 6: medir (um build de lab com um patch de diagnostico, no iPhone, e as linhas "probe:" do log)
# Os patches de diagnostico ficam em $HERE/probes/<nome>.patch, cada um com <nome>.txt dizendo o que registra.
# Um patch de diagnostico so registra valores no log. Nunca e um fix, e nunca entra num commit.
etapa_medir() {
    titulo "Etapa 6: medir os valores que faltam (no $(alvo_nome))"
    tem investigacao.json || aviso "Sem investigacao (etapa 5): nao se sabe o que medir."
    local lista=() d
    # os patches com "_" na frente nao sao diagnosticos: vao junto com qualquer um (o _autorun-ios abre o jogo sozinho)
    for d in "$HERE"/probes/*.patch; do
        case $(basename "$d") in _*) continue ;; esac
        [ -f "$d" ] && lista+=("$(basename "$d" .patch)")
    done
    [ ${#lista[@]} -eq 0 ] && { erro "Nenhum patch de diagnostico em $HERE/probes/."; pausa; return; }
    for d in "${lista[@]}"; do info "$d: $(head -1 "$HERE/probes/$d.txt" 2>/dev/null)"; done
    # Fernando, 2026-10-30: duas opcoes depois da lista (o modo automatico escolhe pelo numero da lista, que nao muda):
    # as da categoria da falha juntas, como no modo automatico, e todas juntas. O pcs-at precisa dos enderecos: no menu,
    # eles vem da investigacao (pcs_needed.py), e o jogo e recompilado com o gancho, como na etapa 6d
    local n=${#lista[@]} cat="" probe sel=() AUTO_PROBES=${AUTO_PROBES:-} PROBE_PCS=${PROBE_PCS:-}
    tem analysis.json && cat=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('category') or '')" "$RUN/analysis.json")
    # AUTO_PROBE (o nome): o modo automatico escolhe pelo nome, sem o menu. O numero da lista muda quando o write_probe.py
    # de outra passada grava uma probe nova. Sem AUTO_PROBE, o menu fica como antes
    if [ -n "${AUTO_PROBE:-}" ]; then
        probe=$AUTO_PROBE
        info "Diagnostico: $probe (AUTO_PROBE)"
    else
    menu "Qual diagnostico?" "${lista[@]}" "Todas as da categoria ${cat:-(sem analise)} juntas, como no modo automatico" \
        "Todas juntas (o pcs-at com os enderecos da investigacao)" "Voltar"
    if [ "$ESCOLHA" -eq $((n + 1)) ] || [ "$ESCOLHA" -eq $((n + 2)) ]; then
        for d in "${lista[@]}"; do
            [ "$d" = pcs-at ] && [ "$ESCOLHA" -eq $((n + 1)) ] && continue
            if [ "$ESCOLHA" -eq $((n + 2)) ] || { [ -n "$cat" ] && grep -q "$cat" "$HERE/probes/$d.txt" 2>/dev/null; }; then sel+=("$d"); fi
        done
        [ ${#sel[@]} -gt 0 ] || { aviso "Nenhum diagnostico cita ${cat:-a categoria}."; pausa; return; }
        probe=${sel[0]}
        AUTO_PROBES="${sel[*]}"
        info "Juntas: ${sel[*]}"
    else
        [ "$ESCOLHA" -le "$n" ] || return
        probe=${lista[$((ESCOLHA - 1))]}
    fi
    fi
    # o pcs-at escolhido no menu: os enderecos que a investigacao pede. Sem nenhum, ele sai (nao mediria nada)
    if [ -z "$AUTO" ] && { [ "$probe" = pcs-at ] || [[ " $AUTO_PROBES " == *" pcs-at "* ]]; }; then
        PROBE_PCS=$(python3 -I "$HERE/pcs_needed.py" "$RUN/investigacao.json" 2>/dev/null)
        if [ -n "$PROBE_PCS" ]; then
            info "pcs-at: o jogo e recompilado com o gancho em $PROBE_PCS (de 4 a 60 minutos a mais)"
        else
            aviso "pcs-at: a investigacao nao pede registrador em endereco nenhum. Ele fica de fora."
            AUTO_PROBES=$(printf '%s' "$AUTO_PROBES" | tr ' ' '\n' | grep -vx pcs-at | tr '\n' ' ')
            [ "$probe" = pcs-at ] && { probe=${AUTO_PROBES%% *}; [ -n "$probe" ] || { pausa; return; }; }
        fi
    fi
    local g
    # 99 = voltar (2026-11-13): de novo "Qual diagnostico?"
    pergunta_jogo || { [ -z "$AUTO" ] && etapa_medir; return; }
    g=$JOGO
    pergunta "Segundos de jogo" "$([ "$TARGET" = ios ] && echo "${SNX_IOS_SECS:-60}" || echo 60)" || { etapa_medir; return; }
    local secs=$REPLY
    case $TARGET in
    ios) info "Isto aplica $probe na $TESTE, instala no iPhone (cerca de 15 minutos) e roda o jogo por $secs s."
         info "Precisa: iPhone desbloqueado, no Wi-Fi, sem cabo, LocalDevVPN ligado." ;;
    sim) info "Isto aplica $probe na $TESTE, compila o app do simulador e roda o jogo por $secs s no simulador." ;;
    *) info "Isto aplica $probe na $TESTE, compila o runtime de macOS e roda o jogo por $secs s no $(alvo_nome)." ;;
    esac
    sim "Comecar?" || return
    local base
    base=$(git -C "$SRC" rev-parse HEAD)
    [ -e "$TESTE/.git" ] || git -C "$SRC" worktree add --detach "$TESTE" "$base" >/dev/null ||
        { erro "Nao criei a worktree."; pausa; return; }
    if [ -n "$(git -C "$TESTE" status --porcelain --untracked-files=no)" ]; then
        git -C "$TESTE" diff > "$RUN/wt-test-anterior.diff"
        info "A $TESTE tinha mudancas: guardadas em $RUN/wt-test-anterior.diff."
        limpa_teste
    fi
    git -C "$TESTE" checkout -q --detach "$base"
    apply_base
    # um diagnostico escrito sobre outra base (a branch do Switch 2 mudou o svcGetInfo, 2026-11-01) aplica com uma
    # linha de contexto, onde as linhas vizinhas mudaram: -C1 antes de desistir
    git -C "$TESTE" apply "$(probe_patch "$probe")" 2> /dev/null || git -C "$TESTE" apply -C1 "$(probe_patch "$probe")" ||
        { erro "O diagnostico nao aplica em ${base:0:8}."; pausa; return; }
    # no modo automatico, os outros diagnosticos da categoria tambem (AUTO_PROBES): juntos mostram mais
    local outro
    for outro in ${AUTO_PROBES:-} $(probes_sempre); do
        case "+$probe+" in *"+$outro+"*) continue ;; esac
        { git -C "$TESTE" apply "$(probe_patch "$outro")" 2> /dev/null || git -C "$TESTE" apply -C1 "$(probe_patch "$outro")"; } &&
            probe="$probe+$outro" || aviso "$outro nao aplica junto: ficou de fora"
    done
    # o build de lab abre sozinho o jogo do Documents/autorun.txt (o play-ios.sh o envia). Sem isso o main espera um
    # toque no iPhone, e em 2026-10-29 o jogo so abriu depois dos 60 s do play-ios.sh
    local extra
    for extra in "$HERE"/probes/_*.patch; do
        [ -f "$extra" ] || continue
        # so o _autorun e obrigatorio: sem o _vkcaps (2026-10-31), o build segue
        case $(basename "$extra") in
        _autorun*) git -C "$TESTE" apply "$(probe_patch "$extra")" || { limpa_teste; erro "$(basename "$extra") nao aplica em ${base:0:8}."; pausa; return; } ;;
        *) aplica_lab "$TESTE" "$(probe_patch "$extra")" || aviso "$(basename "$extra") nao aplica em ${base:0:8}: ficou de fora" ;;
        esac
    done
    # alguns segundos de compilacao antes de 15 minutos de build (check_compile.py)
    # uma probe que nao compila nesta base sai sozinha, e as outras medem (2026-11-05: um probe_ns sem declaracao
    # derrubou a medicao inteira de duas rodadas). So para quando nada sobra ou o erro nao e de uma probe
    local cc ruins="" p f fora
    cc=$(python3 -I "$HERE/check_compile.py" "$TESTE" 2>&1)
    if [ $? -ne 0 ]; then
        printf '%s\n' "$cc" | grep -v ' compiles (' > "$RUN/medir-compila.txt"
        for f in $(printf '%s\n' "$cc" | sed -n 's/^\(src\/[^ ]*\) .*does not compile.*/\1/p' | sort -u); do
            for p in $(printf '%s' "$probe" | tr '+' ' '); do
                grep -q "^+++ b/$f\$" "$(probe_patch "$p")" 2>/dev/null && case " $ruins " in *" $p "*) ;; *) ruins="$ruins $p" ;; esac
            done
        done
        for p in $ruins; do
            tira_lab "$TESTE" "$(probe_patch "$p")"
        done
        fora=$(printf '%s' "$probe" | tr '+' '\n' | grep -vxF -f <(printf '%s\n' $ruins) | paste -sd+ -)
        if [ -n "$ruins" ] && [ -n "$fora" ] && python3 -I "$HERE/check_compile.py" "$TESTE" >> "$RUN/medir-compila.txt" 2>&1; then
            aviso "Nao compilam nesta base, ficaram de fora:$ruins ($RUN/medir-compila.txt)"
            probe=$fora
        else
            limpa_teste
            erro "Os patches nao compilam: nada foi instalado. Primeiro erro: $(grep -m1 'error:' "$RUN/medir-compila.txt" | sed "s|$TESTE/||" | cut -c1-200)"
            pausa; return
        fi
    fi
    local antes inicio
    antes=$(ls -1dt "$RUNS_DIR"/*/ 2>/dev/null | head -1)
    inicio=$(date +%s)
    if [ "$TARGET" = sim ]; then
        :   # o simulador: o jogar_sim compila o app da wt-test, com o diagnostico
    elif [ "$TARGET" = macos ]; then
        # no Mac: o build de macOS da wt-test com o diagnostico, e o jogo roda com esse runtime (jogar_mac)
        if ! (cd "$TESTE" && antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/macos" && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" >/dev/null &&
            nice -n 10 cmake --build --preset macos --parallel "$JOBS") > "$RUN/build-medir.txt" 2>&1 < /dev/null; then
            erro "O build de macOS com o diagnostico falhou ($RUN/build-medir.txt)."; limpa_teste; pausa; return
        fi
    elif ! { antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/ios"; antes_de_pesar "o build" && stale_sdk_fix "$TESTE/build/macos"; instala_app_ios medida; }; then
        erro "A instalacao falhou."; limpa_teste; pausa; return
    fi
    # PROBE_PCS (etapa 6d, Fernando 2026-10-30): o codigo do jogo recompilado pelo recompilador da wt-test, com o gancho
    # do pcs-at.patch antes de cada endereco. Depois da medicao, o codigo volta ao de antes (recompile sem o gancho)
    local gpcs
    gpcs=$(game_id "$g")
    if [ -n "${PROBE_PCS:-}" ]; then
        info "O jogo recompilado com o gancho em $PROBE_PCS (de 4 a 60 minutos)..."
        printf '%s %s\n' "$TARGET" "$gpcs" > "$RODADAS/.pcs-pendente"   # a proxima passada desfaz, se esta parar
        antes_de_pesar "a recompilacao"
        if [ "$TARGET" = macos ]; then
            (SRC=$TESTE SNX_PROBE_PCS=$PROBE_PCS nice -n 10 "$HERE/recompila-mac.sh" "$gpcs") > "$RUN/recompile-pcs.txt" 2>&1 < /dev/null
        else
            { (SRC=$TESTE SNX_PROBE_PCS=$PROBE_PCS nice -n 10 "$HOME/Documents/ScarletNX/lab/iphone/recompile-ios.sh" "$gpcs") &&
              { [ "$TARGET" != ios ] || "$HOME/Documents/ScarletNX/lab/iphone/push-game-ios.sh" "$gpcs" --code-only; }; } > "$RUN/recompile-pcs.txt" 2>&1 < /dev/null
        fi || { erro "A recompilacao com o gancho falhou ($RUN/recompile-pcs.txt)."; limpa_teste; pausa; return; }
        grep -q 'SNX_PROBE_PCS has' "$RUN/recompile-pcs.txt" || aviso "O recompilador nao leu o SNX_PROBE_PCS ($RUN/recompile-pcs.txt)."
    fi
    # o log do jogo no iPhone precisa estar vazio: em 2026-10-29 ele tinha o FATAL de uma execucao anterior, e o
    # play-ios.sh leu esse FATAL 10 s depois de abrir o StikDebug, antes de o jogo comecar
    local gid
    gid=$(game_id "$g")
    if [ "$TARGET" = ios ]; then
    info "O log do jogo no iPhone fica vazio antes de rodar (o de antes iria enganar a leitura)."
    sim "Esvaziar Library/scarletnx/state/recompiled/$gid/$gid.log no iPhone?" ||
        { limpa_teste; info "Sem esvaziar, a medicao nao e confiavel. Parei."; pausa; return; }
    local vazio
    vazio=$(mktemp)
    phone_put "$vazio" "Library/scarletnx/state/recompiled/$gid/$gid.log" ||
        { rm -f "$vazio"; limpa_teste; erro "Nao consegui esvaziar o log no iPhone."; pausa; return; }
    rm -f "$vazio"
    # o autorun do build de lab le o autorun.txt da pasta de dados do app. O play-ios.sh o grava em Documents/, a
    # pasta de dados de 10-27. No main de hoje ela e Library/scarletnx (com config/, cache/ e state/): o arquivo vai
    # para as duas, e o jogo abre sozinho (em 2026-10-29 o app ficou na lista de jogos esperando um toque)
    local auto d2
    auto=$(mktemp)
    printf '%s' "$gid" > "$auto"
    for d2 in Library/scarletnx/autorun.txt Library/scarletnx/state/autorun.txt; do phone_put "$auto" "$d2" || :; done
    rm -f "$auto"
    fi   # so no iPhone
    if [ "$TARGET" != ios ]; then
        jogar_local "$gid" "$secs" "$TESTE" --fps_limit=15
    else
        jogar_com_toques "$gid" "$secs"
    fi
    limpa_teste   # o diagnostico sai da worktree: nunca fica para um teste ou um commit
    if [ -n "${PROBE_PCS:-}" ]; then
        info "O codigo do jogo volta ao de antes, sem o gancho..."
        if [ "$TARGET" = macos ]; then
            (SRC=$TOOLS nice -n 10 "$HERE/recompila-mac.sh" "$gpcs") >> "$RUN/recompile-pcs.txt" 2>&1 < /dev/null
        else
            { (SRC=$TOOLS nice -n 10 "$HOME/Documents/ScarletNX/lab/iphone/recompile-ios.sh" "$gpcs") &&
              { [ "$TARGET" != ios ] || "$HOME/Documents/ScarletNX/lab/iphone/push-game-ios.sh" "$gpcs" --code-only; }; } >> "$RUN/recompile-pcs.txt" 2>&1 < /dev/null
        fi && rm -f "$RODADAS/.pcs-pendente" ||
            aviso "O codigo do jogo ficou com o gancho: a proxima passada recompila sem ele ($RUN/recompile-pcs.txt)."
    fi
    local depois
    depois=$(ls -1dt "$RUNS_DIR"/*/ 2>/dev/null | head -1)
    if [ -z "$depois" ] || [ "$depois" = "$antes" ]; then
        erro "O play-ios.sh nao fez nenhuma execucao nova em $RUNS_DIR."; pausa; return
    fi
    if [ ! -s "${depois%/}/game.log" ]; then
        # log vazio: o jogo nao abriu. Em 2026-10-29 um aviso do iOS ("Apple Account Sign In Requested") ficou na
        # frente do StikDebug, e o toque do JIT nao aconteceu
        local foto
        foto=$(ls -1 "${depois%/}/shots/"*.png 2>/dev/null | tail -1)
        erro "O jogo nao abriu (o log ficou vazio). Veja o ultimo print: ${foto:-nenhum}"
        info "Causas comuns: um aviso do iOS na frente do StikDebug, o iPhone bloqueado, o LocalDevVPN desligado."
        pausa; return
    fi
    # o log tem de ser desta execucao: a hora dele (a do iPhone, mantida na copia) vem depois do inicio da etapa
    if [ "$(stat -f %m "${depois%/}/game.log")" -lt "$inicio" ]; then
        erro "O log do jogo e de antes desta etapa: o jogo nao rodou com o diagnostico. Rode a etapa de novo."
        pausa; return
    fi
    cp "${depois%/}/game.log" "$RUN/medicao.log"
    valores_da_medicao "$g" "$base" "$probe" || { pausa; return; }
    ok "Valores medidos: $(grep -c 'probe:' "$RUN/valores.txt" | tr -d ' ') linhas em $RUN/valores.txt"
    tail -15 "$RUN/valores.txt"
    info "O gerador (etapa 7) le o valores.txt, e a trava sai."
    sim "Seguir pra etapa 7 (gerar patch)?" && etapa_patch
}


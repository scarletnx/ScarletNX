# etapas/auto.sh: step 0: the automatic round. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
etapa_auto() {
    . "$HERE/etapas/auto/prepara.sh"
    local falhas=0 paradas=0   # rodadas seguidas com status 4 (paradas: M689, do teste exploratorio): na 4a, o opencode confere o plano e o patch
    local img_sem=0   # rodadas da imagem seguidas sem patch aceito (plano explora-60fps 1.1)
    local fps_sem=0   # rodadas de fps seguidas sem patch aceito (M258): fora do subshell da rodada, para a conta ficar
    local sem_ger=0 sig_sem="" sig_agora=""   # rodadas de falha seguidas sem patch de nenhum gerador, com a mesma assinatura
    local sem_jogo=0 sig_jogo="" runs_jogo=()   # M497: rodadas de falha seguidas sem patch no jogo, com a mesma assinatura
    local sem_igual=0 sig_igual="" runs_igual=()   # 2026-11-21: rodadas seguidas da mesma falha com patch no jogo e IGUAL
    local volta=1 status=2 acum="$RODADAS/acumulado-$(date +%Y%m%d_%H%M%S).diff" prox="" src0=$SRC
    : > "$acum"
    # a passada parte da main de agora com os patches aceitos por cima (aceitos_diff, Fernando, 2026-10-31)
    if aceitos_diff "$acum" "$src0"; then
        local acu=$ACUM n
        n=$(grep -c '^diff --git' "$acum")
        [ -e "$acu/.git" ] || git -C "$src0" worktree add --detach "$acu" "$(git -C "$src0" rev-parse HEAD)" >/dev/null
        git -C "$acu" checkout -q -- . && git -C "$acu" checkout -q --detach "$(git -C "$src0" rev-parse HEAD)"
        if git -C "$acu" apply --recount "$acum"; then
            SRC=$acu
            info "Base: main $(git -C "$src0" rev-parse --short=8 HEAD) com os patches aceitos ($n arquivos de $ACEITOS_BRANCH)."
            pendentes_na_base "$acu" "$acum"
        else
            # commit por commit: em 2026-11-02 a main ganhou o mesmo conserto do logscan de um commit da branch, o diff
            # inteiro nao aplicou, a passada partiu so da main, e o Z-A caiu de novo no svcBreak que o layout_for da mesma
            # branch corrige. Agora so o commit que nao aplica fica de fora
            git -C "$acu" checkout -q -- .
            : > "$acum"
            local c mb fora="" dentro=0 one
            mb=$(git -C "$ACEITOS_WT" merge-base "$ACEITOS_BRANCH" "$(git -C "$src0" rev-parse HEAD)")
            one=$(mktemp)
            for c in $(git -C "$ACEITOS_WT" rev-list --reverse "$mb..$ACEITOS_BRANCH"); do
                git -C "$ACEITOS_WT" show --format= "$c" -- src tests cmake dist CMakeLists.txt > "$one"
                if [ -s "$one" ] && git -C "$acu" apply --recount "$one" 2> /dev/null; then
                    cat "$one" >> "$acum"; dentro=$((dentro + 1))
                else
                    fora="$fora $(git -C "$ACEITOS_WT" log -1 --format='%h' "$c")"
                fi
            done
            rm -f "$one"
            # um commit que nao aplica na main nova: o rebase da branch num worktree temporario, com o Opus nos conflitos,
            # o check_compile.py e o build (rebase_alvo, base_main.sh). Em 2026-11-03 a main andou 123 commits, 7 dos 9
            # commits ficaram de fora, e a base sem o fix dos vk_desc_pools nao compilou. Um conflito sem solucao para a passada
            if [ -n "$fora" ]; then
                info "Commits de $ACEITOS_BRANCH que nao aplicam na main $(git -C "$src0" rev-parse --short=8 HEAD):$fora. Rebase num worktree temporario, com o Opus nos conflitos (uns 30 min com o build)..."
                [ -s "$acum" ] && { git -C "$acu" apply -R --recount "$acum" || git -C "$acu" checkout -q -- .; }
                # M111: o rebase da mesma ponta da branch sobre a mesma main sai do cache (2026-11-04: duas passadas
                # refizeram o mesmo rebase, uns 30 min cada). Fora de $RODADAS: cada pasta la e uma rodada. A chave tem
                # os dois sha, entao um commit novo na branch ou uma main nova faz o rebase de novo
                local cache
                cache=$HERE/rebase-cache/${TARGET:-ios}/$(git -C "$src0" rev-parse HEAD)-$(git -C "$ACEITOS_WT" rev-parse "$ACEITOS_BRANCH").diff
                if [ -s "$cache" ] && git -C "$acu" apply --check --recount "$cache" 2>/dev/null; then
                    cp "$cache" "$acum" && git -C "$acu" apply --recount "$acum"
                    ok "Rebase: do cache ($cache), sem refazer."
                else
                    . "$HERE/base_main.sh"
                    antes_de_pesar "o build"
                    if ! rebase_alvo "$src0" "$ACEITOS_BRANCH" "$ACEITOS_WT" "$acum" "$RODADAS/rebase-alvo.txt" ||
                        ! git -C "$acu" apply --recount "$acum"; then
                        erro "O rebase de $ACEITOS_BRANCH parou: ${REBASE_PAROU:-o diff do rebase nao aplica na $acu} ($RODADAS/rebase-alvo.txt). A passada nao monta uma base sem esse commit."
                        rel "PAROU: o rebase de $ACEITOS_BRANCH nao aplicou na base. corrija o rebase ($RODADAS/rebase-alvo.txt) e tente de novo."
                        pausa; return 1
                    fi
                    mkdir -p "${cache%/*}" && cp "$acum" "$cache"
                    ok "Rebase: os commits de $ACEITOS_BRANCH aplicam na main, com check_compile.py e build OK ($RODADAS/rebase-alvo.txt)."
                fi
                dentro=$(git -C "$ACEITOS_WT" rev-list --count "$mb..$ACEITOS_BRANCH") fora=""
            fi
            if [ "$dentro" -gt 0 ]; then
                SRC=$acu
                info "Base: main $(git -C "$src0" rev-parse --short=8 HEAD) com $dentro commit(s) de $ACEITOS_BRANCH."
                pendentes_na_base "$acu" "$acum"
            fi
            [ -n "$fora" ] && aviso "Commits de $ACEITOS_BRANCH que nao aplicam na main $(git -C "$src0" rev-parse --short=8 HEAD), fora desta passada:$fora (a main pode ja ter o mesmo conserto: rebase a branch)."
        fi
    elif ls "$PENDENTES"/*.diff > /dev/null 2>&1; then
        local acu=$ACUM
        [ -e "$acu/.git" ] || git -C "$src0" worktree add --detach "$acu" "$(git -C "$src0" rev-parse HEAD)" >/dev/null
        git -C "$acu" checkout -q -- . && git -C "$acu" checkout -q --detach "$(git -C "$src0" rev-parse HEAD)"
        pendentes_na_base "$acu" "$acum" && SRC=$acu
    fi
    scan_da_base "$SRC" && info "Resumo do log: o scanner da base ($SCAN_BIN)." || aviso "O scanner da base nao compilou ($RODADAS/scan-base.txt): fica o da wt-main."
    # no iPhone, a etapa 1 roda o app que esta la: o da base vai antes (o AUTO_FROM=7 comeca na etapa 7 e nao precisa)
    if [ "$TARGET" = ios ] && [ "${AUTO_FROM:-1}" -lt 7 ]; then
        info "Instalando no iPhone o app da base (uns 15 min depois de uma main nova)..."
        instala_base_ios "$SRC" "$acum" || { erro "O app da base nao instalou ($RODADAS/base-instalada.txt)."; rel "PAROU: o app da base nao instalou no iPhone. confira $RODADAS/base-instalada.txt e tente de novo."; pausa; return 1; }
        # pre-voo: o jogo abre e da um log em 25 s? Uma falha de ambiente (a VPN, o JIT, o app sem o autorun) para aqui,
        # com o motivo, e nao 30 min depois na etapa 1 (14 paradas assim de 10-31 a 11-01)
        info "Pre-voo: o jogo abre no iPhone e da um log? (uns 2 min)"
        local pv k tent pvlog="Library/scarletnx/state/recompiled/$gid/$gid.log" m
        for tent in 1 2; do
            # uma linha por passo: a saida da execucao vai para /dev/null, e a tela ficava parada uns 7 min (2026-11-04)
            titulo_janela "Pre-voo, tentativa $tent de 2"
            info "Pre-voo, tentativa $tent de 2: o jogo abre e roda 25 s no iPhone (uns 5 min com a espera do menu)..."
            AUTO=1 jogar_com_toques "$gid" 25 > /dev/null 2>&1
            pv=$(ls -1dt "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}"/*-"$gid"/ 2>/dev/null | head -1)
            [ -n "$pv" ] || { aviso "Pre-voo, tentativa $tent: o jogo nao criou pasta de run"; continue; }
            info "Pre-voo, tentativa $tent de 2: o jogo saiu. Lendo o log e a hora dele no iPhone..."
            # 3 more reads, 10 s apart: on 2026-11-04 12:05 the game ran (the captures), and all reads of the run failed
            # over Wi-Fi. The read 8 min later got the log
            for k in 1 2 3; do
                [ -s "${pv}game.log" ] && break
                sleep 10
                phone_get "$pvlog" "${pv}game.log" || :
            done
            # the log of this run changed on the phone after the run started. The runtime replaces the file at its
            # start, so the marker of the clear can go. On 2026-11-04 13:23 the game stayed on the menu, and the log
            # of 12:05 passed as this run's
            m=$(phone_mtime "$pvlog")
            # a hora que nao veio (o Wi-Fi caiu na leitura) nao e uma hora antiga: em 2026-11-04 22:23 o log desta run
            # (ate 29,96 s, o parado.txt) foi tratado como de antes, porque m vazio virava 0. Mais 2 leituras, e um log
            # sem hora fica, com um aviso. So uma hora que veio e e anterior ao inicio tira o log
            for k in 1 2; do [ -n "$m" ] && break; sleep 10; m=$(phone_mtime "$pvlog"); done
            if [ -s "${pv}game.log" ] && [ -z "$m" ]; then
                aviso "Pre-voo: nao deu para ler a hora do log no iPhone (o Wi-Fi?). O log fica como desta run."
                break
            fi
            if [ -s "${pv}game.log" ] && [ "$m" -ge "$(stat -f %m "${pv}.inicio" 2>/dev/null || echo 0)" ]; then break; fi
            [ -s "${pv}game.log" ] && mv "${pv}game.log" "${pv}game.log.de-antes"
            # a copia por HTTP desta run (probes/_logsink-ios.patch), quando os canais de antes deram um log antigo
            # ou nenhum: sink_copy so aceita uma copia que mudou depois do .inicio
            if sink_copy "$pvlog" "${pv}game.log"; then ok "Pre-voo: o log veio pela copia HTTP."; break; fi
            aviso "Pre-voo: o log no iPhone e de antes desta run, ou nao veio (o jogo nao abriu?). Tentativa $tent de 2."
        done
        # so a marca da limpeza (1 linha, sem "[ hora") nao e log: o jogo nao abriu (2026-11-09, o JIT nao veio)
        if [ -z "$pv" ] || ! grep -a -q '^\[ *[0-9]' "${pv}game.log" 2>/dev/null; then
            erro "Pre-voo: o jogo nao deu log no iPhone. $(cat "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}/.parou" 2>/dev/null) (pasta $pv)"
            info "Confira: iPhone desbloqueado, LocalDevVPN ligado, nenhum aviso do iOS na tela."
            rel "PAROU: o pre-voo nao obteve log do jogo no iPhone. confira o iPhone, a VPN e o JIT, e tente de novo."
            pausa; return 1
        fi
        ok "Pre-voo: o jogo abriu e deu log ($(wc -l < "${pv}game.log" | tr -d ' ') linhas)."
        # sem JIT, o codigo que o AOT perdeu para o jogo: o ciclo dos hints (ios_sem_jit_hints.sh) o junta antes da rodada 1,
        # ate o jogo passar 5 min sem pedir codigo. Em 2026-11-02 foram 4 enderecos ate a customizacao da aparencia
        if [ -n "${SNX_IOS_SEM_JIT:-}" ]; then
            info "Sem JIT: o ciclo dos hints junta o codigo que o AOT perdeu (uns 5 min por endereco que falta)..."
            ios_roteiro "$gid"
            "$HERE/ios_sem_jit_hints.sh" "$gid" 10 300 > "$RODADAS/hints-$(date +%Y%m%d_%H%M).txt" 2>&1
            info "Sem JIT, hints: $(tail -1 "$(ls -1t "$RODADAS"/hints-*.txt | head -1)" | cut -c1-160)"
        fi
    fi
    while [ $volta -le "$maxv" ] && { [ $status -eq 2 ] || [ $status -eq 3 ] || [ $status -eq 4 ]; }; do
        . "$HERE/etapas/auto/rodada.sh"
        . "$HERE/etapas/auto/avalia.sh"
    done
    . "$HERE/etapas/auto/fecha.sh"
}

# arquivos sugeridos pra cada categoria (ponto de partida, voce pode trocar)

. "$HERE/etapas/auto/sugestao.sh"

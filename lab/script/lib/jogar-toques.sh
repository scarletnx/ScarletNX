# jogar-toques.sh (parte 7)
# jogar_com_toques (M1256): o caminho do iPhone numa run. A funcao principal chama as partes; as partes veem as
# variaveis dela (bash escopo dinamico), e um return 1 de uma parte vira "|| return 1" no chamador. As partes que
# fazem a run estao em jogar-toques-run.sh, carregado aqui.
. "$(dirname "${BASH_SOURCE[0]}")/jogar-toques-run.sh"
_toques_secs() {
    local gid=$1 secs=$2 _tfps=${SNX_IOS_FPS:-10}
    [ "${_tfps:-0}" -le 0 ] 2>/dev/null && _tfps=$(fps_piso "$gid")
    [ "${SNX_BASE_MODO:-}" = erro ] && [ -s "$HERE/roteiros/$gid.ini" ] &&
        secs=$(secs_roteiro "$(sed -n 's/^script=//p' "$HERE/roteiros/$gid.ini" | head -1)" "$secs" "$_tfps")
    printf '%s\n' "$secs"
}
jogar_com_toques() {
    local gid=$1 secs=$2 dir n=0 t0 glog="Library/scarletnx/state/recompiled/$1/$1.log" fim=ran mao=""
    export JOGO_DIR=""
    local t_ini
    t_ini=$(date +%s)   # o inicio da espera antes do jogo (espera.txt)
    # o processo do jogo e o nome dele no log do sistema: o do LiveContainer quando o jogo roda nele (SNX_IOS_LC, as
    # teorias tipo app). Lidos aqui, nao quando o arquivo carrega: a teoria liga o SNX_IOS_LC no meio da passada
    local proc=ScarletNX.app/scarletnx nome=scarletnx
    [ -n "${SNX_IOS_LC:-}" ] && proc=LiveContainer.app/ nome=livecontainer
    # os botoes e o nome do roteiro do jogo, sem driver (2026-11-02). O modo "Eu jogo": sem roteiro, a pessoa joga
    if [ "${SNX_BASE_MODO:-}" = manual ]; then SNX_JOGA=0 ios_roteiro "$gid"; else ios_roteiro "$gid"; fi
    secs=$(_toques_secs "$gid" "$secs")
    type ios_garante_dados >/dev/null 2>&1 && ios_garante_dados "$gid"
    # 10 fps fora dos testes de desempenho, para gastar menos bateria (Fernando, 2026-11-02). Uma teoria de desempenho
    # (opcao 7) passa SNX_IOS_FPS=0: com o 10 fixo, ela media so o limite (2026-11-05)
    # SNX_IOS_RES: a resolution do objetivo fps (1). Vazia, os inis ficam com a resolution que tem
    ios_fps "${SNX_IOS_FPS:-10}" "$gid" "${SNX_IOS_RES:-}" || {
        printf '%s\n' "o ini do jogo de Switch 2 nao recebeu memory_fit_mode=1 (Library/scarletnx/config/recompiled/$gid/$gid.ini)" > "$RUNS_DIR/.parou"
        return 1
    }
    local sem_senha=""
    _toques_escolhe || return 1
    _toques_vpn || return 1
    rm -f "$RUNS_DIR/.parou"
    dir=$RUNS_DIR/$(date +%Y-%m-%d_%H%M%S)-$gid
    mkdir -p "$dir/shots"
    export JOGO_DIR=$dir
    # o terceiro canal do log (probes/_logsink-ios.patch): o receptor no Mac e o logsink.txt no iPhone, em todos os
    # modos de abrir o jogo. Uma falha aqui nunca para a run
    logsink_put
    # ta: a hora do launch do app, a base do duracao.txt. O t0 vem depois dos toques (ate 120 s do menu), e a folga da
    # morte saia negativa: um log de 72 s numa espera de 41 s (2026-11-03)
    local ta
    ta=$(date +%s)
    _toques_abre || return 1
    t0=$(date +%s)
    local slog_pid=""
    _toques_log_syslog
    local passo=${SNX_IOS_SHOT_S:-10} t_le manual="" rc motivo
    _toques_passo_manual
    _toques_roda; _toques_leitura_final
    # a log that stops is not yet a dead app: on 2026-11-03 the log stopped at 87.8 s, and iOS killed the app 30 s later
    # (exceeded mem limit: ActiveHard 4096 MB). The capture and the JetsamEvent wait until the app is gone, 90 s at most
    # also a run that ends on its time with the log stopped at the last read (2026-11-03 22:54: the log stopped at 84.9 s,
    # the time ended first, and the capture stopped before the kill)
    local morre="" espera_fim=0
    _toques_espera_morte
    _toques_syslog_fim
    _toques_jetsam
    # o tempo desde o launch do app (ta), nao desde o fim dos toques: um log que para muito antes dele, sem FATAL, e o
    # sistema que fechou o app (classify.py --morte)
    printf '%s\n' "$(( $(date +%s) - ta ))" > "$dir/duracao.txt"
    _toques_sem_fatal
    _toques_sem_log

    [ -s "$dir/game.log" ] || fim=no-log
    _toques_console
    _toques_resultado
}

# _toques_escolhe: o menu "como abrir o jogo" (sem AUTO) e a escolha: mao, sem senha. Ajusta mao e sem_senha da
# funcao principal (bash escopo dinamico)
_toques_escolhe() {
    # Fernando, 2026-10-30: no modo manual, o script pergunta antes se abre o jogo sozinho ou se a pessoa abre
    if [ -z "$AUTO" ]; then
        menu "Como abrir o jogo no iPhone?" "Sozinho, digitando a senha: o driver de UI toca no StikDebug e no jogo" \
            "Sozinho, sem senha: o link do JIT e o autorun.txt, sem driver de UI" \
            "Eu abro a mao (o script so espera e pega o log)" "Voltar"
        [ "$ESCOLHA" = 4 ] && return 1
        [ "$ESCOLHA" = 2 ] && SNX_IOS_SEM_SENHA=1
        [ "$ESCOLHA" = 3 ] && mao=1
    fi
    sem_senha=${SNX_IOS_SEM_SENHA:-}
    [ -n "$mao" ] && sem_senha=""
    return 0
}

# _toques_vpn: sem o modo manual nem o sem senha, o LocalDevVPN tem que estar ligado
_toques_vpn() {
    if [ -z "$mao" ] && [ -z "$sem_senha" ] && ! ios_vpn; then
        erro "$IOS_PAROU"
        mkdir -p "$RUNS_DIR"; printf '%s\n' "$IOS_PAROU" > "$RUNS_DIR/.parou"
        return 1
    fi
    return 0
}


# _toques_abre: o caminho de abrir o jogo: o modo manual, o sem senha ou o normal (com o JIT e o menu)
_toques_abre() {
    if [ -n "$mao" ]; then
        _toques_abre_mao
    elif [ -n "$sem_senha" ]; then
        confere_stikdebug || return 1
        _toques_abre_sem_senha || return 1
    else
        confere_stikdebug || return 1
        _toques_abre_normal || return 1
    fi
    return 0
}

# o modo "Eu abro a mao": a pessoa abre o jogo e aperta Enter
_toques_abre_mao() {
        # the marker line before the run, as in the sem_senha branch: a game that never started left the log of the run
        # before as this run's
        printf 'lab: log cleared before the run %s\n' "$(date +%H:%M:%S)" > "$dir/vazio.log"
        phone_put "$dir/vazio.log" "$glog" 2>/dev/null || :
        sem_last_run_ios
        info "Abra o StikDebug, ligue o JIT do ScarletNX e abra o jogo $gid no iPhone."
        read -r -p "Aperte Enter quando o jogo comecar a abrir: " _
        ta=$(date +%s)
}

# o jogo abre pelo link do JIT e pelo autorun.txt, sem o driver de UI
_toques_abre_sem_senha() {
        info "Sem senha: o link do JIT abre o ScarletNX pelo StikDebug, e o autorun.txt abre o jogo $gid..."
        para_apps_ios || { printf '%s\n' "um app do jogo continuou vivo antes da run" > "$RUNS_DIR/.parou"; return 1; }
        # o log do jogo vazio antes: o laco abaixo le o log do iPhone, e o FATAL de uma execucao antiga parecia novo
        # one line, not an empty file: afcclient did not replace the log with an empty one, and a game that never
        # started left the log of the run before as this run's (2026-11-02, a notice of the setup held the autorun)
        printf 'lab: log cleared before the run %s\n' "$(date +%H:%M:%S)" > "$dir/vazio.log"
        phone_put "$dir/vazio.log" "$glog" 2>/dev/null || :
        sem_last_run_ios
        # o build de lab abre o jogo de Documents/autorun.txt (probes/_autorun-ios.patch) e apaga o arquivo
        printf '%s\n' "$gid" > "$dir/autorun.txt"
        # a queda de conexao do devicectl (CoreDeviceError 7000, "The connection to the remote device was interrupted",
        # 2026-11-04 15:07) parou a rodada na primeira falha. Agora: 30 s, o iPhone conferido (devicectl-info.txt) e mais
        # 2 tentativas. O .parou leva a ultima linha do erro do devicectl (autorun.err)
        # ate 5 tentativas, com a espera dobrando a cada uma (30, 60, 120 e 240 s). O erro de cada tentativa fica em autorun.err
        local tent_a erro_a espera_a=30
        for tent_a in 1 2 3 4 5; do
            phone_put "$dir/autorun.txt" "Documents/autorun.txt" 2> "$dir/autorun.err" &&
                phone_get "Documents/autorun.txt" "$dir/autorun.chk" >/dev/null 2>&1 &&
                cmp -s "$dir/autorun.txt" "$dir/autorun.chk" && break
            if [ "$tent_a" -eq 5 ]; then
                erro_a=$(grep -v -E '^[[:space:]-]*$' "$dir/autorun.err" | tail -1 | sed 's/^[[:space:]]*//')
                printf '%s\n' "falha ao transferir autorun.txt depois de 5 tentativas (o iPhone responde?): ${erro_a:-sem erro do devicectl}" > "$RUNS_DIR/.parou"
                return 1
            fi
            aviso "O autorun.txt nao foi para o iPhone (tentativa $tent_a de 5): espero $espera_a s e confiro o iPhone."
            sleep "$espera_a"
            espera_a=$((espera_a * 2))
            limite 30 xcrun devicectl device info details --device "$UDID" >> "$dir/devicectl-info.txt" 2>&1 || :
        done
        # ta de novo: sem isso o duracao.txt conta a espera das tentativas, e a rodada parece uma morte do app
        ta=$(date +%s)
        if [ -n "${SNX_IOS_LC:-}" ]; then   # o app estatico como hospede do LiveContainer: o link dele abre o ScarletNX
            limite 90 xcrun devicectl device process launch --terminate-existing --device "$UDID" \
                --payload-url "livecontainer://livecontainer-launch?bundle-name=org.scarletnx.app" "$LC_BUNDLE" > "$dir/jit.log" 2>&1 || :
        elif [ -n "${SNX_IOS_SEM_JIT:-}" ]; then   # o codigo do jogo esta no app: abre direto, sem o StikDebug
            limite 90 xcrun devicectl device process launch --terminate-existing --device "$UDID" "$BUNDLE" > "$dir/jit.log" 2>&1 || :
        else
        limite 60 xcrun devicectl device process launch --device "$UDID" --payload-url "stikjit://enable-jit?bundle-id=$BUNDLE" "$STIK" \
            > "$dir/jit.log" 2>&1 || :
        fi
    return 0
}

# o jogo abre pelo driver de UI: o StikDebug, o JIT, o menu e os toques
_toques_abre_normal() {
    info "Abrindo o StikDebug, ligando o JIT e tocando em Games e no jogo (sem toque seu)..."
    # fecha os dois apps antes, como o play-ios.sh: em 2026-10-29 o StikDebug abriu com a folha "Running
    # universal.js" da sessao anterior por cima, e o botao do JIT ficou coberto
    # o devicectl nao fecha o ScarletNX (2026-12-07): o driver fecha pelo XCUITest (passo kill) antes da checagem
    UDID=$UDID limite 60 "$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" "kill|$BUNDLE" >> "$dir/ui.log" 2>&1 || :
    para_apps_ios || { printf '%s\n' "um app do jogo continuou vivo antes da run" > "$RUNS_DIR/.parou"; return 1; }
    # the marker line before the run, as in the sem_senha branch: a game that never started left the log of the run
    # before as this run's
    printf 'lab: log cleared before the run %s\n' "$(date +%H:%M:%S)" > "$dir/vazio.log"
    phone_put "$dir/vazio.log" "$glog" 2>/dev/null || :
    sem_last_run_ios
    # Fernando, 2026-10-31, medido com ~/Documents/ScarletNX/lab/sw/toques-cronometro.sh (uma captura por segundo): o driver abre o
    # StikDebug sozinho (o passo label), entao o launch pelo devicectl e as esperas de 2 s e 4 s sairam. Depois do toque
    # no JIT, o script espera o menu do ScarletNX aparecer (bege nas capturas), em vez de 10 s fixos: no dia 30 o JIT
    # levou 4 s numa vez e quase 60 s em outra, e os toques de 10 s depois cairam no StikDebug
    # 2026-12-07: o toque no botao "Enable JIT" abria o ScarletNX sem o JIT (o jogo nao gravava log). O que deu o JIT foi o
    # o universal.js precisa estar atribuido ao ScarletNX no StikDebug (menu do toque longo > Assign Script). Com ele,
    # o toque em "Enable JIT for ScarletNX" mostra "Running universal.js". Sem essa tela, o passo para antes do jogo
    UDID=$UDID limite 180 "$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" "tapif|$STIK|Done|2;label|$STIK|Enable JIT for ScarletNX;wait|3;has|$STIK|Running universal.js|10;at|$BUNDLE|0.5|0.5;wait|4;alerts|4" \
        > "$dir/ui.log" 2>&1
    if ! grep -q 'SESSION has Running universal.js yes' "$dir/ui.log"; then
        erro "O JIT nao ficou ativo: a tela 'Running universal.js' do StikDebug nao apareceu (capturas em $dir/shots)."
        printf '%s\n' "o JIT nao ficou ativo (sem a tela Running universal.js)" > "$RUNS_DIR/.parou"
        return 1
    fi
    # Fernando, 2026-10-30: os piores tempos das 5 medicoes como piso. O menu levou de 4 a 6 s depois do toque no JIT:
    # o script espera 6 s antes da primeira captura, e depois o menu (2 capturas seguidas), por ate 120 s
    sleep 6
    # a system alert of iOS (the local network one of a new install, 2026-12-10) hides the menu: the driver taps
    # "Allow" (tapif, as the "Done" of StikDebug) and the script waits for the menu one more time
    if ! espera_menu "$dir" 120 && ! { UDID=$UDID limite 60 "$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" \
            "tapif|$BUNDLE|Allow|5" >> "$dir/ui.log" 2>&1 && grep -q 'SESSION tapif' "$dir/ui.log" && espera_menu "$dir" 60; }; then
        erro "O menu do ScarletNX nao apareceu em 120 s depois do toque no JIT (as capturas estao em $dir/shots)."
        printf '%s\n' "o menu do ScarletNX nao apareceu depois do JIT" > "$RUNS_DIR/.parou"
        return 1
    fi
    UDID=$UDID limite 180 "$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" \
        "at|$BUNDLE|$TOQUE_OK_LAST_RUN;wait|2;at|$BUNDLE|$TOQUE_GAMES;wait|3" >> "$dir/ui.log" 2>&1
    _toques_localiza_nsp "$dir"
    UDID=$UDID limite 180 "$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" \
        "at|$BUNDLE|0.25|${ZA_LINHA:-0.197};wait|2;at|$BUNDLE|0.25|${ZA_LINHA:-0.197}" >> "$dir/ui.log" 2>&1
    return 0
}

# _toques_localiza_nsp DIR: no Games do ScarletNX, abre o Z-A e escolhe "Locate..." (Localizar) na pasta Downloads do
# File Provider, onde o NSP esta (2026-12-07: o app esquece o arquivo a cada abertura, e a copia pelo devicectl nao entra
# nessa pasta). Coordenadas medidas numa captura de 2556x1179: a linha do Z-A, o Locate... do menu e o 20__PokemonLegendsZA
# (5o item da lista). Depois, a captura fica em DIR/shots/localiza-nsp.png para conferir.
_toques_localiza_nsp() {
    local dir="$1" linha="0.197" lay
    info "Localizando o NSP do Z-A no ScarletNX (Locate... e o arquivo 20__PokemonLegendsZA)..."
    # a lista muda: com a secao "Recent Games" em cima, a linha do Z-A desce de 0,197 para 0,282 (2026-12-07). Uma captura
    # do ponto (0,30 0,197) diz qual e: fundo bege = secao Recent; faixa escura = a linha do Z-A na lista principal
    UDID=$UDID limite 60 xcrun devicectl device capture screenshot --device "$UDID" --destination "$dir/shots/antes-localiza.png" >/dev/null 2>&1 || :
    lay=$(python3 -I -c 'import sys
from PIL import Image
im = Image.open(sys.argv[1]).convert("RGB"); w, h = im.size
print("recent" if im.getpixel((int(0.30 * w), int(0.197 * h))) == (218, 214, 190) else "principal")' "$dir/shots/antes-localiza.png" 2>/dev/null) || lay=principal
    [ "$lay" = recent ] && linha="0.282"
    ZA_LINHA="$linha"
    info "Lista: $lay (linha do Z-A em $linha)"
    UDID=$UDID limite 120 "$HOME/Documents/ScarletNX/lab/lab/ios-ui/device-test.sh" \
        "at|$BUNDLE|0.258|$linha;wait|2;at|$BUNDLE|0.806|0.662;wait|3;at|$BUNDLE|0.821|0.521;wait|3" >> "$dir/ui.log" 2>&1
    UDID=$UDID limite 60 xcrun devicectl device capture screenshot --device "$UDID" --destination "$dir/shots/localiza-nsp.png" >/dev/null 2>&1 || :
}

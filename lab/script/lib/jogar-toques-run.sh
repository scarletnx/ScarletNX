# jogar-toques-run.sh (M1256): as partes da run do iPhone que jogar_com_toques (jogar-toques.sh) chama.
# Elas veem as variaveis da funcao principal (bash escopo dinamico).
# o log do jogo limpo antes da run, e o syslog do iPhone durante ela
_toques_log_syslog() {
    # tempos.tsv:762: a etapa 1 levou 277 s, e a mediana das ultimas 20 e 127 s. A espera antes do jogo (os inis, a VPN,
    # o JIT e o menu) vai para espera.txt, e uma espera de mais de 60 s vira um aviso. Sem a espera da pessoa (mao)
    if [ -z "$mao" ]; then
        printf '%s\n' "$((t0 - t_ini))" > "$dir/espera.txt"
        [ $((t0 - t_ini)) -gt 60 ] && aviso "Espera de $((t0 - t_ini)) s antes do jogo no iPhone (os inis, a VPN, o JIT e o menu: $dir/espera.txt)."
    fi
    : > "$dir/game.log"
    rm -f "$dir/parado.txt"; u_antes="" parado=0
    # o log do sistema do iPhone durante a run (Fernando, 2026-11-03: "quanto mais logs ... melhor"). O iOS mata o app
    # por memoria sem linha no log do jogo, e o kernel escreve o motivo ("memorystatus: killing ... (per-process-limit)").
    # So as linhas do kill e da saida do app: o log todo tem uns 2000 linhas por segundo, e "runningboard" pegava o
    # RunningBoardServices de todo processo (10000 linhas numa run de 2026-11-03, sem o kill)
    : > "$dir/.inicio"   # the JetsamEvent reports newer than this file are of this run
    if command -v idevicesyslog >/dev/null; then
        # the pid of idevicesyslog itself: it ignores SIGPIPE, so a kill of the grep left it, and the run waited for it
        # (2026-11-03, a preflight of 23 min)
        idevicesyslog $(rede) -u "$UDID" 2>/dev/null \
            > >(grep -a --line-buffered -i -E "memorystatus: .*$nome|$nome.*(exceeded|jetsam|killing|termination reported|Process exited|exited\$)|(ReportSystemMemory|ReportCrash).*$nome" |
                grep -a --line-buffered -v -E 'state update|SUPPRESSING|reaper' > "$dir/syslog.txt") &
        slog_pid=$!
    fi
}

# o passo das capturas e o modo "Eu jogo" (o Enter da pessoa)
_toques_passo_manual() {
    # o modo "Ate o erro": um print por segundo, para o vigia da imagem (10 capturas seguidas sao 10 s, como no Mac)
    [ "${SNX_BASE_MODO:-}" = erro ] && passo=1
    # o modo "Eu jogo": sem tempo e sem a checagem do log parado, ate o Enter da pessoa (ou um crash)
    if [ "${SNX_BASE_MODO:-}" = manual ] && { : < /dev/tty; } 2>/dev/null; then
        manual=1
        info "Jogue no iPhone. Aperte Enter aqui quando terminar."
        parar_pausa
    fi
}

# o laco da run: capturas, leitura do log e o parado
_toques_roda() {
    while [ -n "$manual" ] || [ $(( $(date +%s) - t0 )) -lt $((secs + 15)) ]; do
        # o print a cada SNX_IOS_SHOT_S (1 s no objetivo imagem, para referencia.py), e o log lido a cada 10 s, como
        # antes: parado conta leituras de 10 s
        t_le=$(( $(date +%s) + 10 ))
        while :; do
            if [ -n "$manual" ]; then
                read -r -t "$passo" _ < /dev/tty; rc=$?
                [ "$rc" -gt 128 ] || { fim=manual; break; }   # 0 e o Enter, 1 o fim da entrada
            else sleep "$passo"; fi
            n=$((n + 1))
            # SNX_SEM_CAPTURAS=1 (as runs do fps): sem o print, que custa frames ao jogo (plano explora-60fps 1.2)
            [ -z "${SNX_SEM_CAPTURAS:-}" ] && { limite 60 xcrun devicectl device capture screenshot --device "$UDID" \
                --destination "$dir/shots/$(printf %03d $n)-$(( $(date +%s) - t0 ))s.png" >/dev/null 2>&1 || :; }
            [ "$(date +%s)" -ge "$t_le" ] && break
        done
        if [ "$fim" = manual ]; then phone_get "$glog" "$dir/game.log" || :; fim=ran; break; fi
        phone_get "$glog" "$dir/game.log" || continue
        if grep -a -q "FATAL\|Crash (signal" "$dir/game.log"; then fim=crash; break; fi
        # o modo "Ate o erro": o vigia le o log copiado, e o primeiro problema acaba a run e fecha o app
        if [ "${SNX_BASE_MODO:-}" = erro ] && ! motivo=$(vigia_jogo "$dir" "$dir/game.log" "$dir/shots"); then
            vigia_para "$motivo" "$dir"; para_apps_ios || :; fim=vigia; break
        fi
        [ -n "$manual" ] && continue
        # the game writes a line each 5 s at the least (perf:): a log that stays the same at two reads in a row, with
        # no FATAL, is an app that the system closed (2026-11-02: a wait of 15 s more than the run hid it). parado.txt
        # tells classify.py --morte
        u=$(grep -a -o '^\[ *[0-9.]*\]' "$dir/game.log" | tail -1 | tr -d '[] ')
        if [ -n "$u" ] && [ "$u" = "${u_antes:-}" ]; then parado=$((${parado:-0} + 1)); else parado=0; fi
        u_antes=$u
        # o Switch 2 no iPhone fica 54,6 s sem linha no loading (2026-11-06): 9 leituras (uns 90 s), e nao 2
        if [ "$parado" -ge "$([ "${SNX_SW2:-0}" = 1 ] && echo 9 || echo 2)" ]; then printf '%s\n' "$u" > "$dir/parado.txt"; fim=parado; break; fi
    done
    [ -n "$manual" ] && parar_volta
}

# a ultima leitura do log quando a run acabou no tempo
_toques_leitura_final() {
    # o tempo da run acabou: mais uma leitura do log, ate 3 tentativas com 10 s entre elas. Uma queda do Wi-Fi no fim da
    # run deixava o log de uma leitura antiga, e classify.py --morte dava KILLED_BY_SYSTEM. Sem leitura, a hora vai para
    # leitura-perdida.txt, e classify.py nao conta a morte
    if [ "$fim" = ran ]; then
        local tent_l
        for tent_l in 1 2 3; do
            phone_get "$glog" "$dir/game.log" && break
            if [ "$tent_l" -eq 3 ]; then
                date '+%Y-%m-%d %H:%M:%S' > "$dir/leitura-perdida.txt"
                aviso "iPhone: o log do jogo nao veio depois de 3 tentativas no fim da run (leitura-perdida.txt)."
                break
            fi
            sleep 10
        done
    fi
}

# a espera do fim do app (90 s) e a pausa, para dizer se morreu
_toques_espera_morte() {
    # each run that did not crash waits until the app is gone, 90 s at most, with the capture still on: the kill comes
    # after the log stops, and the log can stop after the run's time (2026-11-04 03:27: the app died after the time of
    # the run, and the capture had stopped). An app gone in the wait is an app that died
    # the wait only when the last read did not move (Fernando, 2026-11-07): a log that still moved is an app that ran
    if [ "$fim" != crash ] && [ "${parado:-0}" -ge 1 ]; then
        local lista vivo=""
        while [ $espera_fim -lt 90 ]; do
            lista=$(limite 30 xcrun devicectl device info processes --device "$UDID" 2>/dev/null)
            [ -n "$lista" ] || { vivo=desconhecido; break; }   # no answer: no death to say
            printf '%s' "$lista" | grep -qiF "$proc" || { vivo=""; break; }
            vivo=1; sleep 5; espera_fim=$((espera_fim + 5))
        done
        if [ -z "$vivo" ]; then
            morre=1
            printf '%s\n' "$espera_fim" > "$dir/morte-depois.txt"   # seconds from the end of the run to the app's end
        elif [ "$vivo" = 1 ] && [ -f "$dir/parado.txt" ]; then
            # alive after the wait: the log paused, the app did not die (2026-11-04 11:20: the log stopped at 83 s
            # under memory pressure, and the game ran on to 637 s at 1.5 fps). The log of now, and no death
            phone_get "$glog" "$dir/game.log" || :
            mv "$dir/parado.txt" "$dir/pausa.txt"
            aviso "O log parou em $(cat "$dir/pausa.txt") s, mas o app continuou vivo depois de 90 s: pausa, nao morte (pausa.txt)."
            # the app is alive after a long pause: the run reads on to its time (t0 + secs + 15), with the same loop. A
            # log that stops again leaves parado.txt
            parado=0
            while [ $(( $(date +%s) - t0 )) -lt $((secs + 15)) ]; do
                t_le=$(( $(date +%s) + 10 ))
                while :; do
                    sleep "$passo"
                    n=$((n + 1))
                    [ -z "${SNX_SEM_CAPTURAS:-}" ] && { limite 60 xcrun devicectl device capture screenshot --device "$UDID" \
                        --destination "$dir/shots/$(printf %03d $n)-$(( $(date +%s) - t0 ))s.png" >/dev/null 2>&1 || :; }
                    [ "$(date +%s)" -ge "$t_le" ] && break
                done
                phone_get "$glog" "$dir/game.log" || continue
                if grep -a -q "FATAL\|Crash (signal" "$dir/game.log"; then fim=crash; break; fi
                u=$(grep -a -o '^\[ *[0-9.]*\]' "$dir/game.log" | tail -1 | tr -d '[] ')
                if [ -n "$u" ] && [ "$u" = "${u_antes:-}" ]; then parado=$((${parado:-0} + 1)); else parado=0; fi
                u_antes=$u
                if [ "$parado" -ge "$([ "${SNX_SW2:-0}" = 1 ] && echo 9 || echo 2)" ]; then printf '%s\n' "$u" > "$dir/parado.txt"; fim=parado; break; fi
            done
        fi
    fi
}

# o kill do app no syslog e no arquivo de logs do iPhone
_toques_syslog_fim() {
    if [ -n "$slog_pid" ]; then
        sleep 3   # the lines of the kill come a moment after the app's end
        kill "$slog_pid" 2>/dev/null; wait "$slog_pid" 2>/dev/null
        k=$(grep -a -i 'memorystatus' "$dir/syslog.txt" | grep -a -i "$nome" | grep -a -i -E 'kill|jetsam|exceeded' | tail -1)
        # no kill in the live capture of an app that died: the log archive of the phone, from the start of the run
        # (Fernando, 2026-11-03: "poe o 2"). It holds what the live relay drops, as the kill of 15:54 showed. About
        # 35 s and 300 MB for each minute, in a folder that goes at once
        if [ -z "$k" ] && { [ -n "$morre" ] || [ "$fim" = crash ]; }; then
            local arq; arq=$(mktemp -d)
            # by cable first, then by Wi-Fi: the Wi-Fi link of usbmuxd can drop while devicectl still sees the phone
            local desde; desde=$(stat -f %m "$dir/.inicio")
            if { limite 240 idevicesyslog -u "$UDID" archive "$arq/a.tar" --start-time "$desde" > /dev/null 2>&1 ||
                 limite 240 idevicesyslog -n -u "$UDID" archive "$arq/a.tar" --start-time "$desde" > /dev/null 2>&1; } &&
                mkdir -p "$arq/a.logarchive" && tar -xf "$arq/a.tar" -C "$arq/a.logarchive" 2> /dev/null; then
                rm -f "$arq/a.tar"
                # the end of the app only: "jetsam" alone takes the priority lists of RunningBoard, many lines each
                /usr/bin/log show --archive "$arq/a.logarchive" --style compact --predicate "eventMessage CONTAINS[c] \"$nome\" AND (eventMessage CONTAINS \"exceeded mem limit\" OR eventMessage CONTAINS \"killing_specific_process\" OR eventMessage CONTAINS \"killed by jetsam\" OR eventMessage CONTAINS \"termination reported\" OR eventMessage CONTAINS \"Process exited\")" 2> /dev/null |
                    grep -a -E '^[0-9]{4}-' | sed 's/^/[archive] /' >> "$dir/syslog.txt"
                k=$(grep -a -i 'memorystatus' "$dir/syslog.txt" | grep -a -i "$nome" | grep -a -i -E 'kill|jetsam|exceeded' | tail -1)
            fi
            rm -rf "$arq"
        fi
        [ -n "$k" ] && info "O iOS fechou o app: ${k:0:220} (syslog.txt)"
    fi
}

# o relatorio de memoria do iOS (JetsamEvent)
_toques_jetsam() {
    # o relatorio de memoria do iOS (JetsamEvent): o footprint e o limite do app na hora em que o iOS o fechou. So com
    # Ajustes > Privacidade e Seguranca > Analise e Melhorias > Compartilhar Analise do iPhone ligado
    if [ -n "$morre" ] && command -v idevicecrashreport >/dev/null; then
        local jt; jt=$(mktemp -d)
        sleep 5   # iOS writes the report some seconds after the kill
        limite 60 idevicecrashreport $(rede) -u "$UDID" -k -f JetsamEvent "$jt" >/dev/null 2>&1 || :
        find "$jt" -type f -name 'JetsamEvent-*.ips' -newer "$dir/.inicio" -exec grep -l -a -i "$nome" {} + 2>/dev/null |
            while read -r f; do mkdir -p "$dir/jetsam"; cp "$f" "$dir/jetsam/"; done
        rm -rf "$jt"
        [ -d "$dir/jetsam" ] && info "Relatorio de memoria do iOS: $dir/jetsam/" ||
            info "Sem relatorio de memoria do iOS (JetsamEvent): veja se Compartilhar Analise do iPhone esta ligado."
    fi
}

# o app que saiu do iPhone sem FATAL: o sistema o fechou
_toques_sem_fatal() {
    # the app gone from the phone at the end of the wait, with no FATAL: iOS closed it. The wait can end before two
    # reads of a stopped log (2026-11-02, pass 10: 148 MiB free 1.6 s before the end, and the goal became an empty
    # warning). An empty list of processes is a devicectl that did not answer, not a death
    if [ ! -f "$dir/parado.txt" ] && [ -s "$dir/game.log" ] && ! grep -a -q "FATAL\|Crash (signal" "$dir/game.log"; then
        local procs
        procs=$(limite 30 xcrun devicectl device info processes --device "$UDID" 2>/dev/null)
        if [ -n "$procs" ] && ! printf '%s' "$procs" | grep -qiF "$proc"; then
            grep -a -o '^\[ *[0-9.]*\]' "$dir/game.log" | tail -1 | tr -d '[] ' > "$dir/parado.txt"
            aviso "O app saiu do iPhone sem FATAL no fim da espera: o sistema o fechou (parado.txt)."
        fi
    fi
}

# o jogo que nao deixou log: as capturas dizem se abriu
_toques_sem_log() {
    # no line of the game: the game never started (the marker of the clear is all), not a result
    # one more read before that: on 2026-11-03 the run saw only the marker, but the game ran (shots/002-46s.png, 9,9 fps)
    # and the log on the iPhone had 31086 lines to 74,46 s. The runtime can replace the log file at the start of the run
    # (log_open), and afcclient can then read the old file
    grep -a -q '^\[ *[0-9]' "$dir/game.log" 2>/dev/null || phone_get "$glog" "$dir/game.log" || :
    if ! grep -a -q '^\[ *[0-9]' "$dir/game.log" 2>/dev/null; then
        # the game on the screen: the last two captures differ (the game draws frames) and the last is not the beige
        # menu of the ScarletNX (brightness above 150, as in espera_menu)
        local s1 s2 bl=""
        s1=$(ls -1 "$dir/shots/"[0-9]*.png 2>/dev/null | tail -2 | head -1)
        s2=$(ls -1 "$dir/shots/"[0-9]*.png 2>/dev/null | tail -1)
        if [ -n "$s2" ]; then
            bl=$(sips -z 8 8 -s format bmp "$s2" --out "$s2.bmp" >/dev/null 2>&1 && python3 -I -c "import sys
d=open(sys.argv[1],'rb').read();o=int.from_bytes(d[10:14],'little');p=d[o:];print(sum(p)//max(1,len(p)))" "$s2.bmp")
            rm -f "$s2.bmp"
        fi
        if [ -n "$s1" ] && [ "$s1" != "$s2" ] && ! cmp -s "$s1" "$s2" && [ "${bl:-255}" -le 150 ]; then
            aviso "O log nao veio: as capturas mostram o jogo, mas o log do iPhone so tem a marca da limpeza (veja as capturas em $dir/shots)."
        else
            aviso "O jogo nao abriu: o log do iPhone so tem a marca da limpeza (veja as capturas em $dir/shots)."
        fi
        : > "$dir/game.log"; rm -f "$dir/parado.txt"; fim=no-log
    fi
}

# o console do app: as linhas MoltenVK e perf: da run
_toques_console() {
    # os erros do MoltenVK vao para o log do console do app (Documents/logs/scarletnx-console-<dia>.log), nao para o do
    # jogo. Em 2026-11-02 o "VK_ERROR_OUT_OF_DEVICE_MEMORY: vkAllocateMemory() ... 134217728 bytes" antes dos crashes do
    # Z-A so estava la, e o planejador apontou outro lugar. As linhas [mvk-*] desta execucao (depois do ultimo
    # "ScarletNX starts") vao para o fim do game.log
    if [ -s "$dir/game.log" ] && phone_get "Documents/logs/scarletnx-console-$(date +%Y-%m-%d).log" "$dir/console.log"; then
        # os erros e as linhas do crash inteiros (ate 30), os avisos uma vez cada, com a contagem: 50 avisos iguais do
        # "primitive restart" empurravam os erros para fora
        awk '/===== ScarletNX starts/ {n = NR} {l[NR] = $0}
             END {for (i = n; i <= NR; i++) {
                     if ((l[i] ~ /^\[mvk-error\]/ || l[i] ~ /MoltenVK \+/) && e++ < 30) print l[i]
                     else if (l[i] ~ /^\[mvk-warn\]/) w[l[i]]++ }
                  for (k in w) printf "%s (%d times)\n", k, w[k] }' "$dir/console.log" > "$dir/console-mvk.txt"
        if [ -s "$dir/console-mvk.txt" ]; then
            { printf '[console] == the app console for this run: the MoltenVK lines (%s) ==\n' "$(wc -l < "$dir/console-mvk.txt" | tr -d ' ')"
              sed 's/^/[console] /' "$dir/console-mvk.txt"; } >> "$dir/game.log"
        fi
        # o game.log da pasta do app para de crescer depois de uns 50 s, e o console tem a corrida inteira (raleigh,
        # 2026-11-05: o game.log acabava aos 52 s, o console tinha 370 linhas perf:). Com mais linhas perf: no console
        # desta execucao (depois do ultimo "ScarletNX starts") que no game.log, as alem das k primeiras vao para o fim
        local kp
        kp=$(grep -a -c 'perf:' "$dir/game.log" 2>/dev/null) || :
        awk -v k="${kp:-0}" '/===== ScarletNX starts/ {c = 0} /perf:/ {p[++c] = $0}
             END {for (i = k + 1; i <= c; i++) print "[console] " p[i]}' "$dir/console.log" >> "$dir/game.log"
    fi
}

# o resultado da run: o SNX_IOS_SEM_JIT, o JIT e o fim
_toques_resultado() {
    [ -s "$dir/game.log" ] && sistema_da_run "$dir"
    local falta
    falta=$(grep -a -m1 -o 'reached code at [0-9a-f]* that the recompiler missed' "$dir/game.log" 2>/dev/null | awk '{print $4}')
    if [ -n "${SNX_IOS_SEM_JIT:-}" ] && [ -n "$falta" ]; then
        # sem JIT, o codigo que o AOT perdeu para o jogo: o endereco vai para os hints do pacote Mach-O, e o proximo app
        # da base (instala_base_ios, que o exploratorio refaz numa parada) o gera (ios_sem_jit_hints.sh faz o mesmo)
        printf '%s\n' "$falta" >> "$HOME/Documents/ScarletNX/lab/packs-ios-static/$gid/$gid.hints"
        erro "Sem JIT: o jogo chegou ao codigo $falta, que o AOT nao gerou. Ele entrou nos hints; o proximo app da base o tem."
        printf '%s\n' "faltou o codigo $falta no app sem JIT (agora nos hints)" > "$RUNS_DIR/.parou"
        return 1
    fi
    if grep -a -q "only for an attached debugger" "$dir/game.log" 2>/dev/null && [ -z "${SNX_IOS_SEM_JIT:-}" ]; then
        erro "O JIT nao ligou: o LocalDevVPN esta ligado? (pasta $dir)"
        printf '%s\n' "o JIT nao ligou (o LocalDevVPN esta ligado?)" > "$RUNS_DIR/.parou"
        return 1
    fi
    info "Resultado: $fim (pasta $dir)"
    [ "$fim" = crash ] && grep -a -m1 "FATAL\|Crash (signal" "$dir/game.log" | cut -c1-160
    return 0
}

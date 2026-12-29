# lib/passada-jogo.sh: o disco e a rodada de um jogo nas passadas do Mac e do simulador (M671). Os testar-macos.sh e
# testar-simulador.sh carregam este arquivo depois de base_main.sh. Nao roda sozinho.
# M671: o disco para um jogo. ID, FATOR (quantas vezes o NSP a recompilacao ocupa), EXTRA (GiB fixos), PRONTO (o arquivo que
# prova o jogo ja compilado: so o piso conta). Volta 0 se cabe no piso de 15 GiB. Deixa DISCO_LIVRE e DISCO_PRECISA para a mensagem
disco_ok() {
    local id=$1 fator=$2 extra=$3 pronto=$4 nsp=0
    DISCO_LIVRE=$(( $(df -k "$HOME" | awk 'NR==2{print $4}') / 1048576 ))
    [ -f "$pronto" ] || nsp=$(( $(du -ck "$GAMES"/*"$id"* 2>/dev/null | tail -1 | cut -f1) / 1048576 ))
    [ "$nsp" -eq 0 ] && extra=0
    DISCO_PRECISA=$(( fator * nsp + extra ))
    [ $(( DISCO_LIVRE - DISCO_PRECISA )) -ge 15 ]
}

# M671: uma rodada de um jogo numa passada (testar-macos.sh, testar-simulador.sh). ID, ALVO (macos ou sim), ROD (a pasta de
# rodadas, dentro de $HERE) e SW2 (1 para um jogo de Switch 2, vazio para os outros). Usa $passada e $HERE.
roda_jogo() {
    local id=$1 alvo=$2 rod=$3 sw2=$4 rc run
    echo "== $(date +%H:%M) $id" | tee -a "$passada/passada.log"
    # na tela e no arquivo: quem roda pelo app do Dock ve cada etapa (2026-10-30)
    touch "$passada/.inicio-$id"   # so uma rodada desta passada vai ao relatorio (2026-10-31)
    env ${sw2:+SNX_SW2=$sw2} TARGET=$alvo "$HERE/snx-etapas.sh" --auto "$id" 2>&1 | tee >(perl "$HERE/lib/hora.pl" > "$passada/$id.txt")
    rc=${PIPESTATUS[0]}
    # o TARGET=ios grava em rodadas-ios/: o RELATORIO.md do iPhone lia a rodada do simulador (2026-10-31)
    run=$(ls -1dt "$HERE/$rod"/*/ | head -1)
    # sem rodada nova (parou antes da rodada 1), a mais nova e de outra passada: em 2026-10-31 o print mostrou
    # o PAROU das 22:09 numa passada das 22:26
    [ -n "$run" ] && [ "${run%/}" -nt "$passada/.inicio-$id" ] || { echo "== $(date +%H:%M) $id: nenhuma rodada nova nesta passada" | tee -a "$passada/passada.log"; run=/nenhuma/; }
    { printf '\n## %s (%s)\n\n' "$id" "$(basename "$run")"; cat "${run}relatorio.md" 2>/dev/null; } >> "$passada/RELATORIO.md"
    grep -E '^- .* (FIM|PAROU|PROXIMA)' "${run}relatorio.md" 2>/dev/null | tail -1 | tee -a "$passada/passada.log"
    # uma quebra do snx-etapas.sh nao deixava linha nenhuma no passada.log (2026-10-31)
    [ "$rc" -eq 0 ] || echo "== $(date +%H:%M) $id PAROU: snx-etapas.sh saiu com $rc" | tee -a "$passada/passada.log"
}


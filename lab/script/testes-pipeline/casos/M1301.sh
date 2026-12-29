# caso M1301: testar-matriz.sh roda os 4 alvos na ordem, tira o Sem JIT do Switch 2 no iPhone e recusa jogos trocados
casos=$((casos + 1))
(   unset SNX_CLAUDE
    md=$(mktemp -d)
    export SNX_MATRIZ_SECO=1 SNX_MATRIZ_PASTA=$md/p SNX_PROBLEMAS=$md/problemas.tsv SNX_VERIFICAR=$md/verificar.tsv
    SNX_IOS_SEM_JIT=1 bash "$HERE/testar-matriz.sh" ZA POKOPIA | grep -E '^SNX_|^matriz:'
    grep -c '^| ' "$md/p/RELATORIO.md"
    bash "$HERE/testar-matriz.sh" POKOPIA ZA; echo "rc $?"
    rm -rf "$md"
) > "$OUT/M1301.txt" 2>&1
printf '%s\n' "matriz: 0100F43008C44000 (Switch 1) e 0400A3A01EE4C000 (Switch 2), 3 rodada(s) por celula" \
    "SNX_IOS_SEM_JIT=1 bash testar-macos.sh 0100F43008C44000" "SNX_IOS_SEM_JIT= bash testar-macos.sh 0400A3A01EE4C000" \
    "SNX_IOS_SEM_JIT=1 bash testar-iphone.sh 0100F43008C44000" "SNX_IOS_SEM_JIT= bash testar-iphone.sh 0400A3A01EE4C000" \
    7 "testar-matriz.sh: POKOPIA e de Switch 2, o primeiro jogo e de Switch 1" "rc 2" > "$OUT/M1301.esperado"
compara M1301 "$OUT/M1301.txt" "$OUT/M1301.esperado" || falhas=$((falhas + 1))

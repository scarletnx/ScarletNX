# compara NOME RESULTADO ESPERADO: OK or FALHOU and the diff. testa-pipeline.sh and roda-caso.sh source this file, with
# OUT, ATUALIZA and _t0 set (plan autonomia, step 4, 2026-11-20). Each call writes "tempo NOME S" in $OUT/tempos.txt,
# the seconds since the call before (step 3)
compara() {
    echo "tempo $1 $((SECONDS - _t0))" >> "$OUT/tempos.txt"; _t0=$SECONDS
    # the agy sandbox forbids setpriority, and nice warns on stderr but runs the command (rc 0). Not a result of the case.
    sed -i "" "/^nice: setpriority: Operation not permitted\$/d" "$2"
    if [ -n "$ATUALIZA" ]; then cp "$2" "$3"; echo "ATUALIZADO $1"; return 0; fi
    if [ ! -f "$3" ]; then echo "FALHOU $1: sem o esperado ($3). Rode com --atualiza e confira o arquivo."; return 1; fi
    if diff -u "$3" "$2" > "$OUT/diff.txt"; then echo "OK $1"; return 0; fi
    echo "FALHOU $1:"; head -30 "$OUT/diff.txt"; return 1
}

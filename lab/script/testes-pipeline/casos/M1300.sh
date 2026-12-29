# caso M1300: cada numero de gerador e cada padrao de escolhe_modelo tem um modelo e um nome
casos=$((casos + 1))
(   unset SNX_CLAUDE
    # 2026-11-24: geradores_do_nivel pedia 22 23 24 e MODELOS_NOME tinha 22 nomes. A passada Switch 2 do Mac morreu na
    # rodada 1 com "MODELOS_NOME[...]: unbound variable" (auto.sh:222). Corrigido em 48d7c4f, e este caso pega a proxima
    eval "$(awk '/^MODELOS(_NOME)?=\(/,/\)$/' "$HERE/etapas/analista-plano.sh")"
    eval "$(awk '/^geradores_(do_nivel|da_feature)\(\)/' "$HERE/lib/experimentos.sh")"
    n=${#MODELOS[@]}
    [ "$n" = "${#MODELOS_NOME[@]}" ] || echo "MODELOS tem $n e MODELOS_NOME tem ${#MODELOS_NOME[@]}"
    for NIVEL in 1 2 3; do
        for g in $(geradores_do_nivel) $(geradores_da_feature); do
            [ "$g" -ge 1 ] && [ "$g" -le "$n" ] || echo "nivel $NIVEL: o gerador $g fica fora da lista de $n modelos"
        done
    done
    for p in $(grep -rhoE 'escolhe_modelo "[^"]*" [0-9]+' "$HERE/etapas" "$HERE/lib" "$HERE/snx-etapas.sh" | awk '{print $NF}'); do
        [ "$p" -le "$n" ] || echo "escolhe_modelo: o padrao $p fica fora da lista de $n modelos"
    done
    echo "ok M1300"
) > "$OUT/M1300.txt" 2>&1
printf 'ok M1300\n' > "$OUT/M1300.esperado"
compara M1300 "$OUT/M1300.txt" "$OUT/M1300.esperado" || falhas=$((falhas + 1))

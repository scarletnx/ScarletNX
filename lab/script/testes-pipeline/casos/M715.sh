# caso M715: limite configuravel de geradores e aborto apos 3 timeouts
casos=$((casos + 1))
(   cd "$HERE"   # the case reads oc.py by its relative name
    python3 -c 'import oc; assert oc.orcamento_gerador() == 900'
    SNX_GERADOR_LIMITE=300 python3 -c 'import oc; assert oc.orcamento_gerador() == 300'
    grep -q 'PAROU: geradores timeout' "$HERE/etapas/auto.sh" "$HERE"/etapas/auto/rodada*.sh && echo "ok M715"
) > "$OUT/M715.txt" 2>&1
echo "ok M715" > "$OUT/M715.esperado"
compara M715 "$OUT/M715.txt" "$OUT/M715.esperado" || falhas=$((falhas + 1))

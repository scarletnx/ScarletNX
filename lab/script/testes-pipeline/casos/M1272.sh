# caso M1272: o ask do oc.py grava o modelo da chamada num log de andamento, e o lib/hora.pl mostra a linha na tela
casos=$((casos + 1))
(   unset SNX_CLAUDE
    rm -f "$OUT/M1272-and" "$OUT/oc-andamento.log"; : > "$OUT/M1272-and"   # como o snx-etapas.sh (linha 42)
    ( cd "$HERE" && SNX_ANDAMENTO=$OUT/M1272-and SNX_OC_ANDAMENTO_PASSO=1 SNX_ETAPA="aplica_melhoria M1" SNX_OC_CHAMADAS=$OUT/M1272-ch.tsv \
        python3 -c '
import oc, subprocess, time
oc._pulado = lambda m: False
def _run(cmd, timeout, input=None, cwd=None, env=None):
    time.sleep(3.5)
    return subprocess.CompletedProcess(cmd, 0, "resposta", "")
oc._run = _run
print(oc.ask("p", ["fake/a", "fake/b"], timeout=600))
' > "$OUT/M1272-py.txt" 2>&1 ) &
    sleep 0.3
    sleep 5 | SNX_HORA_QUIETO=2 SNX_ANDAMENTO=$OUT/M1272-and perl "$HERE/lib/hora.pl" > "$OUT/M1272-tela.txt"
    wait
    cat "$OUT/M1272-py.txt"
    echo "tela com o modelo: $(grep -c 'ainda rodando, oc-andamento.log: .* aplica_melhoria M1: fake/a (1 de 2), [0-9]* min de 600 s' "$OUT/M1272-tela.txt" | sed 's/[1-9][0-9]*/sim/')"
    echo "log com o resultado: $(sed -E 's/^[0-9:]+ //; s/ em [0-9]+ s/ em N s/' "$OUT/oc-andamento.log" | grep -v -E ', [0-9]+ (min|s) de' | tr '\n' '|')"
    echo "caminho: $(basename "$(cat "$OUT/M1272-and")")"
) > "$OUT/M1272.txt" 2>&1
printf '%s\n' "('resposta', 'fake/a')" "tela com o modelo: sim" \
    "log com o resultado: aplica_melhoria M1: fake/a ok em N s|" "caminho: " > "$OUT/M1272.esperado"
compara M1272 "$OUT/M1272.txt" "$OUT/M1272.esperado" || falhas=$((falhas + 1))

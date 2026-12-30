# caso M1245: status.sh responde teve progresso durante a passada com placar dos modelos, workers, funil e git
casos=$((casos + 1))
(   unset SNX_CLAUDE
    D=$OUT/M1245-data; rm -rf "$D"; mkdir -p "$D/wt/w1/testes/melhorias" "$D/wt/w2/testes/melhorias" "$D/repo" "$D/scarlet"
    # logs dos workers
    printf 'w1 comeca M901\n' > "$D/wt/w1/melhorias-todas.log"
    printf 'w2 fim: 2 entradas pedidas\n' > "$D/wt/w2/melhorias-todas.log"
    # logs de tentativas
    printf 'aplica_melhoria: M900: comeca\naplica_melhoria: M900 feita pelo pipeline, commit abc1234 (x.py)\n' > "$D/wt/w1/testes/melhorias/2030-01-01_100000-M900.log"
    printf 'aplica_melhoria: M901: comeca\nOK caso1\ntesta-pipeline: 1 de 2 caso(s) com diferenca\naplica_melhoria: M901: desfeito, testa-pipeline: 1 de 2 caso(s)\n' > "$D/wt/w1/testes/melhorias/2030-01-01_101000-M901.log"
    # oc-chamadas.tsv falso
    printf '2030-01-01\t10:00:00\tmodel-a\t12.5\tok\taplica_melhoria\n' > "$D/oc-chamadas.tsv"
    printf '2030-01-01\t10:05:00\tmodel-a\t5.0\tsem-uso\taplica_melhoria\n' >> "$D/oc-chamadas.tsv"
    printf '2030-01-01\t10:10:00\tmodel-b\t120.0\ttimeout\taplica_melhoria\n' >> "$D/oc-chamadas.tsv"
    # repo git logcls falso
    git -C "$D/repo" init -q -b master
    git -C "$D/repo" config user.email "test@test.com"
    git -C "$D/repo" config user.name "Test"
    git -C "$D/repo" config commit.gpgsign false
    echo "base" > "$D/repo/f.txt"
    git -C "$D/repo" add f.txt
    git -C "$D/repo" commit -qm "initial commit"
    echo "dirty" >> "$D/repo/f.txt"
    # repo git scarlet falso
    git -C "$D/scarlet" init -q -b master
    git -C "$D/scarlet" config user.email "test@test.com"
    git -C "$D/scarlet" config user.name "Test"
    git -C "$D/scarlet" config commit.gpgsign false
    echo "base" > "$D/scarlet/s.txt"
    git -C "$D/scarlet" add s.txt
    git -C "$D/scarlet" commit -qm "initial commit"
    # executa status.py passando tempo futuro e caminhos isolados
    SNX_GIT_EXTRA_DIRS="$D/scarlet:ScarletNX" python3 -I "$HERE/status.py" 1893456000 "$D/wt" "$D/repo" "$D/oc-chamadas.tsv" | sed -E 's/ \([0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\)//; s/, [0-9]+[hms][0-9]*[ms]*\)/, X)/g; s/## (master|main)/## master/'
) > "$OUT/M1245.txt" 2>&1
printf '%s\n' "# Status da Passada" \
    "- Commits (1): M900" \
    "- Workers: w1: M901 (rodando, X), w2: ? (parado, X)" \
    "- Falhas mais comuns: desfeito, testa-pipeline (1)" \
    "- Funil: 3 geracoes, 1 testes, 1 commits" \
    "" \
    "## Modelos (ultimas 24 h)" \
    "- model-a: 2 chamadas, 1 ok, 1 sem-uso, 0 timeout, 8.8s med" \
    "- model-b: 1 chamadas, 0 ok, 0 sem-uso, 1 timeout, 120.0s med" \
    "" \
    "## Git" \
    "[logcls] ## master" \
    "  uncommitted (1):  M f.txt" \
    "[ScarletNX] ## master" \
    "  limpo (sem mudancas, sem unpushed, sem stashes)" > "$OUT/M1245.esperado"
compara M1245 "$OUT/M1245.txt" "$OUT/M1245.esperado" || falhas=$((falhas + 1))

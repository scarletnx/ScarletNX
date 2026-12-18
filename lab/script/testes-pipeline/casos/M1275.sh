# caso M1275: RUNS_DIR (M1275 a M1278) e a pasta das runs: o gravador de jogar.sh, a busca de medir.sh e limpa_runs a usam, e o padrao e iphone/runs
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    H=$OUT/M1275-home; rm -rf "$H"; mkdir -p "$H/Documents/ScarletNX/lab/shots"
    eval "$(awk '/^limpa_runs\(\) *\{/,/^}/' "$HERE/base_main.sh")"
    cfg=$(grep -m1 '^: "\${RUNS_DIR:=' "$HERE/lib/config.sh")
    echo "padrao: $(unset RUNS_DIR; HOME=/h; eval "$cfg"; echo "$RUNS_DIR")"
    echo "exportada: $(unset RUNS_DIR; HOME=/h; eval "$cfg"; bash -c 'echo $RUNS_DIR')"
    echo "o ambiente vence: $(RUNS_DIR=/x/y; eval "$cfg"; echo "$RUNS_DIR")"
    RUNS_DIR=$OUT/M1275-runs; mkdir -p "$RUNS_DIR/2020-01-01_000000-G" "$RUNS_DIR/2099-01-01_000000-G"
    touch -t 202001010000 "$RUNS_DIR/2020-01-01_000000-G"
    gid=G
    eval "$(grep -hm1 '^ *dir=\$RUNS_DIR/.*-sim$' "$HERE"/lib/jogar-*.sh)"; echo "gravador sim: ${dir%/*}"
    eval "$(grep -hm1 '^ *dir=\$RUNS_DIR/.*-mac$' "$HERE"/lib/jogar-*.sh)"; echo "gravador mac: ${dir%/*}"
    eval "$(grep -hm1 '^ *dir=\$RUNS_DIR/.*-\$gid$' "$HERE"/lib/jogar-*.sh)"; echo "gravador ios: ${dir%/*}"
    eval "$(grep -m1 'antes=\$(ls ' "$HERE/etapas/medir.sh")"
    eval "$(grep -m1 'depois=\$(ls ' "$HERE/etapas/medir.sh")"
    antes=${antes%/}; depois=${depois%/}; echo "busca: ${antes##*/} ${depois##*/}"
    echo "fixo em jogar e medir: $(grep -v '^ *#' "$HERE/lib/jogar.sh" "$HERE/etapas/medir.sh" | grep -c 'iphone/runs')"
    mkdir -p "$H/Documents/ScarletNX/lab/iphone/runs/2020-02-02_000000-G"; touch -t 202001010000 "$H/Documents/ScarletNX/lab/iphone/runs/2020-02-02_000000-G"
    ( HOME=$H; limpa_runs "$H/log.txt" > /dev/null 2>&1 )
    echo "limpa_runs: $(ls "$RUNS_DIR" | tr '\n' ' ')"
    echo "pasta fixa intacta: $(ls "$H/Documents/ScarletNX/lab/iphone/runs" | wc -l | tr -d ' ')"
    ( set -u; unset RUNS_DIR; HOME=$H; limpa_runs "$H/log2.txt" > /dev/null 2>&1; echo "sem RUNS_DIR com set -u: rc $?, pasta fixa: $(ls "$H/Documents/ScarletNX/lab/iphone/runs" | wc -l | tr -d ' ')" )
) > "$OUT/M1275.txt" 2>&1
printf '%s\n' "padrao: /h/Documents/ScarletNX/lab/iphone/runs" "exportada: /h/Documents/ScarletNX/lab/iphone/runs" "o ambiente vence: /x/y" \
    "gravador sim: $OUT/M1275-runs" "gravador mac: $OUT/M1275-runs" "gravador ios: $OUT/M1275-runs" \
    "busca: 2099-01-01_000000-G 2099-01-01_000000-G" "fixo em jogar e medir: 0" \
    "limpa_runs: 2099-01-01_000000-G " "pasta fixa intacta: 1" "sem RUNS_DIR com set -u: rc 0, pasta fixa: 0" > "$OUT/M1275.esperado"
compara M1275 "$OUT/M1275.txt" "$OUT/M1275.esperado" || falhas=$((falhas + 1))

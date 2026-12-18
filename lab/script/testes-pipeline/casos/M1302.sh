# caso M1302: problemas.tsv da o estado de cada problema, e um commit de patch exige as outras celulas (M1303, M1304)
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_SW2
    pd=$(mktemp -d)
    export SNX_PROBLEMAS=$pd/problemas.tsv SNX_VERIFICAR=$pd/verificar.tsv SNX_REPO_PRINCIPAL=$pd/repo
    git init -q "$pd/repo" && git -C "$pd/repo" config user.email t@t && git -C "$pd/repo" config user.name t
    git -C "$pd/repo" config commit.gpgsign false
    echo a > "$pd/repo/f.c"; git -C "$pd/repo" add f.c; git -C "$pd/repo" commit -q -m um
    obs() {   # obs N CELULA SW2 RESULTADO ASSINATURA: one base run on the HEAD of the repo now
        mkdir -p "$pd/r$1"; echo "$pd/r$1/game.log" > "$pd/r$1/fonte.txt"
        printf '{"outcome": "%s", "signature": "%s"}\n' "$4" "$5" > "$pd/r$1/scan.json"
        python3 -I "$HERE/problemas.py" registra "$pd/r$1" "$2" "$3" JOGO "${SRCOBS:-$pd/repo}"
    }
    obs 1 macos 0 crash "svcBreak em X"
    obs 1 macos 0 crash "svcBreak em X"          # the same base log again: no new line
    obs 2 ios 1 hang "hang em Y"
    obs 3 ios 0 "no failure logged" ""
    obs 4 macos 0 "no failure logged" ""        # X is fixed on the Mac
    obs 5 macos 0 crash "svcBreak em X"          # and comes back
    python3 -I "$HERE/problemas.py" tabela | cut -d'|' -f2,3,4,7,8
    # the patch: a commit of the pipeline on the Mac, with the files of commit_patch.py
    git -C "$pd/repo" branch apple
    git -C "$pd/repo" worktree add -q "$pd/wt" apple
    mkdir -p "$pd/run"; printf -- '--- a/f.c\n+++ b/f.c\n@@ -1 +1 @@\n-a\n+b\n' > "$pd/run/patch.diff"
    : > "$pd/run/jogo-com-patch.log"; : > "$pd/run/jogo-com-patch-1.log"; : > "$pd/run/jogo-com-patch-2.log"
    printf '{"signature": "svcBreak em X"}\n' > "$pd/run/scan.json"
    SNX_COMMIT_BRANCH=apple SNX_COMMIT_WT=$pd/wt python3 -I "$HERE/commit_patch.py" "$pd/run" "$pd/repo" m/x MELHOROU "ok (r)" macos |
        sed -E 's/COMMIT [0-9a-f]+/COMMIT H/'
    git -C "$pd/wt" log -1 --format=%b | grep -o 'Verified on macOS: the build and ctest passed. The game ran 3 time(s)'
    cut -f3,4 "$SNX_VERIFICAR"
    SNX_VERIFICAR=$pd/outro.tsv python3 -I "$HERE/problemas.py" exige abc ios src/nx/platform/ios/x.m src/ios_jit.c
    # the iPhone (Switch 1) runs the base with the commit: no failure before, a crash now
    SRCOBS=$pd/wt obs 6 ios 0 crash "crash em Z"
    python3 -I "$HERE/problemas.py" verifica | sed -E 's/^\| [0-9a-f]{9} /| H /'
    rm -rf "$pd"
) > "$OUT/M1302.txt" 2>&1
printf '%s\n' " Jogo | Celula | Problema | Vezes | Estado " "---|---|---|---|---" \
    " JOGO | ios-sw2 | hang em Y | 1 | aberto " " JOGO | macos | svcBreak em X | 2 | regrediu " \
    "COMMIT H [runtime] Fix svcBreak em X" "Verified on macOS: the build and ctest passed. The game ran 3 time(s)" \
    "origem	celulas" "macos	macos-sw2,ios,ios-sw2" "ios-sw2" \
    "| Commit | Origem | Celula | Resultado |" "|---|---|---|---|" "| H | macos | macos-sw2 | pendente |" \
    "| H | macos | ios | PIOROU: JOGO piorou |" "| H | macos | ios-sw2 | pendente |" > "$OUT/M1302.esperado"
compara M1302 "$OUT/M1302.txt" "$OUT/M1302.esperado" || falhas=$((falhas + 1))

# etapas/issue.sh: one open GitHub issue on one platform (the option "Issues abertas", plan issues-option.md revision
# 4). snx-etapas.sh sources this file after etapas/pr.sh. It is not a program: testar-issues.sh runs
# snx-etapas.sh --issue N GAME, with SNX_ISSUE_RUN (issues/runs/<date>-issue<N>/), SNX_ISSUE_UPDATED and
# SNX_ISSUE_PRIMEIRA (1 on the first platform of the set) in the environment.
# The first platform makes the design (feature.py desenho-issue) and the steps (rodada_feature ISSUE i<N>, levels 1 to 3)
# into $SNX_ISSUE_RUN/issue.diff. Each platform runs the base, the build and ctest, the game, and the review. The result is
# the first line of $SNX_ISSUE_RUN/<platform>/resultado.txt: ACEITO, FALHOU <why>, SEM REVISAO, MAQUINA <why>,
# PULADA sem diff, or JA TENTADA. Nothing goes to GitHub.

# issue_resultado RUN SRC: the result of the test and the game of one platform (R5), into RUN/resultado.txt
issue_resultado() {
    local r=$1 src=$2 v rc
    if [ -e "$r/lab-build-falhou" ]; then
        echo "MAQUINA o build do lab falhou numa biblioteca de fora (build.txt)" > "$r/resultado.txt"; return 0
    fi
    if [ -e "$r/jogo-sem-log" ] && [ ! -s "$r/jogo.txt" ]; then
        echo "MAQUINA o jogo com a mudanca nao deu log" > "$r/resultado.txt"; return 0
    fi
    if ! grep -q '^PASSOU' "$r/teste.txt" 2>/dev/null; then
        echo "FALHOU $(head -1 "$r/teste.txt" 2>/dev/null || echo "sem o resultado do teste")" > "$r/resultado.txt"; return 0
    fi
    v=$(head -1 "$r/jogo.txt" 2>/dev/null)
    case $v in
        IGUAL* | MELHOROU* | "MUDOU: a mesma falha bem mais tarde"*) ;;
        *) echo "FALHOU ${v:-sem veredito do jogo}" > "$r/resultado.txt"; return 0 ;;
    esac
    SNX_ISSUE_RUN=$SNX_ISSUE_RUN python3 -I "$HERE/review_patch.py" "$r" "$src" > "$r/revisao.txt" 2> "$r/revisao.err"
    rc=$?
    case $rc in
        0) echo "ACEITO $(head -1 "$r/revisao.txt")" > "$r/resultado.txt" ;;
        1 | 3) if grep -qE '^(RECUSA|SENSIVEL)' "$r/revisao.txt"; then echo "FALHOU $(head -1 "$r/revisao.txt")" > "$r/resultado.txt"
               else echo "SEM REVISAO o review_patch.py parou: $(cat "$r/revisao.err" "$r/revisao.txt" 2>/dev/null | grep . | tail -1 | cut -c1-160)" > "$r/resultado.txt"; fi ;;
        *) echo "SEM REVISAO $(head -1 "$r/revisao.txt" | sed 's/^SEM REVISAO:* *//')" > "$r/resultado.txt" ;;
    esac
    return 0
}

etapa_issue() {
    local n=$1 plat gid sha linha rc est fimtxt
    AUTO_JOGO=$2
    [ -n "${SNX_ISSUE_RUN:-}" ] || { erro "etapa_issue: sem SNX_ISSUE_RUN"; return 1; }
    plat=$TARGET; [ "$TARGET" = macos ] && [ "${SNX_SW2:-0}" = 1 ] && plat=sw2
    RUN=$SNX_ISSUE_RUN/$plat
    mkdir -p "$RUN"
    rm -f "$RUN/resultado.txt"
    T0=$(date +%s)
    printf '%s\n' "$SRC" > "$RUN/src.txt"   # issue_commit.sh: the base tree of this platform
    gid=$(game_id "$AUTO_JOGO") || { echo "MAQUINA jogo desconhecido: $AUTO_JOGO" > "$RUN/resultado.txt"; return 0; }
    titulo "Issue #$n no $plat"
    TITULO_RODADA="Issue #$n"
    titulo_janela "$plat"
    # 1. R10: the same issue, updatedAt, base, platform and game were tried before
    sha=$(git -C "$SRC" rev-parse HEAD)
    linha=$(printf '%s\t%s\t%s\t%s\t%s' "$n" "${SNX_ISSUE_UPDATED:-}" "$sha" "$plat" "$gid")
    printf '%s\n' "$linha" > "$RUN/tentada.txt"   # testar-issues.sh appends it to issues/tentadas.tsv
    if grep -qxF "$linha" "$HERE/issues/tentadas.tsv" 2>/dev/null; then
        echo "JA TENTADA" > "$RUN/resultado.txt"; return 0
    fi
    # 2. the issue text (R1), one time for all the platforms
    if [ ! -s "$SNX_ISSUE_RUN/issue.md" ]; then
        python3 -I "$HERE/issues.py" texto "$n" "$SNX_ISSUE_RUN/issue.md" 2> "$RUN/issue.err" ||
            { echo "MAQUINA o texto da issue nao veio ($(tail -1 "$RUN/issue.err" | cut -c1-160))" > "$RUN/resultado.txt"; return 0; }
    fi
    # 3. the base run, shared with the PRs
    base_run "$RUN" || { echo "MAQUINA $(cat "$RUN/base-falhou.txt")" > "$RUN/resultado.txt"; return 0; }
    # 4. R5: version 1 has only the objective falha
    echo falha > "$RUN/objetivo.txt"
    : > "$RUN/alvo.txt"
    # 5. the first platform: the design and the steps, levels 1 to 3 of the generators
    if [ ! -s "$SNX_ISSUE_RUN/issue.diff" ] && [ "${SNX_ISSUE_PRIMEIRA:-}" = 1 ]; then
        src0=$SRC   # feature_prepara makes $FEATWT from it
        est=$HERE/features/estado/i$n
        for NIVEL in 1 2 3; do
            rm -f "$RUN/feature-fim.txt"
            rel "4f. issue #$n: os passos no nivel $NIVEL"
            ( rodada_feature ISSUE "i$n" )   # a subshell: its exit 1 (PAROU) ends only the subshell
            rc=$?
            if [ "$rc" = 0 ] && [ -s "$est.diff" ]; then cp "$est.diff" "$SNX_ISSUE_RUN/issue.diff"; break; fi
            if [ -e "$RUN/lab-build-falhou" ] || grep -qE '^- estado: *bloqueada' "$est.md" 2>/dev/null ||
                grep -q 'PAROU:' "$RUN/relatorio.md" 2>/dev/null; then
                echo "MAQUINA $(grep -h 'PAROU:' "$RUN/relatorio.md" 2>/dev/null | tail -1 | sed 's/.*PAROU: //' | cut -c1-200)" > "$RUN/resultado.txt"
                return 0
            fi
            [ "$rc" = 4 ] && [ "$NIVEL" -lt 3 ] && continue
            fimtxt=$(tail -1 "$RUN/feature-fim.txt" 2>/dev/null)
            [ -n "$fimtxt" ] || fimtxt=$(grep -h '4f\.' "$RUN/relatorio.md" 2>/dev/null | tail -1 | sed 's/^- [0-9:]* //')
            echo "FALHOU ${fimtxt:-a rodada da feature saiu com $rc}" > "$RUN/resultado.txt"
            return 0
        done
        [ -s "$SNX_ISSUE_RUN/issue.diff" ] || return 0
    fi
    # 6. a later platform with no diff from the first one
    if [ ! -s "$SNX_ISSUE_RUN/issue.diff" ]; then
        echo "PULADA sem diff" > "$RUN/resultado.txt"; return 0
    fi
    # 7. the test of the sum of the steps on the base of this platform. SNX_PR=1: each STEP already passed regras.py
    cp "$SNX_ISSUE_RUN/issue.diff" "$RUN/patch.diff"
    rm -f "$RUN/jogo.txt" "$RUN/jogo-sem-log" "$RUN/lab-build-falhou"
    SNX_PR=1 AUTO_REPLY="" SNX_TESTADOR=off etapa_teste
    if grep -q '^PASSOU' "$RUN/teste.txt" 2>/dev/null; then
        etapa_jogo
        fps_do "$RUN/jogo-com-patch.log" > "$RUN/fps-depois.txt"
    fi
    # 8. the result (R5), 9. the test tree back to the base
    issue_resultado "$RUN" "$SRC"
    rel "issue #$n no $plat: $(head -1 "$RUN/resultado.txt")"
    limpa_teste
    return 0
}

# snx-etapas.sh --issue N JOGO: one issue on the platform of TARGET, with no question (testar-issues.sh calls it)
if [ "${1:-}" = --issue ]; then
    AUTO=1
    etapa_issue "$2" "${3:-ZA}"
    exit $?
fi

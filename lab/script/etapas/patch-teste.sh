# etapas/patch-teste.sh: steps 7 and 8: the generator and the tester. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# ---- etapa 4: gerador de patch (modelo maior)
_patch_fila() {
    if [ -z "$AUTO" ] && tem scan.json; then
        local filas=() c
        for c in $(candidatos_da_falha); do filas+=("${c#c:}"); done
        if [ ${#filas[@]} -gt 0 ]; then
            local nomes=()
            for c in "${filas[@]}"; do nomes+=("Candidato da fila: $(basename "$c" .diff) ($(grep -c '^[-+][^-+]' "$c") linhas)"); done
            menu "Ha ${#filas[@]} patch(es) na fila: passaram no ctest e nao tiveram veredito do jogo" "${nomes[@]}" "Nao: gerar um patch novo"
            if [ "$ESCOLHA" -le ${#filas[@]} ]; then
                c=${filas[$((ESCOLHA - 1))]}
                cp "$c" "$RUN/patch.diff"; : > "$RUN/patch-reply.md"
                printf '%s\n' "$c" > "$RUN/.candidato"
                if git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2>"$RUN/patch-check.txt"; then
                    ok "O candidato aplica no $SRC."
                    sim "Seguir pra etapa 8 (testar)?" && etapa_teste
                else
                    erro "O candidato nao aplica mais na base: ele sai da fila."; head -3 "$RUN/patch-check.txt"
                    candidato_tira "$c"; pausa
                fi
        return 0
            fi
        fi
    fi
    return 1
}

etapa_patch() {
    [ -z "$AUTO" ] && [ ! -e "$RUN/.historico" ] && { historico; diario_herda; }   # os fatos e o diario tambem no semi-automatico
    titulo "Etapa 7: gerador de patch"
    tem analysis.json || { aviso "Faca a etapa 3 antes."; pausa; return; }
    # a fila de candidatos (Fernando, 2026-11-01): patches que passaram no ctest e ficaram sem veredito do jogo
    rm -f "$RUN/.candidato"
    _patch_fila && return 0
    tem plano.json || aviso "Sem plano (etapa 4). O gerador vai usar so a sugestao da categoria."
    local cat s
    cat=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1]))['category'])" "$RUN/analysis.json")
    s=$(sugestao "$cat")
    if tem plano.json; then
        s=$(python3 -I -c "
import json,sys
p=json.load(open(sys.argv[1]))
print(' '.join('%s:%d-%d' % (x['file'], max(1, x['first'] - 20), x['last'] + 20) for x in p.get('places', [])))
" "$RUN/plano.json")
        info "Trechos do plano (etapa 4), com 20 linhas a mais de cada lado."
    fi
    info "Categoria: $cat"
    info "Diga os arquivos (caminho a partir de src/ do repo), separados por espaco."
    info "Opcional: um trecho por arquivo, como src/nx/memory/mem.c:200-420. Sem trecho = as primeiras 400 linhas."
    pergunta "Arquivos" "$s" || return
    local specs=$REPLY sp
    for sp in $specs; do
        [ -f "$SRC/${sp%%:*}" ] || { erro "Nao existe: $SRC/${sp%%:*}"; pausa; return; }
    done
    escolhe_modelo "Modelo do gerador:" 5 || return
    local m=$MODELO
    remoto "$m" || precisa_ollama || { pausa; return; }
    # oc.py online_primeiro: um modelo online gratis responde antes de um modelo local grande, e o local so roda se nenhum
    # responder (Fernando, 2026-11-06: a linha antiga dizia que o local ia gerar)
    if remoto "$m" || [ "${SNX_LOCAL_PRIMEIRO:-}" = 1 ]; then info "Gerando com $m (pode levar alguns minutos)..."
    else info "Gerando: primeiro um modelo online gratis, e o $m (local) so se nenhum responder. Pode levar alguns minutos..."; fi
    # M274: o gerador nunca pode escrever na base. Em 2026-11-05 um patch de gerador ficou na wt-switch2, e a causa nao
    # apareceu nos logs. O estado da base antes e depois de cada gerador aponta o culpado na proxima vez
    local base0
    base0=$(base_estado "$SRC")
    # shellcheck disable=SC2086
    python3 -I -B "$HERE/gen_patch.py" "$m" "$RUN" "$SRC" $specs || { base_confere "$SRC" "$base0" "o gerador $m"; erro "O gerador falhou."; pausa; return; }
    base_confere "$SRC" "$base0" "o gerador $m"
    sed -n '1,60p' "$RUN/patch-reply.md"
    info "(resposta inteira em $RUN/patch-reply.md)"
    if tem patch.diff; then
        if git -C "$SRC" apply --check --recount "$RUN/patch.diff" 2>"$RUN/patch-check.txt"; then
            ok "O patch aplica no $SRC."
            sim "Seguir pra etapa 8 (testar)?" && etapa_teste
            return
        fi
        erro "O patch nao aplica:"; head -5 "$RUN/patch-check.txt"
        info "Rode a etapa 7 de novo, com outro trecho ou outro modelo."
    fi
    pausa
}

# filtro_do_patch DIFF: o filtro do ctest (-R) do modo automatico, dos arquivos do patch: o nome de cada arquivo e o da
# pasta dele (src/nx/hle/kernel/sync.c da "sync|kernel"). Antes era um "memory" fixo, da morte por memoria do Z-A no
# Mac: em 2026-10-30 um patch no sync.c passou com os 10 testes de memoria, e nenhum roda o kernel_mutex
filtro_do_patch() {
    sed -nE 's|^\+\+\+ b/||p' "$1" | while IFS= read -r f; do
        n=${f##*/}; printf '%s\n' "${n%.*}"
        case $f in */*) n=${f%/*}; printf '%s\n' "${n##*/}" ;; esac
    done | awk 'NF && !s[$0]++' | paste -sd'|' -
}
# ---- etapa 5: testador (sem IA): aplica, compila e roda o ctest
# M080 (2026-11-04): o testador escreve um teste novo (write_test.py) para o mecanismo do plano, e o roda sem o patch
# (deve falhar) e com o patch (deve passar). O resultado vai para teste-novo.txt. Em 2026-10-31 um patch que so apagava
# o aviso passou no ctest, porque o ctest so roda os testes que ja existem. Um teste que nao compila, ou que passa sem o
# patch, so vira nota. Um teste que falha com o patch da FALHOU uma vez (o auto manda o patch de volta ao gerador com
# SNX_TESTADOR_REUSA=1). Na segunda vez o mesmo teste so vira nota: o teste de um modelo tambem pode estar errado
teste_novo_roda() {   # NAO_COMPILA, PASSA ou FALHA do lab_novo na $TESTE de agora
    (cd "$TESTE" && nice -n 10 cmake --build --preset macos --parallel "$JOBS" --target "$1") >> "$RUN/teste-novo-build.txt" 2>&1 < /dev/null || { echo NAO_COMPILA; return; }
    if ctest --test-dir "$TESTE/build/macos" -R '^lab_novo$' --output-on-failure >> "$RUN/teste-novo-ctest.txt" 2>&1; then echo PASSA; else echo FALHA; fi
}
# patch_so_log DIFF: 0 quando o patch so adiciona linhas de LOG (uma medida): nenhuma linha "-", e cada linha "+" e uma
# chamada LOG(...); ou logf_(...); inteira, sem outra instrucao, atribuicao, ++ ou -- (fora das strings). Uma linha
# que tambem muda codigo, uma linha em branco ou um LOG de varias linhas da 1, e o teste novo roda
patch_so_log() {
    python3 -I - "$1" <<'PY'
import re, sys
add, hunk = 0, False
for l in open(sys.argv[1], errors="replace"):
    l = l.rstrip("\n")
    if l.startswith("diff --git"): hunk = False; continue
    if l.startswith("@@"): hunk = True; continue
    if not hunk: continue
    if l.startswith("-"): sys.exit(1)
    if l.startswith("+"):
        s = re.sub(r'"(?:[^"\\]|\\.)*"', '""', l[1:]).strip()
        if not re.fullmatch(r"(LOG|logf_)\([^;{}]*\);", s) or re.search(r"\+\+|--|[^=!<>]=[^=]", s): sys.exit(1)
        add += 1
sys.exit(0 if add else 1)
PY
}
testador_novo() {
    [ "${SNX_TESTADOR:-on}" = off ] && return 0
    tem plano.json || return 0
    if patch_so_log "$RUN/patch.diff"; then
        printf 'sem teste novo (patch so de LOG: o jogo mede)\n' > "$RUN/teste-novo.txt"; return 0
    fi
    # Claude writes the test, not the generator's local model: qwen3.6 looped before === CMAKE (Fernando, 2026-11-04).
    # Sonnet, then Opus (write_test.py asks the named Claude model first, plan part A, 2026-11-15)
    local modelo=${SNX_TESTADOR_MODELO:-claude/claude-sonnet-5-5} alvo sem com
    if [ -z "${SNX_TESTADOR_REUSA:-}" ] || [ ! -s "$RUN/teste-novo.diff" ]; then
        rm -f "$RUN/teste-novo.diff"
        if ! python3 -I -B "$HERE/write_test.py" "$modelo" "$RUN" "$TESTE" > "$RUN/teste-novo-gera.txt" 2>&1; then
            printf 'sem teste novo (%s)\n' "$(tail -1 "$RUN/teste-novo-gera.txt" | cut -c1-140)" > "$RUN/teste-novo.txt"; return 0
        fi
    fi
    alvo=$(cat "$RUN/teste-novo-alvo.txt")
    if ! git -C "$TESTE" apply --recount "$RUN/teste-novo.diff" 2> "$RUN/teste-novo-build.txt"; then
        printf 'sem teste novo (o diff do teste nao aplicou)\n' > "$RUN/teste-novo.txt"; return 0
    fi
    : > "$RUN/teste-novo-build.txt"; : > "$RUN/teste-novo-ctest.txt"
    # sem o patch primeiro: no fim o build fica com o patch, como a etapa 9 espera
    # cada git apply e conferido: um apply que falha da FALHA COM O PATCH, e o teste novo sai da $TESTE mesmo assim
    local apl=
    if git -C "$TESTE" apply -R --recount "$RUN/patch.diff" 2>> "$RUN/teste-novo-build.txt"; then
        sem=$(teste_novo_roda "$alvo")
        git -C "$TESTE" apply --recount "$RUN/patch.diff" 2>> "$RUN/teste-novo-build.txt" || apl="o patch nao voltou depois do teste sem ele"
    else
        apl="o patch nao saiu para o teste sem ele"
    fi
    [ -z "$apl" ] && com=$(teste_novo_roda "$alvo")
    git -C "$TESTE" apply -R --recount "$RUN/teste-novo.diff" 2>> "$RUN/teste-novo-build.txt" || apl=${apl:-"o teste novo nao saiu da $TESTE"}
    if [ -n "$apl" ]; then
        rm -f "$RUN/teste-novo-revisao.txt"
        echo "FALHA COM O PATCH: um git apply falhou ($apl, teste-novo-build.txt)"
    else
    case "$com/$sem" in
        PASSA/FALHA) echo "o teste novo prova o patch (falha sem ele, passa com ele)" ;;
        PASSA/PASSA) echo "nota: o teste novo passa tambem sem o patch, entao nao prova nada" ;;
        PASSA/NAO_COMPILA) echo "nota: o teste novo usa um nome novo do patch e nao compila sem ele" ;;
        NAO_COMPILA/*) echo "nota: o teste novo nao compila (teste-novo-build.txt)" ;;
        FALHA/*) if [ -n "${SNX_TESTADOR_REUSA:-}" ]; then echo "nota: o teste novo ainda falha com o patch novo (o jogo decide)"
                 elif [ "$sem" = FALHA ]; then echo "nota: o teste novo falha tambem sem o patch, entao nao prova nada"
                 else echo "FALHA COM O PATCH: o teste novo falha com o patch (sem o patch: $sem)"; fi ;;
    esac
    fi > "$RUN/teste-novo.txt"
    # o log de compilacao inteiro vai para o relatorio, na secao compilation_error: sem abrir o teste-novo-build.txt
    if [ -n "$AUTO" ] && [ -z "$apl" ] && [ "$com" = NAO_COMPILA ]; then
        { printf '\ncompilation_error (teste-novo-build.txt):\n\n```\n'; cat "$RUN/teste-novo-build.txt"; printf '```\n\n'; } >> "$RUN/relatorio.md"
    fi
    if [ -z "$apl" ] && grep -q '^FALHA COM O PATCH' "$RUN/teste-novo.txt"; then
        { printf 'A new test, tests/lab_novo.c, checks the mechanism of the plan. It fails with your patch. Its output:\n'
          grep -v '^[[:space:]]*$' "$RUN/teste-novo-ctest.txt" | tail -30
          printf '\nThe test:\n'; sed -n 's/^+//p' "$RUN/teste-novo.diff" | sed '/^++ b\//d' | head -200
          printf '\nWrite the change again so that this test passes, as blocks of old and new text (FILE:, <<<<<<< OLD, =======, >>>>>>> NEW).\n'; } > "$RUN/teste-novo-revisao.txt"
    fi
    return 0
}

. "$HERE/etapas/teste-etapa8.sh"

etapa_teste() {
    local base="" filtro="" espera0 espera res=FALHOU motivo=
    _teste_checa || return 0
    _teste_filtro || return 1
    # tempos.tsv:759: a etapa 8 levou 119 s, e a mediana das ultimas 20 e 31 s. A espera antes do build (wait_machine_free,
    # o lock e a memoria livre de antes_de_pesar) vai para espera-teste.txt, e uma espera de mais de 60 s vira um aviso
    local espera0 espera
    espera0=$(date +%s)
    rm -f "$RUN/.build-inicio"
    wait_machine_free
    info "Compilando (a primeira vez demora mais)..."
    if _teste_build; then _teste_ctest; fi
    rm -f "$RUN/teste-novo.txt"
    if [ $res = PASSOU ]; then
        info "Testador: um teste novo para o mecanismo do plano (write_test.py)..."
        testador_novo
        grep -q '^FALHA COM O PATCH' "$RUN/teste-novo.txt" 2>/dev/null && { res=FALHOU; motivo="o teste novo falha com o patch"; }
    fi
    espera=$(( $(cat "$RUN/.build-inicio" 2>/dev/null || date +%s) - espera0 ))
    printf '%s s de espera antes do build (wait_machine_free e antes_de_pesar, as linhas dele em build.txt)\n' "$espera" > "$RUN/espera-teste.txt"
    if [ "$espera" -gt 60 ]; then
        aviso "A etapa 8 esperou $espera s antes do build (a outra passada, o lock ou a memoria livre: veja $RUN/build.txt)."
        [ -n "$AUTO" ] && rel "8. espera de $espera s antes do build (espera-teste.txt, build.txt)"
    fi
    {
        printf '%s %s\n' "$res" "${motivo:+($motivo)}"
        printf 'base %s, patch %s, filtro %s\n' "${base:0:8}" "$RUN/patch.diff" "${filtro:-todos}"
        [ -s "$RUN/teste-novo.txt" ] && head -1 "$RUN/teste-novo.txt"
    } > "$RUN/teste.txt"
    if [ $res = PASSOU ]; then
        ok "PASSOU: build e ctest."
        # no semi-automatico, o patch entra na fila ate a etapa 10 dar um veredito (o automatico faz isso no laco)
        if [ -z "$AUTO" ] && [ ! -s "$RUN/.candidato" ] && tem scan.json; then
            candidato_guarda "manual" > "$RUN/.candidato" && info "O patch entrou na fila de candidatos ate a etapa 10 dar um veredito."
        fi
        tail -3 "$RUN/ctest.txt"
        local pulados
        pulados=$(grep -c 'Skipped' "$RUN/ctest.txt" | tr -d ' ')
        [ "${pulados:-0}" -gt 0 ] && aviso "$((pulados / 2)) teste(s) pulado(s) neste host (codigo 77): $(grep -E '^\s+[0-9]+ - .*Skipped' "$RUN/ctest.txt" | sed -E 's/^ *[0-9]+ - //; s/ \(Skipped\)//' | tr '\n' ' ')"
        aviso "Isto nao prova o fix. Um build nao e um teste: rode o jogo na cena (etapa 9)."
    else
        erro "FALHOU: $motivo."
        if [ "$motivo" = "o build falhou" ]; then grep -nE 'error:' "$RUN/build.txt" | head -8
        else grep -nE 'Failed|\*\*\*' "$RUN/ctest.txt" | head -8; fi
        info "Log completo em $RUN/build.txt e $RUN/ctest.txt"
    fi
    pausa
}


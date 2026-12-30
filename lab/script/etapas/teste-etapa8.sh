# etapas/teste-etapa8.sh: as partes da etapa 8 (testador) que etapa_teste chama (M1261). patch-teste.sh le este arquivo.

_teste_checa() {
    titulo "Etapa 8: testador (compila e roda os testes)"
    tem patch.diff || { aviso "Faca a etapa 7 antes."; pausa; return 1; }
    # as hard rules do AGENTS.md antes de mexer na worktree (regras.py, 2026-11-02). O PR de uma pessoa (SNX_PR) e
    # testado mesmo assim: regras.txt vai para o relatorio do PR
    if ! python3 -I "$HERE/regras.py" "$RUN/patch.diff" > "$RUN/regras.txt" && [ -z "${SNX_PR:-}" ]; then
        printf 'FALHOU (o patch quebra uma regra do AGENTS.md)\n' > "$RUN/teste.txt"; cat "$RUN/regras.txt" >> "$RUN/teste.txt"
        erro "O patch quebra uma regra do AGENTS.md:"; head -3 "$RUN/regras.txt"; pausa; return 1
    fi
    base=$(git -C "$SRC" rev-parse HEAD)
    if [ ! -e "$TESTE/.git" ]; then
        info "Criando a worktree $TESTE (uma vez so)..."
        git -C "$SRC" worktree add --detach "$TESTE" "$base" >/dev/null || { erro "Nao criei a worktree."; pausa; return 1; }
    fi
    if [ -n "$(git -C "$TESTE" status --porcelain --untracked-files=no)" ]; then
        aviso "A $TESTE tem um patch de antes:"; git -C "$TESTE" diff --stat | tail -3
        sim "Desfazer esse patch e aplicar o desta rodada?" || return 1
        git -C "$TESTE" diff > "$RUN/wt-test-anterior.diff"
        limpa_teste
    fi
    git -C "$TESTE" checkout -q --detach "$base"
    # M370: uma base que nao aplica deixava o patch ser testado numa arvore diferente da arvore do commit
    if ! apply_base; then
        printf 'FALHOU (a base nao montou)\nbase %s, BASE_DIFF %s\n' "$base" "$BASE_DIFF" > "$RUN/teste.txt"
        erro "A base ($BASE_DIFF) nao aplicou na $TESTE."; pausa; return 1
    fi
    if ! git -C "$TESTE" apply --recount "$RUN/patch.diff"; then
        # o motivo vai para o teste.txt: sem ele, o modo automatico mostrava "teste " vazio (2026-10-30)
        printf 'FALHOU (o patch nao aplicou)\nbase %s, patch %s\n' "$base" "$RUN/patch.diff" > "$RUN/teste.txt"
        erro "O patch nao aplicou."; pausa; return 1
    fi
    # segundos antes do build de minutos: em 2026-10-30 um "duplicate case value" custou um build inteiro
    if ! python3 -I "$HERE/check_compile.py" "$TESTE" > "$RUN/patch-compila.txt" 2>&1; then
        cp "$RUN/patch-compila.txt" "$RUN/build.txt"
        printf 'FALHOU (o build falhou)\nbase %s, patch %s: check_compile.py\n' "$base" "$RUN/patch.diff" > "$RUN/teste.txt"
        erro "O patch nao compila:"; grep -m3 'error:' "$RUN/patch-compila.txt"; pausa; return 1
    fi
    return 0
}

_teste_filtro() {
    # Fernando, 2026-10-30: a pergunta nao dizia o que escolher. Agora diz o que cada escolha roda e quanto demora
    if [ -z "$AUTO" ]; then
        local ntot nmem
        ntot=$(ctest --test-dir "$TOOLS/build/macos" -N 2>/dev/null | sed -nE 's/^Total Tests: ([0-9]+)/\1/p')
        nmem=$(ctest --test-dir "$TOOLS/build/macos" -N -R memory 2>/dev/null | sed -nE 's/^Total Tests: ([0-9]+)/\1/p')
        info "Quais testes rodar depois do build:"
        info "  Enter (vazio): todos os ${ntot:-?} testes, uns 3 min. Recomendado: pega tambem os testes de fora da area do patch."
        info "  memory: os ${nmem:-?} testes de memoria, em segundos."
        info "  O modo automatico roda os testes com o nome de um arquivo do patch ou da pasta dele ($(filtro_do_patch "$RUN/patch.diff"))."
        info "  Outro filtro: uma parte do nome do teste (ctest -R), por exemplo swipc ou svc."
    fi
    pergunta "Filtro do ctest (-R), vazio = todos" "" || return 1
    filtro=$REPLY
    # um filtro que nao pega nenhum teste roda todos: um ctest sem teste passa
    if [ -n "$filtro" ] && [ "$(ctest --test-dir "$TOOLS/build/macos" -N -R "$filtro" 2>/dev/null | sed -nE 's/^Total Tests: ([0-9]+)/\1/p')" = 0 ]; then
        info "O filtro $filtro nao pega nenhum teste: rodam todos."
        filtro=""
    fi
    return 0
}

_teste_build() {
    if ! (cd "$TESTE" && antes_de_pesar "o build" && date +%s > "$RUN/.build-inicio" && stale_sdk_fix "$TESTE/build/macos" && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" >/dev/null &&
        nice -n 10 cmake --build --preset macos --parallel "$JOBS") > "$RUN/build.txt" 2>&1 < /dev/null; then
        motivo="o build falhou"
        # um build que falha numa biblioteca de fora (FFmpeg, OpenSSL) e sem erro de compilacao nosso e do lab, nao do
        # patch: em 2026-10-29 o Xcode trocou o SDK 27.0 pelo 27.2, e o make do FFmpeg pedia o SDKSettings.json antigo
        if ! grep -q 'error:' "$RUN/build.txt" && grep -qE '^FAILED: .*(ffmpeg|openssl|_build-)' "$RUN/build.txt"; then
            motivo="o build do lab falhou fora do patch"
            : > "$RUN/lab-build-falhou"
        fi
    return 1
    fi
    return 0
}

_teste_ctest() {
    # shellcheck disable=SC2086
    if ctest --test-dir "$TESTE/build/macos" ${filtro:+-R "$filtro"} --output-on-failure > "$RUN/ctest.txt" 2>&1; then
        res=PASSOU
    else
        # cada teste que falhou roda de novo no build do main (sem patch): em 2026-10-29 o unit_cache falhava no
        # main e barrava um patch que nao tinha relacao com ele
        local falhos novos="" antigos="" t difs="" lp lm
        falhos=$(sed -nE 's/^[[:space:]]*[0-9]+ - ([A-Za-z0-9_.-]+) \(Failed\).*/\1/p' "$RUN/ctest.txt")  # o ctest poe um tab antes
        for t in $falhos; do
            # ctest -N -R ^teste$ no $SRC tem de listar 1 teste. Senao a falha e nova.
            if [ "$(ctest --test-dir "$SRC/build/macos" -N -R "^${t}\$" 2>/dev/null | sed -nE 's/^Total Tests: ([0-9]+)/\1/p')" = "1" ]; then
                if ctest --test-dir "$SRC/build/macos" -R "^${t}\$" --output-on-failure > "$RUN/ctest-main-$t.txt" 2>&1; then novos="$novos $t"
                else
                    # a mesma falha: a linha do assert, sem o caminho e sem o numero de linha, igual no main e no patch
                    lp=$(awk -v t="$t" '$0 ~ "Test +#[0-9]+: " t "( |$)" {on=1; next} /^[[:space:]]*Start +[0-9]+:/ {on=0} on' "$RUN/ctest.txt" | grep -m1 -E '\.c:[0-9]+: ' | sed -E 's/^[[:space:]]+//; s|^[^ ]*/||; s|:[0-9]+||')
                    lm=$(grep -m1 -E '\.c:[0-9]+: ' "$RUN/ctest-main-$t.txt" | sed -E 's/^[[:space:]]+//; s|^[^ ]*/||; s|:[0-9]+||')
                    if [ "$lp" = "$lm" ]; then antigos="$antigos $t"
                    else novos="$novos $t"; difs="$difs$t: main: $lm | patch: $lp"$'\n'; fi
                fi
            else
                novos="$novos $t"
            fi
        done
        printf 'falhas novas com o patch:%s\nfalhas que ja existem no main:%s\n' "${novos:- nenhuma}" "${antigos:- nenhuma}" > "$RUN/ctest-falhas.txt"
        if [ -n "$difs" ]; then printf 'mesmo teste, outra mensagem de falha:\n%s' "$difs" >> "$RUN/ctest-falhas.txt"; fi
        # uma falha nova que so confere o valor que o patch mudou (o assert cita um nome das linhas "+" do
        # patch) e esperada: o teste fixa o comportamento antigo. O patch segue para o jogo como experimento, e
        # o teste fica para atualizar. Em 2026-10-29 o memory_accounting fixava o heap de 8 GiB do layout_for
        local fixa=""
        # num PR (SNX_PR) um teste que quebra e um achado para a pessoa, nunca um experimento
        if [ -n "$novos" ] && [ -z "${SNX_PR:-}" ]; then
            fixa=$(python3 -I - "$RUN/ctest.txt" "$RUN/patch.diff" $novos <<'PY'
import re, sys
ctest, patch, tests = open(sys.argv[1]).read(), open(sys.argv[2]).read(), sys.argv[3:]
names = set(re.findall(r"[A-Za-z_][A-Za-z0-9_.]{5,}", "\n".join(l[1:] for l in patch.split("\n") if l.startswith("+") and not l.startswith("+++"))))
names -= {"size", "GIB", "MIB", "u64", "u32", "int", "return 1", "static", "void", "const",
          "unsigned", "struct", "sizeof", "break", "while", "size_t", "uint8_t", "uint64_t"}
ok = []
for t in tests:
    m = re.search(r"Test +#\d+: %s\b.*?(?=\n\s*Start \d+:|\Z)" % re.escape(t), ctest, re.S)
    asserts = [l for l in (m.group(0) if m else "").split("\n") if re.search(r"\.c:\d+: ", l)]
    if asserts and all(any(n in a for n in names) for a in asserts):
        ok.append(t)
print(" ".join(ok) if len(ok) == len(tests) else "")
PY
)
        fi
        if [ -z "$novos" ] && [ -n "$antigos" ]; then
            res=PASSOU; motivo="so falhas que ja existem no main:$antigos"
        elif [ -n "$fixa" ]; then
            res=PASSOU; motivo="experimento: $fixa fixa o valor que o patch muda (atualizar o teste)"
        else
            motivo="o patch quebrou:$novos"
        fi
    fi
}

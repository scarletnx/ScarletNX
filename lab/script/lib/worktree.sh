# lib/worktree.sh: the worktree and the test of main of melhorias-paralelo.sh (2026-11-23). Source it after HERE is set.

# faz_worktree DIR: a detached worktree at DIR, at the HEAD of apple (no branch of its own), with the copies of the jogo.log files of
# testes-pipeline/ (outside git, and testa-pipeline.sh needs them) and the links of the round folders of main
faz_worktree() {
    local w=$1 c
    git -C "$HERE" worktree prune
    if [ ! -d "$w" ]; then
        mkdir -p "${w%/*}"
        git -C "$HERE" worktree add -q --detach "$w" HEAD || return 1
    fi
    git -C "$w" reset -q --hard "$(git -C "$HERE" rev-parse HEAD)" || return 1
    for c in "$HERE"/testes-pipeline/*/jogo.log; do   # so nos casos que o git tem (o esperado.txt)
        c=${c#"$HERE"/}
        [ -f "$HERE/$c" ] && [ -d "$w/${c%/*}" ] && cp "$HERE/$c" "$w/$c"
    done
    for c in rodadas rodadas-ios rodadas-sim rodadas-switch2; do
        [ -d "$HERE/$c" ] && [ ! -e "$w/$c" ] && [ ! -L "$w/$c" ] && ln -s "$HERE/$c" "$w/$c"
    done
    return 0
}

# confere_main [NAME]: testa-pipeline.sh on main before a pass (plano autonomia, passo 1, 2026-11-20). On the night of
# 11-20 the case modos failed on main, and each patch of 8 h failed the test with no warning. testes/.teste-main-ok
# keeps the HEAD of the last test that passed (here, or in no_main of aplica_melhoria.py), and the same HEAD does not
# run the test again
confere_main() {
    local quem=${1:-melhorias-paralelo} ok=$HERE/testes/.teste-main-ok head out rc casos id
    head=$(git -C "$HERE" rev-parse HEAD)
    [ "$(cat "$ok" 2>/dev/null)" = "$head" ] && return 0
    echo "$quem: o teste do main ($(git -C "$HERE" rev-parse --short HEAD)), uns 4 min..."
    out=$("$HERE/testa-pipeline.sh" 2>&1); rc=$?
    [ "$rc" = 0 ] && { printf '%s\n' "$head" > "$ok"; return 0; }
    casos=$(sed -n 's/^FALHOU \([^: ]*\).*/\1/p' <<< "$out" | sort -u | tr '\n' ' ')
    if [ -z "$casos" ]; then   # exit 2: no scanner, or a function that the script reads is missing
        echo "PAROU: o testa-pipeline.sh nao roda no main: $(tail -1 <<< "$out")"; return 1
    fi
    id=$(python3 -I "$HERE/teste_main.py" "$HERE/MELHORIAS.md" $casos 2>/dev/null)
    echo "PAROU: o teste falha no main (${casos% }). Corrija antes da passada.${id:+ A entrada: $id.}"
    return 1
}

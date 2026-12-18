# jogar-medicao.sh (M1256): as funcoes de medicao e de limpeza do teste, que estavam em jogar-toques.sh
# valores_da_medicao JOGO BASE PROBES: o valores.txt a partir do $RUN/medicao.log (as linhas probe:, os fatos do caminho,
# as regioes, as chamadas que falharam). A etapa 6 e, com as probes sempre ligadas (probes_sempre), a etapa 1 o usam
valores_da_medicao() {
    local g=$1 base=$2 probe=$3
    {
        printf '# %s, %s, build %s com o diagnostico %s\n' "$(date '+%Y-%m-%d %H:%M')" "$g" "${base:0:8}" "$probe"
        # cada chamada que falhou (um resultado diferente de 0), mesmo antiga, e depois as ultimas 60: em
        # 2026-10-29 o unico svcMapPhysicalMemory que falhou era o 8o de 333, e o tail -60 o cortava
        grep -E 'probe: .*-> [0-9a-f]+' "$RUN/medicao.log" | grep -v 'probe: reg x' | grep -vE -- '-> 0( |$)' | head -40
        python3 -I "$HERE/crash_history.py" "$RUN/medicao.log"   # a ultima mudanca do bloco do endereco do crash
        # os bytes nos registradores do crash (regs-at-crash, 2026-10-30): todos, porque a investigacao pede campos
        # dos argumentos ("o byte em x0+0x56"), e fora do tail -60, que eles encheriam
        grep -E 'probe: reg x' "$RUN/medicao.log" | head -160
        # a etapa 6d (pcs-at) como fatos: o caminho que o codigo fez e o que cada instrucao escreveu (pcs_facts.py). Em
        # 2026-10-30 a investigacao recebeu 30 linhas de registradores crus e pediu os mesmos valores de novo
        [ -n "${PROBE_PCS:-}" ] && python3 -I "$HERE/pcs_facts.py" "$RUN/medicao.log" "$PROBE_PCS" \
            "$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('caller',''))" "$RUN/investigacao.json" 2>/dev/null)"
        # as regioes de memoria que o runtime informa ao jogo, com os nomes da Switchbrew (region_facts.py, 2026-10-30)
        python3 -I "$HERE/region_facts.py" "$RUN/medicao.log"
        grep -E 'probe:' "$RUN/medicao.log" | grep -v 'probe: reg x' | grep -v 'probe: at pc' | tail -60
        grep -E 'FATAL|svcBreak' "$RUN/medicao.log" | head -3
    } > "$RUN/valores.txt.novo"
    # os fatos da 6d (pcs_facts.py) nao tem "probe:": em 2026-10-30 5470 linhas "probe: at pc" deram so o caminho, e a
    # etapa disse que nao gravou valores
    if ! grep -qE 'probe:|^measured path' "$RUN/valores.txt.novo"; then
        erro "O log nao tem nenhuma linha probe: (o jogo pode nao ter chegado ao codigo do diagnostico)."
        mv "$RUN/valores.txt.novo" "$RUN/valores-vazio.txt"; return 1
    fi
    mv "$RUN/valores.txt.novo" "$RUN/valores.txt"
    # com as linhas de frame, os registradores e os argumentos das funcoes da investigacao, lidos da pilha
    if grep -q 'probe: frame' "$RUN/medicao.log" && tem investigacao.json; then
        local fn id2
        id2=$(game_id "$g")
        python3 -I -c "import json,sys;[print(f) for f in json.load(open(sys.argv[1])).get('functions',[])[:1]]" "$RUN/investigacao.json" |
            while IFS= read -r fn; do
                python3 -I "$HERE/reconstruct_frames.py" "$RUN/medicao.log" "$DATA/cache/work/$id2" "$TOOLS" "$fn" >> "$RUN/valores.txt" 2>> "$RUN/reconstrucao.err" || :
            done
        info "Argumentos lidos da pilha: $(grep -c 'probe: entry' "$RUN/valores.txt") linhas"
    fi
    python3 -I "$HERE/entry_bytes.py" "$RUN/valores.txt" > /dev/null   # os bytes de cada argumento de entrada
    python3 -I "$HERE/annotate_probe.py" "$RUN/valores.txt"   # o nome de cada InfoType e os tamanhos
    return 0
}

# limpa_teste: the test tree back to its commit, with the new files of a patch out too. checkout alone left the new
# mip_skip.h of a feature step, and the sum of the next steps did not apply on it (2026-11-03). Only src/ and tests/:
# out/ and the build stay
# $RODADAS/.mexeu-teste-$$: this pass touched the test tree, so sair() cleans it on a Ctrl+C. The subshells of a round keep
# the $$ of the pass, and the menu of another Terminal has another $$ (apply_base, lib/config.sh, writes it too)
limpa_teste() { { : > "$RODADAS/.mexeu-teste-$$"; } 2>/dev/null; git -C "$TESTE" checkout -q -- . && git -C "$TESTE" clean -fdq -- src tests; }

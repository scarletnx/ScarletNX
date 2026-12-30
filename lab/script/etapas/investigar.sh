# etapas/investigar.sh: step 5: what the code of the game checks. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# ---- etapa 5: investigador (le o codigo do jogo nas funcoes dos frames, antes de alguem escrever um patch)
etapa_investigar() {
    [ -z "$AUTO" ] && [ ! -e "$RUN/.historico" ] && { historico; diario_herda; }   # os fatos e o diario tambem no semi-automatico
    titulo "Etapa 5: investigador (o que o codigo do jogo confere)"
    tem scan.json || { aviso "Faca a etapa 2 antes."; pausa; return 1; }
    local id work
    id=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('title_id') or '')" "$RUN/scan.json")
    work="$DATA/cache/work/$id"
    [ -d "$work/exefs" ] || { erro "Sem o jogo extraido em $work. Rode ~/Documents/ScarletNX/lab/script/recompila-mac.sh antes."; pausa; return 1; }
    escolhe_modelo "Modelo do investigador:" 4 || return 1
    local m=$MODELO
    remoto "$m" || precisa_ollama || { pausa; return 1; }
    info "Desmontando as funcoes dos frames e perguntando ao $m..."
    python3 -I -B "$HERE/investigate.py" "$m" "$RUN" "$TOOLS" "$work" || { erro "O investigador falhou."; pausa; return 1; }
    python3 -I - "$RUN" <<'PY'
import json, os, sys
B, D, Y, G, N = "\033[1m", "\033[2m", "\033[33m", "\033[32m", "\033[0m"
d = json.load(open(os.path.join(sys.argv[1], "investigacao.json")))
print(D + "Funcoes: " + "; ".join(d["functions"]) + N)
print(B + "Condicoes que levam a falha:" + N)
for c in d.get("conditions", []): print("  %s  %s  %s(de: %s)%s" % (c["address"], c["tests"][:90], D, c["value_from"][:50], N))
print(B + "Valores que faltam saber:" + N)
for v in d.get("values_needed", []): print("  - " + v)
print(B + "Como obter:" + N, d.get("how_to_get_them", ""))
print((Y + "Checagem: " + "; ".join(d["check"]) + N) if d.get("check") else (G + "Checagem: os enderecos conferem com o disassembly." + N))
PY
    info "(disassembly em $RUN/disasm.txt)"
    info "A etapa 6 (medir) pega esses valores no $(alvo_nome) e grava $RUN/valores.txt, que o gerador le."
    info "Sem os valores, o gerador nao grava patch (trava)."
    sim "Seguir pra etapa 6 (medir os valores no $(alvo_nome))?" && etapa_medir
}

# ---- o alvo: TARGET=ios (o padrao, o iPhone), TARGET=macos (este Mac) ou TARGET=sim (o simulador de iOS deste Mac)
TARGET=${TARGET:-ios}
RUNSUF=mac; [ "$TARGET" = sim ] && RUNSUF=sim   # o fim do nome das pastas de runs/ de uma execucao neste Mac

# etapas/analista-plano.sh: steps 3 and 4: the analyst and the planner, and the lists of models. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.

# ---- etapa 3: analista (as regras do classify.py classificam; se nenhuma serve, UNCLASSIFIED e uma entrada para uma
# regra nova no MELHORIAS.md). Rules only by default since 2026-11-15 (the automatic-session plan, part B): 86 of 104
# analyses came from a rule, and the model (hermes3:8b) gave only NO_FAILURE, which a rule gives now. The menu still
# offers each model
# Fernando, 2026-10-30: cada etapa com IA mostra a mesma lista: os 7 modelos locais, os do opencode, OpenRouter, apinex,
# kilo, ovh e google (os gratis deles) e o Claude Code (Sonnet 5.5, depois Opus 5.5). Os modelos online recebem o texto inteiro, com o log e o
# disassembly (SNX_FILTRA_JOGO=1 filtra). No modo automatico, AUTO_MODELO escolhe o modelo, ou o padrao da etapa
MODELOS=(hf.co/HauhauCS/Gemma4-26B-A4B-QAT-Uncensored-HauhauCS-Balanced-MTP:Q4_K_M huihui_ai/qwen3.5-abliterated:27b
    devstral-small-2:24b qwen3.6:35b-a3b-coding qwen3.8:27b gpt-oss:20b qwen3-coder:30b
    opencode/glm-5.3-flash-free opencode/deepseek-v4.1-flash-free opencode/nemotron-3.5-lightning-free
    openrouter/nvidia/nemotron-3-ultra-550b-a55b:free openrouter/thinkingmachines/inkling:free openrouter/openrouter/free
    claude/claude-sonnet-5-5
    moonmath-zro/deepseek-v4.1-flash
    kilo-free/kilo-auto/free ovh-free/Qwen3.5-397B-A17B ovh-free/gpt-oss-120b google/gemini-3.5-flash
    kilo-free/nvidia/nemotron-3-ultra-550b-a55b:free
    opencode-go/glm-5.3 opencode-go/deepseek-v4.1-flash opencode-go/kimi-k3.1-pro)
MODELOS_NOME=("Gemma4 26B (local)" "qwen3.5 27B (local)" "devstral-small-2 24B (local)" "qwen3.6 35B MoE (local)"
    "qwen3.8 27B (local)" "gpt-oss 20B (local)" "qwen3-coder 30B (local)"
    "opencode glm-5.3-flash (gratis, fora da maquina)" "opencode deepseek-v4.1-flash (gratis, fora da maquina)"
    "opencode nemotron-3.5-lightning (gratis, fora da maquina)" "OpenRouter nemotron-3-ultra-550b (gratis, fora da maquina)"
    "OpenRouter inkling (gratis, fora da maquina)" "OpenRouter free, o roteador escolhe (gratis, fora da maquina)"
    "Claude desligado: usa a cascata, OpenCode Go primeiro (fora da maquina)"
    "moonmath-zro deepseek-v4.1-flash (gratis, fora da maquina)"
    "kilo auto, o roteador escolhe (gratis, fora da maquina)" "OVH Qwen3.5-397B (gratis, fora da maquina)"
    "OVH gpt-oss-120b (gratis, fora da maquina)" "Google gemini-3.5-flash (gratis, fora da maquina)"
    "kilo nemotron-3-ultra-550b (gratis, fora da maquina)"
    "OpenCode Go glm-5.3 (pago, fora da maquina)" "OpenCode Go deepseek-v4.1-flash (pago, fora da maquina)"
    "OpenCode Go kimi-k3.1-pro (pago, fora da maquina)")
# escolhe_modelo TITULO PADRAO [PRIMEIRA]: MODELO recebe o modelo escolhido. PADRAO e o numero na lista MODELOS.
# PRIMEIRA e uma opcao a mais no topo (o analista: os 3 leves). Com ela escolhida, MODELO fica vazio
escolhe_modelo() {
    local titulo=$1 padrao=$2 primeira=${3:-} i itens=() base=0
    MODELO=
    if [ -n "$AUTO" ]; then
        if [ -n "$primeira" ] && [ -z "${AUTO_MODELO:-}" ]; then return 0; fi
        MODELO=${AUTO_MODELO:-${MODELOS[$((padrao - 1))]}}; return 0
    fi
    [ -n "$primeira" ] && { itens+=("$primeira"); base=1; }
    for i in "${!MODELOS[@]}"; do
        itens+=("${MODELOS_NOME[$i]}$([ "$((i + 1))" = "$padrao" ] && [ -z "$primeira" ] && printf '  - padrao')")
    done
    menu "$titulo" "${itens[@]}" "Voltar"
    [ "$ESCOLHA" -le $((${#MODELOS[@]} + base)) ] || return 1
    [ "$ESCOLHA" -le "$base" ] && return 0
    MODELO=${MODELOS[$((ESCOLHA - base - 1))]}
}
remoto() { case $1 in claude/* | opencode/* | opencode-go/* | openrouter/* | apinex/* | moonmath-zro/* | kilo-free/* | ovh-free/* | google/*) return 0 ;; esac; return 1; }
etapa_analista() {
    titulo "Etapa 3: analista (as regras do classify.py)"
    tem scan.json || { aviso "Faca a etapa 2 antes."; pausa; return; }
    # Fernando, 2026-10-30: cada etapa com IA mostra os modelos locais e o Claude Code Opus 5.5. O opencode fica fora
    # das etapas cujo prompt tem linhas do log ou disassembly (o analista, o planejador e o investigador)
    local lista=(regras)
    escolhe_modelo "Modelo do analista:" 0 "So as regras do classify.py; se nenhuma serve, UNCLASSIFIED  -  padrao" || return
    [ -n "$MODELO" ] && lista=("$MODELO")
    # the model "regras" calls no model, so it needs no Ollama
    [ "${lista[0]}" = regras ] || remoto "${lista[0]}" || precisa_ollama || { pausa; return; }
    mkdir -p "$RUN/analistas"
    local m f
    for m in "${lista[@]}"; do
        f=$RUN/analistas/$(printf '%s' "$m" | tr '/:' '__').json
        info "Perguntando ao $m..."
        # um limite por modelo: em 2026-11-03 a etapa 3 levou 324 s, e a mediana das ultimas 20 e 16 s (tempos.tsv:720).
        # Sem resposta no limite, o modelo conta como ERRO e a comparacao segue com os outros
        limite 180 python3 -I "$HERE/classify.py" "$m" "$RUN/scan.json" > "$f" ||
            { [ -s "$f" ] || { printf '{"error": "sem resposta em 180 s (limite)"}\n' > "$f"
                               aviso "O $m nao respondeu em 180 s: sigo sem ele."; }; }
    done
    python3 -I - "$RUN" "${lista[@]}" <<'PY' || { pausa; return; }
import json, os, sys
from collections import Counter
run, models = sys.argv[1], sys.argv[2:]
G, Y, R, B, D, N = "\033[32m", "\033[33m", "\033[31m", "\033[1m", "\033[2m", "\033[0m"
got = []
for m in models:
    d = json.loads(open(os.path.join(run, "analistas", m.replace("/", "_").replace(":", "_") + ".json")).readline())
    got.append((m, d))
ok = [(m, d) for m, d in got if "answer" in d]
if not ok:
    print(R + "Nenhum modelo respondeu." + N); sys.exit(1)
votes = Counter(d["answer"]["category"] for _, d in ok)
top = max(votes.values())
winner = next(d["answer"]["category"] for _, d in ok if votes[d["answer"]["category"]] == top)
for m, d in got:
    name = m.split("/")[-1]
    if "answer" not in d:
        print("%s%-24s%s %sERRO%s %s" % (B, name, N, R, N, d.get("error", "")[:80])); continue
    a = d["answer"]; c = a["category"]
    cor = G if c == winner else Y
    print("%s%-24s%s %s%-30s%s %s%5.1f s%s" % (B, name, N, cor, c, N, D, d["s"], N))
    if a["evidence"]: print("   %sevidencia: %s%s" % (D, a["evidence"][0][:140], N))
n = len(ok)
falhou = "" if n == len(got) else " (%d de %d responderam)" % (n, len(got))
if top == n:
    print("\n" + G + "Os %d modelos que responderam concordam: %s%s" % (n, winner, falhou) + N)
else:
    print("\n" + Y + "Sem consenso. Maioria: %s (%d de %d)%s. Confira as evidencias acima." % (winner, top, n, falhou) + N)
best = next(d for _, d in ok if d["answer"]["category"] == winner)
res = dict(best["answer"], model=best["model"], seconds=best["s"], votes=dict(votes), agree=top, answered=n)
json.dump(res, open(os.path.join(run, "analysis.json"), "w"), ensure_ascii=False, indent=1)
PY
    sim "Seguir pra etapa 4 (planejador)?" && etapa_plano
}

# ---- etapa 4: planejador (acha no codigo as linhas que imprimem o log, e um modelo escreve o plano)
etapa_plano() {
    [ -z "$AUTO" ] && [ ! -e "$RUN/.historico" ] && { historico; diario_herda; }   # os fatos e o diario tambem no semi-automatico
    titulo "Etapa 4: planejador (onde mexer e o plano)"
    tem analysis.json || { aviso "Faca a etapa 3 antes."; pausa; return 1; }
    local cat
    cat=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1]))['category'])" "$RUN/analysis.json")
    # notas do teste de 2026-10-29 (um log): Gemma4 7, qwen3.5 6-7, devstral 5, qwen3.6 5, qwen3.8 5, gpt-oss 3, qwen3-coder 3
    # o padrao e o Opus (Fernando, 2026-10-30): no Z-A, so ele achou o layout de memoria. O melhor local e o Gemma4
    escolhe_modelo "Modelo do planejador (os criticos continuam locais):" 14 || return 1
    local m=$MODELO t4 t4p t4f segunda=""
    t4=$(date +%s)
    precisa_ollama || { pausa; return 1; }
    # Skip adding memory facts and the iOS log lines when the analyst reported NO_FAILURE.
    # In automatic runs (AUTO) also log that these data were omitted because there was no failure.
    if [ -n "$AUTO" ] && [ "$cat" = NO_FAILURE ]; then
        rel "memória e linhas [system] ficaram de fora porque a run não teve falha"
    else
        [ "$cat" = NO_FAILURE ] || memoria_nos_fatos
    fi
    t4p=$(date +%s)
    info "Procurando no codigo as linhas que imprimem o log, perguntando ao $m e depois ao critico..."
    # shellcheck disable=SC2046
    python3 -I -B "$HERE/plan.py" "$m" "$RUN" "$SRC" $(sugestao "$cat") || { erro "O planejador falhou."; pausa; return 1; }
    # um lugar fora do codigo que o modelo recebeu: o planejador recebe esse trecho e responde mais uma vez
    # (Fernando, 2026-10-30, como no gerador). So uma vez: SNX_PLAN_EXTRA ja posto quer dizer a segunda resposta
    local fora
    fora=$(python3 -I -c "
import json,re,sys
p=json.load(open(sys.argv[1]))
out=[]
for c in p.get('check') or []:
    m=re.search(r'outside the code that the model received: (\S+):(\d+)-(\d+)',str(c))
    if m: out.append('%s:%d-%d' % (m.group(1), max(1,int(m.group(2))-20), int(m.group(3))+20))
print(' '.join(out[:4]))" "$RUN/plano.json" 2>/dev/null)
    if [ -n "$fora" ] && [ -z "${SNX_PLAN_EXTRA:-}" ]; then
        info "O plano citou codigo fora do que recebeu ($fora): o planejador responde de novo com esse trecho."
        segunda=" (com a segunda resposta, $fora)"
        cp "$RUN/plano.json" "$RUN/plano-1.json"
        SNX_PLAN_EXTRA=$fora python3 -I -B "$HERE/plan.py" "$m" "$RUN" "$SRC" $(sugestao "$cat") ||
            { cp "$RUN/plano-1.json" "$RUN/plano.json"; aviso "A segunda resposta do planejador falhou: fica a primeira."; }
    fi
    # tempos.tsv:840: a etapa 4 levou 201 s, e a mediana das ultimas 20 da mesma subetapa e 58 s. O tempo antes do planejador (o ollama
    # serve e o memoria.py) e o do plan.py (o planejador, os criticos e a segunda resposta) vao para tempo-plano.txt, e
    # uma etapa de mais de 120 s vira um aviso
    local sub=${SUBETAPA_PLANO:-4}
    t4f=$(date +%s)
    # o modelo que respondeu (plan.py grava em plano.json): com o Claude desligado, "claude/..." do menu vira a cascata
    m=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("model") or sys.argv[2])' "$RUN/plano.json" "$m" 2>/dev/null || echo "$m")
    printf '%s: %s s antes do planejador (precisa_ollama, memoria_nos_fatos), %s s no plan.py com %s%s\n' \
        "$sub" $((t4p - t4)) $((t4f - t4p)) "$m" "$segunda" >> "$RUN/tempo-plano.txt"
    if [ $((t4f - t4)) -gt 120 ]; then
        aviso "A etapa $sub levou $((t4f - t4)) s: $(tail -n 1 "$RUN/tempo-plano.txt")"
        [ -n "$AUTO" ] && rel "$sub. etapa lenta, $((t4f - t4)) s: $(tail -n 1 "$RUN/tempo-plano.txt") (tempo-plano.txt)"
    fi
    python3 -I - "$RUN" <<'PY'
import json, sys, os
run = sys.argv[1]
B, D, G, Y, N = "\033[1m", "\033[2m", "\033[32m", "\033[33m", "\033[0m"
loc = json.load(open(os.path.join(run, "locais.json")))
print(D + "Lugares achados no codigo: %d" % len(loc) + N)
for l in loc[:8]:
    print(D + "  %s:%s  %s" % (l["file"], l.get("line") or "-", l["why"][:90]) + N)
p = json.load(open(os.path.join(run, "plano.json")))
print("\n" + B + "Hipotese:" + N, p["hypothesis"])
print(B + "Evidencias:" + N)
for e in p["evidence"]: print("  - " + e[:160])
print(B + "Onde mexer:" + N)
for x in p["places"]: print("  %s%s:%d-%d%s  %s" % (G, x["file"], x["first"], x["last"], N, x["why"][:120]))
print(B + "Passos:" + N)
for i, s in enumerate(p["steps"], 1): print("  %d. %s" % (i, s))
print(B + "Como verificar:" + N, p["verify"])
if p.get("missing"): print(Y + "Falta: " + p["missing"] + N)
if p.get("check"):
    print("\n" + Y + B + "Checagem automatica: %d problema(s). Confira antes de gerar o patch:" % len(p["check"]) + N)
    for c in p["check"]: print(Y + "  - " + c + N)
else:
    print("\n" + G + "Checagem automatica: evidencias e lugares conferem com o log e o codigo." + N)
PY
    info "(plano em $RUN/plano.json, lugares em $RUN/locais.json)"
    sim "Seguir pra etapa 5 (investigar o codigo do jogo)?" && etapa_investigar
}


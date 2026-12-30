# testa-pipeline.sh, parte 04: as linhas 876 a 1158 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

rm -rf "$OUT/doc"; mkdir -p "$OUT/doc"
printf '%s\n' "# x" "" "- **M005**, aberta: um" "  - arquivo: plan.py" > "$OUT/doc/MELHORIAS.md"
python3 -I - "$OUT/doc/MELHORIAS.md" "$HERE" > "$OUT/doc.txt" 2>&1 <<'PY'
import sys, importlib.util
md, here = sys.argv[1], sys.argv[2]
sys.argv = ["aplica_melhoria.py", md, "--escolhe"]   # on import main() only prints the entry
spec = importlib.util.spec_from_file_location("am", here + "/aplica_melhoria.py")
am = importlib.util.module_from_spec(spec); spec.loader.exec_module(am)
old = open(here + "/plan.py").read().split("\n")[0]
am.blocks_to_diff("FILE: plan.py\n<<<<<<< OLD\n%s\n=======\n#!/x\n>>>>>>> NEW\nDOC: README.md: o passo do plano\n" % old, ["plan.py"])
am.md = md
print(am.DOCS, am.doc_entries({"id": 5}, "abc1234"), am.valid_files("README.md, plan.py:10-12"))
print([l for l in open(md).read().split("\n") if l.startswith(("- **M006", "  - arquivo: README"))])
PY
printf '%s\n' "M005 plan.py" "['README.md: o passo do plano'] [6] ['README.md', 'plan.py']" \
    "['- **M006**, aberta: a documentacao ficou desatualizada: o passo do plano', '  - arquivo: README.md']" > "$OUT/doc.esperado"
compara doc "$OUT/doc.txt" "$OUT/doc.esperado" || falhas=$((falhas + 1))
# a ordem do aplica_melhoria.py (2026-11-03): as entradas das regras e das sessoes antes das ideias do modelo local
if [ -f "$T/rodada-aplica-ordem/MELHORIAS.md" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/ao"; mkdir -p "$OUT/ao"; cp "$T/rodada-aplica-ordem/MELHORIAS.md" "$OUT/ao/"
    python3 -I "$HERE/aplica_melhoria.py" "$OUT/ao/MELHORIAS.md" --escolhe > "$OUT/aplica-ordem.txt" 2>&1
    printf '%s\n' "M003 critic.py" > "$OUT/aplica-ordem.esperado"
    compara aplica-ordem "$OUT/aplica-ordem.txt" "$OUT/aplica-ordem.esperado" || falhas=$((falhas + 1))
fi
# a trava de memoria (memoria_mac.py): um modelo de 9B ou menos nao espera, um nome desconhecido tambem nao, e um modelo
# grande roda abaixo de 19 GB de pico ou quando o Ollama ja o tem
if [ -f "$HERE/memoria_mac.py" ]; then
    casos=$((casos + 1))
    {   t0=$(date +%s)
        # sem o Ollama (um Mac que acabou de ligar) a trava tambem nao espera, e diz isso numa linha a mais: o caso nao
        # pode depender do Ollama (2026-11-04: a M110 perdeu as 2 tentativas so por isso)
        { SNX_MEM_JANELA_S=60 python3 -I "$HERE/memoria_mac.py" hermes3:8b 2>&1
          SNX_MEM_JANELA_S=60 python3 -I "$HERE/memoria_mac.py" nao-existe:70b 2>&1; } | grep -v 'sem resposta do Ollama'
        echo "esperou: $([ $(( $(date +%s) - t0 )) -lt 10 ] && echo nao || echo sim)"
        python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import memoria_mac as m; print("usada > 1 GB:", m.usada() > 1e9); G = 1e9
print("cabe:", m.cabe(18 * G, False), m.cabe(19 * G, False), m.cabe(25 * G, True))' "$HERE"
        # M108: com um limite de janelas a trava desiste (False), e sem limite ela espera ate caber (True)
        SNX_MEM_JANELA_S=0.1 SNX_MEM_AMOSTRA_S=0.02 python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import memoria_mac as m
m.modelo = lambda n: (27, 17e9, False); m.tecla = lambda s: False; m.destaque = lambda *a: None; m.desligada = lambda: False
m.log = lambda *a: None; m.usada = lambda: 30e9; a = m.espera("x:27b", 2); m.usada = lambda: 1e9
print("desiste:", a, m.espera("x:27b", 2), m.espera("x:27b"))' "$HERE"
        # 2026-11-18: parar.py takes the keys i and j, and the workers read its files
        rm -f "$OUT/pa.mem-i" "$OUT/pa.mem-j"
        ( sleep 0.5; : > "$OUT/pa.mem-i" ) &
        PARAR_ARQ=$OUT/pa SNX_MEM_JANELA_S=0.1 SNX_MEM_AMOSTRA_S=0.02 python3 -I -c 'import sys, time; sys.path.insert(0, sys.argv[1]); import memoria_mac as m
m.modelo = lambda n: (27, 17e9, False); m.tecla = lambda s: (time.sleep(s), "")[1]; m.destaque = lambda *a: None
m.log = lambda *a: None; m.na_tela = lambda *a: None; m.usada = lambda: 30e9
t0 = time.time(); print("tecla i:", m.espera("x:27b"), time.time() - t0 < 5)
open(sys.argv[2] + ".mem-j", "w").close(); print("tecla j:", m.desligada())' "$HERE" "$OUT/pa"
        wait
    } > "$OUT/memoria-mac.txt" 2>&1
    printf '%s\n' "esperou: nao" "usada > 1 GB: True" "cabe: True False True" "desiste: False True True" "tecla i: True True" "tecla j: True" > "$OUT/memoria-mac.esperado"
    compara memoria-mac "$OUT/memoria-mac.txt" "$OUT/memoria-mac.esperado" || falhas=$((falhas + 1))
fi
# lib/hora.pl: a hora na primeira linha do bloco e em cada secao (== e +--), nada na linha vazia, e "ainda rodando"
# depois de um tempo sem texto, mas nunca numa pergunta sem fim de linha
if [ -f "$HERE/lib/hora.pl" ]; then
    casos=$((casos + 1))
    { ( printf 'a\nb\n  == secao\n\n'; sleep 3; printf 'pergunta: '; sleep 3; printf 'x\n' ) | SNX_HORA_QUIETO=2 perl "$HERE/lib/hora.pl" |
        sed -E 's/^[0-9]{2}:[0-9]{2} /HH:MM /; s/ha [0-9]+ min/ha N min/'; } > "$OUT/hora.txt" 2>&1
    printf '%s\n' "HH:MM a" "      b" "HH:MM   == secao" "" "HH:MM ainda rodando, sem saida ha N min" "HH:MM pergunta: HH:MM x" > "$OUT/hora.esperado"
    sed -i '' -E 's/pergunta: [0-9]{2}:[0-9]{2} x/pergunta: HH:MM x/' "$OUT/hora.txt"
    compara hora "$OUT/hora.txt" "$OUT/hora.esperado" || falhas=$((falhas + 1))
fi
# lib/hora.pl com SNX_ANDAMENTO: a ultima linha do log do passo longo (depois do ultimo \r, sem cor), so quando o log
# cresceu. O tempo decide quantas linhas saem, entao o caso confere a ultima e que nenhuma se repete
if [ -f "$HERE/lib/hora.pl" ]; then
    casos=$((casos + 1))
    : > "$OUT/and.log"; echo "$OUT/and.log" > "$OUT/and"
    { ( printf 'a\n'; for i in 1 2 3; do sleep 2.5; printf 'linha %s\r\033[1mfase %s\033[0m\n' $i $i >> "$OUT/and.log"; done; sleep 2.5 ) |
        SNX_HORA_QUIETO=2 SNX_ANDAMENTO=$OUT/and perl "$HERE/lib/hora.pl" | grep 'ainda rodando, and.log:' | sed -E 's/^[0-9]{2}:[0-9]{2} //' |
        awk '{ if (seen[$0]++) print "repetida: " $0; u = $0 } END { print "ultima: " u }'; } > "$OUT/hora-and.txt" 2>&1
    printf '%s\n' "ultima: ainda rodando, and.log: fase 3" > "$OUT/hora-and.esperado"
    compara hora-and "$OUT/hora-and.txt" "$OUT/hora-and.esperado" || falhas=$((falhas + 1))
fi
# M1272: o ask do oc.py grava a linha do modelo (n de N, limite) num log de andamento e o caminho dele em SNX_ANDAMENTO,
# e o lib/hora.pl mostra a ultima linha na tela (SNX_HORA_QUIETO=2). Um opencode falso dorme 3 s. Depois da chamada o
# resultado vai no log e o caminho de antes volta para SNX_ANDAMENTO
if [ -f "$HERE/lib/hora.pl" ] && [ -f "$HERE/oc_andamento.py" ]; then
    casos=$((casos + 1))
    mkdir -p "$OUT/M1272-bin"; printf '#!/bin/sh\nsleep 3\necho resposta\n' > "$OUT/M1272-bin/opencode"; chmod +x "$OUT/M1272-bin/opencode"
    rm -f "$OUT/M1272-oc-andamento.log" "$OUT/M1272-ch.tsv"; mkdir -p "$OUT/M1272-d"; rm -f "$OUT/M1272-d/oc-andamento.log"
    echo "$OUT/M1272-d/antes.log" > "$OUT/M1272-d/and"
    { ( printf 'a\n'; ( cd "$HERE" && PATH="$OUT/M1272-bin:$PATH" SNX_OC_CHAMADAS="$OUT/M1272-ch.tsv" SNX_OC_ESGOTADOS="$OUT/M1272-es.tsv" \
            SNX_ETAPA=aplica_melhoria SNX_ANDAMENTO="$OUT/M1272-d/and" SNX_OC_ANDAMENTO_PASSO=1 \
            python3 -c "import oc; oc.ask('oi', ['m/um', 'm/dois'], timeout=600)" ); sleep 2.5 ) |
        SNX_HORA_QUIETO=2 SNX_ANDAMENTO="$OUT/M1272-d/and" perl "$HERE/lib/hora.pl" | grep 'ainda rodando, oc-andamento.log:' |
        sed -E 's/^[0-9]{2}:[0-9]{2} //; s/log: [0-9:]{8} /log: HH:MM:SS /' | sort -u
      echo "ultima do log: $(tail -1 "$OUT/M1272-d/oc-andamento.log" | sed -E 's/^[0-9:]{8} //')"
      echo "caminho de antes: $(sed "s|$OUT|OUT|" "$OUT/M1272-d/and")"; } > "$OUT/M1272.txt" 2>&1
    printf '%s\n' "ainda rodando, oc-andamento.log: HH:MM:SS aplica_melhoria: m/um (1 de 2), 0 min de 600 s" \
        "ultima do log: aplica_melhoria: m/um ok em 3 s" "caminho de antes: OUT/M1272-d/antes.log" > "$OUT/M1272.esperado"
    compara M1272 "$OUT/M1272.txt" "$OUT/M1272.esperado" || falhas=$((falhas + 1))
fi
# feature.py pendente: uma resposta que deixa blocos para depois volta para o modelo (2026-11-05, #836 passo 4)
if [ -f "$HERE/feature.py" ]; then
    casos=$((casos + 1))
    fp=$OUT/pendente; mkdir -p "$fp"
    printf 'FILE: a.c\n<<<<<<< OLD\nx\n=======\ny\n>>>>>>> NEW\n\nThe change keeps the old behavior.\n' > "$fp/ok.md"
    printf 'FILE: a.c\n<<<<<<< OLD\nx\n=======\ny\n>>>>>>> NEW\n\nAinda pendente neste passo (1 bloco):\n1. o include\n' > "$fp/pt.md"
    printf 'FILE: a.c\n<<<<<<< OLD\nx\n=======\ny\n>>>>>>> NEW\n\nStill to do: the include of errno.h.\n' > "$fp/en.md"
    { echo "ok: [$(python3 -I "$HERE/feature.py" pendente "$fp/ok.md")]"
      echo "pt: [$(python3 -I "$HERE/feature.py" pendente "$fp/pt.md" | head -1)]"
      echo "en: [$(python3 -I "$HERE/feature.py" pendente "$fp/en.md")]"; } > "$OUT/pendente.txt" 2>&1
    printf '%s\n' "ok: []" "pt: [Ainda pendente neste passo (1 bloco):]" "en: [Still to do: the include of errno.h.]" > "$OUT/pendente.esperado"
    compara pendente "$OUT/pendente.txt" "$OUT/pendente.esperado" || falhas=$((falhas + 1))
fi
# M274: base_confere desfaz o que um gerador escreveu numa base limpa, e so avisa numa base que ja estava suja
casos=$((casos + 1))
bc=$OUT/base-confere; rm -rf "$bc"; mkdir -p "$bc/src" "$bc/run"
{   git -C "$bc" init -q && git -C "$bc" config user.email lab@localhost && git -C "$bc" config user.name lab
    git -C "$bc" config commit.gpgsign false   # a assinatura global (1Password) falha com o Mac travado
    echo a > "$bc/src/x.c"; git -C "$bc" add -A && git -C "$bc" commit -qm base
    bash -c '. "$1/lib/historico.sh" 2>/dev/null; . "$1/lib/historico-candidatos.sh" 2>/dev/null; B= N= RUN=$2/run
        e0=$(base_estado "$2"); echo b > "$2/src/x.c"; echo novo > "$2/src/y.c"
        base_confere "$2" "$e0" "o gerador g1" > /dev/null
        echo "limpa: [$(base_estado "$2")] x=$(cat "$2/src/x.c") diff=$(grep -c "^+b" "$2/run/base-mudou.diff")"
        echo c > "$2/src/x.c"; e1=$(base_estado "$2"); echo d > "$2/src/x.c"
        base_confere "$2" "$e1" "o gerador g2" > /dev/null
        echo "suja: [$(git -C "$2" status --porcelain -- src)] x=$(cat "$2/src/x.c")"
        sed -E "s/^- [0-9:]+ /- /; s|$2|BASE|" "$2/run/relatorio.md"' _ "$HERE" "$bc"; } > "$OUT/base-confere.txt" 2>&1
printf '%s\n' "limpa: [] x=a diff=1" "suja: [ M src/x.c] x=d" \
    "- AVISO: o gerador g1 mudou arquivos na base (BASE). O diff esta em base-mudou.diff, e a base voltou ao commit." \
    "- AVISO: o gerador g2 mudou arquivos na base (BASE), que ja estava suja. O diff esta em base-mudou.diff. Limpe a base a mao." > "$OUT/base-confere.esperado"
compara base-confere "$OUT/base-confere.txt" "$OUT/base-confere.esperado" || falhas=$((falhas + 1))
# M198, M210: alvo_aviso pula um aviso sem texto, e uma linha vazia em desistidos nao tira aviso nenhum
casos=$((casos + 1))
av=$OUT/alvo-vazio; rm -rf "$av"; mkdir -p "$av"
printf '{"warnings": [{"message": ""}, {"message": "  "}, {"message": "texture format 0 at image 0x11f9ba080"}]}' > "$av/scan.json"
printf '\n\n' > "$av/desistidos.txt"
{   bash -c '. "$1/lib/jogar.sh" 2>/dev/null; . "$1/lib/jogar-vigia.sh" 2>/dev/null; DESISTIDOS=$2/desistidos.txt alvo_aviso "$2/scan.json"' _ "$HERE" "$av"
    printf 'texture format 0 at image\n' >> "$av/desistidos.txt"
    echo "[$(bash -c '. "$1/lib/jogar.sh" 2>/dev/null; . "$1/lib/jogar-vigia.sh" 2>/dev/null; DESISTIDOS=$2/desistidos.txt alvo_aviso "$2/scan.json"' _ "$HERE" "$av")]"; } > "$OUT/alvo-vazio.txt" 2>&1
printf '%s\n' "texture format 0 at image" "[]" > "$OUT/alvo-vazio.esperado"
compara alvo-vazio "$OUT/alvo-vazio.txt" "$OUT/alvo-vazio.esperado" || falhas=$((falhas + 1))
# M149, M217: o limite de tempo do gerador inteiro (SNX_GERADOR_LIMITE) corta um modelo que nao responde
if [ -d "$T/rodada-blocos" ]; then
    casos=$((casos + 1))
    gl=$OUT/gl; rm -rf "$gl"; mkdir -p "$gl/bin" "$gl/w/run"; cp -R "$T/rodada-blocos/src" "$gl/w/src"; git -C "$gl/w" init -q
    cp "$T/rodada-blocos/scan.json" "$T/rodada-blocos/analysis.json" "$gl/w/run/"
    printf '#!/bin/sh\nexec sleep 30\n' > "$gl/bin/opencode"; chmod +x "$gl/bin/opencode"
    t0=$(date +%s)
    PATH=$gl/bin:$PATH SNX_GERADOR_LIMITE=2 SNX_OC_MODEL=teste/x python3 -I -B "$HERE/gen_patch.py" teste/x "$gl/w/run" "$gl/w" src/nx/ring.c > /dev/null 2>&1
    { cat "$gl/w/run/patch-reply.md"; [ $(( $(date +%s) - t0 )) -lt 10 ] && echo "cortou antes de 10 s"; } > "$OUT/limite.txt" 2>&1
    printf '%s\n' "no answer: the generator time limit of 2 s (SNX_GERADOR_LIMITE)" "cortou antes de 10 s" > "$OUT/limite.esperado"
    compara limite-gerador "$OUT/limite.txt" "$OUT/limite.esperado" || falhas=$((falhas + 1))
fi
# M153, M160: um passo da feature com blocos que nao aplicam chama o mesmo modelo de novo (_call_again) sem o
# UnboundLocalError do oc de 2026-11-05 (um "import oc" dentro da funcao tornava o oc local)
if [ -d "$T/rodada-blocos" ]; then
    casos=$((casos + 1))
    sd=$OUT/sd; rm -rf "$sd"; mkdir -p "$sd/bin" "$sd/w/run"; cp -R "$T/rodada-blocos/src" "$sd/w/src"; git -C "$sd/w" init -q
    cp "$T/rodada-blocos/scan.json" "$T/rodada-blocos/analysis.json" "$sd/w/run/"; echo "passo 1: x" > "$sd/w/run/feature-passo.txt"
    printf '#!/bin/sh\necho x >> "$CHAMADAS"\nprintf "FILE: src/nx/ring.c\\n<<<<<<< OLD\\nnot in the file\\n=======\\nint y;\\n>>>>>>> NEW\\n"\n' > "$sd/bin/opencode"
    chmod +x "$sd/bin/opencode"
    PATH=$sd/bin:$PATH CHAMADAS=$sd/ch SNX_GERADOR_LIMITE=60 SNX_OC_MODEL=opencode/x SNX_PASSO=$sd/w/run/feature-passo.txt \
        python3 -I -B "$HERE/gen_patch.py" opencode/x "$sd/w/run" "$sd/w" src/nx/ring.c > "$sd/out.txt" 2>&1
    echo "chamadas=$(wc -l < "$sd/ch" | tr -d ' ') traceback=$(grep -c Traceback "$sd/out.txt")" > "$OUT/passo-sem-diff.txt"
    echo "chamadas=2 traceback=0" > "$OUT/passo-sem-diff.esperado"
    compara passo-sem-diff "$OUT/passo-sem-diff.txt" "$OUT/passo-sem-diff.esperado" || falhas=$((falhas + 1))
fi
# gen_patch._best_hit: de duas definicoes do mesmo nome, a do arquivo que o modelo recebeu, depois a da mesma pasta
# (2026-11-05: o bar_room do menu, src/gui, no lugar do da GPU, src/nx/gpu/vk/cmd.c)
if [ -f "$HERE/gen_patch/parte-02.py" ]; then
    casos=$((casos + 1))
    python3 -I - "$HERE/gen_patch/parte-03.py" > "$OUT/best-hit.txt" 2>&1 <<'PY'
import os, sys
src = open(sys.argv[1]).read()
g = {"os": os, "given": [("src/nx/gpu/vk/cmd.c", 265, 316)]}
exec(src[src.index("def _best_hit"):src.index("def _code_it_asks_for")], g)
h = ["src/gui/main.c:3048:static int bar_room(const App* app) {", "src/nx/gpu/vk/cmd.c:225:static int bar_room(void) {"]
print("arquivo recebido:", g["_best_hit"](h).split(":")[0])
g["given"][:] = [("src/nx/gpu/vk/memory.c", 1, 9)]
print("mesma pasta:", g["_best_hit"](h).split(":")[0])
g["given"][:] = [("src/nx/hle/svc/svc_mem.c", 1, 9)]
print("nenhum:", g["_best_hit"](h).split(":")[0], g["_best_hit"]([]))
PY
    printf '%s\n' "arquivo recebido: src/nx/gpu/vk/cmd.c" "mesma pasta: src/nx/gpu/vk/cmd.c" "nenhum: src/gui/main.c None" > "$OUT/best-hit.esperado"
    compara best-hit "$OUT/best-hit.txt" "$OUT/best-hit.esperado" || falhas=$((falhas + 1))
fi
# o receptor do log por HTTP (logsink.py): token, nomes, offsets, 409 com X-Size, corpo curto, e a saida sem o pid
if [ -f "$HOME/Documents/ScarletNX/lab/iphone/logsink_test.py" ]; then
    casos=$((casos + 1))
    /usr/bin/python3 -I "$HOME/Documents/ScarletNX/lab/iphone/logsink_test.py" > "$OUT/logsink.txt" 2>&1
    printf '%s\n' "logsink_test: OK" > "$OUT/logsink.esperado"
    compara logsink "$OUT/logsink.txt" "$OUT/logsink.esperado" || falhas=$((falhas + 1))
fi
# o terceiro canal do log (probes/_logsink-ios.patch): com o afcclient e o devicectl falhando, o phone_get usa a copia
# HTTP desta run e escreve canal.txt, e recusa uma copia mais velha que o .inicio da run
if [ -f "$HOME/Documents/ScarletNX/lab/iphone/common.sh" ] && [ -f "$HOME/Documents/ScarletNX/lab/iphone/logsink.py" ]; then
    casos=$((casos + 1))
    sk=$OUT/sink; mkdir -p "$sk/bin" "$sk/run" "$sk/copias"
    for b in afcclient xcrun idevice_id; do printf '#!/bin/sh\nexit 1\n' > "$sk/bin/$b"; chmod +x "$sk/bin/$b"; done
    {   PATH="$sk/bin:$PATH" bash -c '
            . "$HOME/Documents/ScarletNX/lab/iphone/common.sh" >/dev/null 2>&1
            SINK=$1/copias; r=Library/scarletnx/state/recompiled/0100F43008C44000/0100F43008C44000.log
            sleep() { :; }
            limite() { return 1; }; env() { return 1; }; afcclient() { return 1; }; xcrun() { return 1; }
            : > "$1/run/.inicio"; touch -t 202601010000 "$1/run/.inicio"
            printf "[   1.00] this run\n" > "$SINK/0100F43008C44000.log"
            phone_get "$r" "$1/run/game.log" && echo "nova: $(cat "$1/run/game.log")"; cat "$1/run/canal.txt" | cut -c10-
            echo "hora: $([ "$(phone_mtime "$r")" = "$(stat -f %m "$SINK/0100F43008C44000.log")" ] && echo da copia)"
            touch -t 202501010000 "$SINK/0100F43008C44000.log"; rm -f "$1/run/game.log"
            phone_get "$r" "$1/run/game.log" || echo "velha: recusada"
            phone_get Library/outro.txt "$1/run/x.txt" || echo "outro arquivo: sem copia"' _ "$sk"
    } > "$OUT/sink.txt" 2>/dev/null
    printf '%s\n' "nova: [   1.00] this run" "log: from the HTTP copy (0100F43008C44000.log)" "hora: da copia" \
        "velha: recusada" "outro arquivo: sem copia" > "$OUT/sink.esperado"
    compara sink "$OUT/sink.txt" "$OUT/sink.esperado" || falhas=$((falhas + 1))
fi
# M112: um critico sem memoria para o modelo local vai para o Opus, o segundo critico sem memoria fica de fora, e o modo
# programa do critic.py (que testa o modelo que ele nomeia) espera sem limite e nunca troca o modelo
if [ -f "$HERE/critic.py" ]; then
    casos=$((casos + 1))
    python3 -I - "$HERE" 2>/dev/null > "$OUT/criticos.txt" <<'PY'
import sys; sys.path.insert(0, sys.argv[1])
import memoria_mac as mm, oc
calls = []
mm.log = lambda *a: None; mm.na_tela = lambda *a: None
oc.ask_claude = lambda p, models, **k: (calls.append(models[0]) or '{"contradictions": [{"item": "step 1", "line": "L1", "why": "x"}], "values_agree_with_log": true, "values_reason": "r", "changed_code_runs": true, "runs_reason": "r"}', models[0])
oc.ask = lambda p, models, **k: (None, None)   # no opencode model answers: Opus reads
import critic
mm.espera = lambda name, max_janelas=None: False if max_janelas else True
plan = {"hypothesis": "h", "steps": ["s"], "verify": "v"}
kept, each = critic.critique_all(["big:35b", "other:26b"], plan, {"L1": "a line"})
print("plano: leram", list(each), "opus", calls, "contradicoes", len(kept))
votes = critic.critique_patch(["big:35b", "other:26b"], "v", "diff", "code", {"L1": "x"})
print("patch: votaram", list(votes), "opus", len(calls))
seen = []
mm.espera = lambda name, max_janelas=None: seen.append(max_janelas) or True
critic.ask = lambda *a: {"contradictions": []}
critic.critique_all(["big:35b"], plan, {"L1": "a"}, fallback=False)
print("modo programa: limite", seen)
# oc.ask_fora: the opencode models first, with no log line in the text, and Opus only when none answers
sent, claude = [], []
oc.ask = lambda p, models, **k: (sent.append((models[0], p)) or ("ok" if models[0] == oc.FREE[1] else None), None)
oc.ask_claude = lambda p, models, **k: (claude.append(1) or "opus", models[0])
oc._ONLINE_FALHOU = False   # the critics above asked online_primeiro, and its stubs left the mark of "all failed"
t, who = oc.ask_fora("question\n[  64.80] memory: a log line\nend")
print("fora: respondeu", who == oc.FREE[1], "tentou", len(sent), "opus", len(claude), "log vai", all("64.80" in p for _, p in sent))
import os; os.environ["SNX_FILTRA_JOGO"] = "1"; sent.clear(); oc._ONLINE_FALHOU = False
oc.ask_fora("question\n[  64.80] memory: a log line\nend")
print("com SNX_FILTRA_JOGO=1, log fora:", all("64.80" not in p for _, p in sent)); del os.environ["SNX_FILTRA_JOGO"]
# a local model that fails (the Ollama down, a timeout) after the key i or j: opencode, then Opus, and not a lost step
import urllib.request, classify
def caiu(*a, **k):
    raise OSError("connection refused")
urllib.request.urlopen = caiu
mm.espera = lambda name, max_janelas=None: True
got = []
oc.ask_fora = lambda p, **k: (got.append(1) or '{"contradictions": []}', "opencode/x")
print("local caiu: critico", critic.ask_patch("big:35b", "u", True), "analista", classify.ask("big:35b", {}, user="u")[0], "fora", len(got))
PY
    printf '%s\n' "plano: leram ['big:35b'] opus ['claude-sonnet-5-5'] contradicoes 1" "patch: votaram ['big:35b'] opus 2" \
        "modo programa: limite [None]" "fora: respondeu True tentou 2 opus 0 log vai True" "com SNX_FILTRA_JOGO=1, log fora: True" \
        "local caiu: critico {'contradictions': []} analista {\"contradictions\": []} fora 2" > "$OUT/criticos.esperado"
    compara criticos "$OUT/criticos.txt" "$OUT/criticos.esperado" || falhas=$((falhas + 1))
fi
# o que o iOS disse da run (sistema_ios.py): o kill do log do sistema uma vez, o JetsamEvent, o MetricKit, o console
if [ -f "$T/rodada-sistema/esperado.txt" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/sis"; cp -R "$T/rodada-sistema" "$OUT/sis"   # .txt in git: .gitignore takes every *.log
    mv "$OUT/sis/console.txt" "$OUT/sis/console.log"; mv "$OUT/sis/error.txt" "$OUT/sis/error.log"
    SNX_SIMBOLOS=$OUT/sis/simbolos python3 -I "$HERE/sistema_ios.py" "$OUT/sis" > "$OUT/sistema.txt" 2>&1
    compara sistema "$OUT/sistema.txt" "$T/rodada-sistema/esperado.txt" || falhas=$((falhas + 1))
fi
# o testador (write_test.py, M080): uma resposta pronta vira um diff que aplica na wt-main, com o alvo do CMake
if [ -f "$T/rodada-testador/resposta.txt" ] && [ -d "$HOME/Documents/ScarletNX/lab/main/tests" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/tt"; cp -R "$T/rodada-testador" "$OUT/tt"
    mv "$OUT/tt/patch.txt" "$OUT/tt/patch.diff"   # .gitignore takes every *.diff
    {   SNX_TESTADOR_RESPOSTA=$OUT/tt/resposta.txt python3 -I "$HERE/write_test.py" nenhum "$OUT/tt" "$HOME/Documents/ScarletNX/lab/main" > /dev/null 2>&1
        echo "saida: $?"
        git -C "$HOME/Documents/ScarletNX/lab/main" apply --check "$OUT/tt/teste-novo.diff" 2>&1 && echo "aplica: sim"
        cat "$OUT/tt/teste-novo-alvo.txt"
    } > "$OUT/testador.txt" 2>&1
    printf '%s\n' "saida: 0" "aplica: sim" "snx-test-lab-novo" > "$OUT/testador.esperado"
    compara testador "$OUT/testador.txt" "$OUT/testador.esperado" || falhas=$((falhas + 1))
fi
# B2 (plano 2026-11-15, parte B, linha 9): o clang -fsyntax-only compila o teste com as flags do vizinho, na arvore
# falsa tt2. A primeira resposta tem um erro de sintaxe, e a segunda resposta recebe o texto do erro. Sem o
# compile_commands.json, uma linha diz que a checagem nao roda

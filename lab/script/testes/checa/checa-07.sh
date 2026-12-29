# testa-pipeline.sh, parte 07: as linhas 1707 a 1988 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

# plano explora-60fps passo 4 (2026-11-13): o veredito do fps pelas quedas (as medianas de 3 runs de cada lado). Menos
# quedas com a media no maximo 2% abaixo e MELHOROU, mais quedas e PIOROU, as mesmas quedas e a media perto e IGUAL, e o
# resto e MUDOU. Tambem a mediana, o piso de fps-alvo/ e um log da base com outra resolution
casos=$((casos + 1))
rm -rf "$OUT/vq"; mkdir -p "$OUT/vq"
printf '{"outcome": "no failure logged", "seconds": 600}\n' > "$OUT/vq/scan.json"; cp "$OUT/vq/scan.json" "$OUT/vq/jogo-com-patch.scan.json"
: > "$OUT/vq/jogo.log"; : > "$OUT/vq/jogo-com-patch.log"
{   for c in "50 49.5 12 4" "50 50 12 15" "50 50.5 12 12" "50 45 12 4" "50 50 12 12x"; do
        set -- $c; SNX_RESOLUCAO=1 HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/vq" fps "" "$1" "$2" "" "$3" "$4"
    done
    printf '[   1.00] settings: resolution=0.5 (default 1)\n' > "$OUT/vq/fps-base-2.log"
    SNX_RESOLUCAO=1 HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/vq" fps "" 50 50 "" 12 4
    ( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null; HERE=$OUT/vq
      echo "mediana: $(mediana 7 ? 3 9), $(mediana 4 2), [$(mediana ?)]"
      TARGET=macos; echo "piso: $(fps_piso 0100A00000000000)"; TARGET=ios; echo "piso: $(fps_piso 0100A00000000000)"
      mkdir -p "$HERE/fps-alvo"; echo 50 > "$HERE/fps-alvo/0100A00000000000-ios.txt"; echo "piso: $(fps_piso 0100A00000000000)" )
} > "$OUT/veredito-quedas.txt" 2>&1
printf '%s\n' "MELHOROU: 12 para 4 quedas (a mediana de 3 runs), media de 50 para 49.5 fps" \
    "PIOROU: 12 para 15 quedas (a mediana de 3 runs), media de 50 para 50 fps" \
    "IGUAL: 12 para 12 quedas (a mediana de 3 runs), media de 50 para 50.5 fps" \
    "MUDOU: 12 para 4 quedas (a mediana de 3 runs), media de 50 para 45 fps" \
    "IGUAL: 50 fps para 50 fps (menos de 5%)" \
    "INVALIDA: a run fps-base-2.log rodou com resolution=0.5, e o objetivo fps pede 1 (o settings.ini global do iPhone vence o ini do jogo)" \
    "mediana: 7, 2, []" "piso: 60" "piso: 60" "piso: 50" > "$OUT/veredito-quedas.esperado"
compara veredito-quedas "$OUT/veredito-quedas.txt" "$OUT/veredito-quedas.esperado" || falhas=$((falhas + 1))
# o Ctrl+Esc (M544): o leitor de teclas num pseudo-terminal, sem passada
casos=$((casos + 1))
python3 -I -B "$HERE/testa_parar.py" > "$OUT/parar.txt" 2>&1
printf 'testa_parar: ok\n' > "$OUT/parar.esperado"
compara parar "$OUT/parar.txt" "$OUT/parar.esperado" || falhas=$((falhas + 1))
# plano explora-60fps 1.1 e o 3 do "depois" (2026-11-13): decidir_sem_jogo.py --tipo fps e imagem, a entrada de uma
# queda ou de uma cena que nenhum patch corrigiu, uma vez so para cada jogo
casos=$((casos + 1))
python3 -I "$HERE/decidir_sem_jogo.py" --teste 2>&1 | tail -1 > "$OUT/decidir-tipo.txt"
printf 'decidir_sem_jogo self-test: ok\n' > "$OUT/decidir-tipo.esperado"
compara decidir-tipo "$OUT/decidir-tipo.txt" "$OUT/decidir-tipo.esperado" || falhas=$((falhas + 1))
# plano melhorias-3workers, passo 1 (2026-11-13): um modelo local acima de 9B por vez (oc.um_local), tambem de dois
# processos. Um de 9B ou menos nao espera. awk conta quantas chamadas estavam abertas ao mesmo tempo
casos=$((casos + 1))
um_local() {   # um_local NOME BILHOES: segura oc.um_local por 2 s, com uma linha no inicio e outra no fim
    python3 -I -c '
import sys, time, types
sys.modules["memoria_mac"] = types.SimpleNamespace(modelo=lambda m: (float(sys.argv[3]), 0, False), MAX_B=9.0)
sys.path.insert(0, sys.argv[1])
import oc
with oc.um_local("x"):
    print(sys.argv[2], "inicio", flush=True); time.sleep(2); print(sys.argv[2], "fim", flush=True)
' "$HERE" "$1" "$2"
}
juntas() { awk '$2 == "inicio" {n++; if (n > m) m = n} $2 == "fim" {n--} END {print m}'; }
{   echo "27B: $( { um_local a 27 & sleep 0.5; um_local b 27; wait; } | juntas) aberta(s) por vez"
    echo "4B: $( { um_local c 4 & sleep 0.5; um_local d 4; wait; } | juntas) aberta(s) por vez"; } > "$OUT/local-trava.txt" 2>&1
printf '%s\n' "27B: 1 aberta(s) por vez" "4B: 2 aberta(s) por vez" > "$OUT/local-trava.esperado"
compara local-trava "$OUT/local-trava.txt" "$OUT/local-trava.esperado" || falhas=$((falhas + 1))
# plano melhorias-3workers, passo 2 (2026-11-13): a reserva dos arquivos de uma entrada (claim). Um worker segura a M900
# (plan.py). Outro pula a M901, que tambem tem o plan.py, e pega a M902. Um MOVE da M903 para o plan.py fica para outra
# passada, sem tentativa. Depois do kill -9 do primeiro, o plan.py fica livre
casos=$((casos + 1))
rm -rf "$OUT/cl"; mkdir -p "$OUT/cl/main"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a" "  - arquivo: plan.py" "- **M901**, aberta: b" "  - arquivo: plan.py, critic.py" \
    "- **M902**, aberta: c" "  - arquivo: classify.py" "- **M903**, aberta: d" "  - arquivo: critic.py" > "$OUT/cl/MELHORIAS.md"
printf 'MOVE: plan.py\n' > "$OUT/cl/resposta.txt"
git -C "$HERE" worktree add -q --detach "$OUT/cl/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$OUT/cl/wt/"
cp -R "$HERE/aplica" "$OUT/cl/wt/"
(   export SNX_MELHORIA_MAIN=$OUT/cl/main
    SNX_MELHORIA_WORKER=w1 python3 -I -u -c '
import importlib.util, sys, time
here, md = sys.argv[1], sys.argv[2]
sys.argv = ["aplica_melhoria.py", md, "--escolhe"]   # main() runs on import: it prints the entry and keeps its claim
spec = importlib.util.spec_from_file_location("am", here + "/aplica_melhoria.py")
spec.loader.exec_module(importlib.util.module_from_spec(spec))
time.sleep(120)
' "$OUT/cl/wt" "$OUT/cl/MELHORIAS.md" > "$OUT/cl/w1.txt" 2>&1 &
    w1=$!
    for _ in $(seq 1 100); do [ -s "$OUT/cl/w1.txt" ] && break; sleep 0.1; done
    echo "w1: $(cat "$OUT/cl/w1.txt")"
    echo "w2: $(SNX_MELHORIA_WORKER=w2 python3 -I "$OUT/cl/wt/aplica_melhoria.py" "$OUT/cl/MELHORIAS.md" --escolhe 2>&1 | tr '\n' ' ')"
    SNX_MELHORIA_WORKER=w2 SNX_MELHORIA_RESPOSTA=$OUT/cl/resposta.txt python3 -I "$OUT/cl/wt/aplica_melhoria.py" "$OUT/cl/MELHORIAS.md" --id 903
    grep -A2 '^- \*\*M903' "$OUT/cl/MELHORIAS.md"
    kill -9 "$w1"; wait "$w1" 2>/dev/null
    echo "depois do kill: $(SNX_MELHORIA_WORKER=w2 python3 -I "$OUT/cl/wt/aplica_melhoria.py" "$OUT/cl/MELHORIAS.md" --escolhe 2>&1)"
) > "$OUT/claim.txt" 2>&1
git -C "$HERE" worktree remove --force "$OUT/cl/wt"
printf '%s\n' "w1: M900 plan.py" "w2: aplica_melhoria: 2 entrada(s) puladas, com um arquivo de outro worker (M900 M901) M902 classify.py " \
    "aplica_melhoria: M903: o lugar certo (plan.py) esta com outro worker, fica para outra passada" \
    "- **M903**, aberta: d" "  - arquivo: critic.py" "depois do kill: M900 plan.py" > "$OUT/claim.esperado"
compara claim "$OUT/claim.txt" "$OUT/claim.esperado" || falhas=$((falhas + 1))
# 2026-11-19 (Fernando: todas as categorias nos workers): um arquivo de FORA_OK, com caminho absoluto, segura tambem a
# trava FORA. Os workers nao tem copia dessas pastas, entao um segundo worker nao pega outro arquivo de la, mas pega um
# arquivo do logcls
casos=$((casos + 1))
rm -rf "$OUT/cf"; mkdir -p "$OUT/cf/main"; printf '# MELHORIAS\n' > "$OUT/cf/MELHORIAS.md"
printf '%s\n' 'import importlib.util, sys, time' 'here, md, f, segura = sys.argv[1:5]' \
    'sys.argv = ["aplica_melhoria.py", md, "--escolhe"]' \
    'spec = importlib.util.spec_from_file_location("am", here + "/aplica_melhoria.py")' \
    'm = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)' \
    'print("%s %s" % (f, m.claim([f])), flush=True)' 'time.sleep(60 if segura == "1" else 0)' > "$OUT/cf/c.py"
(   export SNX_MELHORIA_MAIN=$OUT/cf/main
    SNX_MELHORIA_WORKER=w1 python3 -I "$OUT/cf/c.py" "$HERE" "$OUT/cf/MELHORIAS.md" /fora/a.sh 1 > "$OUT/cf/w1.txt" 2>/dev/null &
    w1=$!
    for _ in $(seq 1 100); do grep -q True "$OUT/cf/w1.txt" 2>/dev/null && break; sleep 0.1; done
    cat "$OUT/cf/w1.txt"
    SNX_MELHORIA_WORKER=w2 python3 -I "$OUT/cf/c.py" "$HERE" "$OUT/cf/MELHORIAS.md" /fora/b.sh 0 2>/dev/null
    SNX_MELHORIA_WORKER=w2 python3 -I "$OUT/cf/c.py" "$HERE" "$OUT/cf/MELHORIAS.md" plan.py 0 2>/dev/null
    kill -9 "$w1"; wait "$w1" 2>/dev/null
) | grep -v '^aplica_melhoria:' > "$OUT/claim-fora.txt" 2>&1
printf '%s\n' "/fora/a.sh True" "/fora/b.sh False" "plan.py True" > "$OUT/claim-fora.esperado"
compara claim-fora "$OUT/claim-fora.txt" "$OUT/claim-fora.esperado" || falhas=$((falhas + 1))
# plano melhorias-3workers, passo 3 (2026-11-13): a integracao no main, num repositorio de rascunho com um
# testa-pipeline.sh falso (roda o gancho $GANCHO uma vez, e falha quando $FALHA existe). Um patch bom chega ao main uma
# vez, com o commit da lista. Um patch que conflita com um commit do main feito no meio da aplicacao conta uma
# tentativa. O main com uma mudanca no arquivo deixa a entrada para outra passada, sem tentativa. Um SKIP faz so o
# commit da lista, no main. Um main que andou em outro arquivo roda o teste de novo, e a falha dele conta uma tentativa
casos=$((casos + 1))
ig=$OUT/ig; rm -rf "$ig"; mkdir -p "$ig/main"
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$ig/main/"
cp -R "$HERE/aplica" "$ig/main/"
printf '%s\n' '#!/bin/bash' '[ -f "${FALHA:-}" ] && { echo "falhou de proposito"; exit 1; }' \
    '[ -f "${GANCHO:-}" ] && { mv "$GANCHO" "$GANCHO.feito"; bash "$GANCHO.feito"; }' 'exit 0' > "$ig/main/testa-pipeline.sh"
chmod +x "$ig/main/testa-pipeline.sh"
printf 'testes/\n__pycache__/\nMELHORIAS.md.lock\n' > "$ig/main/.gitignore"
for f in a b c; do printf 'echo %s\n' "$f" > "$ig/main/$f.sh"; done
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a" "  - arquivo: a.sh" "- **M901**, aberta: b" "  - arquivo: b.sh" \
    "- **M902**, aberta: c" "  - arquivo: c.sh" "- **M903**, aberta: d" "  - arquivo: a.sh" \
    "- **M904**, aberta: e" "  - arquivo: b.sh" "  - decisao: z" > "$ig/main/MELHORIAS.md"
patch_de() { printf -- '--- a/%s.sh\n+++ b/%s.sh\n@@ -1 +1 @@\n-echo %s\n+echo %s novo\n' "$1" "$1" "$1" "$1" > "$ig/$1.diff"; }
for f in a b c; do patch_de "$f"; done
printf 'SKIP: vaga demais\n' > "$ig/skip.txt"
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_MELHORIA_MAIN=$ig/main
    g() { git -C "$ig/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste
    g add -A; g commit -q -m base
    g worktree add -q -b melhorias/w1 "$ig/w1"; g worktree add -q -b melhorias/w2 "$ig/w2"
    aplica() { SNX_MELHORIA_WORKER=$1 python3 -I "$ig/$1/aplica_melhoria.py" "$ig/main/MELHORIAS.md" --id "$2" | sed 's/commit [0-9a-f]\{7,\}/commit H/'; }
    SNX_MELHORIA_PATCH=$ig/a.diff aplica w1 900
    printf 'echo b outro\n' > "$ig/main/b.sh"; printf '%s\n' "cd '$ig/main' && git commit -q -m outro -- b.sh" > "$ig/gancho"
    GANCHO=$ig/gancho SNX_MELHORIA_PATCH=$ig/b.diff aplica w2 901
    printf 'echo c sujo\n' > "$ig/main/c.sh"
    SNX_MELHORIA_PATCH=$ig/c.diff aplica w1 902
    g checkout -q -- c.sh
    SNX_MELHORIA_QUEM=claude/claude-opus-5-5 SNX_MELHORIA_RESPOSTA=$ig/skip.txt aplica w2 903   # so o SKIP do Claude descarta (2026-11-20)
    SNX_MELHORIA_QUEM=claude/claude-sonnet-5-5 SNX_MELHORIA_RESPOSTA=$ig/skip.txt aplica w2 904   # 2026-11-16: com a abordagem do Fernando, o SKIP e uma tentativa
    printf 'echo b mais\n' > "$ig/main/b.sh"
    printf '%s\n' "cd '$ig/main' && git commit -q -m mais -- b.sh && touch '$ig/falha'" > "$ig/gancho"
    GANCHO=$ig/gancho FALHA=$ig/falha SNX_MELHORIA_PATCH=$ig/c.diff aplica w1 902
    g log --format=%s | grep -v 'estado da passada' | sed 's/([0-9a-f]*)/(H)/'
    echo "a.sh: $(cat "$ig/main/a.sh"), b.sh: $(cat "$ig/main/b.sh"), c.sh: $(cat "$ig/main/c.sh"), sem commit: [$(g status --porcelain | tr '\n' ' ')]"
    grep -E '^(- |  - )' "$ig/main/MELHORIAS.md"
    grep -c -E '^- \*\*M90[03]' "$ig/main/MELHORIAS-FEITAS.md" "$ig/main/MELHORIAS-DESCARTADAS.md" | sed "s|$ig/main/||"
) > "$OUT/integra.txt" 2>&1
printf '%s\n' "aplica_melhoria: M900 feita pelo pipeline, commit H (a.sh)" \
    "aplica_melhoria: M901: desfeito, o patch nao aplica sobre o main de agora (conflito em b.sh)" \
    "aplica_melhoria: M902: o main tem mudancas sem commit em c.sh, fica para outra passada" \
    "aplica_melhoria: M903: descartada pelo modelo, vaga demais" \
    "aplica_melhoria: M904: fica aberta, SKIP com a abordagem do Fernando: vaga demais" \
    "aplica_melhoria: M902: desfeito, sobre o main de agora: testa-pipeline: falhou de proposito" \
    "mais" "melhorias: M903 descartada pelo modelo" "outro" "melhorias: M900 feita (H)" "melhorias: M900 by the pipeline, a" "base" \
    "a.sh: echo a novo, b.sh: echo b mais, c.sh: echo c, sem commit: []" \
    "- **M901**, aberta: b" "  - arquivo: b.sh" "  - tentativas: 1 (a ultima: o patch nao aplica sobre o main de agora (conflito em b.sh))" \
    "- **M902**, aberta: c" "  - arquivo: c.sh" "  - tentativas: 1 (a ultima: sobre o main de agora: testa-pipeline: falhou de proposito)" \
    "- **M904**, aberta: e" "  - arquivo: b.sh" "  - decisao: z" "  - tentativas: 1 (a ultima: SKIP com a abordagem do Fernando: vaga demais)" \
    "MELHORIAS-FEITAS.md:1" "MELHORIAS-DESCARTADAS.md:1" > "$OUT/integra.esperado"
compara integra "$OUT/integra.txt" "$OUT/integra.esperado" || falhas=$((falhas + 1))
# no modo worker, a integracao que falha no main (no_main) devolve o texto velho ao arquivo fora do logcls: o COPIAS.clear()
# de antes do no_main deixava a mudanca la, sem o commit dela no main. Um patch do Claude muda o a.sh e um arquivo de
# FORA_OK (o HOME de rascunho), e o main que andou falha o teste de novo
casos=$((casos + 1))
fi5=$OUT/fi5; rm -rf "$fi5"; mkdir -p "$fi5/main" "$fi5/home/Documents/ScarletNX/lab/iphone"
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$HERE/repair_diff.py" "$fi5/main/"
cp -R "$HERE/aplica" "$fi5/main/"
printf '%s\n' '#!/bin/bash' '[ -f "${FALHA:-}" ] && { echo "falhou de proposito"; exit 1; }' \
    '[ -f "${GANCHO:-}" ] && { mv "$GANCHO" "$GANCHO.feito"; bash "$GANCHO.feito"; }' 'exit 0' > "$fi5/main/testa-pipeline.sh"
chmod +x "$fi5/main/testa-pipeline.sh"
printf 'testes/\n__pycache__/\nMELHORIAS.md.lock\n' > "$fi5/main/.gitignore"
printf 'echo a\n' > "$fi5/main/a.sh"; printf 'echo b\n' > "$fi5/main/b.sh"; printf 'echo x\n' > "$fi5/home/Documents/ScarletNX/lab/iphone/x.sh"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a e x" "  - arquivo: a.sh, $fi5/home/Documents/ScarletNX/lab/iphone/x.sh" > "$fi5/main/MELHORIAS.md"
printf '%s\n' "FILE: a.sh" "<<<<<<< OLD" "echo a" "=======" "echo a novo" ">>>>>>> NEW" \
    "FILE: $fi5/home/Documents/ScarletNX/lab/iphone/x.sh" "<<<<<<< OLD" "echo x" "=======" "echo x novo" ">>>>>>> NEW" > "$fi5/resposta.txt"
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_MELHORIA_MAIN=$fi5/main
    g() { git -C "$fi5/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    g worktree add -q -b melhorias/w1 "$fi5/w1"
    printf 'echo b mais\n' > "$fi5/main/b.sh"
    printf '%s\n' "cd '$fi5/main' && git commit -q -m mais -- b.sh && touch '$fi5/falha'" > "$fi5/gancho"
    HOME=$fi5/home GANCHO=$fi5/gancho FALHA=$fi5/falha SNX_MELHORIA_WORKER=w1 SNX_MELHORIA_QUEM=claude/claude-sonnet-5-5 \
        SNX_MELHORIA_RESPOSTA=$fi5/resposta.txt python3 -I "$fi5/w1/aplica_melhoria.py" "$fi5/main/MELHORIAS.md" --id 900
    echo "x.sh: $(cat "$fi5/home/Documents/ScarletNX/lab/iphone/x.sh"), copias: [$(ls "$fi5/home/Documents/ScarletNX/lab/iphone" | grep antes | tr '\n' ' ')]"
    echo "a.sh no main: $(cat "$fi5/main/a.sh"), main: $(g log --format=%s | grep -v 'estado da passada' | tr '\n' ' ')"
) 2>&1 | sed "s|$fi5/||g" > "$OUT/fora-integra.txt"
printf '%s\n' "aplica_melhoria: M900: desfeito, sobre o main de agora: testa-pipeline: falhou de proposito" \
    "x.sh: echo x, copias: []" "a.sh no main: echo a, main: mais base " > "$OUT/fora-integra.esperado"
compara fora-integra "$OUT/fora-integra.txt" "$OUT/fora-integra.esperado" || falhas=$((falhas + 1))
# plano melhorias-3workers, passo 4 (2026-11-13): melhorias-paralelo.sh --so-prepara num repositorio de rascunho. Cada
# worktree tem os 2 jogo.log (fora do git) e os 4 links das rodadas do main, tambem na segunda vez
casos=$((casos + 1))
pp=$OUT/pp; rm -rf "$pp"; mkdir -p "$pp/main/testes-pipeline/gpu-oom" "$pp/main/testes-pipeline/morte-silenciosa"
cp "$HERE/melhorias-paralelo.sh" "$pp/main/"
mkdir -p "$pp/main/lib"; cp "$HERE/lib/worktree.sh" "$pp/main/lib/"   # prepara e confere_main (kanban-fila, 2026-11-23)
for c in gpu-oom morte-silenciosa; do echo e > "$pp/main/testes-pipeline/$c/esperado.txt"; echo "log $c" > "$pp/main/testes-pipeline/$c/jogo.log"; done
for c in rodadas rodadas-ios rodadas-sim rodadas-switch2; do mkdir -p "$pp/main/$c"; done
printf '*.log\nrodadas*/\n' > "$pp/main/.gitignore"
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_MELHORIA_WT=$pp/wt
    g() { git -C "$pp/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    "$pp/main/melhorias-paralelo.sh" 2 --so-prepara && "$pp/main/melhorias-paralelo.sh" 2 --so-prepara && echo "prepara: ok"
    for w in w1 w2; do
        echo "$w: $(git -C "$pp/wt/$w" branch --show-current), $(cat "$pp/wt/$w/testes-pipeline/gpu-oom/jogo.log"), $(cat "$pp/wt/$w/testes-pipeline/morte-silenciosa/jogo.log")"
        for c in rodadas rodadas-ios rodadas-sim rodadas-switch2; do echo "  $c -> $(readlink "$pp/wt/$w/$c" | sed "s|$pp/||")"; done
    done
    [ -e "$pp/wt/w3" ] && echo "w3 sobrou"
    g worktree list | wc -l | tr -d ' '
) > "$OUT/paralelo.txt" 2>&1
printf '%s\n' "prepara: ok" "w1: , log gpu-oom, log morte-silenciosa" "  rodadas -> main/rodadas" "  rodadas-ios -> main/rodadas-ios" \
    "  rodadas-sim -> main/rodadas-sim" "  rodadas-switch2 -> main/rodadas-switch2" \
    "w2: , log gpu-oom, log morte-silenciosa" "  rodadas -> main/rodadas" "  rodadas-ios -> main/rodadas-ios" \
    "  rodadas-sim -> main/rodadas-sim" "  rodadas-switch2 -> main/rodadas-switch2" "3" > "$OUT/paralelo.esperado"
compara paralelo "$OUT/paralelo.txt" "$OUT/paralelo.esperado" || falhas=$((falhas + 1))
# duas runs do melhorias-paralelo.sh ao mesmo tempo: a segunda fazia o reset --hard da w1 da primeira. Com a trava de
# testes/.melhorias-paralelo.lock na mao de outra run, a run escreve uma linha e sai com 0, sem tocar nas worktrees
casos=$((casos + 1))
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_MELHORIA_WT=$pp/wt
    echo "trabalho da primeira" > "$pp/wt/w1/testes-pipeline/gpu-oom/esperado.txt"
    exec 8> "$pp/main/testes/.melhorias-paralelo.lock"
    python3 -I -c 'import fcntl; fcntl.flock(8, fcntl.LOCK_EX)'   # a trava fica com o fd 8 deste subshell, a "primeira run"
    "$pp/main/melhorias-paralelo.sh" 2 --so-prepara; echo "saida: $?"
    echo "w1: $(cat "$pp/wt/w1/testes-pipeline/gpu-oom/esperado.txt")"
    exec 8>&-
    "$pp/main/melhorias-paralelo.sh" 1 --so-prepara; echo "sem a trava: $?, w1: $(cat "$pp/wt/w1/testes-pipeline/gpu-oom/esperado.txt")"
) > "$OUT/paralelo-trava.txt" 2>&1
printf '%s\n' "melhorias-paralelo: outra run ja roda (testes/.melhorias-paralelo.lock), esta sai sem fazer nada" "saida: 0" \
    "w1: trabalho da primeira" "sem a trava: 0, w1: e" > "$OUT/paralelo-trava.esperado"
compara paralelo-trava "$OUT/paralelo-trava.txt" "$OUT/paralelo-trava.esperado" || falhas=$((falhas + 1))
# plano melhorias-3workers, passo 5 (2026-11-13): o laco de um worker de ponta a ponta. O melhorias-todas.sh de uma
# worktree de rascunho roda com --lista do main e --categoria Script, com um curl falso (o Ollama "no ar", sem subir
# nada) e um testa-pipeline.sh falso. A M900 tem o arquivo sujo no main: fica para outra passada, e o laco pula a
# entrada, sem tentativa. O patch de a.sh nao e da M901: duas tentativas, e o laco acaba sem entrada
casos=$((casos + 1))
lw=$OUT/lw; rm -rf "$lw"; mkdir -p "$lw/main/lib" "$lw/bin"
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$HERE/melhorias-todas.sh" "$lw/main/"
cp -R "$HERE/aplica" "$lw/main/"
cp "$HERE/lib/parar.sh" "$lw/main/lib/"
printf '#!/bin/bash\nexit 0\n' > "$lw/main/testa-pipeline.sh"; printf '#!/bin/sh\nexit 0\n' > "$lw/bin/curl"
chmod +x "$lw/main/testa-pipeline.sh" "$lw/bin/curl"
printf 'testes/\n__pycache__/\nMELHORIAS.md.lock\n*.log\n' > "$lw/main/.gitignore"
for f in a b; do printf 'echo %s\n' "$f" > "$lw/main/$f.sh"; done
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a" "  - arquivo: a.sh" "- **M901**, aberta: b" "  - arquivo: b.sh" \
    "- **M902**, aberta: c" "  - arquivo: b.sh" "  - categoria: iOS" > "$lw/main/MELHORIAS.md"
printf -- '--- a/a.sh\n+++ b/a.sh\n@@ -1 +1 @@\n-echo a\n+echo a novo\n' > "$lw/a.diff"
(   export GIT_CONFIG_GLOBAL=/dev/null
    g() { git -C "$lw/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    g worktree add -q -b melhorias/w1 "$lw/w1"
    printf 'echo a sujo\n' > "$lw/main/a.sh"
    PATH=$lw/bin:$PATH SNX_MELHORIA_WORKER=w1 SNX_MELHORIA_MAIN=$lw/main SNX_MELHORIA_PATCH=$lw/a.diff \
        "$lw/w1/melhorias-todas.sh" --categoria Script --lista "$lw/main/MELHORIAS.md" < /dev/null |
        grep -v 'as etapas:' | sed 's/^[0-9:]* //'
    g checkout -q -- a.sh
    echo "main: $(g log --format=%s | grep -v 'estado da passada' | tr '\n' ' ')"
    grep -E '^(- |  - )' "$lw/main/MELHORIAS.md"
    grep -E '^- ' "$lw/main/MELHORIAS-DECIDIR.md"   # 2 tries: M901 waits for Fernando (para_decidir)
) > "$OUT/worker.txt" 2>&1
printf '%s\n' "1 M900 a.sh: aplica_melhoria: M900: o main tem mudancas sem commit em a.sh, fica para outra passada" \
    "pulada: M900, fica para outra passada" \
    "1 M901 b.sh: aplica_melhoria: M901: desfeito, o patch muda arquivos fora da entrada (a.sh)" \
    "2 M901 b.sh: aplica_melhoria: M901: desfeito, o patch muda arquivos fora da entrada (a.sh)" \
    "fim: aplica_melhoria: nenhuma entrada aberta para o pipeline" "main: base " \
    "- **M900**, aberta: a" "  - arquivo: a.sh" "- **M902**, aberta: c" "  - arquivo: b.sh" \
    "  - categoria: iOS" "- **M901**, aberta: decidir (2 tentativas): b" > "$OUT/worker.esperado"
compara worker "$OUT/worker.txt" "$OUT/worker.esperado" || falhas=$((falhas + 1))
# o plano da sessao automatica, parte D (D1, 2026-11-15): noite.sh --dry mostra as respostas da noite e o comando, e sai
# com 0. Sem alvo, a noite de antes (o iPhone, sem senha e sem JIT)
casos=$((casos + 1))
{   bash "$HERE/noite.sh" macos --dry; echo "saida: $?"
    bash "$HERE/noite.sh" 07:30 --dry; echo "saida: $?"
} > "$OUT/noite-dry.txt" 2>&1
printf '%s\n' "alvo: macos" "jogos: cada jogo de macOS (testar-macos.sh sem jogo)" "Jogar sozinho?: Sim" "ate: 08:00" \
    "comando: SNX_ATE_CORRIGIR=1 SNX_EXPLORA=1 SNX_JOGA=1 caffeinate -dims ./testar-macos.sh" "saida: 0" \
    "alvo: iphone" "jogos: ZA" "Jogar sozinho?: Sim" "Como abrir o jogo no iPhone?: Sem senha, sem JIT" "ate: 07:30" \
    "comando: SNX_ATE_CORRIGIR=1 SNX_EXPLORA=1 SNX_JOGA=1 SNX_IOS_SEM_SENHA=1 SNX_IOS_SEM_JIT=1 caffeinate -dims ./testar-iphone.sh ZA" \
    "saida: 0" > "$OUT/noite-dry.esperado"
compara noite-dry "$OUT/noite-dry.txt" "$OUT/noite-dry.esperado" || falhas=$((falhas + 1))
# parte D, item 5 (D2): a conferencia do iPhone de antes de cada jogo (espera_iphone do testar-iphone.sh). Um iPhone que
# nao responde tem 3 tentativas, com 10 min entre elas (um sleep falso), e a passada para com a mensagem. Um iPhone que
# responde na 2a tentativa segue
casos=$((casos + 1))

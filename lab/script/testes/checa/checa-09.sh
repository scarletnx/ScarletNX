# testa-pipeline.sh, parte 09: as linhas 2278 a 2308 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

(   export GIT_CONFIG_GLOBAL=/dev/null HOME=$am/home
    git init -q -b main "$am/origem"; git -C "$am/origem" config user.name t; git -C "$am/origem" config user.email t@t
    echo a > "$am/origem/f"; git -C "$am/origem" add f; git -C "$am/origem" commit -q -m um
    git clone -q "$am/origem" "$am/home/Documents/ScarletNX/lab/main"; git -C "$am/home/Documents/ScarletNX/lab/main" checkout -q --detach
    echo b > "$am/origem/f"; git -C "$am/origem" commit -q -am dois; novo=$(git -C "$am/origem" rev-parse --short=8 HEAD)
    mkdir -p "$am/home/Documents/ScarletNX/lab/main/build/macos"; : > "$am/home/Documents/ScarletNX/lab/main/build/macos/scarletnx"
    chmod +x "$am/home/Documents/ScarletNX/lab/main/build/macos/scarletnx"; printf '%s\n' "$novo" > "$am/home/Documents/ScarletNX/lab/main/build/macos/.base-main"
    mkdir -p "$am/bin"; printf '#!/bin/sh\nexit 0\n' > "$am/bin/cmake"; chmod +x "$am/bin/cmake"; export PATH=$am/bin:$PATH
    mkdir -p "$am/home/Documents/ScarletNX/lab/iphone"; echo LLVM_MACOS=x > "$am/home/Documents/ScarletNX/lab/iphone/common.sh"
    . "$HERE/base_main.sh"
    sleep 30 & vivo=$!; mkdir "$am/home/Documents/ScarletNX/lab/script/testes/.lock-ios"; printf 'x, PID %s, desde 00:00\n' "$vivo" > "$am/home/Documents/ScarletNX/lab/script/testes/.lock-ios/dono"
    atualiza_main "$am/log" > /dev/null; LIMPA_FEITO=1
    kill "$vivo"; wait "$vivo" 2>/dev/null
    atualiza_main "$am/log" > /dev/null
    [ "$(git -C "$am/home/Documents/ScarletNX/lab/main" rev-parse --short=8 HEAD)" = "$novo" ] && echo "a main tem a origin/main"
    sed -E 's/^== [0-9:]+ /== HH:MM /; s/\([0-9a-f]{8}\)/(H)/g; s/de [0-9a-f]{8} para/de H para/; s/origin\/main \([0-9a-f]{8},/origin\/main (H,/' "$am/log"
) > "$OUT/atualiza-main.txt" 2>&1
printf '%s\n' "a main tem a origin/main" \
    "== HH:MM AVISO: a main (H) esta 1 commits atras da origin/main e fica (a passada da .lock-ios roda). A passada usa a main local" \
    "== HH:MM main: compilando a main de macOS (H)..." \
    "== HH:MM main: a main foi de H para a origin/main (H, 1 commits)" \
    "== HH:MM main: compilando a main de macOS (H)..." > "$OUT/atualiza-main.esperado"
compara atualiza-main "$OUT/atualiza-main.txt" "$OUT/atualiza-main.esperado" || falhas=$((falhas + 1))
[ -s "$OUT/probes-lab.txt" ] && sed 's/^/testa-pipeline: AVISO do lab: /' "$OUT/probes-lab.txt"
# plano autonomia, passo 4 (2026-11-20): o caso de cada entrada que um modelo fez, testes-pipeline/casos/MNNN.sh. O
# aplica_melhoria.py confere a forma de cada um (forma_do_caso), e roda-caso.sh roda um so
for c in "$T"/casos/*.sh; do [ -f "$c" ] && . "$c"; done
casos=$((casos + 1))
python3 -I "$HERE/tamanho.py" > "$OUT/tamanho.txt" 2>&1
printf 'tamanho: ok\n' > "$OUT/tamanho.esperado"
compara tamanho "$OUT/tamanho.txt" "$OUT/tamanho.esperado" || falhas=$((falhas + 1))
# M646: o PAROU da etapa 1 diz qual log esperava e o estado dele contra o inicio da rodada
casos=$((casos + 1))
(   eval "$(awk '/^log_novo_diz\(\) *\{/,/^}/' "$HERE"/lib/*.sh)"
    RUN=$OUT/lnd; mkdir -p "$RUN"; T0=$(date -j -f %Y%m%d%H%M%S 20261201120000 +%s)
    log_novo_diz jogo.log | sed "s|$RUN|RUN|"
    : > "$RUN/jogo.log"; touch -t 202611301200 "$RUN/jogo.log"; log_novo_diz jogo.log | sed "s|$RUN|RUN|"
    echo x > "$RUN/jogo.log"; touch -t 202611301200 "$RUN/jogo.log"; log_novo_diz jogo.log | sed "s|$RUN|RUN|"
) > "$OUT/lnd.txt" 2>&1
printf '%s\n' "Log esperado: RUN/jogo.log (nao existe)." \
    "Log esperado: RUN/jogo.log (vazio, modificado em 12:00:00 30/11, inicio da rodada 12:00:00 01/12)." \
    "Log esperado: RUN/jogo.log (modificado em 12:00:00 30/11, antes do inicio da rodada em 12:00:00 01/12)." > "$OUT/lnd.esperado"
compara lnd "$OUT/lnd.txt" "$OUT/lnd.esperado" || falhas=$((falhas + 1))
# M1299: a64_manual_doc manda o Operation real e o Decode da forma do operando, nunca o primeiro Decode da pagina
casos=$((casos + 1))
mkdir -p "$OUT/man/a64"
cat > "$OUT/man/a64/ldr_imm_gen.html" <<'HTML'
<h2 class="classheading" id="Memory_single_general_immediate_signed_post_index">post</h2>
<h3>Decode for this encoding</h3>
<pre>postindex = true</pre>
<h2 class="classheading" id="Memory_single_general_immediate_unsigned">unsigned</h2>
<h3>Decode for this encoding</h3>
<pre>postindex = false</pre>
<h2 class="pseudocode">Operation</h2>
<pre>address = X[n]</pre>
HTML
printf '<h2 class="pseudocode">Operation</h2>\n<pre>offset = ExtendReg</pre>\n' > "$OUT/man/a64/ldr_reg_gen.html"
(
    SNX_MANUAL_DIR="$OUT/man" python3 -I - "$HERE/investigate/parte-01.py" <<'PY'
import ast, glob, os, re, sys
src = open(sys.argv[1]).read()
fn = [n for n in ast.parse(src).body if isinstance(n, ast.FunctionDef) and n.name == "a64_manual_doc"][0]
g = {"os": os, "re": re, "glob": glob}
exec(ast.get_source_segment(src, fn), g)
for ops in ("x0, [x1, #8]", "x0, [x1], #8", "x0, [x1, x2]", "x0, x1"):
    print("%s: %s" % (ops, g["a64_manual_doc"]("ldr", ops).replace("\n", " | ")))
PY
) > "$OUT/a64.txt" 2>&1
printf '%s\n' "x0, [x1, #8]: Operation: address = X[n] | Decode (unsigned): postindex = false" \
    "x0, [x1], #8: Operation: address = X[n] | Decode (post-index): postindex = true" \
    "x0, [x1, x2]: Operation: offset = ExtendReg" \
    "x0, x1: Operation: address = X[n]" > "$OUT/a64.esperado"
compara a64-manual "$OUT/a64.txt" "$OUT/a64.esperado" || falhas=$((falhas + 1))
# M1234 e M1233: a conclusao do objetivo de imagem diz quantas capturas foram comparadas, e a linha PROXIMA cita o piso do fps
casos=$((casos + 1))
(   eval "$(awk '/^(imagem_numeros|imagem_feito|imagem_feito_arq|fps_piso)\(\) *\{/,/^}/' "$HERE"/lib/*.sh)"
    H=$OUT/im; mkdir -p "$H/fps-alvo"; echo 90 > "$H/fps-alvo/G-macos.txt"
    HERE=$H; RODADAS=$H; TARGET=macos
    rel() { echo "rel: ${*//$H/H}"; }
    printf '{"referencia": {"capturas": 600, "julgadas": 590, "casadas": 580, "ultimo_tempo_casado_s": 598.5}}\n' > "$H/scan.json"
    echo "numeros: $(imagem_numeros "$H/scan.json")"
    echo "sem campo: [$(echo '{}' > "$H/vazio.json"; imagem_numeros "$H/vazio.json")]"
    imagem_feito G "a imagem nao difere" "$(imagem_numeros "$H/scan.json")"
    imagem_feito G2 "motivo simples"
) > "$OUT/img-feito.txt" 2>&1
printf '%s\n' "numeros: 600 capturas, 590 julgadas, 580 casadas, video ate 598.5 s" "sem campo: []" \
    "rel: PROXIMA: o objetivo imagem esta feito (a imagem nao difere (600 capturas, 590 julgadas, 580 casadas, video ate 598.5 s)). A rodada seguinte parte para o fps, piso de 90 fps (H/.imagem-feita-G-macos)." \
    "rel: PROXIMA: o objetivo imagem esta feito (motivo simples). A rodada seguinte parte para o fps, piso de 60 fps (H/.imagem-feita-G2-macos)." > "$OUT/img-feito.esperado"
compara img-feito "$OUT/img-feito.txt" "$OUT/img-feito.esperado" || falhas=$((falhas + 1))
# M1209 e M1205: um PAROU do relatorio diz a etapa e quanto tempo ela levou
casos=$((casos + 1))
(   eval "$(awk '/^rel\(\) *\{/,/^}/' "$HERE"/lib/historico.sh)"
    RUN=$OUT/par; mkdir -p "$RUN"; B="" N=""; PAINEL_NOMES=("" "Rodar o jogo" "Resumo do log" "Analista")
    PAINEL_ETAPA=3; PAINEL_T=$(( $(date +%s) - 42 ))
    rel "PAROU: o analista nao respondeu" > /dev/null
    rel "3. analista: ok" > /dev/null
    PAINEL_ETAPA="4b"; rel "PAROU: sem etapa numerica" > /dev/null
    PAINEL_ETAPA=""; rel "PAROU: sem etapa" > /dev/null
    sed -E 's/^- [0-9:]+ //; s/parou 4[2-4] s/parou 42 s/' "$RUN/relatorio.md"
) > "$OUT/parou.txt" 2>&1
printf '%s\n' "PAROU: o analista nao respondeu (etapa 3, Analista, parou 42 s depois de comecar)" "3. analista: ok" \
    "PAROU: sem etapa numerica" "PAROU: sem etapa" > "$OUT/parou.esperado"
compara parou "$OUT/parou.txt" "$OUT/parou.esperado" || falhas=$((falhas + 1))

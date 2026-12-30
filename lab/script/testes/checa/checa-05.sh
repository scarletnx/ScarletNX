# testa-pipeline.sh, parte 05: as linhas 1159 a 1416 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

if [ -f "$T/rodada-testador/resposta.txt" ] && command -v clang > /dev/null; then
    casos=$((casos + 1))
    rm -rf "$OUT/tt2"; mkdir -p "$OUT/tt2/run" "$OUT/tt2/tree/tests" "$OUT/tt2/tree/build/macos"
    cp "$T/rodada-testador/plano.json" "$OUT/tt2/run/"; cp "$T/rodada-testador/patch.txt" "$OUT/tt2/run/patch.diff"
    printf '// mem.c\nint main(void) { return 0; }\n' > "$OUT/tt2/tree/tests/vizinho.c"
    printf 'add_executable(snx-test-vizinho vizinho.c)\nadd_test(NAME vizinho COMMAND snx-test-vizinho)\n' > "$OUT/tt2/tree/tests/CMakeLists.txt"
    printf '[{"directory": "%s", "file": "%s", "command": "clang -std=c99 -Wall -Werror -o x.o -c %s"}]\n' "$OUT/tt2/tree/build/macos" \
        "$OUT/tt2/tree/tests/vizinho.c" "$OUT/tt2/tree/tests/vizinho.c" > "$OUT/tt2/tree/build/macos/compile_commands.json"
    sed 's/return 0; }/return 0 }/' "$T/rodada-testador/resposta.txt" > "$OUT/tt2/ruim.txt"
    wt2() { SNX_TESTADOR_RESPOSTA=$1 python3 -I "$HERE/write_test.py" nenhum "$OUT/tt2/run" "$OUT/tt2/tree" 2>&1; echo "saida: $?"; }
    {   echo "== erro, depois a resposta boa"; wt2 "$OUT/tt2/ruim.txt:$T/rodada-testador/resposta.txt" | sed 's/ (vizinho.*//'
        ls "$OUT/tt2/run" | grep -c '^teste-novo-reply-'
        grep -c "tests/lab_novo.c:2:.*error:" "$OUT/tt2/run/teste-novo-pedido-compila.md"
        rm -f "$OUT/tt2/run/teste-novo"*
        echo "== erro duas vezes"; wt2 "$OUT/tt2/ruim.txt"
        echo "== sem compile_commands.json"; rm "$OUT/tt2/tree/build/macos/compile_commands.json"
        wt2 "$OUT/tt2/ruim.txt" | sed -e "s#$OUT/tt2/tree#TREE#" -e 's/ (vizinho.*//'
    } > "$OUT/testador-compila.txt"
    printf '%s\n' "== erro, depois a resposta boa" "teste novo: tests/lab_novo.c" "saida: 0" 2 1 \
        "== erro duas vezes" "write_test.py: the test does not compile after one more answer (teste-novo-compila.txt)" "saida: 1" \
        "== sem compile_commands.json" "write_test.py: no TREE/build/macos/compile_commands.json, the compile check of the test is skipped" \
        "teste novo: tests/lab_novo.c" "saida: 0" > "$OUT/testador-compila.esperado"
    compara testador-compila "$OUT/testador-compila.txt" "$OUT/testador-compila.esperado" || falhas=$((falhas + 1))
fi
# a memoria dos rings e das imagens (memoria.py): o uso da memoria do VMA e cada ring que cresceu nos ultimos 30 s
if [ -f "$T/rodada-memoria-rings/esperado.txt" ]; then
    casos=$((casos + 1))
    cp "$T/rodada-memoria-rings/jogo.txt" "$OUT/rings.log"   # .txt in git: .gitignore takes every *.log
    python3 -I "$HERE/memoria.py" "$OUT/rings.log" > "$OUT/rings.txt" 2>&1
    compara memoria-rings "$OUT/rings.txt" "$T/rodada-memoria-rings/esperado.txt" || falhas=$((falhas + 1))
fi
# o revisor (validate_step.py): as lentes rodam juntas, e os problemas de todas entram num veredito so. Um oc falso
# responde no lugar dos modelos. Desde 2026-11-15 o nivel 1 e o dos modelos online (antes o 2), e o nivel 2 o do modelo
# local. O modelo que escreveu o patch (online-usados.txt) nao revisa: sem outro modelo online, nenhum revisor responde
if [ -f "$T/rodada-revisor/esperado.txt" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/rv"; cp -R "$T/rodada-revisor" "$OUT/rv"
    cp "$HERE/validate_step.py" "$HERE/memoria_mac.py" "$OUT/rv/"
    mkdir -p "$OUT/rv/validate_step"; cp "$HERE/validate_step/"*.py "$OUT/rv/validate_step/"
    mv "$OUT/rv/run/patch.txt" "$OUT/rv/run/patch.diff"   # .gitignore takes every *.diff
    rv() { SNX_FILA=$OUT/rv/fila SNX_RECUSAS=$OUT/rv/recusas.txt python3 -I "$OUT/rv/validate_step.py" "$1" "$OUT/rv/run" "$OUT/rv/src" 2> /dev/null; echo "saida: $?"; }
    {   printf 'plan nivel 1: '; SNX_NIVEL=1 rv plan
        printf 'patch nivel 1: '; SNX_NIVEL=1 rv patch
        printf 'patch geral com problema: '; MOCK_GERAL="PROBLEM: wrong place" SNX_NIVEL=1 rv patch
        printf 'plan so a pergunta geral: '; SNX_NIVEL=1 SNX_LENTES=geral rv plan
        echo x/fake > "$OUT/rv/run/online-usados.txt"
        printf 'patch do proprio revisor: '; SNX_NIVEL=1 SNX_LENTES=geral rv patch
        # nivel 2 (2026-11-15): o gen_patch.py grava tambem o gerador local no online-usados.txt, e o revisor local pula ele
        echo loc-a >> "$OUT/rv/run/online-usados.txt"
        printf 'patch local de outro modelo: '; SNX_MEM_GATE=0 SNX_REVISOR_LOCAL=loc-b SNX_REVISOR_LOCAL_ALT=loc-a SNX_NIVEL=2 SNX_LENTES=geral rv patch
        printf 'patch do proprio revisor local: '; SNX_MEM_GATE=0 SNX_REVISOR_LOCAL=loc-a SNX_REVISOR_LOCAL_ALT=loc-b SNX_NIVEL=2 SNX_LENTES=geral rv patch
    } > "$OUT/revisor.txt" 2>&1
    compara revisor "$OUT/revisor.txt" "$T/rodada-revisor/esperado.txt" || falhas=$((falhas + 1))
fi
# melhorias-trava: o tipo de cada falha de aplica_melhoria.py, que decide quando o melhorias-todas.sh para (linhas reais)
casos=$((casos + 1))
(   eval "$(awk '/^tipo_falha\(\) *\{/,/^}/' "$HERE/melhorias-todas.sh")"
    while IFS= read -r l; do echo "$(tipo_falha "$l") | $l"; done << 'LINHAS'
aplica_melhoria: M280 feita pelo pipeline, commit 07c7334 (oc.py)
aplica_melhoria: M140: desfeito, testa-pipeline: testa-pipeline: 2 de 32 caso(s) com diferenca
aplica_melhoria: M275: desfeito, testa-pipeline: mudou o esperado de casos fora de esperados: x.esperado.txt
aplica_melhoria: M277: desfeito, revisao: PROBLEM: check_compile.py:13 reads SNX_SRC
aplica_melhoria: M279: descartada pelo modelo, Tirar a contagem quebra o memoria.py
aplica_melhoria: M281: sem patch, o modelo apontou outro lugar que nao existe aqui: MELHORIAS.md
aplica_melhoria: M275: sem patch, o lugar certo (base_main.sh) tem mudancas sem commit
aplica_melhoria: M200: sem patch, Command '['claude', '-p']' timed out after 600 seconds
aplica_melhoria: M201: desfeito, o patch muda arquivos fora da entrada (a.sh)
aplica_melhoria: M202: o commit falhou (index.lock exists), desfeito
aplica_melhoria: M203: sem patch, o juiz so muda pelo Claude (o patch veio de opencode/x)
aplica_melhoria: M204: desfeito, os casos do commit base falham: a
LINHAS
) > "$OUT/melhorias-trava.txt" 2>&1
compara melhorias-trava "$OUT/melhorias-trava.txt" "$T/melhorias-trava.esperado.txt" || falhas=$((falhas + 1))
# o plano da sessao automatica, parte C, item 2 (C4, 2026-11-15): com o SNX_MELHORIA_ATE no passado, o melhorias-todas.sh
# aplica 0 entradas, e nao sobe o Ollama. A copia do script roda numa pasta de rascunho, e o log fica la
casos=$((casos + 1))
rm -rf "$OUT/pz"; mkdir -p "$OUT/pz"; cp "$HERE/melhorias-todas.sh" "$OUT/pz/"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a" "  - arquivo: plan.py" > "$OUT/pz/MELHORIAS.md"; cp "$OUT/pz/MELHORIAS.md" "$OUT/pz/antes.md"
{   SNX_MELHORIA_ATE=$(( $(date +%s) - 1 )) "$OUT/pz/melhorias-todas.sh" --lista "$OUT/pz/MELHORIAS.md" 3 | sed 's/^[0-9:]* //'
    echo "saida: ${PIPESTATUS[0]}, a lista igual: $(cmp -s "$OUT/pz/MELHORIAS.md" "$OUT/pz/antes.md" && echo sim || echo nao)"
} > "$OUT/prazo.txt" 2>&1
printf '%s\n' "fim: 0 entrada(s), o prazo SNX_MELHORIA_ATE ja passou" "saida: 0, a lista igual: sim" > "$OUT/prazo.esperado"
compara prazo "$OUT/prazo.txt" "$OUT/prazo.esperado" || falhas=$((falhas + 1))
# o plano da sessao automatica, parte C, item 11 (C5, 2026-11-15): o melhorias.py confere cada entrada nova por script.
# Um arquivo que nao existe, ou um nome entre crases que nao esta nos arquivos, da prioridade baixa e a linha triagem:
casos=$((casos + 1))
python3 -I - "$HERE" > "$OUT/triagem.txt" 2>&1 <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
import melhorias
melhorias.run = "/x/2026-11-15_000000"
for arq, mud in (("nao_ha.py", "x"), ("plan.py", "mudar a `funcao_que_nao_existe`"), ("plan/parte-01.py", "mudar a `hang_places`")):
    b = melhorias.render(900, melhorias.entry("k", "a ideia", arq, "e", mud, "regra"))
    print(arq, [l for l in b.split("\n") if l.startswith(("  - prioridade", "  - triagem"))])
PY
printf '%s\n' "nao_ha.py ['  - prioridade: 2', '  - triagem: nao_ha.py nao existe']" \
    "plan.py ['  - prioridade: 2', '  - triagem: \`funcao_que_nao_existe\` nao esta em plan.py']" "plan/parte-01.py []" > "$OUT/triagem.esperado"
compara triagem "$OUT/triagem.txt" "$OUT/triagem.esperado" || falhas=$((falhas + 1))
# o alvo de cada passada (Switch 2 no iOS, revisao EGM 2026-11-06): lib/config.sh num HOME e num HERE de mentira, com o
# common.sh de verdade. Confere as pastas, a trava, a base, a branch e os 240 s do Switch 2 no iOS, que o iPhone do
# Switch 1 nao mudou, e o limite do phone_put para um arquivo de 434 MB
FH=$OUT/home FHERE=$OUT/logcls
mkdir -p "$FH/Documents/ScarletNX/lab/main/build/macos" "$FHERE/testes"
mkdir -p "$FH/Documents/ScarletNX/lab" && ln -s "$HOME/Documents/ScarletNX/lab/iphone" "$FH/Documents/ScarletNX/lab/iphone"
: > "$FH/Documents/ScarletNX/lab/main/build/macos/scarletnx"; chmod +x "$FH/Documents/ScarletNX/lab/main/build/macos/scarletnx"
ln -s "$HERE/lib" "$FHERE/lib"; ln -s "$HERE/pesado.sh" "$FHERE/pesado.sh"
alvo() {   # alvo TARGET SNX_SW2: as variaveis que lib/config.sh da a esse alvo
    ( export HOME=$FH TARGET=$1 SNX_SW2=$2; unset SNX_COMMIT_BRANCH SNX_COMMIT_WT SNX_IOS_SECS SRC PACKS
      HERE=$FHERE; . "$FHERE/lib/config.sh" > /dev/null 2>&1
      for v in RODADAS TESTE ACUM SRC MEU_LOCK ACEITOS_BRANCH ACEITOS_WT PROBES_BASE SNX_GENCHECK LAB_HOME; do
          printf '%s %s=%s\n' "$1/$2" "$v" "$(eval "printf '%s' \"\${$v:-}\"" | sed "s#$FH#~#; s#$FHERE#.#")"
      done
      printf '%s secs=%s alvo=%s\n' "$1/$2" "$(secs_do_teste /nenhum)" "$(alvo_nome)" )
}
{ alvo ios 1; alvo ios 0; alvo macos 1
  n=454557696   # 434 MB
  echo "phone_put limite para 434 MB: $((30 + n / 524288)) s ($(grep -c 't=$((30 + n / 524288))' "$HOME/Documents/ScarletNX/lab/iphone/common.sh") no common.sh)"
} > "$OUT/alvos.txt" 2>&1
compara alvos "$OUT/alvos.txt" "$T/alvos.esperado.txt" || falhas=$((falhas + 1))
# o desenho de uma issue (feature.py desenho-issue, plano issues-option.md revisao 4, fase 2), sem modelo: as respostas
# vem de uma pasta (1.txt, 2.txt, ...). NENHUM sai com 3, o JSON decisao com 5, uma linha de chave com 6, e o caso ok
# faz o desenho de 2 passos, as 3 revisoes e o desenho de novo
if [ -d "$T/rodada-issue" ]; then
    casos=$((casos + 1))
    for c in nenhum decisao ok chave; do
        I=$OUT/id-$c; rm -rf "$I"; mkdir -p "$I/run"
        cp "$HERE/feature.py" "$HERE/oc.py" "$HERE/seguro.py" "$HERE/regras.py" "$HERE/memoria.py" "$I/"
        cp -R "$HERE/oc" "$I/"
        cp -R "$HERE/feature" "$I/"
        md=$T/rodada-issue/issue.md; [ -f "$T/rodada-issue/$c/issue.md" ] && md=$T/rodada-issue/$c/issue.md
        echo "== $c"
        SNX_FEATURE_RESPOSTA=$T/rodada-issue/$c python3 -I -B "$I/feature.py" desenho-issue 901 "$md" "$I/run" "$T/rodada-blocos" 2> /dev/null
        echo "saida: $?"
        [ -f "$I/run/feature-fim.txt" ] && echo "fim: $(cat "$I/run/feature-fim.txt")"
        if [ -f "$I/features/estado/i901.md" ]; then
            sed -E 's/^- [0-9-]+ [0-9:]+ /- DATA /' "$I/features/estado/i901.md"
            grep '^## ' "$I/features/estado/i901-revisao.md"
        fi
    done > "$OUT/issue-desenho.txt" 2>&1
    compara issue-desenho "$OUT/issue-desenho.txt" "$T/issue-desenho.esperado.txt" || falhas=$((falhas + 1))
fi
# o commit de uma issue (issue_commit.sh, fase 3) num repositorio de rascunho: ACEITO no macos e FALHOU no ios dao um
# commit na branch issue-901-<data>, com " (partial)" no assunto e "Verified on: macOS" no corpo. GIT_CONFIG_GLOBAL=
# /dev/null: o gpgsign = true global nao pede o 1Password
casos=$((casos + 1))
IC=$OUT/ic; rm -rf "$IC"; mkdir -p "$IC/here/features/estado" "$IC/home" "$IC/repo/src/nx" "$IC/ri/macos" "$IC/ri/ios"
cp "$HERE/issue_commit.sh" "$HERE/commit_patch.py" "$IC/here/"
printf 'int ring_count(void)\n{\n    return 4;\n}\n' > "$IC/repo/src/nx/ring.c"
{   export GIT_CONFIG_GLOBAL=/dev/null GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
    git -C "$IC/repo" init -q -b main && git -C "$IC/repo" add -A && git -C "$IC/repo" commit -q -m base
    printf '# Issue #901: Make ring_count follow ring_size\n\n- categoria: ISSUE\n\n## desenho\n\nSTEP 1: one slot count\nfile: src/nx/ring.c\n\nSTEP 2: ring_count from ring_size\nfile: src/nx/ring.c\n\n## historico\n' > "$IC/here/features/estado/i901.md"
    printf '# #901: The ring count does not follow the ring size\n\nbody\n' > "$IC/ri/issue.md"
    printf -- '--- a/src/nx/ring.c\n+++ b/src/nx/ring.c\n@@ -2,3 +2,3 @@\n {\n-    return 4;\n+    return 2 * 2;\n }\n' > "$IC/ri/macos/patch.diff"
    echo "ACEITO APROVA: ok (m)" > "$IC/ri/macos/resultado.txt"; echo "$IC/repo" > "$IC/ri/macos/src.txt"
    echo "FALHOU FALHOU (o build falhou)" > "$IC/ri/ios/resultado.txt"
    HOME=$IC/home bash "$IC/here/issue_commit.sh" 901 "$IC/ri" | sed -E 's/COMMIT [0-9a-f]+ /COMMIT SHA /'
    git -C "$IC/repo" branch --list 'issue-901-*' --format='%(refname:short)' | sed -E 's/[0-9]{8}-[0-9]{4}$/DATA/'
    git -C "$IC/home/Documents/ScarletNX/lab/wt-issues"/issue-901-* log -1 --format=%B
    echo "== sem ACEITO"; echo "FALHOU x" > "$IC/ri/macos/resultado.txt"; HOME=$IC/home bash "$IC/here/issue_commit.sh" 901 "$IC/ri"
    unset GIT_CONFIG_GLOBAL GIT_AUTHOR_NAME GIT_AUTHOR_EMAIL GIT_COMMITTER_NAME GIT_COMMITTER_EMAIL
} > "$OUT/issue-commit.txt" 2>&1
compara issue-commit "$OUT/issue-commit.txt" "$T/issue-commit.esperado.txt" || falhas=$((falhas + 1))
# o resultado de uma plataforma (issue_resultado de etapas/issue.sh, R5), sem jogo: arquivos falsos de teste.txt,
# jogo.txt e lab-build-falhou, e um review_patch.py falso que responde pela variavel FAKE
casos=$((casos + 1))
IE=$OUT/ie; rm -rf "$IE"; mkdir -p "$IE/here"
printf '#!/usr/bin/env python3\nimport os, sys\nv, rc = os.environ["FAKE"].split("|")\nprint(v)\nsys.exit(int(rc))\n' > "$IE/here/review_patch.py"
(   eval "$(awk '/^issue_resultado\(\) *\{/,/^}/' "$HERE/etapas/issue.sh")"
    HERE=$IE/here SNX_ISSUE_RUN=$IE
    caso() {   # caso NOME TESTE JOGO FAKE [lab|semlog]
        local r=$IE/$1; mkdir -p "$r"
        [ -n "$2" ] && echo "$2" > "$r/teste.txt"; [ -n "$3" ] && echo "$3" > "$r/jogo.txt"
        [ "${5:-}" = lab ] && : > "$r/lab-build-falhou"; [ "${5:-}" = semlog ] && : > "$r/jogo-sem-log"
        FAKE=$4 issue_resultado "$r" /nenhum; echo "$1: $(cat "$r/resultado.txt")"
    }
    caso lab "FALHOU (o build falhou)" "" "x|0" lab
    caso sem-log "PASSOU (ctest)" "" "x|0" semlog
    caso build "FALHOU (o build falhou)" "" "x|0"
    caso piorou "PASSOU (ctest)" "PIOROU: uma falha nova" "x|0"
    caso mudou-outra "PASSOU (ctest)" "MUDOU: outra falha" "x|0"
    caso igual "PASSOU (ctest)" "IGUAL: a mesma falha" "APROVA: ok (m)|0"
    caso melhorou-recusa "PASSOU (ctest)" "MELHOROU: x" "RECUSA: a linha + x (m; 1 de 1 recusaram)|1"
    caso mais-tarde "PASSOU (ctest)" "MUDOU: a mesma falha bem mais tarde (1 s contra 2 s): x" "SEM REVISAO: nenhum modelo do opencode respondeu|2"
    caso sensivel "PASSOU (ctest)" "IGUAL: a mesma falha" "SENSIVEL: a line in the format of a key file|3"
    caso traceback "PASSOU (ctest)" "IGUAL: a mesma falha" "Traceback|1"
) > "$OUT/issue-etapa.txt" 2>&1
compara issue-etapa "$OUT/issue-etapa.txt" "$T/issue-etapa.esperado.txt" || falhas=$((falhas + 1))
# a opcao "Issues abertas" (plano issues-option.md revisao 4, fase 1): o --teste de cada script, com caches falsos numa
# pasta temporaria (SNX_ISSUES_DIR), sem gh e sem modelo
for t in issues:issues.py issues-plataforma:issues_plataforma.py seguro:seguro.py lint-melhorias:lint_melhorias.py; do
    casos=$((casos + 1))
    SNX_ISSUES_DIR=$OUT/issues-dir python3 -I -B "$HERE/${t#*:}" --teste > "$OUT/${t%%:*}.txt" 2>&1
    printf '%s: teste OK\n' "${t#*:}" > "$OUT/${t%%:*}.esperado"
    compara "${t%%:*}" "$OUT/${t%%:*}.txt" "$OUT/${t%%:*}.esperado" || falhas=$((falhas + 1))
done
# plano explora-60fps passo 1 (2026-11-13): a ordem falha, aviso, fps, imagem. Um "image differs" e falha fora do
# exploratorio. No exploratorio ele espera o fps (o resumo volta a "no failure logged"), e depois do fps_feito e a imagem
casos=$((casos + 1))
rm -rf "$OUT/ob"; mkdir -p "$OUT/ob/run"
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null; rel() { echo "rel: ${*%% (*}"; }
  RUN=$OUT/ob/run RODADAS=$OUT/ob TARGET=macos AUTO_JOGO=0100A00000000000 DESISTIDOS=""; : > "$RUN/jogo.log"
  dif='{"outcome": "image differs", "signature": "image differs from the reference video", "failure": {"kind": "image"}, "missed": [], "warnings": []}'
  saida() { python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["outcome"])' "$RUN/scan.json"; }
  printf '%s\n' "$dif" > "$RUN/scan.json"; echo "fora do exploratorio: $(SNX_EXPLORA="" objetivo), $(saida)"
  echo "exploratorio, sem o fps feito: $(SNX_EXPLORA=1 objetivo), $(saida)"
  printf '%s\n' "${dif/\"missed\": []/\"referencia\": {\"cenas\": [{\"capturas\": 20}]}, \"missed\": []}" > "$RUN/scan.json"
  echo "exploratorio, 20 capturas erradas, sem o fps feito: $(SNX_EXPLORA=1 objetivo), $(saida)"
  printf '%s\n' "${dif/\"missed\": []/\"referencia\": {\"cenas\": [{\"capturas\": 19}]}, \"missed\": []}" > "$RUN/scan.json"
  echo "exploratorio, 19 capturas erradas, sem o fps feito: $(SNX_EXPLORA=1 objetivo), $(saida)"
  printf '%s\n' "$dif" > "$RUN/scan.json"; fps_feito "$AUTO_JOGO" "3 rodadas de fps seguidas sem patch aceito"
  echo "exploratorio, com o fps feito: $(SNX_EXPLORA=1 objetivo), $(saida)"
  printf '%s\n' "${dif/\"warnings\": []/\"warnings\": [{\"message\": \"gpu: a warning\"}]}" > "$RUN/scan.json"
  echo "exploratorio, com um aviso: $(SNX_EXPLORA=1 objetivo)"
  printf '{"outcome": "no failure logged", "missed": [], "warnings": []}\n' > "$RUN/scan.json"
  echo "exploratorio, sem falha e com o fps feito: $(SNX_EXPLORA=1 objetivo)"
  # 2026-11-13: the only warning is in desistidos, and DESISTIDOS is not exported yet (etapa 2 runs before historico)
  HERE=$OUT/ob; unset DESISTIDOS; mkdir -p "$HERE/desistidos"; rm -f "$(fps_feito_arq "$AUTO_JOGO")"
  printf 'gpu: a warning\n' > "$HERE/desistidos/$AUTO_JOGO-macos.txt"; printf '[ 0.00] title %s\n' "$AUTO_JOGO" > "$RUN/jogo.log"
  printf '{"outcome": "no failure logged", "missed": [], "warnings": [{"message": "gpu: a warning"}]}\n' > "$RUN/scan.json"
  echo "exploratorio, o aviso em desistidos: $(SNX_EXPLORA=1 objetivo)"
  # 2026-11-18: a imagem antes do fps. Com a imagem feita, o fps. Com os dois feitos, fim. O simulador sem imagem
  printf '%s\n' "$dif" > "$RUN/scan.json"; imagem_feito "$AUTO_JOGO" "sem diferenca"
  echo "exploratorio, a imagem feita: $(SNX_EXPLORA=1 objetivo), $(saida)"
  fps_feito "$AUTO_JOGO" "sem queda"
  echo "exploratorio, a imagem e o fps feitos: $(SNX_EXPLORA=1 objetivo)"
  estavel_feito "$AUTO_JOGO" "8 runs limpas"
  echo "exploratorio, estabilidade feita: $(SNX_EXPLORA=1 objetivo)"
  rm -f "$(imagem_feito_arq "$AUTO_JOGO")" "$(fps_feito_arq "$AUTO_JOGO")" "$(estavel_feito_arq "$AUTO_JOGO")"
  printf '{"outcome": "no failure logged", "missed": [], "warnings": []}\n' > "$RUN/scan.json"
  echo "exploratorio, o simulador: $(TARGET=sim SNX_EXPLORA=1 objetivo)"
) > "$OUT/objetivo-ordem.txt" 2>&1
printf '%s\n' "fora do exploratorio: falha, image differs" "exploratorio, sem o fps feito: imagem, image differs" \
    "exploratorio, 20 capturas erradas, sem o fps feito: imagem, image differs" \
    "exploratorio, 19 capturas erradas, sem o fps feito: imagem, image differs" \
    "rel: PROXIMA: o objetivo fps esta feito" "exploratorio, com o fps feito: imagem, image differs" \
    "exploratorio, com um aviso: aviso" "exploratorio, sem falha e com o fps feito: imagem" \
    "exploratorio, o aviso em desistidos: imagem" "rel: PROXIMA: o objetivo imagem esta feito" \
    "exploratorio, a imagem feita: fps, no failure logged" "rel: PROXIMA: o objetivo fps esta feito" \
    "exploratorio, a imagem e o fps feitos: estavel" "rel: PROXIMA: o objetivo estabilidade esta feito" \
    "exploratorio, estabilidade feita: fim" "exploratorio, o simulador: fps" > "$OUT/objetivo-ordem.esperado"
compara objetivo-ordem "$OUT/objetivo-ordem.txt" "$OUT/objetivo-ordem.esperado" || falhas=$((falhas + 1))
# o vigia do modo "Ate o erro" (plano modos-de-teste, 2026-11-18): logs feitos a mao, o que ele imprime e o codigo de saida
casos=$((casos + 1))
rm -rf "$OUT/vg"; mkdir -p "$OUT/vg/desistidos"
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  HERE=$OUT/vg TARGET=macos; id=0100A00000000000
  printf 'gpu: format 7 is unsupported\n' > "$HERE/desistidos/$id-macos.txt"
  caso() {   # caso NOME LINHA: um log com o title ID e LINHA
      printf '[   0.10] title %s\n[   1.00] %s\n' "$id" "$2" > "$OUT/vg/$1.log"
      local r; r=$(vigia_jogo "$OUT/vg/run-$1" "$OUT/vg/$1.log"); echo "$1: rc $? ${r:-nada}"
  }
  caso fatal 'FATAL: svcBreak reason 0x1 at 0x80001234'
  caso aviso 'gpu: shader op 12 is unsupported'
  caso desistido 'gpu: format 7 is unsupported'
  caso limpo 'vi: present 1'
  r=$(vigia_jogo "$OUT/vg/run-sem" "$OUT/vg/nenhum.log"); echo "sem log: rc $? ${r:-nada}"
) > "$OUT/vigia.txt" 2>&1
printf '%s\n' "fatal: rc 1 falha fatal svcBreak reason N at N" "aviso: rc 1 aviso gpu: shader op 12 is unsupported" \
    "desistido: rc 0 nada" "limpo: rc 0 nada" "sem log: rc 0 nada" > "$OUT/vigia.esperado"
compara vigia "$OUT/vigia.txt" "$OUT/vigia.esperado" || falhas=$((falhas + 1))
# a imagem no vigia (plano vigia-fps-imagem, parte A): capturas feitas a mao, a checagem em segundo plano e o problema
# na chamada seguinte. A captura mais nova fica de fora, e sem SHOTS nao ha checagem
casos=$((casos + 1))
rm -rf "$OUT/vi"; mkdir -p "$OUT/vi/referencias/0100A00000000000"

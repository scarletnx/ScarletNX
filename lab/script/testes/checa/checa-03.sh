# testa-pipeline.sh, parte 03: as linhas 586 a 875 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

(   export GIT_CONFIG_GLOBAL=/dev/null SNX_CLAUDE=1
    g() { git -C "$jo/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    SNX_MELHORIA_QUEM=opencode/x SNX_MELHORIA_RESPOSTA=$jo/oc.txt python3 -I "$jo/main/aplica_melhoria.py" "$jo/main/MELHORIAS.md" --id 900 2>/dev/null
    echo "oc.py: $(sed -n 2p "$jo/main/oc.py"), commits: $(g log --format=%s | grep -v 'estado da passada' | tr '\n' ' ')"
    python3 -I - "$jo/main" <<'PY'
import sys, importlib.util
sys.argv = ["aplica_melhoria.py", sys.argv[1] + "/MELHORIAS.md", "--escolhe"]   # on import main() only prints the entry
spec = importlib.util.spec_from_file_location("am", sys.argv[1].rsplit("/", 1)[0] + "/aplica_melhoria.py")
am = importlib.util.module_from_spec(spec); spec.loader.exec_module(am)
print([f for f in ("oc.py", "repair_diff.py", "arquiva_melhorias.py", "seguro.py", "testes-pipeline/c/esperado.txt", "plan.py") if am.do_juiz(f)])
PY
) 2>&1 | grep -v "^M900 " > "$OUT/juiz-oc.txt"
printf '%s\n' "aplica_melhoria: M900: sem patch, o juiz so muda pelo Claude (o patch veio de opencode/x)" \
    "oc.py:     return \"\", \"opencode/x\", commits: base " \
    "['oc.py', 'repair_diff.py', 'arquiva_melhorias.py', 'seguro.py', 'testes-pipeline/c/esperado.txt']" > "$OUT/juiz-oc.esperado"
compara juiz-oc "$OUT/juiz-oc.txt" "$OUT/juiz-oc.esperado" || falhas=$((falhas + 1))
# a entrada feita com uma IA externa (externa.sh, Fernando 2026-11-23): o prompt sai com o arquivo inteiro e sem linha
# de log do jogo, um SKIP da IA nao muda nada, um arquivo que mudou depois do prompt pede outro, e a resposta boa vira
# feita com o commit "by externo/teste". Num repositorio de rascunho, com um oc.py falso (o revisor responde OK)
casos=$((casos + 1))
ex=$OUT/ex; rm -rf "$ex"; mkdir -p "$ex/main"
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$HERE/repair_diff.py" "$ex/main/"
cp -R "$HERE/aplica" "$ex/main/"
printf '#!/bin/bash\nexit 0\n' > "$ex/main/testa-pipeline.sh"; chmod +x "$ex/main/testa-pipeline.sh"
printf '%s\n' 'import re' 'CLAUDE_SEM_COTA = ""' 'def em_cascata(*a, **k):' '    return "OK", "teste/x"' \
    'def sem_jogo(t):' '    return "\n".join(l for l in t.split("\n") if "LINHA_DO_JOGO" not in l)' > "$ex/main/oc.py"
printf 'echo um\n' > "$ex/main/x.sh"
printf 'testes/\n__pycache__/\nMELHORIAS.md.lock\n' > "$ex/main/.gitignore"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: o x.sh diz dois" "  - arquivo: x.sh" "  - evidencia: LINHA_DO_JOGO 4.42" \
    "  - teste: nenhum" > "$ex/main/MELHORIAS.md"
printf '%s\n' '```' "FILE: x.sh" "<<<<<<< OLD" "echo um" "=======" "echo dois" ">>>>>>> NEW" '```' > "$ex/bom.txt"
printf 'SKIP: nao sei\n' > "$ex/skip.txt"
(   export GIT_CONFIG_GLOBAL=/dev/null; unset SNX_CLAUDE
    g() { git -C "$ex/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    am() { python3 -I "$ex/main/aplica_melhoria.py" "$ex/main/MELHORIAS.md" --id 900 2>/dev/null | sed "s#$ex#EX#g; s/commit [0-9a-f]\{7,\}/commit H/"; }
    d=$ex/main/testes/externa/M900; mkdir -p "$d"
    SNX_MELHORIA_EXTERNA_PROMPT=$d/prompt.md am
    echo "prompt: arquivo inteiro $(grep -c '^echo um$' "$d/prompt.md"), log do jogo $(grep -c 'LINHA_DO_JOGO' "$d/prompt.md")"
    SNX_MELHORIA_EXTERNA=$ex/skip.txt SNX_MELHORIA_QUEM=externo/teste am
    echo 'echo outro' > "$ex/main/x.sh"; g commit -q -am outro
    SNX_MELHORIA_EXTERNA=$ex/bom.txt SNX_MELHORIA_QUEM=externo/teste am
    g reset -q --hard HEAD~1
    SNX_MELHORIA_EXTERNA=$ex/bom.txt SNX_MELHORIA_QUEM=externo/teste am
    echo "x.sh: $(cat "$ex/main/x.sh")"
    g log --format=%s | grep -v 'estado da passada' | head -2 | sed 's/([0-9a-f]*)/(H)/'
) > "$OUT/externa.txt" 2>&1
printf '%s\n' "aplica_melhoria: M900: prompt em EX/main/testes/externa/M900/prompt.md" "prompt: arquivo inteiro 1, log do jogo 0" \
    "aplica_melhoria: M900: a IA externa respondeu: SKIP: nao sei" "aplica_melhoria: M900: os arquivos mudaram, gere outro prompt" \
    "aplica_melhoria: M900 feita por externo/teste, commit H (x.sh)" "x.sh: echo dois" "melhorias: M900 feita (H)" \
    "melhorias: M900 by externo/teste, o x.sh diz dois" > "$OUT/externa.esperado"
compara externa "$OUT/externa.txt" "$OUT/externa.esperado" || falhas=$((falhas + 1))
# externa_varias (Fernando, 2026-11-23: a IA externa com as escolhas das categorias): 5 segue a ordem do --escolhe e
# pula as que ja deu, todas para quando o --escolhe nao da mais nenhuma, e o Voltar (melhoria_externa da 1) para a lista
casos=$((casos + 1))
(   ev=$OUT/ev; rm -rf "$ev"; mkdir -p "$ev"
    printf '%s\n' 'import sys' 'a = sys.argv' 'p = set(a[a.index("--pula") + 1].split(",")) if "--pula" in a else set()' \
        'l = [m for m in ("M3", "M1", "M2") if m[1:] not in p]' \
        'print("%s x.sh" % l[0] if l else "aplica_melhoria: nenhuma entrada aberta para o pipeline")' > "$ev/aplica_melhoria.py"
    . "$HERE/externa.sh"
    HERE=$ev
    info() { echo "$*"; }
    melhoria_externa() { echo "fez $1"; [ "$1" != M9 ]; }
    externa_varias 9 "" --categoria iOS 2
    externa_varias 3 ""
    externa_varias 0 1 M7 M9 M8
) > "$OUT/externa-varias.txt" 2>&1
printf '%s\n' "[1 de 2] M3" "fez M3" "[2 de 2] M1" "fez M1" \
    "[1 de 3] M3" "fez M3" "[2 de 3] M1" "fez M1" "[3 de 3] M2" "fez M2" "Nenhuma entrada aberta a mais." \
    "[1 de 3] M7" "fez M7" "[2 de 3] M9" "fez M9" > "$OUT/externa-varias.esperado"
compara externa-varias "$OUT/externa-varias.txt" "$OUT/externa-varias.esperado" || falhas=$((falhas + 1))
# o limite das tentativas externas (Fernando, 2026-11-23): com 3 feitas, o prompt nao sai, e SNX_MELHORIA_EXTERNA_MAX=6
# (o "Mais 3 tentativas" do externa.sh) da o prompt de novo
casos=$((casos + 1))
(   el=$OUT/el; rm -rf "$el"; mkdir -p "$el/testes/externa/M901"
    cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$HERE/repair_diff.py" "$HERE/oc.py" "$HERE/oc_andamento.py" "$el/"
    cp -R "$HERE/oc" "$el/"
    cp -R "$HERE/aplica" "$el/"
    printf 'echo um\n' > "$el/x.sh"
    printf '%s\n' "# MELHORIAS" "- **M901**, aberta: o x.sh diz dois" "  - arquivo: x.sh" "  - evidencia: teste" \
        "  - externa: 3 (o caso nao tem a forma)" > "$el/MELHORIAS.md"
    pr=$el/testes/externa/M901/prompt.md
    SNX_MELHORIA_EXTERNA_PROMPT=$pr python3 -I "$el/aplica_melhoria.py" "$el/MELHORIAS.md" --id 901 2>/dev/null | tail -1
    echo "prompt com 3: $([ -s "$pr" ] && echo sim || echo nao)"
    SNX_MELHORIA_EXTERNA_MAX=6 SNX_MELHORIA_EXTERNA_PROMPT=$pr python3 -I "$el/aplica_melhoria.py" "$el/MELHORIAS.md" --id 901 \
        > /dev/null 2>&1
    echo "prompt com 6: $([ -s "$pr" ] && echo sim || echo nao)"
) > "$OUT/externa-limite.txt" 2>&1
printf '%s\n' "aplica_melhoria: M901: ja teve 3 tentativas externas" "prompt com 3: nao" "prompt com 6: sim" \
    > "$OUT/externa-limite.esperado"
compara externa-limite "$OUT/externa-limite.txt" "$OUT/externa-limite.esperado" || falhas=$((falhas + 1))
# o plano da sessao automatica, parte C, item 9 (2026-11-15): um arquivo fora do logcls, numa pasta de FORA_OK (aqui uma
# pasta de rascunho). So um arquivo que se pode escrever vai ao modelo. O bloco dele vira o texto novo, sem diff do git,
# e so o Claude o muda (juiz_ok)
casos=$((casos + 1))
rm -rf "$OUT/fo"; mkdir -p "$OUT/fo"; printf 'echo a\n' > "$OUT/fo/x.sh"; printf 'echo r\n' > "$OUT/fo/ro.sh"; chmod 444 "$OUT/fo/ro.sh"
printf '%s\n' "# x" "- **M005**, aberta: um" "  - arquivo: plan.py" > "$OUT/fo/MELHORIAS.md"
python3 -I - "$OUT/fo" "$HERE" 2>&1 <<'PY' | sed "s#$OUT/fo#FO#g" > "$OUT/fora.txt"
import sys, os, importlib.util
d, here = sys.argv[1], sys.argv[2]
sys.argv = ["aplica_melhoria.py", d + "/MELHORIAS.md", "--escolhe"]   # on import main() only prints the entry
spec = importlib.util.spec_from_file_location("am", here + "/aplica_melhoria.py")
am = importlib.util.module_from_spec(spec); spec.loader.exec_module(am)
am.FORA_OK[:] = [d + os.sep]
print(am.valid_files("%s/x.sh, %s/ro.sh, plan.py" % (d, d)), am.so_leitura({"arquivo": d + "/ro.sh"}))
diff = am.blocks_to_diff("FILE: %s/x.sh\n<<<<<<< OLD\necho a\n=======\necho b\n>>>>>>> NEW\n" % d, [d + "/x.sh"])
print(repr(diff), list(am.BODIES.values()), "online:", am.juiz_ok(diff, "opencode/x"), "claude:", am.juiz_ok(diff, "claude/claude-opus-5-5"))
PY
printf '%s\n' "M005 plan.py" "['FO/x.sh', 'plan.py'] ['FO/ro.sh']" "'' ['echo b\\n'] online: False claude: True" > "$OUT/fora.esperado"
compara fora-do-logcls "$OUT/fora.txt" "$OUT/fora.esperado" || falhas=$((falhas + 1))
# 2026-11-13 (Fernando): o decidir.py auto da a cada entrada a decidir a abordagem recomendada, sem pergunta
casos=$((casos + 1))
python3 -I "$HERE/decidir.py" --teste 2>&1 | grep -v "^# decidir " > "$OUT/decidir.txt"
echo "decidir: ok" > "$OUT/decidir.esperado"
compara decidir "$OUT/decidir.txt" "$OUT/decidir.esperado" || falhas=$((falhas + 1))
# o plano da sessao automatica, parte C, item 7 (C3, 2026-11-15): uma entrada com decisao: que falhou ganha decisoes: 2,
# a falha: e uma abordagem nova. Quando ela volta ao Decidir melhorias, vai para as descartadas, com os motivos
casos=$((casos + 1))
rm -rf "$OUT/dd"; mkdir -p "$OUT/dd"; printf '# x\n' > "$OUT/dd/MELHORIAS.md"
printf '%s\n' "# d" "" "- **M900**, aberta: decidir (2 tentativas): a ideia" "  - arquivo: plan.py" "  - decisao: fazer A" \
    "  - tentativas: 2 (a ultima: revisao: PROBLEM: A quebra o plano)" > "$OUT/dd/MELHORIAS-DECIDIR.md"
python3 -I - "$OUT/dd/MELHORIAS.md" "$HERE" 2>&1 <<'PY' | grep -v "^# decidir " > "$OUT/decidir-2.txt"
import sys
md, here = sys.argv[1], sys.argv[2]
sys.path.insert(0, here)
import decidir
perguntas = []
print(decidir.auto(md, ask=lambda u: perguntas.append(u) or ["fazer B", "fazer C"]))
print("a pergunta tem a falha:", "falha: revisao: PROBLEM: A quebra o plano" in perguntas[0])
t = open(md).read()
print([l for l in t.split("\n") if l.startswith(("- **M900", "  - decis", "  - falha"))])
# two more failed tries: the entry comes back to MELHORIAS-DECIDIR.md, as aplica_melhoria.py moves it
b = t[t.index("- **M900**"):].replace("- **M900**, aberta: ", "- **M900**, aberta: decidir (2 tentativas): ")
open(md, "w").write(t[:t.index("- **M900**")])
open(decidir.arquivo(md), "a").write(b + "  - tentativas: 2 (a ultima: revisao: PROBLEM: B tambem)\n")
print(decidir.auto(md, ask=lambda u: 1 / 0))
print([l for l in open(md.replace("MELHORIAS.md", "MELHORIAS-DESCARTADAS.md")).read().split("\n") if l.startswith("- **M900")])
PY
printf '%s\n' "['M900 volta para o MELHORIAS.md com a abordagem: fazer B']" "a pergunta tem a falha: True" \
    "['- **M900**, aberta: a ideia', '  - decisao antes: fazer A', '  - decisoes: 2', '  - falha: revisao: PROBLEM: A quebra o plano', '  - decisao (auto): fazer B']" \
    "['M900 descartada']" \
    "['- **M900**, descartada (pelo pipeline, 2 decisoes falharam: revisao: PROBLEM: B tambem, antes: revisao: PROBLEM: A quebra o plano): a ideia']" \
    > "$OUT/decidir-2.esperado"
compara decidir-2 "$OUT/decidir-2.txt" "$OUT/decidir-2.esperado" || falhas=$((falhas + 1))
# 2026-11-13 (Fernando): uma entrada com mais de 3 arquivos vira partes de 1 a 3 arquivos, pela divisao do modelo. Sem uma
# divisao que cubra todos os arquivos, uma entrada por arquivo
casos=$((casos + 1))
rm -rf "$OUT/dv"; mkdir -p "$OUT/dv"
for l in a b; do printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a ideia de teste" \
    "  - arquivo: plan.py, critic.py, etapas/auto.sh, lib/jogar.sh" "  - mudanca: x" "  - chave: k900" > "$OUT/dv/$l.md"; done
printf 'PART: plan.py, critic.py | a\nPART: etapas/auto.sh, lib/jogar.sh | b\n' > "$OUT/dv/boa.txt"
printf 'PART: plan.py | a\n' > "$OUT/dv/ruim.txt"
git -C "$HERE" worktree add -q --detach "$OUT/dv/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$OUT/dv/wt/"
cp -R "$HERE/aplica" "$OUT/dv/wt/"
{   python3 -I "$OUT/dv/wt/aplica_melhoria.py" "$OUT/dv/a.md" --escolhe
    SNX_MELHORIA_DIVISAO=$OUT/dv/boa.txt python3 -I "$OUT/dv/wt/aplica_melhoria.py" "$OUT/dv/a.md"
    grep -E '^- |arquivo|parte:' "$OUT/dv/a.md"
    SNX_MELHORIA_DIVISAO=$OUT/dv/ruim.txt python3 -I "$OUT/dv/wt/aplica_melhoria.py" "$OUT/dv/b.md" --id 900 2>/dev/null
    grep -c '^  - arquivo: [^,]*$' "$OUT/dv/b.md"; } > "$OUT/aplica-divide.txt" 2>&1
git -C "$HERE" worktree remove --force "$OUT/dv/wt"
printf '%s\n' "M900 plan.py critic.py etapas/auto.sh lib/jogar.sh" \
    "aplica_melhoria: M900 dividida em M901, M902 (mais de 3 arquivos, divisao de SNX_MELHORIA_DIVISAO)" \
    "- **M901**, aberta: a ideia de teste (parte 1 de 2 da M900)" "  - arquivo: plan.py, critic.py" \
    "  - parte: 1 de 2, junto com M902" "- **M902**, aberta: a ideia de teste (parte 2 de 2 da M900)" \
    "  - arquivo: etapas/auto.sh, lib/jogar.sh" "  - parte: 2 de 2, junto com M901" \
    "aplica_melhoria: M900 dividida em M901, M902, M903, M904 (mais de 3 arquivos, divisao de uma por arquivo)" "4" \
    > "$OUT/aplica-divide.esperado"
compara aplica-divide "$OUT/aplica-divide.txt" "$OUT/aplica-divide.esperado" || falhas=$((falhas + 1))
# 2026-11-11: a run que nao testou o patch e INVALIDA (veredito.py), e as linhas probe: viram fatos (probe_facts.py)
casos=$((casos + 1))
rm -rf "$OUT/inv"; mkdir -p "$OUT/inv"
printf '{"outcome": "no failure logged", "seconds": 200}\n' > "$OUT/inv/scan.json"
cp "$OUT/inv/scan.json" "$OUT/inv/jogo-com-patch.scan.json"
printf '[ 0.02] memory: memory_fit_mode=0 (Auto): the game is told 10240 MiB\n' > "$OUT/inv/jogo.log"
{   printf '[ 0.02] memory: memory_fit_mode=0 (Auto): the game is told 6011 MiB\n' > "$OUT/inv/jogo-com-patch.log"
    HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/inv" falha "" "" ""
    cp "$OUT/inv/jogo.log" "$OUT/inv/jogo-com-patch.log"; printf 'present-targets\n' > "$OUT/inv/probes-jogo.txt"
    HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/inv" falha "" "" ""
    rm "$OUT/inv/probes-jogo.txt"; printf 'x\n' > "$OUT/inv/probes-jogo-falhou.txt"
    HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/inv" falha "" "" ""
    python3 -I "$HERE/probe_facts.py" --self-test; } > "$OUT/invalida.txt" 2>&1
printf '%s\n' "INVALIDA: o jogo com o patch recebeu 6011 MiB, e a base 10240 MiB" \
    "INVALIDA: as probes (present-targets) estavam no build, e o log nao tem nenhuma linha probe:" \
    "INVALIDA: o build com as probes falhou (build-jogo.txt)" "self-test OK" > "$OUT/invalida.esperado"
compara invalida "$OUT/invalida.txt" "$OUT/invalida.esperado" || falhas=$((falhas + 1))
# M697 (2026-11-10): imagem.py, a imagem quase toda branca ou preta depois do primeiro frame com conteudo
casos=$((casos + 1))
python3 -I "$HERE/imagem.py" --self-test 2>&1 | tail -1 > "$OUT/imagem.txt"
printf '%s\n' "imagem self-test: boot preto: no failure logged, branco: image wrong: almost all white, fade curto: no failure logged" > "$OUT/imagem.esperado"
compara imagem "$OUT/imagem.txt" "$OUT/imagem.esperado" || falhas=$((falhas + 1))
# o video de referencia do exploratorio (2026-11-10): referencia.py casa as capturas com os frames do video pela forma,
# acha a cena com a exposicao errada, e mede o brilho a parte
casos=$((casos + 1))
python3 -I "$HERE/referencia.py" --self-test 2>&1 | tail -1 > "$OUT/referencia.txt"
printf '%s\n' "referencia self-test: branco: True, escuro casa: True, escuro falha: True, texto: True, png e cenas: True, juiz: True, porcentagem: True, saturacao: True" > "$OUT/referencia.esperado"
compara referencia "$OUT/referencia.txt" "$OUT/referencia.esperado" || falhas=$((falhas + 1))
# 2026-11-19: a passada da noite roda o /usr/bin/python3 (3.9), e o bisect com key= (3.10) quebrou o vigia a noite toda.
# O self-test roda tambem nele
if [ -x /usr/bin/python3 ]; then
    casos=$((casos + 1))
    /usr/bin/python3 -I "$HERE/referencia.py" --self-test 2>&1 | tail -1 > "$OUT/referencia39.txt"
    compara referencia-python39 "$OUT/referencia39.txt" "$OUT/referencia.esperado" || falhas=$((falhas + 1))
fi
# o exploratorio comeca sem save (sem_save de lib/jogar.sh, 2026-11-10): os saves vao para save-explora/, e ficam o
# primeiro e os 3 mais novos
casos=$((casos + 1))
rm -rf "$OUT/sv"; mkdir -p "$OUT/sv/save/user.x/AAA" "$OUT/sv/recompiled/AAA/AAA_data/save"
echo s > "$OUT/sv/save/user.x/AAA/f"; echo p > "$OUT/sv/recompiled/AAA/AAA_data/save/p"
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null; info() { :; }; DATA=$OUT/sv
  sem_save AAA; primeiro=$(ls "$DATA/save-explora/AAA" | head -1)
  for i in 1 2 3 4 5; do mkdir -p "$DATA/save-explora/AAA/2099-01-0${i}_000000"; done
  mkdir -p "$DATA/save/user.x/AAA"; echo n > "$DATA/save/user.x/AAA/f"; sem_save AAA
  echo "guardados: $(ls "$DATA/save-explora/AAA" | wc -l | tr -d ' ')"
  echo "o primeiro fica: $([ -d "$DATA/save-explora/AAA/$primeiro" ] && echo sim || echo nao)"
  echo "o jogo sem save: $([ -e "$DATA/save/user.x/AAA" ] || [ -e "$DATA/recompiled/AAA/AAA_data/save" ] && echo nao || echo sim)"
) > "$OUT/sem-save.txt" 2>&1
printf '%s\n' "guardados: 4" "o primeiro fica: sim" "o jogo sem save: sim" > "$OUT/sem-save.esperado"
compara sem-save "$OUT/sem-save.txt" "$OUT/sem-save.esperado" || falhas=$((falhas + 1))
# as categorias das melhorias (categoria.py, 2026-11-06): o teste do classificador, e --categoria no aplica_melhoria.py
casos=$((casos + 1))
rm -rf "$OUT/cat"; mkdir -p "$OUT/cat"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a ideia do script" "  - arquivo: plan.py" "  - categoria: Script" \
    "- **M901**, aberta: a ideia do iPhone" "  - arquivo: critic.py" "  - categoria: iOS" > "$OUT/cat/MELHORIAS.md"
{   python3 -I "$HERE/categoria.py" teste && echo "classificador: ok"
    for c in iOS Script SW2; do echo "$c: $(python3 -I "$HERE/aplica_melhoria.py" "$OUT/cat/MELHORIAS.md" --escolhe --categoria $c)"; done
} > "$OUT/categorias.txt" 2>&1
printf '%s\n' "classificador: ok" "iOS: M901 critic.py" "Script: M900 plan.py" "SW2: aplica_melhoria: nenhuma entrada aberta para o pipeline" > "$OUT/categorias.esperado"
compara categorias "$OUT/categorias.txt" "$OUT/categorias.esperado" || falhas=$((falhas + 1))
# M365 (2026-11-07): um arquivo do portao do commit (veredito.py) so entrava numa entrada com "decisao:" do Fernando.
# Desde 2026-11-15 (o plano da sessao automatica, parte C, item 4) toda entrada pode nomear o portao, e o juiz_ok deixa
# so o Claude mudar o arquivo (os casos juiz-online e juiz-claude, abaixo)
casos=$((casos + 1))
rm -rf "$OUT/gate"; mkdir -p "$OUT/gate"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: sem decisao" "  - arquivo: veredito.py" \
    "- **M901**, aberta: com decisao" "  - arquivo: veredito.py, plan.py" "  - decisao: x" > "$OUT/gate/MELHORIAS.md"
python3 -I "$HERE/aplica_melhoria.py" "$OUT/gate/MELHORIAS.md" --escolhe > "$OUT/gate.txt" 2>&1
printf '%s\n' "M900 veredito.py" > "$OUT/gate.esperado"
compara portao "$OUT/gate.txt" "$OUT/gate.esperado" || falhas=$((falhas + 1))
# M1175 (2026-11-17): com o Claude desligado, uma etapa com ferramentas da aos modelos online o agente so-leitura, numa
# copia dos arquivos que o git segue (nunca a arvore viva). Sem ferramentas, o sem-tools numa pasta vazia
casos=$((casos + 1))
rm -rf "$OUT/sl"; mkdir -p "$OUT/sl/bin"
cat > "$OUT/sl/bin/opencode" <<'SH'
#!/bin/sh
a=""; while [ $# -gt 0 ]; do [ "$1" = --agent ] && a=$2; shift; done
echo "$a $( [ -f plan.py ] && echo com-plan.py || echo vazia ) $( [ -d .git ] && echo com-git || echo sem-git ) $( [ "$(pwd -P)" = "$(cd "$SL_HERE" && pwd -P)" ] && echo viva || echo copia )" >> "$SL_LOG"
echo resposta
SH
chmod +x "$OUT/sl/bin/opencode"
( unset SNX_CLAUDE; export PATH=$OUT/sl/bin:$PATH SL_LOG=$OUT/sl/log SL_HERE=$HERE SNX_OC_MODEL=teste/x
  copias() { find "${TMPDIR:-/tmp}" -maxdepth 1 -name 'snx-oc-ler-*' 2>/dev/null | wc -l | tr -d ' '; }; antes=$(copias)
  python3 -I - "$HERE" 2> /dev/null <<'PY'
import sys; sys.path.insert(0, sys.argv[1]); import oc
oc.FREE = ["teste/x"]; oc.ordena = lambda f: list(f)
ok = lambda t: None
print(oc.em_cascata("nenhum", "s", "u", ok, tools="Read,Grep,Glob", cwd=sys.argv[1])[1])
print(oc.em_cascata("nenhum", "s", "u", ok)[1])
PY
  cat "$SL_LOG"; echo "copias que ficaram: $(( $(copias) - antes ))" ) > "$OUT/so-leitura.txt" 2>&1
printf '%s\n' "teste/x" "teste/x" "so-leitura com-plan.py sem-git copia" "sem-tools vazia sem-git copia" "copias que ficaram: 0" > "$OUT/so-leitura.esperado"
compara so-leitura "$OUT/so-leitura.txt" "$OUT/so-leitura.esperado" || falhas=$((falhas + 1))
# M1036 (2026-11-17): com a cascata vazia, a linha diz o motivo da ultima recusa. Um bloco para um arquivo fora da
# entrada vira um MOVE (uma falha da entrada, nao do sistema)
casos=$((casos + 1))
rm -rf "$OUT/rc"; mkdir -p "$OUT/rc"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: x" "  - arquivo: plan.py" > "$OUT/rc/MELHORIAS.md"
python3 -I - "$HERE" "$OUT/rc/MELHORIAS.md" > "$OUT/recusa.txt" 2>&1 <<'PY'
import importlib.util, sys
here, md = sys.argv[1], sys.argv[2]
sys.argv = ["aplica_melhoria.py", md, "--escolhe"]
spec = importlib.util.spec_from_file_location("am", here + "/aplica_melhoria.py")
am = importlib.util.module_from_spec(spec); spec.loader.exec_module(am)
e = {"id": 900, "ideia": "x", "arquivo": "plan.py"}
for resposta in ("FILE: critic.py\n<<<<<<< OLD\na\n=======\nb\n>>>>>>> NEW\n", "sem blocos"):
    def falsa(*a, check=None, **k):
        try:
            check(resposta)
        except Exception:
            pass
        return None, None
    sys.path.insert(0, here); import oc; oc.em_cascata = falsa   # diff_of imports oc inside: the same module
    try:
        am.diff_of(e, ["plan.py"])
    except Exception as x:
        print(type(x).__name__, str(x)[:90])
PY
printf '%s\n' "M900 plan.py" "Move o modelo apontou um arquivo fora da entrada: a block for critic.py, which is not a file of" \
    "RuntimeError no usable answer, the last one was refused: the answer has no block" > "$OUT/recusa.esperado"
compara recusa "$OUT/recusa.txt" "$OUT/recusa.esperado" || falhas=$((falhas + 1))
# a linha DOC (Fernando, 2026-11-07): o modelo nao muda doc. Uma doc desatualizada vira entrada nova. Desde 2026-11-15
# (o plano da sessao automatica, parte C, item 4) um .md vai ao modelo como arquivo da entrada, e so o Claude o muda
casos=$((casos + 1))

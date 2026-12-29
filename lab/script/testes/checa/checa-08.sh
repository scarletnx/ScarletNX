# testa-pipeline.sh, parte 08: as linhas 1989 a 2277 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

(   eval "$(awk '/^espera_iphone\(\) *\{/,/^}/' "$HERE/testar-iphone.sh")"
    limite() { shift; "$@"; }; sleep() { echo "sleep $1"; }
    UDID=x BUNDLE=org.scarletnx; rm -f "$OUT/ie.n"
    xcrun() { echo "ERROR: CoreDeviceError error 4016"; }
    espera_iphone "$OUT/ie.log"; echo "saida: $?"
    # $(xcrun) e um subshell: a contagem das tentativas fica num arquivo
    xcrun() { echo x >> "$OUT/ie.n"; if [ "$(wc -l < "$OUT/ie.n")" -eq 1 ]; then echo "not connected"; else echo "$BUNDLE"; fi; }
    espera_iphone "$OUT/ie.log"; echo "saida: $?"
    # antes de cada jogo: a chamada fica dentro do laco dos jogos
    awk '/^for g in "\$@"; do/{l=1} l && /espera_iphone "\$passada\/passada.log" \|\| exit 1/{print "no laco: sim"; exit}' "$HERE/testar-iphone.sh"
) 2>&1 | sed 's/^== [0-9:]* /== /' > "$OUT/iphone-espera.txt"
printf '%s\n' "== o iPhone nao responde (tentativa 1 de 3): espero 10 min" "sleep 600" \
    "== o iPhone nao responde (tentativa 2 de 3): espero 10 min" "sleep 600" \
    "== PAROU: o iPhone nao responde (bloqueado, tela apagada ou fora do Wi-Fi) em 3 tentativas: desbloqueie o iPhone e deixe o Bloqueio Automatico em Nunca" \
    "saida: 1" "== o iPhone nao responde (tentativa 1 de 3): espero 10 min" "sleep 600" "saida: 0" "no laco: sim" > "$OUT/iphone-espera.esperado"
compara iphone-espera "$OUT/iphone-espera.txt" "$OUT/iphone-espera.esperado" || falhas=$((falhas + 1))
# decisao D6 (D3): uma passada falsa do exploratorio, do main de rascunho, roda da worktree de rascunho (SNX_NOITE_WT-passa,
# no lugar da ~/Documents/ScarletNX/lab/script-noite-<alvo>) e escreve os arquivos de uma passada. Cada um fica no main. Um commit do main entre
# as duas passadas chega a worktree antes da segunda, e um arquivo novo da primeira vai para o main. O link de um arquivo
# que esse commit poe no git (nova.txt) sai, e o fast-forward passa. Sem SNX_EXPLORA, a
# passada roda do main. Os 3 testar-*.sh entram na worktree e fazem o fast-forward antes de cada jogo
casos=$((casos + 1))
nw=$OUT/nw; rm -rf "$nw"; mkdir -p "$nw/main/lib" "$nw/main/probes" "$nw/main/testes-pipeline/c" "$nw/main/rodadas"
cp "$HERE/lib/noite-wt.sh" "$nw/main/lib/"
cat > "$nw/main/passa.sh" <<'PASSA'
#!/bin/bash
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib/noite-wt.sh"; noite_entra "$0" "$@"
noite_avanca "$HERE/testes/passada.log"
echo "passada $1: de ${HERE#"$SNX_RASCUNHO"/}, $(cat "$HERE/versao.txt"), $(cat "$HERE/testes-pipeline/c/jogo.log")"
mkdir -p "$HERE/rodadas/r$1" "$HERE/noites/n"; echo fim > "$HERE/rodadas/r$1/relatorio.md"
echo "$1" >> "$HERE/testes/passada.log"; echo "$1" >> "$HERE/noites/n/noite.log"
printf 'x\t%s\n' "$1" >> "$HERE/oc-chamadas.tsv"; echo "$1" >> "$HERE/tempos.tsv"
echo "- **M90$1**, aberta: b" >> "$HERE/MELHORIAS.md"; echo "## patch $1" >> "$HERE/PATCHES.md"
echo "nova $1" > "$HERE/probes/nova-$1.patch"; echo "$1" > "$HERE/novo-$1.txt"
PASSA
chmod +x "$nw/main/passa.sh"
printf '# MELHORIAS\n' > "$nw/main/MELHORIAS.md"; printf '# PATCHES\n' > "$nw/main/PATCHES.md"; printf '# DECIDIR\n' > "$nw/main/MELHORIAS-DECIDIR.md"; echo a > "$nw/main/probes/a.patch"
echo v1 > "$nw/main/versao.txt"; echo nova > "$nw/main/nova.txt"; echo e > "$nw/main/testes-pipeline/c/esperado.txt"; echo "log c" > "$nw/main/testes-pipeline/c/jogo.log"
printf '%s\n' rodadas/ testes/ noites/ oc-chamadas.tsv tempos.tsv '*.log' __pycache__/ > "$nw/main/.gitignore"; : > "$nw/main/tempos.tsv"
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_NOITE_WT=$nw/noite SNX_RASCUNHO=$nw
    g() { git -C "$nw/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base; g branch -q apple
    SNX_EXPLORA=1 "$nw/main/passa.sh" 1 | grep -v "o exploratorio roda da worktree"
    echo v2 > "$nw/main/versao.txt"; g add versao.txt nova.txt; g commit -q -m "o aplicador"
    SNX_EXPLORA=1 "$nw/main/passa.sh" 2 | grep -v "o exploratorio roda da worktree"
    echo "nova.txt na worktree: $([ -f "$nw/noite-passa/nova.txt" ] && [ ! -L "$nw/noite-passa/nova.txt" ] && echo arquivo do git || echo link)"
    "$nw/main/passa.sh" 3 | sed 's/, v2.*//'
    echo "rodadas: $(ls "$nw/main/rodadas" | tr '\n' ' ')"
    for f in testes/passada.log noites/n/noite.log oc-chamadas.tsv tempos.tsv MELHORIAS.md PATCHES.md; do
        echo "$f: $(tr '\t\n' ' |' < "$nw/main/$f")"
    done
    echo "probes: $(ls "$nw/main/probes" | tr '\n' ' ')"
    echo "novo-1.txt no main: $([ -f "$nw/main/novo-1.txt" ] && [ ! -L "$nw/main/novo-1.txt" ] && echo sim || echo nao)"
    echo "a worktree: $(git -C "$nw/noite-passa" branch --show-current), no main: $([ "$(git -C "$nw/noite-passa" rev-parse HEAD)" = "$(g rev-parse HEAD)" ] && echo sim || echo nao), mudancas: [$(git -C "$nw/noite-passa" status --porcelain -uno | tr '\n' ' ')]"
    echo "o main: [$(g status --porcelain -uno | tr '\n' ' ')]"
) > "$OUT/noite-wt.txt" 2>&1
for f in testar-macos.sh testar-iphone.sh testar-simulador.sh; do
    echo "$f: $(grep -c '^\. "\$HERE/lib/noite-wt.sh"; noite_entra "\$0" "\$@"$' "$HERE/$f") $(grep -c '^    noite_avanca "\$passada/passada.log"$' "$HERE/$f")"
done >> "$OUT/noite-wt.txt"
printf '%s\n' "passada 1: de noite-passa, v1, log c" "passada 2: de noite-passa, v2, log c" "nova.txt na worktree: arquivo do git" \
    "passada 3: de main" "rodadas: r1 r2 r3 " \
    "testes/passada.log: 1|2|3|" "noites/n/noite.log: 1|2|3|" "oc-chamadas.tsv: x 1|x 2|x 3|" "tempos.tsv: 1|2|3|" \
    "MELHORIAS.md: # MELHORIAS|- **M901**, aberta: b|- **M902**, aberta: b|- **M903**, aberta: b|" \
    "PATCHES.md: # PATCHES|## patch 1|## patch 2|## patch 3|" "probes: a.patch nova-1.patch nova-2.patch nova-3.patch " \
    "novo-1.txt no main: sim" "a worktree: , no main: sim, mudancas: []" "o main: [ M MELHORIAS.md  M PATCHES.md ]" \
    "testar-macos.sh: 1 1" "testar-iphone.sh: 1 1" "testar-simulador.sh: 1 1" > "$OUT/noite-wt.esperado"
compara noite-wt "$OUT/noite-wt.txt" "$OUT/noite-wt.esperado" || falhas=$((falhas + 1))
# a lista da worktree da noite e um link para o main: cada escritor de uma lista grava pelo link com um os.replace, e o
# arquivo do main muda, e o link fica link (o os.replace no link punha um arquivo no lugar dele, e o main nao mudava)
casos=$((casos + 1))
python3 -I - "$nw/noite-passa" "$HERE" 2>&1 <<'PY' > "$OUT/noite-link.txt"
import sys, os, importlib.util
w, here = sys.argv[1], sys.argv[2]
sys.path.insert(0, here)
import arquiva_melhorias, decidir, categoria, melhorias
md = w + "/MELHORIAS.md"
arquiva_melhorias.escreve(md, open(md).read() + "- **M910**, aberta: arquiva\n")
decidir.escreve(w + "/MELHORIAS-DECIDIR.md", "# DECIDIR\n- **M911**, aberta: decidir (x): decidir\n")
os.environ["SNX_MELHORIAS_MODELO"] = "nenhum"
melhorias.adiciona(md, [{"chave": "t:912", "arquivo": "x.sh", "evidencia": "e", "render": lambda i: "- **M%03d**, aberta: melhorias\n" % i}])
categoria.preenche(md)
sys.argv = ["aplica_melhoria.py", md, "--escolhe"]   # on import main() only prints the entry
spec = importlib.util.spec_from_file_location("am", here + "/aplica_melhoria.py")
am = importlib.util.module_from_spec(spec); spec.loader.exec_module(am)
am.write(open(md).read().rstrip("\n").split("\n") + ["- **M914**, aberta: aplica", ""])
for f in ("MELHORIAS.md", "MELHORIAS-DECIDIR.md"):
    print("%s: link %s, %s" % (f, os.path.islink(w + "/" + f), open(os.path.realpath(w + "/" + f)).read().replace("\n", "|")))
PY
printf '%s\n' "iOS 0 MacOS 0 SW2 0 Simulador 0 Mini 0 Script 5" "aplica_melhoria: nenhuma entrada aberta para o pipeline" \
    "MELHORIAS.md: link True, # MELHORIAS|- **M901**, aberta: b|  - categoria: Script|- **M902**, aberta: b|  - categoria: Script|- **M903**, aberta: b|  - categoria: Script|- **M910**, aberta: arquiva|  - categoria: Script|- **M912**, aberta: melhorias|  - categoria: Script|- **M914**, aberta: aplica|" \
    "MELHORIAS-DECIDIR.md: link True, # DECIDIR|- **M911**, aberta: decidir (x): decidir|" > "$OUT/noite-link.esperado"
compara noite-link "$OUT/noite-link.txt" "$OUT/noite-link.esperado" || falhas=$((falhas + 1))
# cada alvo tem a sua worktree (logcls-noite-<alvo>, branch noite-<alvo>): o fast-forward da passada de um alvo nao muda
# os scripts da passada do outro no meio de um jogo. Na sincronizacao, um link num caminho que o main nao poe no git fica
# (sair e voltar deixava uma escrita entre os dois passos fazer um arquivo de verdade). Um arquivo de verdade no lugar de
# um link esconde o arquivo do main: uma linha AVISO em cada sincronizacao (a do noite_entra e a do noite_avanca)
casos=$((casos + 1))
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_NOITE_WT=$nw/noite SNX_RASCUNHO=$nw
    g() { git -C "$nw/main" "$@"; }
    cp "$nw/main/passa.sh" "$nw/main/testar-a.sh"; cp "$nw/main/passa.sh" "$nw/main/testar-b.sh"
    g add testar-a.sh testar-b.sh; g commit -q -m alvos
    SNX_EXPLORA=1 "$nw/main/testar-a.sh" 4 | grep -v "o exploratorio roda da worktree"
    SNX_EXPLORA=1 "$nw/main/testar-b.sh" 5 | grep -v "o exploratorio roda da worktree"
    echo v3 > "$nw/main/versao.txt"; g commit -q -m "o aplicador 2" -- versao.txt
    SNX_EXPLORA=1 "$nw/main/testar-a.sh" 6 | grep -v "o exploratorio roda da worktree"
    echo "a worktree b: $(git -C "$nw/noite-b" branch --show-current), $(cat "$nw/noite-b/versao.txt")"
    echo "a worktree a: $(git -C "$nw/noite-a" branch --show-current), $(cat "$nw/noite-a/versao.txt")"
    i=$(stat -f %i "$nw/noite-a/oc-chamadas.tsv")
    rm "$nw/noite-a/tempos.tsv"; echo real > "$nw/noite-a/tempos.tsv"   # uma escrita entre a saida e a volta do link
    SNX_EXPLORA=1 "$nw/main/testar-a.sh" 7 | grep -v "o exploratorio roda da worktree"
    echo "o link de oc-chamadas.tsv ficou: $([ -L "$nw/noite-a/oc-chamadas.tsv" ] && [ "$(stat -f %i "$nw/noite-a/oc-chamadas.tsv")" = "$i" ] && echo sim || echo nao)"
    echo "AVISO no passada.log: $(grep -c 'AVISO: o arquivo .*/noite-a/tempos.tsv esconde o .*/main/tempos.tsv' "$nw/main/testes/passada.log")"
    echo "worktrees: $(g worktree list --porcelain | sed -n 's|^worktree .*/||p' | tr '\n' ' ')"
) 2>&1 | sed -e 's/^== [0-9:]* /== /' -e "s|$nw/||g" -e "s|/private||g" > "$OUT/noite-alvos.txt"
printf '%s\n' "passada 4: de noite-a, v2, log c" "passada 5: de noite-b, v2, log c" "passada 6: de noite-a, v3, log c" \
    "a worktree b: , v2" "a worktree a: , v3" \
    "== AVISO: o arquivo noite-a/tempos.tsv esconde o main/tempos.tsv, a passada nao escreve no main" \
    "== AVISO: o arquivo noite-a/tempos.tsv esconde o main/tempos.tsv, a passada nao escreve no main" \
    "passada 7: de noite-a, v3, log c" "o link de oc-chamadas.tsv ficou: sim" "AVISO no passada.log: 1" \
    "worktrees: main noite-a noite-b noite-passa " > "$OUT/noite-alvos.esperado"
compara noite-alvos "$OUT/noite-alvos.txt" "$OUT/noite-alvos.esperado" || falhas=$((falhas + 1))
# a decisao D4 (2026-11-15): o melhorias-paralelo.sh conta o prazo antes da espera pela maquina livre, e a espera para
# no prazo. Um wait_machine_free falso espera 5 s, e o prazo e de 1 s: nem o Ollama nem o worker sobem
casos=$((casos + 1))
mp=$OUT/mp; rm -rf "$mp"; mkdir -p "$mp/main" "$mp/home/Documents/ScarletNX/lab/iphone"
cp "$HERE/melhorias-paralelo.sh" "$mp/main/"
mkdir -p "$mp/main/lib"; cp "$HERE/lib/worktree.sh" "$mp/main/lib/"   # prepara e confere_main (kanban-fila, 2026-11-23)
printf '#!/bin/bash\nexit 0\n' > "$mp/main/testa-pipeline.sh"; chmod +x "$mp/main/testa-pipeline.sh"   # o teste do main passa
printf 'testes/\n' > "$mp/main/.gitignore"
printf 'wait_machine_free() { /bin/sleep 5; }\n' > "$mp/home/Documents/ScarletNX/lab/iphone/common.sh"
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_MELHORIA_WT=$mp/wt
    g() { git -C "$mp/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    t0=$(date +%s)
    HOME=$mp/home SNX_MELHORIA_ATE=$((t0 + 1)) "$mp/main/melhorias-paralelo.sh" 1 --todas; echo "saida: $?"
    echo "antes dos 5 s: $([ $(( $(date +%s) - t0 )) -lt 5 ] && echo sim || echo nao)"
    HOME=$mp/home "$mp/main/melhorias-paralelo.sh" 1 --todas --prazo=0; echo "saida: $?"
) 2>&1 | sed -E 's/o teste do main \([0-9a-f]+\)/o teste do main (H)/' > "$OUT/prazo-espera.txt"
printf '%s\n' "melhorias-paralelo: o teste do main (H), uns 4 min..." \
    "melhorias-paralelo: fim: 0 entrada(s), o prazo SNX_MELHORIA_ATE passou na espera pela maquina livre" "saida: 0" \
    "antes dos 5 s: sim" "melhorias-paralelo: fim: 0 entrada(s), o prazo SNX_MELHORIA_ATE passou na espera pela maquina livre" \
    "saida: 0" > "$OUT/prazo-espera.esperado"
compara prazo-espera "$OUT/prazo-espera.txt" "$OUT/prazo-espera.esperado" || falhas=$((falhas + 1))
# plano autonomia, passo 1 (2026-11-20): um teste que falha no main para a passada antes dos workers, com uma linha e
# uma entrada de prioridade 10. Um teste que passa grava o HEAD em testes/.teste-main-ok, e o mesmo HEAD nao roda o
# teste de novo (a marca do teste falso nao aparece na 3a run)
casos=$((casos + 1))
tm=$OUT/tm; rm -rf "$tm"; mkdir -p "$tm/main" "$tm/home/Documents/ScarletNX/lab/iphone"
cp "$HERE/melhorias-paralelo.sh" "$HERE/teste_main.py" "$HERE/melhorias.py" "$HERE/arquiva_melhorias.py" "$HERE/categoria.py" "$tm/main/"
mkdir -p "$tm/main/melhorias"; cp "$HERE/melhorias/"*.py "$tm/main/melhorias/"
mkdir -p "$tm/main/lib"; cp "$HERE/lib/worktree.sh" "$tm/main/lib/"   # prepara e confere_main (kanban-fila, 2026-11-23)
printf '#!/bin/bash\necho rodou >> "$(dirname "$0")/testes/marca"; [ -f "$(dirname "$0")/passa" ] && exit 0\necho "FALHOU x:"; exit 1\n' > "$tm/main/testa-pipeline.sh"
chmod +x "$tm/main/testa-pipeline.sh"; printf 'testes/\npassa\n__pycache__/\n*.lock\n' > "$tm/main/.gitignore"
printf '# Melhorias\n' > "$tm/main/MELHORIAS.md"
printf 'wait_machine_free() { :; }\n' > "$tm/home/Documents/ScarletNX/lab/iphone/common.sh"
(   export GIT_CONFIG_GLOBAL=/dev/null SNX_MELHORIA_WT=$tm/wt
    g() { git -C "$tm/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste; g add -A; g commit -q -m base
    mkdir -p "$tm/main/testes"
    HOME=$tm/home "$tm/main/melhorias-paralelo.sh" 1 --todas --prazo=0; echo "saida: $?"
    grep -c '^- \*\*M' "$tm/main/MELHORIAS.md"; grep -o 'chave: teste-main:x:' "$tm/main/MELHORIAS.md"
    grep -o 'prioridade: 10' "$tm/main/MELHORIAS.md"; ls "$tm/wt/w1/melhorias-todas.log" 2>/dev/null || echo "sem worker"
    touch "$tm/main/passa"; rm -f "$tm/main/testes/marca"
    HOME=$tm/home "$tm/main/melhorias-paralelo.sh" 1 --todas --prazo=0 > /dev/null; echo "saida: $?"
    [ "$(cat "$tm/main/testes/.teste-main-ok")" = "$(g rev-parse HEAD)" ] && echo "cache: o HEAD"
    rm -f "$tm/main/testes/marca"
    HOME=$tm/home "$tm/main/melhorias-paralelo.sh" 1 --todas --prazo=0 > /dev/null
    [ -f "$tm/main/testes/marca" ] && echo "o teste rodou de novo" || echo "o teste nao rodou de novo"
) 2>&1 | sed -E 's/o teste do main \([0-9a-f]+\)/o teste do main (H)/; s/A entrada: M[0-9]+/A entrada: MN/' > "$OUT/teste-main.txt"
printf '%s\n' "melhorias-paralelo: o teste do main (H), uns 4 min..." \
    "PAROU: o teste falha no main (x). Corrija antes da passada. A entrada: MN." "saida: 1" "1" "chave: teste-main:x:" \
    "prioridade: 10" "sem worker" "saida: 0" "cache: o HEAD" "o teste nao rodou de novo" > "$OUT/teste-main.esperado"
compara teste-main "$OUT/teste-main.txt" "$OUT/teste-main.esperado" || falhas=$((falhas + 1))
# plano autonomia, passo 2 (2026-11-20): relatorio_passada.py le os logs de tentativa depois do INICIO (o de antes fica
# fora), a origem de cada entrada e o oc-chamadas.tsv da passada (ok +1, sem-uso -1, e a linha de outro passo fica fora)
casos=$((casos + 1))
rp=$OUT/rp; rm -rf "$rp"; mkdir -p "$rp/main" "$rp/wt/w1/testes/melhorias" "$rp/wt/w2/testes/melhorias"
printf -- '- **M1**, aberta: a\n  - origem: modelo x\n- **M2**, aberta: b\n  - origem: sessao Claude\n' > "$rp/main/MELHORIAS.md"
printf 'aplica_melhoria: M1: velho\n' > "$rp/wt/w1/testes/melhorias/2020-01-01_000000-M1.log"
printf 'linha\naplica_melhoria: M1: comeca\naplica_melhoria: M1: desfeito, testa-pipeline: 2 de 91 caso(s)\n' > "$rp/wt/w1/testes/melhorias/2030-01-01_000000-M1.log"
printf 'aplica_melhoria: M2 feita pelo pipeline, commit abc (x.py)\n' > "$rp/wt/w2/testes/melhorias/2030-01-01_000100-M2.log"
printf '2030-01-01\t00:00:10\tm/a\t5\tok\taplica_melhoria\n2030-01-01\t00:00:20\tm/a\t5\tok\taplica_melhoria\n2030-01-01\t00:00:30\tm/b\t120\ttimeout\taplica_melhoria\n2030-01-01\t00:00:40\tm/c\t5\tok\ttriagem\n2020-01-01\t00:00:00\tm/b\t5\tok\taplica_melhoria\n' > "$rp/main/oc-chamadas.tsv"
python3 -I "$HERE/relatorio_passada.py" "$(python3 -c 'import time; print(int(time.mktime(time.strptime("2029-12-31", "%Y-%m-%d"))))')" "$rp/wt" "$rp/main" 2>&1 |
    sed -E 's/\([0-9.-]+ h\)/(H h)/; s/\(([0-9.]+|-[0-9.]+) por hora\)/(N por hora)/; s#\(o relatorio: .*/#(o relatorio: #' > "$OUT/relatorio.txt"
printf '%s\n' "# Passada de 2029-12-31 00:00 (H h)" "- commits: 1, tentativas: 2 (N por hora)" \
    "- falhas mais comuns: desfeito, testa-pipeline (1)" "- por origem (commits/tentativas): modelo 0/1, sessao 1/1" \
    "- modelos com mais respostas usadas: m/a (2)" "- modelos com mais respostas sem uso: m/b (1)" \
    "(o relatorio: 2029-12-31_0000.md)" > "$OUT/relatorio.esperado"
compara relatorio "$OUT/relatorio.txt" "$OUT/relatorio.esperado" || falhas=$((falhas + 1))
# plano autonomia, passo 4 (2026-11-20): com o Claude desligado, a resposta traz antes o caso novo
# testes-pipeline/casos/MNNN.sh. Um caso fora da forma (exit) e um caso que passa sem a mudanca desfazem a tentativa. Um
# caso que falha antes e passa depois vai no commit. Uma entrada com teste: nenhum segue sem caso. O testa-pipeline.sh
# da worktree e falso (exit 0): o caso confere os passos do caso novo, e o teste todo tem os seus casos
casos=$((casos + 1))
cf=$OUT/cf; rm -rf "$cf"; mkdir -p "$cf"
git -C "$HERE" worktree add -q --detach "$cf/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$cf/wt/"
cp -R "$HERE/aplica" "$cf/wt/"
mkdir -p "$cf/wt/testes-pipeline"; cp "$T/roda-caso.sh" "$T/compara.sh" "$cf/wt/testes-pipeline/"
printf '#!/bin/bash\nexit 0\n' > "$cf/wt/testa-pipeline.sh"
git -C "$cf/wt" add -A . > /dev/null; git -C "$cf/wt" -c user.name=t -c user.email=t@t commit -q -m base
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a marca" "  - arquivo: categoria.py" "  - mudanca: x" \
    "- **M901**, aberta: outra marca" "  - arquivo: categoria.py" "  - mudanca: y" "  - teste: nenhum" \
    "- **M902**, aberta: a marca, de novo" "  - arquivo: categoria.py" "  - mudanca: z" > "$cf/MELHORIAS.md"
resposta() {   # resposta ARQUIVO LINHA_DO_CASO ESPERADO [MARCA]: um caso que conta a marca no categoria.py, e a mudanca
    { printf '%s\n' "FILE: testes-pipeline/casos/M900.sh" "<<<<<<< OLD" "=======" "# caso M900: a marca no categoria.py" \
        'casos=$((casos + 1))' '(   unset SNX_CLAUDE' "    $2" ') > "$OUT/M900.txt" 2>&1' \
        "printf '%s\\n' \"$3\" > \"\$OUT/M900.esperado\"" \
        'compara M900 "$OUT/M900.txt" "$OUT/M900.esperado" || falhas=$((falhas + 1))' ">>>>>>> NEW"
      printf '%s\n' "FILE: categoria.py" "<<<<<<< OLD" "$(head -1 "$HERE/categoria.py")" "=======" \
        "$(head -1 "$HERE/categoria.py")" "# ${4:-marca-M900}" ">>>>>>> NEW"; } > "$1"
}
resposta "$cf/exit.txt" 'grep -c marca-M900 "$HERE/categoria.py"; exit 0' 1
resposta "$cf/passa.txt" 'grep -c marca-M900 "$HERE/categoria.py"' 0
resposta "$cf/bom.txt" 'grep -c marca-M900 "$HERE/categoria.py"' 1
sed -i '' 's/M900/M902/g' "$cf/bom.txt"   # a entrada M900 ja tem 2 tentativas
printf '%s\n' "FILE: categoria.py" "<<<<<<< OLD" "$(head -1 "$HERE/categoria.py")" "=======" \
    "$(head -1 "$HERE/categoria.py")" "# marca-M901" ">>>>>>> NEW" > "$cf/nenhum.txt"
(   unset SNX_CLAUDE; export GIT_CONFIG_GLOBAL=/dev/null GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
    for r in exit passa exit; do   # 3 tentativas: o limite de uma entrada que falha no caso (MAX_TRIES_CASO)
        SNX_MELHORIA_RESPOSTA=$cf/$r.txt python3 -I "$cf/wt/aplica_melhoria.py" "$cf/MELHORIAS.md" --id 900 2>/dev/null
        git -C "$cf/wt" status --porcelain | tr '\n' ' '; echo "(o status)"
    done
    SNX_MELHORIA_RESPOSTA=$cf/nenhum.txt python3 -I "$cf/wt/aplica_melhoria.py" "$cf/MELHORIAS.md" --id 901 2>/dev/null
    SNX_MELHORIA_RESPOSTA=$cf/bom.txt python3 -I "$cf/wt/aplica_melhoria.py" "$cf/MELHORIAS.md" --id 902 2>/dev/null
    git -C "$cf/wt" show --name-only --format= HEAD
    grep -h '^- \*\*M900\*\*' "$cf/MELHORIAS-DECIDIR.md"   # 3 tentativas do caso: vai para o decidir
) 2>&1 | sed -E 's/commit [0-9a-f]{7,}/commit H/' > "$OUT/caso-novo.txt"
git -C "$HERE" worktree remove --force "$cf/wt"
printf '%s\n' "aplica_melhoria: M900: desfeito, o caso nao tem a forma: exit" "(o status)" \
    "aplica_melhoria: M900: desfeito, o caso novo passa sem a mudanca" "(o status)" \
    "aplica_melhoria: M900: desfeito, o caso nao tem a forma: exit" "(o status)" \
    "aplica_melhoria: M901 feita pelo pipeline, commit H (categoria.py)" \
    "aplica_melhoria: M902 feita pelo pipeline, commit H (testes-pipeline/casos/M902.sh categoria.py)" \
    "categoria.py" "testes-pipeline/casos/M902.sh" \
    "- **M900**, aberta: decidir (nenhum modelo gratis conseguiu fazer o caso de teste, 3 tentativas): a marca" > "$OUT/caso-novo.esperado"
compara caso-novo "$OUT/caso-novo.txt" "$OUT/caso-novo.esperado" || falhas=$((falhas + 1))
# M275 (2026-11-16): limpa_runs de base_main.sh. Uma pasta de 8 dias sai, a citada no MELHORIAS.md fica, uma de 2 dias
# fica com 3 shots (o primeiro, o do meio e o ultimo), uma de agora fica inteira, e uma segunda chamada nao faz nada
casos=$((casos + 1))
lr=$OUT/lr; rm -rf "$lr"; mkdir -p "$lr/home/Documents/ScarletNX/lab/script" "$lr/runs" "$lr/shots"
printf -- '- **M1**, aberta: x\n  - evidencia: runs/2026-01-01_000000-citada\n' > "$lr/home/Documents/ScarletNX/lab/script/MELHORIAS.md"
for n in 2026-01-01_000000-velha 2026-01-01_000000-citada 2026-01-02_000000-fina 2026-01-03_000000-nova; do
    mkdir -p "$lr/runs/$n"
    for i in 1 2 3 4 5; do printf 'P6\n' > "$lr/runs/$n/shot_000$i.ppm"; done
    printf 'log\n' > "$lr/runs/$n/game.log"
done
mkdir -p "$lr/shots/ab-velha"
touch -t "$(date -v-8d +%Y%m%d%H%M)" "$lr/runs/2026-01-01_000000-velha" "$lr/runs/2026-01-01_000000-citada" "$lr/shots/ab-velha"
touch -t "$(date -v-2d +%Y%m%d%H%M)" "$lr/runs/2026-01-02_000000-fina"
(   . "$HERE/base_main.sh"
    HOME=$lr/home limpa_runs "$lr/log" "$lr/runs" "$lr/shots" > /dev/null
    HOME=$lr/home limpa_runs "$lr/log" "$lr/runs" > /dev/null; echo "segunda chamada: $?"
    (cd "$lr" && find runs shots -mindepth 1 | sort)
    sed 's/[0-9][0-9]:[0-9][0-9] limpeza/HH:MM limpeza/; s/, [0-9]* MB livres/, N MB livres/' "$lr/log" | sed "s|$lr/||"
) > "$OUT/limpa-runs.txt" 2>&1
printf '%s\n' "segunda chamada: 0" runs/2026-01-01_000000-citada runs/2026-01-01_000000-citada/game.log \
    runs/2026-01-01_000000-citada/shot_0001.ppm runs/2026-01-01_000000-citada/shot_0002.ppm \
    runs/2026-01-01_000000-citada/shot_0003.ppm runs/2026-01-01_000000-citada/shot_0004.ppm \
    runs/2026-01-01_000000-citada/shot_0005.ppm runs/2026-01-02_000000-fina runs/2026-01-02_000000-fina/game.log \
    runs/2026-01-02_000000-fina/shot_0001.ppm runs/2026-01-02_000000-fina/shot_0003.ppm \
    runs/2026-01-02_000000-fina/shot_0005.ppm runs/2026-01-03_000000-nova runs/2026-01-03_000000-nova/game.log \
    runs/2026-01-03_000000-nova/shot_0001.ppm runs/2026-01-03_000000-nova/shot_0002.ppm \
    runs/2026-01-03_000000-nova/shot_0003.ppm runs/2026-01-03_000000-nova/shot_0004.ppm \
    runs/2026-01-03_000000-nova/shot_0005.ppm \
    "== HH:MM limpeza de runs: 1 pasta(s) com mais de 7 dias, 1 com so 3 shots, N MB livres" \
    "== HH:MM limpeza de shots: 1 pasta(s) com mais de 7 dias, 0 com so 3 shots, N MB livres" > "$OUT/limpa-runs.esperado"
compara limpa-runs "$OUT/limpa-runs.txt" "$OUT/limpa-runs.esperado" || falhas=$((falhas + 1))
# 2026-11-18: no bash 3.2, cada "done < <(...)" de uma funcao deixa um descritor aberto, e a limpa_runs de 323 pastas
# passou do limite de 256. Nenhum script do lab usa mais < <(...). A limpa_runs roda com 120 pastas num limite de 64
casos=$((casos + 1))
{   ps_pat='< <''('   # partido em dois: esta linha nao conta como um uso
    grep -nF "$ps_pat" "$HERE"/*.sh "$HERE"/lib/*.sh "$HERE"/etapas/*.sh | grep -v ':[0-9]*: *#' | sed "s|$HERE/||" | sed 's/^/process substitution: /'
    rm -rf "$OUT/fd"; mkdir -p "$OUT/fd/runs"
    for i in $(seq -w 1 120); do
        mkdir "$OUT/fd/runs/fd-teste-$i"; for k in 1 2 3 4 5; do : > "$OUT/fd/runs/fd-teste-$i/shot_000$k.ppm"; done
        touch -t "$(date -v-2d +%Y%m%d%H%M)" "$OUT/fd/runs/fd-teste-$i"
    done
    ( ulimit -n 64; eval "$(awk '/^limpa_runs\(\) *\{/,/^}/' "$HERE/base_main.sh")"; limpa_runs "$OUT/fd/log" "$OUT/fd/runs" ) 2>&1 |
        sed -E 's/^== [0-9:]+ /== HH:MM /; s|'"$OUT"'|OUT|; s/, [0-9]+ MB livres/, N MB livres/'
    echo "shots que ficaram: $(ls "$OUT"/fd/runs/*/shot_*.ppm | wc -l | tr -d ' '), os da pasta 001: $(ls "$OUT/fd/runs/fd-teste-001" | tr '\n' ' ')"
} > "$OUT/descritores.txt" 2>&1
printf '%s\n' "== HH:MM limpeza de OUT/fd/runs: 0 pasta(s) com mais de 7 dias, 120 com so 3 shots, N MB livres" \
    "shots que ficaram: 360, os da pasta 001: shot_0001.ppm shot_0003.ppm shot_0005.ppm " > "$OUT/descritores.esperado"
compara descritores "$OUT/descritores.txt" "$OUT/descritores.esperado" || falhas=$((falhas + 1))
# 2026-11-16: atualiza_main move a wt-main para a origin/main quando ela esta limpa e nenhuma outra passada vive. Com a
# trava de uma passada viva (um sleep), ela fica e avisa
casos=$((casos + 1))
am=$OUT/am; rm -rf "$am"; mkdir -p "$am/home/Documents/ScarletNX/lab/script/testes"

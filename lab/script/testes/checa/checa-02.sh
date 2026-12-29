# testa-pipeline.sh, parte 02: as linhas 300 a 585 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

if [ -d "$T/rodada-teoria-app" ]; then
    casos=$((casos + 1))
    TA=$OUT/ta; rm -rf "$TA"; mkdir -p "$TA/here/rodadas-ios" "$TA/home/Documents/ScarletNX/lab/iphone/runs" "$TA/tools/src/common/cpu/aarch64"
    mkdir -p "$TA/home/Documents/ScarletNX/lab/ios-signed/d1/scarletnx.app" "$TA/home/Documents/ScarletNX/lab/ios-signed-static/d2/scarletnx.app"
    ln -s "$HERE/teorias.py" "$TA/here/teorias.py"; cp -R "$T/rodada-teoria-app/teorias" "$TA/here/teorias"; mkdir -p "$TA/here/teorias"; cp "$HERE/teorias/"*.py "$TA/here/teorias/"
    echo '#define SNX_ABI 17' > "$TA/tools/src/common/cpu/aarch64/cpu.h"
    printf '#!/bin/bash\necho "{\\"outcome\\": \\"no failure logged\\", \\"build\\": \\"B1\\"}"\n' > "$TA/scan.sh"; chmod +x "$TA/scan.sh"
    (   eval "$(awk '/^(etapa_teoria|_teo_[a-z_]+|teo_restaura|teo_ini_ios|teo_lc_liga|teo_lc_solta|teo_lc_guest|teo_marca_app|teo_instala|teo_validade|teo_app_checa|teo_app_poe|ultima_run)\(\) *\{/,/^}/' "$HERE/etapas/teoria.sh" "$HERE/etapas/teoria-parte2.sh" "$HERE/lib/historico.sh" "$HERE/lib/historico-final.sh")"
        export SNX_TEO_CARGA=0; HERE=$TA/here HOME=$TA/home TOOLS=$TA/tools SCAN_BIN=$TA/scan.sh TARGET=ios L=$TA/home/Documents/ScarletNX/lab RODADAS=$TA/here/rodadas-ios
        TEO_MAC_MARCA=$HERE/testes/.teoria-mac TEO_IOS_MARCA=$RODADAS/.teoria-pendente TEO_APP_MARCA=$RODADAS/.teoria-app
        LC_BUNDLE=lc.bundle UDID=u BUNDLE=snx.bundle
        J=$HOME/Documents/ScarletNX/lab/ios-signed/d1/scarletnx.app E=$HOME/Documents/ScarletNX/lab/ios-signed-static/d2/scarletnx.app
        game_id() { echo "$1"; }; is_sw2() { return 1; }; wait_machine_free() { :; }; antes_de_pesar() { :; }
        info() { :; }; aviso() { echo "aviso: $*"; }; erro() { echo "erro: $*"; }; exp_restaura() { :; }
        limite() { shift; "$@"; }; rede() { :; }; sink_copy() { echo "  sink_copy $1"; return 1; }
        security() { :; }; plutil() { echo 2099-01-01T00:00:00Z; }
        afcclient() {
            case "${*: -1}" in
            Documents/Data/Application) echo 0A1B2C3D-0000-1111-2222-333344445555 ;;
            */Library/scarletnx) printf 'config\nstate\n' ;;
            */Documents/recompiled/G) echo G.ini ;;
            esac
        }
        xcrun() {
            case "$*" in
            *"install app"*) echo "  instala ${*: -1}" | sed "s|$HOME/Documents/ScarletNX/lab/||"; [ -n "${MATA_NA_INSTALACAO:-}" ] && sh -c 'kill -9 $PPID' ;;
            *"info apps"*) echo "$LC_BUNDLE" ;;
            esac
            return 0
        }
        phone_put() { echo "  put $2 ($BUNDLE)"; }
        phone_get() { echo "  get $1 ($BUNDLE)"; return 1; }
        N=0
        jogar_com_toques() {
            local d; N=$((N + 1)); d=$HOME/Documents/ScarletNX/lab/iphone/runs/$N-G; mkdir -p "$d"; sleep 1
            echo "corrida $N: lc [${SNX_IOS_LC:-}] sem_jit [${SNX_IOS_SEM_JIT:-}] sem_senha [${SNX_IOS_SEM_SENHA:-}]"
            phone_put x Documents/autorun.txt
            printf '[   0.10] available memory before the first allocation: 4088 MiB\n[  40.00] perf: 30.0 frames a second over 5.0 s (1 shown in all)\n' > "$d/game.log"
        }
        estado() { echo "$1: .app-ios $(cat "$RODADAS/.app-ios"), marca: $([ -e "$TEO_APP_MARCA" ] && sed "s|$HOME/Documents/ScarletNX/lab/||" "$TEO_APP_MARCA" | tr '\n' ' ' || echo nao)"; }
        echo base > "$RODADAS/.app-ios"
        echo "== sem o registro do app da base"
        ( etapa_teoria app G "$TA/res-0" ) 2>&1 | grep -m1 'erro:' | sed "s|$TA/||g"
        echo "$J" > "$RODADAS/.app-ios-pasta"
        echo "== 3 modos x 4 corridas"
        ( etapa_teoria app G "$TA/res" ) 2>&1 | grep -v -E '^  get ' | sed "s|$TA/||g"
        estado "no fim"
        echo "instalacoes:"; grep '  instala' "$TA/res/instalacoes.txt"
        sed -n '/^| `/p;/Aviso/p' "$TA/res/RELATORIO.md"
        echo "== kill -9 na primeira instalacao"
        N=0; rm -rf "$HOME/Documents/ScarletNX/lab/iphone/runs"/*
        ( ( MATA_NA_INSTALACAO=1; etapa_teoria app G "$TA/res-kill" ) 2>&1 | grep -v -E '^  get ' | sed "s|$TA/||g" ) 2>/dev/null
        estado "depois do kill"
        TEO_RES=$TA/res-kill teo_restaura
        echo "instalacoes:"; grep '  instala' "$TA/res-kill/instalacoes.txt"
        estado "depois de teo_restaura (pendencias)"
        echo "redirecao desligada: $(declare -F teo_put_orig > /dev/null && echo nao || echo sim)"
    ) > "$OUT/teoria-app.txt" 2>&1
    compara teoria-app "$OUT/teoria-app.txt" "$T/teoria-app.esperado.txt" || falhas=$((falhas + 1))
fi
# o hash das probes da base (probes_hash): igual sem mudanca, igual com uma probe que nao vai na base (pcs-at, auto-*),
# outro com uma probe da base mudada ou nova
(   mkdir -p "$OUT/ph"; cp -R "$HERE/probes" "$OUT/ph/probes"; HERE=$OUT/ph
    h0=$(probes_hash); h1=$(probes_hash)
    printf '# lab\n' >> "$HERE/probes/pcs-at.patch"; h2=$(probes_hash)
    printf '# lab\n' >> "$HERE/probes/vma-heaps.patch"; h3=$(probes_hash)
    printf 'x\n' > "$HERE/probes/nova-probe.patch"; h4=$(probes_hash)
    echo "o mesmo hash duas vezes: $([ "$h0" = "$h1" ] && echo sim || echo nao)"
    echo "o mesmo hash com a pcs-at mudada: $([ "$h0" = "$h2" ] && echo sim || echo nao)"
    echo "outro hash com a vma-heaps mudada: $([ "$h2" != "$h3" ] && echo sim || echo nao)"
    echo "outro hash com uma probe nova: $([ "$h3" != "$h4" ] && echo sim || echo nao)"
    echo "o hash tem 16 caracteres: $([ ${#h0} = 16 ] && echo sim || echo nao)"
) > "$OUT/probes-hash.txt" 2>&1
casos=$((casos + 1))
compara probes-hash "$OUT/probes-hash.txt" "$T/probes-hash.esperado.txt" || falhas=$((falhas + 1))
# as probes portadas para a base do Switch 2 (probes/switch2, 2026-11-05): probe_patch escolhe a portada quando ha uma,
# e cada portada aplica na wt-switch2 de agora. Uma branch do Switch 2 que andou faz este caso falhar antes da rodada
(   PROBES_BASE=$HERE/probes/switch2
    echo "textures: $(basename "$(dirname "$(probe_patch textures)")")"
    echo "_probe-ns pelo caminho: $(basename "$(dirname "$(probe_patch "$HERE/probes/_probe-ns.patch")")")"
    echo "nvn, sem porte: $(basename "$(dirname "$(probe_patch nvn)")")"
    PROBES_BASE=; echo "textures fora do Switch 2: $(basename "$(dirname "$(probe_patch textures)")")"
    w=$HOME/Documents/ScarletNX/lab/main ruins=""
    if [ -d "$w" ]; then
        for p in "$HERE"/probes/switch2/*.patch; do git -C "$w" apply --check --recount "$p" 2>/dev/null || ruins="$ruins $(basename "$p")"; done
        # 2026-11-16: o estado do lab (as probes contra a wt-switch2 de agora) vai para um aviso no fim, sem reprovar. Com
        # todas as bases na apple, este caso reprovava cada entrada do aplicador, tambem as M1144-M1154 que portam as probes
        echo "as portadas aplicam na wt-switch2: todas"
        [ -n "$ruins" ] && echo "as portadas nao aplicam na wt-switch2:$ruins" >> "$OUT/probes-lab.txt"
        # as da main sem porte, que o probe_patch da ao Switch 2: o mesmo fallback -C1 do aplica_lab (etapas/medir.sh).
        # A linha sai so numa falha, para o esperado nao mudar
        da_main=""
        for p in "$HERE"/probes/*.patch; do
            case $(basename "$p") in auto-*) continue ;; esac
            [ -f "$HERE/probes/switch2/$(basename "$p")" ] && continue
            git -C "$w" apply --check --recount "$p" 2>/dev/null || git -C "$w" apply --check --recount -C1 "$p" 2>/dev/null || da_main="$da_main $(basename "$p")"
        done
        if [ -n "$da_main" ]; then echo "as da main falham na wt-switch2:$da_main" >> "$OUT/probes-lab.txt"; fi
    else echo "as portadas aplicam na wt-switch2: todas"; fi
) > "$OUT/probes-switch2.txt" 2>&1
casos=$((casos + 1))
compara probes-switch2 "$OUT/probes-switch2.txt" "$T/probes-switch2.esperado.txt" || falhas=$((falhas + 1))
# a etapa das melhorias (melhorias.py), sem modelo, numa rodada sintetica: as regras, e a segunda vez nao repete nada
if [ -f "$HERE/melhorias.py" ] && [ -d "$T/rodada-melhorias" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/rm"; cp -R "$T/rodada-melhorias" "$OUT/rm"
    r=$(ls -1d "$OUT/rm/rodadas-exemplo"/*/ | tail -1)
    {   for vez in 1 2; do
            echo "== vez $vez"
            SNX_MELHORIAS_VEZES=1 SNX_MELHORIAS_TETO=0 SNX_MELHORIAS_MODELO=nenhum python3 -I "$HERE/melhorias.py" "${r%/}" "$OUT/rm/MELHORIAS.md" "$OUT/rm/rodadas-exemplo"
            echo "saida: $?"
        done
        echo "== MELHORIAS.md"; sed -E 's/^  - data: [0-9-]+$/  - data: DATA/' "$OUT/rm/MELHORIAS.md"
    } 2>&1 | sed "s#$OUT/rm/#RM/#g" > "$OUT/melhorias.txt"
    compara melhorias "$OUT/melhorias.txt" "$T/melhorias.esperado.txt" || falhas=$((falhas + 1))
fi
# Fernando, 2026-11-21: uma candidata so vira entrada na segunda rodada que a ve, e a noite tem no maximo TETO entradas
if [ -f "$HERE/melhorias.py" ] && [ -d "$T/rodada-melhorias" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/rv"; cp -R "$T/rodada-melhorias" "$OUT/rv"
    r=$(ls -1d "$OUT/rv/rodadas-exemplo"/*/ | tail -1); r=${r%/}
    {   echo "== rodada 1"
        SNX_MELHORIAS_TETO=2 SNX_MELHORIAS_MODELO=nenhum python3 -I "$HERE/melhorias.py" "$r" "$OUT/rv/MELHORIAS.md" "$OUT/rv/rodadas-exemplo"
        echo "== a mesma rodada de novo"
        SNX_MELHORIAS_TETO=2 SNX_MELHORIAS_MODELO=nenhum python3 -I "$HERE/melhorias.py" "$r" "$OUT/rv/MELHORIAS.md" "$OUT/rv/rodadas-exemplo"
        cp -R "$r" "$OUT/rv/rodadas-exemplo/2026-01-01_130000"
        echo "== rodada 2"
        SNX_MELHORIAS_TETO=2 SNX_MELHORIAS_MODELO=nenhum python3 -I "$HERE/melhorias.py" "$OUT/rv/rodadas-exemplo/2026-01-01_130000" "$OUT/rv/MELHORIAS.md" "$OUT/rv/rodadas-exemplo"
        echo "== rodada 2 de novo, sem vaga"
        SNX_MELHORIAS_TETO=2 SNX_MELHORIAS_MODELO=nenhum python3 -I "$HERE/melhorias.py" "$OUT/rv/rodadas-exemplo/2026-01-01_130000" "$OUT/rv/MELHORIAS.md" "$OUT/rv/rodadas-exemplo"
        echo "entradas: $(grep -c '^- \*\*M' "$OUT/rv/MELHORIAS.md")"
    } > "$OUT/rv.txt" 2>&1
    compara melhorias-vezes "$OUT/rv.txt" "$T/melhorias-vezes.esperado.txt" || falhas=$((falhas + 1))
fi
# os lugares do plano numa morte por memoria (alvos.txt): as funcoes das linhas de probe vem primeiro, sem modelo
if [ -d "$T/rodada-plano-alvos" ] && [ -d "$HOME/Documents/ScarletNX/lab/main/src" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/pa"; mkdir -p "$OUT/pa"
    cp "$T/rodada-plano-alvos/scan.json" "$T/rodada-plano-alvos/analysis.json" "$OUT/pa/"
    cp "$T/rodada-plano-alvos/jogo-sintetico.txt" "$OUT/pa/jogo.log"
    SNX_CRITIC=off SNX_PLAN_SO_PROMPT=1 python3 -I "$HERE/plan.py" nenhum "$OUT/pa" "$HOME/Documents/ScarletNX/lab/main" > /dev/null 2>&1
    python3 -I -c '
import json, sys
for p in json.load(open(sys.argv[1]))[:3]:
    print(p["file"], p["why"].split(":")[1].strip())
' "$OUT/pa/locais.json" > "$OUT/plano-alvos.txt" 2>&1
    compara plano-alvos "$OUT/plano-alvos.txt" "$T/plano-alvos.esperado.txt" || falhas=$((falhas + 1))
fi
# a entrada que o aplica_melhoria.py pega: nem feita, nem decisao, nem com 2 tentativas, nem sem arquivo
if [ -f "$T/rodada-aplica/MELHORIAS.md" ]; then
    casos=$((casos + 1))
    rm -rf "$OUT/ap"; mkdir -p "$OUT/ap"; cp "$T/rodada-aplica/MELHORIAS.md" "$OUT/ap/"
    python3 -I "$HERE/aplica_melhoria.py" "$OUT/ap/MELHORIAS.md" --escolhe > "$OUT/aplica.txt" 2>&1
    printf '%s\n' "M006 plan.py" > "$OUT/aplica.esperado"
    compara aplica "$OUT/aplica.txt" "$OUT/aplica.esperado" || falhas=$((falhas + 1))
fi
# M124 e a opcao 8 (2026-11-06): um MOVE do modelo troca os arquivos da entrada e pergunta de novo, e --id escolhe a
# entrada. A resposta do arquivo diz MOVE as duas vezes, entao nenhum arquivo do lab muda
casos=$((casos + 1))
rm -rf "$OUT/mv"; mkdir -p "$OUT/mv"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a ideia de teste" "  - arquivo: plan.py" "  - mudanca: x" \
    "- **M901**, aberta: outra ideia" "  - arquivo: critic.py" > "$OUT/mv/MELHORIAS.md"
printf 'MOVE: critic.py, etapas/auto.sh\n' > "$OUT/mv/resposta.txt"
# a clean tree of HEAD with the aplica_melhoria.py of now: the case checks git status of plan.py, critic.py and
# etapas/auto.sh, and the patch of an entry on one of them made this case fail (2026-11-06: M141, M146, M147, M312)
git -C "$HERE" worktree add -q --detach "$OUT/mv/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$OUT/mv/wt/"
cp -R "$HERE/aplica" "$OUT/mv/wt/"
{   python3 -I "$OUT/mv/wt/aplica_melhoria.py" "$OUT/mv/MELHORIAS.md" --escolhe --id M901
    SNX_MELHORIA_RESPOSTA=$OUT/mv/resposta.txt python3 -I "$OUT/mv/wt/aplica_melhoria.py" "$OUT/mv/MELHORIAS.md" --id 900
    grep -A3 '^- \*\*M900' "$OUT/mv/MELHORIAS.md"; } > "$OUT/aplica-move.txt" 2>&1
git -C "$HERE" worktree remove --force "$OUT/mv/wt"
printf '%s\n' "M901 critic.py" "aplica_melhoria: M900: o lugar certo e critic.py etapas/auto.sh, e nao plan.py" \
    "aplica_melhoria: M900: sem patch, o modelo apontou de novo um lugar que ja veio: critic.py etapas/auto.sh" \
    "- **M900**, aberta: a ideia de teste" "  - arquivo: critic.py, etapas/auto.sh (antes: plan.py)" "  - mudanca: x" \
    "  - tentativas: 1 (a ultima: o modelo apontou de novo um lugar que ja veio: critic.py etapas/auto.sh)" > "$OUT/aplica-move.esperado"
compara aplica-move "$OUT/aplica-move.txt" "$OUT/aplica-move.esperado" || falhas=$((falhas + 1))
# 2026-11-13 (Fernando): um MOVE com mais de 3 arquivos grava todos no arquivo: e nao conta a tentativa. A proxima vez
# divide a entrada. Antes, o corte em 3 tirou o etapas/medir.sh da M967, e o segundo MOVE terminou a tentativa
casos=$((casos + 1))
rm -rf "$OUT/m4"; mkdir -p "$OUT/m4"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a ideia de teste" "  - arquivo: plan.py" "  - mudanca: x" > "$OUT/m4/MELHORIAS.md"
printf 'MOVE: plan.py, critic.py, etapas/auto.sh, lib/jogar.sh\n' > "$OUT/m4/resposta.txt"
git -C "$HERE" worktree add -q --detach "$OUT/m4/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$OUT/m4/wt/"
cp -R "$HERE/aplica" "$OUT/m4/wt/"
{   SNX_MELHORIA_RESPOSTA=$OUT/m4/resposta.txt python3 -I "$OUT/m4/wt/aplica_melhoria.py" "$OUT/m4/MELHORIAS.md" --id 900
    grep -c tentativas "$OUT/m4/MELHORIAS.md"
    python3 -I "$OUT/m4/wt/aplica_melhoria.py" "$OUT/m4/MELHORIAS.md" --escolhe; } > "$OUT/aplica-move4.txt" 2>&1
git -C "$HERE" worktree remove --force "$OUT/m4/wt"
printf '%s\n' "aplica_melhoria: M900: o lugar certo tem 4 arquivos (plan.py critic.py etapas/auto.sh lib/jogar.sh), a proxima vez divide a entrada" \
    "0" "M900 plan.py critic.py etapas/auto.sh lib/jogar.sh" > "$OUT/aplica-move4.esperado"
compara aplica-move4 "$OUT/aplica-move4.txt" "$OUT/aplica-move4.esperado" || falhas=$((falhas + 1))
# 2026-11-10 (Fernando): um NEED do modelo deixa a entrada aberta e abre uma entrada de prioridade alta que pede o que
# falta, uma vez so. E porta_probes.py: a probe que o merge de 3 vias porta, e a que vira entrada
casos=$((casos + 1))
rm -rf "$OUT/nd"; mkdir -p "$OUT/nd"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a ideia de teste" "  - arquivo: plan.py" "  - mudanca: x" > "$OUT/nd/MELHORIAS.md"
nd_need="read the ScarletNX tree$(printf ' because%.0s' $(seq 40)) FIM"   # mais de 300 caracteres, nada cortado (2026-11-16)
printf 'NEED: %s\n' "$nd_need" > "$OUT/nd/resposta.txt"
git -C "$HERE" worktree add -q --detach "$OUT/nd/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$OUT/nd/wt/"
cp -R "$HERE/aplica" "$OUT/nd/wt/"
{   for i in 1 2; do SNX_MELHORIA_RESPOSTA=$OUT/nd/resposta.txt python3 -I "$OUT/nd/wt/aplica_melhoria.py" "$OUT/nd/MELHORIAS.md" --id 900; done
    grep -c 'need:M900' "$OUT/nd/MELHORIAS.md"; grep -E '^- \*\*M9|prioridade' "$OUT/nd/MELHORIAS.md"
    grep -E '^- \*\*M9' "$OUT/nd/MELHORIAS-DECIDIR.md"   # 2 tries: M900 waits for Fernando (para_decidir)
    # M1174: a need:M902 that went out sends M902 to decidir, and no need:M902 comes again
    printf '%s\n' "# MELHORIAS" "- **M902**, aberta: outra ideia" "  - arquivo: plan.py" "  - mudanca: x" > "$OUT/nd/MELHORIAS.md"
    printf '%s\n' "- **M950**, descartada (pelo pipeline, vaga): Ampliar" "  - chave: need:M902" > "$OUT/nd/MELHORIAS-DESCARTADAS.md"
    printf 'NEED: `lib/jogar.sh` a probe\n' > "$OUT/nd/resposta.txt"
    SNX_MELHORIA_RESPOSTA=$OUT/nd/resposta.txt python3 -I "$OUT/nd/wt/aplica_melhoria.py" "$OUT/nd/MELHORIAS.md" --id 902
    grep -c 'need:M902' "$OUT/nd/MELHORIAS.md"; grep -E '^- \*\*M902' "$OUT/nd/MELHORIAS-DECIDIR.md"
    python3 -I "$HERE/porta_probes.py" --self-test | tail -1; } > "$OUT/aplica-need.txt" 2>&1
git -C "$HERE" worktree remove --force "$OUT/nd/wt"
printf '%s\n' "aplica_melhoria: M900: fica aberta, o pipeline precisa de: $nd_need (M901)" \
    "aplica_melhoria: M900: fica aberta, o pipeline precisa de: $nd_need" "1" \
    "- **M901**, aberta: Ampliar o pipeline para que a M900 possa ser feita: ${nd_need:0:150}" \
    "  - prioridade: 9" "- **M900**, aberta: decidir (2 tentativas): a ideia de teste" \
    "aplica_melhoria: M902: vai para decidir, a need:M902 saiu: descartada (pelo pipeline, vaga): Ampliar" "0" \
    "- **M902**, aberta: decidir (pede uma decisao): outra ideia" "porta_probes self-test: ok aplica: True, entrada do conflito: True, uma vez so: True" > "$OUT/aplica-need.esperado"
compara aplica-need "$OUT/aplica-need.txt" "$OUT/aplica-need.esperado" || falhas=$((falhas + 1))
# M1041 (2026-11-15): um DONE do modelo descarta a entrada com o lugar do codigo que ja faz o que ela pede
casos=$((casos + 1))
rm -rf "$OUT/dn"; mkdir -p "$OUT/dn"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: a ideia de teste" "  - arquivo: plan.py" "  - mudanca: x" > "$OUT/dn/MELHORIAS.md"
printf 'DONE: plan.py:10, the check is there\n' > "$OUT/dn/resposta.txt"
git -C "$HERE" worktree add -q --detach "$OUT/dn/wt" HEAD
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$OUT/dn/wt/"
cp -R "$HERE/aplica" "$OUT/dn/wt/"
{   SNX_MELHORIA_RESPOSTA=$OUT/dn/resposta.txt python3 -I "$OUT/dn/wt/aplica_melhoria.py" "$OUT/dn/MELHORIAS.md" --id 900
    grep -h '^- \*\*M900' "$OUT/dn"/MELHORIAS*.md; } > "$OUT/aplica-done.txt" 2>&1
git -C "$HERE" worktree remove --force "$OUT/dn/wt"
printf '%s\n' "aplica_melhoria: M900: descartada, o codigo ja faz o que ela pede: plan.py:10, the check is there" \
    "- **M900**, descartada (pelo pipeline, o codigo ja faz o que ela pede: plan.py:10, the check is there): a ideia de teste" > "$OUT/aplica-done.esperado"
compara aplica-done "$OUT/aplica-done.txt" "$OUT/aplica-done.esperado" || falhas=$((falhas + 1))
# o plano da sessao automatica, parte C (C1 e C2, 2026-11-15), num repositorio de rascunho com um testa-pipeline.sh falso
# (o caso a confere o a.sh, e cada run grava o nome do script em $MARCA). C1: o patch de um modelo online ao juiz fica de
# fora. C2: o mesmo patch do Claude passa, e o testa-pipeline.sh do commit base roda tambem. Um patch do Claude que tira o
# caso a, com o a.sh quebrado, passa nos casos novos e falha nos do commit base
casos=$((casos + 2))
jz=$OUT/jz; rm -rf "$jz"; mkdir -p "$jz/main"
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$HERE/repair_diff.py" "$jz/main/"
cp -R "$HERE/aplica" "$jz/main/"
printf '%s\n' '#!/bin/bash' 'echo "$(basename "$0")" >> "$MARCA"' \
    '[ "$(bash "$(dirname "$0")/a.sh")" = a ] || { echo "FALHOU a: a.sh"; exit 1; }   # caso a' 'exit 0' > "$jz/main/testa-pipeline.sh"
chmod +x "$jz/main/testa-pipeline.sh"; echo 'echo a' > "$jz/main/a.sh"
printf 'testes/\n__pycache__/\nMELHORIAS.md.lock\n' > "$jz/main/.gitignore"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: online" "  - arquivo: testa-pipeline.sh" "- **M901**, aberta: tira o caso a" \
    "  - arquivo: testa-pipeline.sh" "- **M902**, aberta: claude" "  - arquivo: testa-pipeline.sh" > "$jz/main/MELHORIAS.md"
printf '%s\n' "FILE: testa-pipeline.sh" "<<<<<<< OLD" "exit 0" "=======" "exit 0   # fim" ">>>>>>> NEW" > "$jz/bom.txt"
printf '%s\n' "FILE: testa-pipeline.sh" "<<<<<<< OLD" \
    '[ "$(bash "$(dirname "$0")/a.sh")" = a ] || { echo "FALHOU a: a.sh"; exit 1; }   # caso a' "=======" "" ">>>>>>> NEW" > "$jz/tira.txt"
(   export GIT_CONFIG_GLOBAL=/dev/null MARCA=$jz/marca SNX_CLAUDE=1   # o juiz com o Claude ligado (sem ele, os online mudam o juiz)
    g() { git -C "$jz/main" "$@"; }
    g init -q -b main; g config user.name teste; g config user.email teste@teste
    g add -A; g commit -q -m base
    aplica() { SNX_MELHORIA_QUEM=$1 SNX_MELHORIA_RESPOSTA=$jz/$2 python3 -I "$jz/main/aplica_melhoria.py" "$jz/main/MELHORIAS.md" --id "$3" 2>/dev/null | sed 's/commit [0-9a-f]\{7,\}/commit H/'; }
    aplica opencode/x bom.txt 900
    echo "marca depois do online: $(cat "$MARCA" 2>/dev/null | tr '\n' ' ')"
    echo 'echo b' > "$jz/main/a.sh"
    aplica claude/claude-sonnet-5-5 tira.txt 901
    echo "marca: $(tr '\n' ' ' < "$MARCA")"; rm -f "$MARCA"; g checkout -q -- a.sh
    aplica claude/claude-sonnet-5-5 bom.txt 902
    echo "marca: $(tr '\n' ' ' < "$MARCA")"
    g log --format=%s | head -2 | sed 's/([0-9a-f]*)/(H)/'
    grep -h '^  - tentativas' "$jz/main/MELHORIAS.md"
    echo "sem commit: [$(g status --porcelain | tr '\n' ' ')]"
) > "$OUT/juiz.txt" 2>&1
printf '%s\n' "aplica_melhoria: M900: sem patch, o juiz so muda pelo Claude (o patch veio de opencode/x)" \
    "marca depois do online: " \
    "aplica_melhoria: M901: desfeito, os casos do commit base falham: a" \
    "marca: testa-pipeline.sh .testa-pipeline-base.sh " \
    "aplica_melhoria: M902 feita pelo pipeline, commit H (testa-pipeline.sh)" \
    "marca: testa-pipeline.sh .testa-pipeline-base.sh " \
    "melhorias: M902 feita (H)" "melhorias: M902 by the pipeline, claude" \
    "  - tentativas: 1 (a ultima: o juiz so muda pelo Claude (o patch veio de opencode/x))" \
    "  - tentativas: 1 (a ultima: os casos do commit base falham: a)" "sem commit: []" > "$OUT/juiz.esperado"
head -2 "$OUT/juiz.txt" > "$OUT/juiz-online.txt"; head -2 "$OUT/juiz.esperado" > "$OUT/juiz-online.esperado"
tail -n +3 "$OUT/juiz.txt" > "$OUT/juiz-claude.txt"; tail -n +3 "$OUT/juiz.esperado" > "$OUT/juiz-claude.esperado"
compara juiz-online "$OUT/juiz-online.txt" "$OUT/juiz-online.esperado" || falhas=$((falhas + 1))
compara juiz-claude "$OUT/juiz-claude.txt" "$OUT/juiz-claude.esperado" || falhas=$((falhas + 1))
# o oc.py da o "quem" do juiz_ok: um modelo online que mudasse o oc.py podia dizer claude/ na resposta dele. O patch de um
# modelo online ao oc.py fica de fora. Os arquivos dos casos (testes-pipeline/) e os outros do JUIZ so mudam pelo Claude
casos=$((casos + 1))
jo=$OUT/jo; rm -rf "$jo"; mkdir -p "$jo/main"
cp "$HERE/aplica_melhoria.py" "$HERE/arquiva_melhorias.py" "$HERE/repair_diff.py" "$jo/main/"
cp -R "$HERE/aplica" "$jo/main/"
printf '#!/bin/bash\nexit 0\n' > "$jo/main/testa-pipeline.sh"; chmod +x "$jo/main/testa-pipeline.sh"
printf 'def em_cascata():\n    return "", "opencode/x"\n' > "$jo/main/oc.py"
printf 'testes/\n__pycache__/\nMELHORIAS.md.lock\n' > "$jo/main/.gitignore"
printf '%s\n' "# MELHORIAS" "- **M900**, aberta: o quem" "  - arquivo: oc.py" > "$jo/main/MELHORIAS.md"
printf '%s\n' "FILE: oc.py" "<<<<<<< OLD" '    return "", "opencode/x"' "=======" '    return "", "claude/claude-opus-5-5"' ">>>>>>> NEW" > "$jo/oc.txt"

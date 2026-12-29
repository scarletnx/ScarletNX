# testa-pipeline.sh, parte 01: as linhas 31 a 299 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

export SNX_AGY=0   # M1282: um caso sem o agy falso nunca chama o agy de verdade (o caso M1282 liga)
export SNX_LLM_LOCAL_TRAVA="$OUT/llm-local.lock"   # a fake local call of a case does not wait for a real one (oc.um_local)
# Fernando, 2026-11-21: um caso sem o claude falso no PATH nunca chama o Claude Code de verdade
mkdir -p "$OUT/sem-claude" && printf '#!/bin/sh\necho "claude bloqueado no teste" >&2\nexit 97\n' > "$OUT/sem-claude/claude" &&
    chmod +x "$OUT/sem-claude/claude" && export PATH="$OUT/sem-claude:$PATH"
trap 'rm -rf "$OUT"' EXIT
# as funcoes de snx-etapas.sh que o teste usa, e um rel que nao escreve nada
eval "$(awk '/^(t_falha|secs_do_teste|memoria_nos_fatos|probes_sempre|probes_hash|probe_patch|uma_run)\(\) *\{/,/^}/' "$HERE/snx-etapas.sh" "$HERE"/lib/*.sh "$HERE"/etapas/*.sh)"
for f in t_falha secs_do_teste memoria_nos_fatos probes_sempre probes_hash probe_patch uma_run; do
    declare -F "$f" > /dev/null || { echo "testa-pipeline: a funcao $f nao esta no snx-etapas.sh, em lib/ nem em etapas/"; exit 2; }
done
rel() { :; }
AUTO=""
export HERE

resumo() {   # o resumo em uma linha por campo, sem o build nem os caminhos
    python3 -I -c '
import json, sys
d = json.load(open(sys.argv[1]))
for k in ("outcome", "signature", "seconds", "failure"):
    v = d.get(k)
    if k == "failure" and isinstance(v, dict):  # the scanner and the lab write a dict: its text is fatal
        v = v.get("fatal") or v.get("kind")
    print("%s: %s" % (k, v))
' "$1"
}
classifica() {
    SNX_SO_REGRAS=1 python3 -I "$HERE/classify.py" regras "$1" | python3 -I -c '
import json, sys
d = json.loads(sys.stdin.readline())
a = d.get("answer") or {}
print("category: %s" % (a.get("category") or "ERRO " + d.get("error", "")))
for e in a.get("evidence", []):
    print("evidence: %s" % e)
'
}
# o log de um caso: jogo.log (o trecho de um log de jogo, fora do git) ou jogo-sintetico.txt (escrito a mao, no git)
log_do_caso() { if [ -s "$1/jogo.log" ]; then printf '%s\n' "$1/jogo.log"; else printf '%s\n' "$1/jogo-sintetico.txt"; fi; }
prepara() {   # prepara CASO PASTA: o log do caso, o resumo e a morte, como a etapa 2
    local c=$1 r=$2
    mkdir -p "$r"
    cp "$(log_do_caso "$c")" "$r/jogo.log"
    [ -f "$c/duracao.txt" ] && cp "$c/duracao.txt" "$r/duracao.txt"
    "$SCAN_BIN" --scan-log "$r/jogo.log" > "$r/scan.json" 2> /dev/null
    python3 -I "$HERE/travamento.py" "$r/scan.json" "$r/jogo.log" > /dev/null 2>&1 || :
    python3 -I "$HERE/hang_scan.py" "$r/scan.json" "$r/jogo.log" "$r/fatos.txt" > /dev/null 2>&1 || :
    python3 -I "$HERE/classify.py" --morte "$r/scan.json" "$r/jogo.log" > /dev/null 2>&1 || :
}
veredito() {   # veredito SEM COM: o log de SEM como o sem patch, o de COM como o com patch
    local v=$OUT/veredito-$$-$RANDOM
    mkdir -p "$v"
    cp "$1/scan.json" "$v/scan.json"; cp "$1/jogo.log" "$v/jogo.log"
    cp "$2/scan.json" "$v/jogo-com-patch.scan.json"; cp "$2/jogo.log" "$v/jogo-com-patch.log"
    SNX_REPETE=${SNX_REPETE-1} HERE="$HERE" TARGET=ios python3 -I "$HERE/veredito.py" "$v" falha "" "" "" ""
    [ -s "$v/tela.txt" ] && cat "$v/tela.txt"
    return 0
}
_t0=$SECONDS
. "$T/compara.sh"   # plano autonomia, passos 3 e 4: a mesma funcao no roda-caso.sh

falhas=0 casos=0 pulados=0
for c in "$T"/*/; do
    c=${c%/}; n=$(basename "$c")
    case $n in rodada-*|casos) continue ;; esac   # uma rodada sintetica, para o caso das melhorias abaixo. casos/: os casos de cada entrada, no fim
    log=$(log_do_caso "$c")
    if [ ! -s "$log" ]; then
        if git -C "$HERE" check-ignore -q "$c/jogo.log" 2>/dev/null; then
            pulados=$((pulados + 1))
            echo "PULOU $n: sem $n/jogo.log (ignorado pelo git)"
            continue
        fi
        casos=$((casos + 1))
        echo "FALHOU $n: sem $n/jogo.log (o trecho do log fica fora do git)"; falhas=$((falhas + 1)); continue
    fi
    casos=$((casos + 1))
    RUN=$OUT/$n
    prepara "$c" "$RUN"
    {   echo "== resumo"; resumo "$RUN/scan.json"
        echo "== t_falha e secs_do_teste"; echo "t_falha: $(t_falha "$RUN/jogo.log")"; echo "secs_do_teste: $(secs_do_teste "$RUN/jogo.log")"
        echo "== classificacao"; classifica "$RUN/scan.json"
        echo "== memoria"; python3 -I "$HERE/memoria.py" "$RUN/jogo.log"
        echo "== fatos do planejador"; memoria_nos_fatos; cat "$RUN/fatos.txt" 2> /dev/null
        # o plan.py le o scan.json e monta os fatos e o prompt, sem modelo: um failure em texto parou a passada 9
        echo "== prompt do planejador (linhas do resumo)"
        [ -f "$RUN/analysis.json" ] || SNX_SO_REGRAS=1 python3 -I "$HERE/classify.py" regras "$RUN/scan.json" | python3 -I -c '
import json, sys
print(json.dumps(json.loads(sys.stdin.readline()).get("answer") or {}))
' > "$RUN/analysis.json"
        SNX_CRITIC=off SNX_PLAN_SO_PROMPT=1 python3 -I "$HERE/plan.py" nenhum "$RUN" "$HOME/Documents/ScarletNX/lab/main" > /dev/null
        echo "saida: $?"; grep '^S[0-9]*: ' "$RUN/prompt.txt" 2> /dev/null
        echo "== veredito (o mesmo log com e sem o patch)"; veredito "$RUN" "$RUN"
    } > "$RUN/resultado.txt" 2>&1
    compara "$n" "$RUN/resultado.txt" "$c/esperado.txt" || falhas=$((falhas + 1))
done
# os casos cruzados: uma falha sem o patch e outra com ele
if [ -s "$T/gpu-oom/jogo.log" ] && [ -s "$T/morte-silenciosa/jogo.log" ]; then
    { echo "== veredito: sem o patch gpu-oom, com o patch morte-silenciosa"; veredito "$OUT/gpu-oom" "$OUT/morte-silenciosa"
      echo "== veredito: sem o patch morte-silenciosa, com o patch gpu-oom"; veredito "$OUT/morte-silenciosa" "$OUT/gpu-oom"
    } > "$OUT/cruzado.txt" 2>&1
    casos=$((casos + 1))
    compara cruzado "$OUT/cruzado.txt" "$T/cruzado.esperado.txt" || falhas=$((falhas + 1))
fi
# B1 (plano da sessao automatica, parte B, 2026-11-15): o analista so com as regras. Um resumo sem linha de falha da
# NO_FAILURE sem modelo, um resumo que nenhuma regra classifica da UNCLASSIFIED, e o melhorias.py escreve uma entrada
# para uma regra nova. Um claude e um opencode falsos e o registro do oc.py (SNX_OC_CHAMADAS) contam as chamadas
casos=$((casos + 1))
b1=$OUT/b1; mkdir -p "$b1/bin" "$b1/nf" "$b1/uc/rodadas/r1"
for b in claude opencode; do printf '#!/bin/sh\necho %s >> "%s/chamou"\n' "$b" "$b1" > "$b1/bin/$b"; chmod +x "$b1/bin/$b"; done
printf '{"outcome": "no failure logged", "signature": "no failure logged"}\n' > "$b1/nf/scan.json"
printf '{"outcome": "guest abort", "signature": "nn::x abort at 0x10"}\n' > "$b1/uc/rodadas/r1/scan.json"
{   for s in "$b1/nf/scan.json" "$b1/uc/rodadas/r1/scan.json"; do
        PATH=$b1/bin:$PATH SNX_OC_CHAMADAS=$b1/ch python3 -I "$HERE/classify.py" regras "$s" | python3 -I -c '
import json, sys
a = json.loads(sys.stdin.readline())["answer"]
print("%s: %s" % (a["category"], a["evidence"][0]))
'
    done
    printf '{"category": "UNCLASSIFIED", "evidence": ["nn::x abort at 0x10"]}\n' > "$b1/uc/rodadas/r1/analysis.json"
    SNX_MELHORIAS_VEZES=1 SNX_MELHORIAS_TETO=0 SNX_MELHORIAS_MODELO=nenhum python3 -I "$HERE/melhorias.py" "$b1/uc/rodadas/r1" "$b1/uc/MELHORIAS.md" "$b1/uc/rodadas" |
        sed -E 's/^M[0-9]+ /MNNN /'
    grep -c 'arquivo: classify.py' "$b1/uc/MELHORIAS.md"
    echo "chamadas de modelo: $(cat "$b1/chamou" "$b1/ch" 2> /dev/null | wc -l | tr -d ' ')"
} > "$OUT/b1.txt" 2>&1
printf '%s\n' "NO_FAILURE: no failure logged" "UNCLASSIFIED: nn::x abort at 0x10" \
    "MNNN (regra analista): nenhuma regra do classify.py classificou a falha: nn::x abort at 0x10" "1" "chamadas de modelo: 0" \
    > "$OUT/b1.esperado"
compara analista-so-regras "$OUT/b1.txt" "$OUT/b1.esperado" || falhas=$((falhas + 1))
# o veredito pela medida (2026-11-03): o pico do footprint nos 10 s antes da morte da base, numa run e em 3 runs (2 de 3)
if [ -d "$T/rodada-medida" ]; then
    casos=$((casos + 1))
    for n in base menos menos-2 mais pouco cena-base cena-vive cena-vive-2 cena-curta; do
        mkdir -p "$OUT/md/$n"; cp "$T/rodada-medida/$n/scan.json" "$OUT/md/$n/"
        cp "$T/rodada-medida/$n/jogo-sintetico.txt" "$OUT/md/$n/jogo.log"
    done
    {   echo "== numa run, 250 MiB a menos"; veredito "$OUT/md/base" "$OUT/md/menos"
        echo "== numa run, 200 MiB a mais"; veredito "$OUT/md/base" "$OUT/md/mais"
        echo "== numa run, 30 MiB a menos"; veredito "$OUT/md/base" "$OUT/md/pouco"
        echo "== numa run, 250 MiB a menos, para quem nao roda mais 2 vezes (sem SNX_REPETE)"; SNX_REPETE="" veredito "$OUT/md/base" "$OUT/md/menos"
        echo "== 3 runs, 2 com 100 MiB a menos"
        SNX_TEMPOS_EXTRA="79.5 80.5" SNX_LOGS_EXTRA="$OUT/md/menos-2/jogo.log $OUT/md/pouco/jogo.log" veredito "$OUT/md/base" "$OUT/md/menos"
        echo "== 3 runs, so 1 com 100 MiB a menos"
        SNX_TEMPOS_EXTRA="80.5 ?" SNX_LOGS_EXTRA="$OUT/md/pouco/jogo.log ?" veredito "$OUT/md/base" "$OUT/md/menos"
        echo "== a cena (2026-11-04): numa run, o jogo vive 16 s a mais depois de 3000 MiB"; veredito "$OUT/md/cena-base" "$OUT/md/cena-vive"
        echo "== a cena: 3 runs, 2 vivem 10 s a mais"
        SNX_TEMPOS_EXTRA="88.5 75.0" SNX_LOGS_EXTRA="$OUT/md/cena-vive-2/jogo.log $OUT/md/cena-curta/jogo.log" veredito "$OUT/md/cena-base" "$OUT/md/cena-vive"
        echo "== a cena: 3 runs, so 1 vive mais"
        SNX_TEMPOS_EXTRA="75.0 75.0" SNX_LOGS_EXTRA="$OUT/md/cena-curta/jogo.log $OUT/md/cena-curta/jogo.log" veredito "$OUT/md/cena-base" "$OUT/md/cena-vive"
        echo "== uma_run pede mais 2 runs"
        for v in "MELHOROU: o pico do footprint caiu de 1 para 2 MiB (-1 MiB) nos 10 s antes da morte da base, numa run: x" \
                 "MELHOROU: o pico do footprint caiu 100 MiB ou mais em 2 de 3 runs (x): x" "MUDOU: a mesma falha bem mais tarde (1 s contra 2 s): x" \
                 "MUDOU: na cena, 18.5 s contra 2.5 s da base, numa run: x"; do
            printf '%s: %s\n' "$(printf '%s\n' "$v" | uma_run && echo sim || echo nao)" "${v:0:60}"
        done
    } 2>&1 | sed "s#$OUT/#OUT/#g" > "$OUT/medida.txt"
    compara medida "$OUT/medida.txt" "$T/medida.esperado.txt" || falhas=$((falhas + 1))
fi
# os blocos de texto velho e novo dos geradores (gen_patch.py, 2026-11-03), sem modelo: o diff que sai deles aplica, o
# ```diff e o substituto, e um bloco que nao esta no arquivo nao da patch
if [ -d "$T/rodada-blocos" ]; then
    casos=$((casos + 1))
    B=$T/rodada-blocos
    {   for r in blocos diff errada nova; do
            rm -rf "$OUT/bl"; mkdir -p "$OUT/bl/run"; cp -R "$B/src" "$OUT/bl/src"; git -C "$OUT/bl" init -q
            cp "$B/scan.json" "$B/analysis.json" "$OUT/bl/run/"
            echo "== resposta $r"
            SNX_GEN_RESPOSTA=$B/resposta-$r.txt python3 -I -B "$HERE/gen_patch.py" nenhum "$OUT/bl/run" "$OUT/bl" src/nx/ring.c 2>&1 | grep -v '^$'
            if [ -s "$OUT/bl/run/patch.diff" ]; then
                cat "$OUT/bl/run/patch.diff"
                git -C "$OUT/bl" apply --check --recount "$OUT/bl/run/patch.diff" && echo "aplica: sim"
            fi
        done
    } > "$OUT/blocos.txt" 2>&1
    compara blocos "$OUT/blocos.txt" "$T/blocos.esperado.txt" || falhas=$((falhas + 1))
fi
# o modo feature (feature.py, 2026-11-03), sem modelo: a feature seguinte, o desenho, os passos, o prompt e o estado
if [ -d "$T/rodada-feature" ]; then
    casos=$((casos + 1))
    F=$OUT/ft; rm -rf "$F"; mkdir -p "$F/features" "$F/run"
    cp "$HERE/feature.py" "$HERE/memoria.py" "$F/"; mkdir -p "$F/feature"; cp "$HERE/feature/"*.py "$F/feature/"; cp "$T/rodada-feature/TESTE.txt" "$F/features/"
    {   fp() { SNX_FEATURE_RESPOSTA=$T/rodada-feature/desenho.txt python3 -I "$F/feature.py" "$@"; echo "saida: $?"; }
        echo "== proxima"; fp proxima TESTE
        echo "== desenho"; fp desenho 901 TESTE "$F/run" "$T/rodada-blocos"
        echo "== passo"; fp passo 901 "$T/rodada-blocos"
        echo "== prompt do passo 1, com o erro"; echo "error: x" > "$F/erro.txt"; fp prompt 901 1 "$F/erro.txt" > "$F/p.txt"; head -6 "$F/p.txt"; tail -4 "$F/p.txt"
        echo "== passo 1 feito, passo 2"; fp marca 901 ok 1 m5; fp passo 901 "$T/rodada-blocos"
        echo "== passo 2 feito, nenhum passo"; fp marca 901 ok 2 m6; fp passo 901 "$T/rodada-blocos"
        echo "== o jogo sem veredito, a feature continua"; fp marca 901 jogo "sem veredito do jogo"; fp proxima TESTE
        echo "== IGUAL: a feature seguinte"; fp marca 901 jogo "IGUAL: a mesma falha"; fp proxima TESTE
        echo "== o estado"; sed -E 's/^- [0-9-]+ [0-9:]+ /- DATA /' "$F/features/estado/901.md" | sed -n '1,7p;/## historico/,$p'
    } > "$OUT/feature.txt" 2>&1
    compara feature "$OUT/feature.txt" "$T/feature.esperado.txt" || falhas=$((falhas + 1))
fi
# as teorias da opcao 7 (teorias.py, 2026-11-05), sem jogo: a lista, os campos, as medidas de um log e o relatorio
if [ -d "$T/rodada-teorias" ]; then
    casos=$((casos + 1))
    R=$T/rodada-teorias TD=$OUT/teo; rm -rf "$TD"; mkdir -p "$TD/run" "$TD/res"
    {   tp() { SNX_TEORIAS=$R/teorias SNX_SETTINGS=$R/settings.txt python3 -I -B "$HERE/teorias.py" "$@"; echo "saida: $?"; }
        echo "== lista"; tp lista 2>&1 | sed "s|$R/||"
        echo "== le boa"; tp le boa
        echo "== le chave-ruim"; tp le chave-ruim 2>&1
        echo "== teste (o tipo app)"; tp teste 2>&1
        echo "== medidas, desempenho 1 (sem os 30 s do comeco)"
        cp "$R/run-sintetico.txt" "$TD/run/game.log"; cp "$R/run-sintetico.scan.json" "$TD/run/game.scan.json"
        tp medidas "$TD/run" 1; cat "$TD/run/medidas.json"; echo
        echo "== medidas, desempenho 0"; tp medidas "$TD/run" 0; python3 -I -c 'import json,sys;print(json.load(open(sys.argv[1]))["fps"])' "$TD/run/medidas.json"
        echo "== relatorio"
        cp "$R/teorias/boa.txt" "$TD/res/teoria.txt"
        mk() { mkdir -p "$TD/res/$1/$2"; printf '%s\n' "$3" > "$TD/res/$1/$2/medidas.json"; }
        mk v0-opt_2 r1 '{"fps": 40.0, "footprint_pico_mib": 2000, "falha": null}'
        mk v0-opt_2 r2 '{"fps": 41.0, "footprint_pico_mib": 2010, "falha": null}'
        mk v0-opt_2 r3 '{"fps": 42.0, "footprint_pico_mib": 2020, "falha": null}'
        mk v1-opt_s_resolution_0.5 r1 '{"fps": 50.0, "footprint_pico_mib": 2015, "falha": null}'
        mk v1-opt_s_resolution_0.5 r2 '{"fps": 51.0, "footprint_pico_mib": null, "falha": null}'
        mk v1-opt_s_resolution_0.5 r3 '{"fps": 52.0, "footprint_pico_mib": 2025, "falha": {"outcome": "fatal", "signature": "x", "t": 41}}'
        mk v1-opt_s_resolution_0.5 r4 '{"fps": null, "footprint_pico_mib": 2030, "falha": null}'
        mk v2-opt_z r1 '{"fps": 60.0, "footprint_pico_mib": 2500, "falha": null}'
        mk v2-opt_z r2 '{}'
        mk v2-opt_z r3 '{"fps": 61.0, "footprint_pico_mib": 2510, "falha": null}'
        echo '{"recompile_s": 600, "tamanho_mib": 210.5}' > "$TD/res/v1-opt_s_resolution_0.5/variante.json"
        tp relatorio "$TD/res" | sed "s|$TD/||"; cat "$TD/res/RELATORIO.md"
    } > "$OUT/teorias.txt" 2>&1
    compara teorias "$OUT/teorias.txt" "$T/teorias.esperado.txt" || falhas=$((falhas + 1))
fi
# a passada de uma teoria no Mac (etapas/teoria.sh, 2026-11-05), sem jogo: o recompile e o jogo sao stubs. Confere as
# corridas alternadas, as chaves de cada variante, o codigo da base de volta no fim, e de volta depois de um kill -9
if [ -d "$T/rodada-teoria-mac" ]; then
    casos=$((casos + 1))
    TM=$OUT/tm; rm -rf "$TM"; mkdir -p "$TM/here/testes" "$TM/home/Documents/ScarletNX/lab/iphone/runs" "$TM/tools/src/common/cpu/aarch64" "$TM/data/recompiled/G"
    ln -s "$HERE/teorias.py" "$TM/here/teorias.py"; cp -R "$T/rodada-teoria-mac/teorias" "$TM/here/teorias"; mkdir -p "$TM/here/teorias"; cp "$HERE/teorias/"*.py "$TM/here/teorias/"
    echo '#define SNX_ABI 17' > "$TM/tools/src/common/cpu/aarch64/cpu.h"
    echo base > "$TM/data/recompiled/G/G_code.so"; echo 17 > "$TM/data/recompiled/G/G.abi"
    printf '#!/bin/bash\nd=$DATA/recompiled/$1; shift; echo "variante $*" > "$d/${d##*/}_code.so"\n' > "$TM/here/recompila-mac.sh"
    printf '#!/bin/bash\necho "{\\"outcome\\": \\"no failure logged\\"}"\n' > "$TM/scan.sh"
    chmod +x "$TM/here/recompila-mac.sh" "$TM/scan.sh"
    (   eval "$(awk '/^(etapa_teoria|_teo_[a-z_]+|teo_restaura|teo_ini_ios|teo_lc_solta|ultima_run)\(\) *\{/,/^}/' "$HERE/etapas/teoria.sh" "$HERE/etapas/teoria-parte2.sh" "$HERE/lib/historico.sh" "$HERE/lib/historico-final.sh")"
        export DATA=$TM/data SNX_TEO_CARGA=0
        HERE=$TM/here HOME=$TM/home TOOLS=$TM/tools SCAN_BIN=$TM/scan.sh TARGET=macos L=$TM/home/Documents/ScarletNX/lab
        TEO_MAC_MARCA=$HERE/testes/.teoria-mac TEO_IOS_MARCA=$HERE/testes/.teoria-ios
        game_id() { echo "$1"; }; is_sw2() { return 1; }; wait_machine_free() { :; }; antes_de_pesar() { :; }
        info() { :; }; aviso() { echo "aviso: $*"; }; erro() { echo "erro: $*"; }
        N=0
        jogar_local() {   # uma corrida: o codigo e as chaves que ela recebeu, e um fps que depende deles
            local d c fps=40; N=$((N + 1)); d=$HOME/Documents/ScarletNX/lab/iphone/runs/$RANDOM$RANDOM-mac; mkdir -p "$d"; sleep 1
            c=$(cat "$DATA/recompiled/$1/$1_code.so"); case "$c $*" in *opt=s* | *resolution=0.5*) fps=60 ;; esac
            echo "corrida $N: codigo [$c] args [${*:4}]"
            printf '[  40.00] perf: %s frames a second over 5.0 s (1 shown in all)\n' "$fps" > "$d/game.log"
            [ "$N" = "${MATA_NA:-0}" ] && sh -c 'kill -9 $PPID'
            return 0
        }
        echo "== recompile, 2 variantes x 3 corridas"
        ( etapa_teoria rec G "$TM/res-rec" ) | sed "s|$TM/||g"
        echo "o codigo da base no fim: $(cat "$DATA/recompiled/G/G_code.so"), marca: $([ -e "$TEO_MAC_MARCA" ] && echo sim || echo nao)"
        sed -n '/^| `/p' "$TM/res-rec/RELATORIO.md"
        echo "== ini, desempenho 1"
        ( etapa_teoria ini G "$TM/res-ini" ) | sed "s|$TM/||g"
        sed -n '/^| `/p' "$TM/res-ini/RELATORIO.md"
        echo "== kill -9 na corrida 2"
        N=0; ( ( MATA_NA=2; etapa_teoria rec G "$TM/res-kill" ) | sed "s|$TM/||g" ) 2>/dev/null
        echo "depois do kill: codigo [$(cat "$DATA/recompiled/G/G_code.so")], marca: $([ -e "$TEO_MAC_MARCA" ] && echo sim || echo nao)"
        teo_restaura
        echo "depois de teo_restaura (pendencias): codigo [$(cat "$DATA/recompiled/G/G_code.so")], marca: $([ -e "$TEO_MAC_MARCA" ] && echo sim || echo nao), restos: $(ls "$DATA/recompiled" | tr '\n' ' ')"
    ) > "$OUT/teoria-mac.txt" 2>&1
    # the recompile seconds of a table row (column 8) depend on the clock: N in place of the number
    awk -F' [|] ' 'BEGIN{OFS=" | "} /^[|] `/ && NF >= 10 && $8 ~ /^[0-9]+$/ {$8="N"} {print}' "$OUT/teoria-mac.txt" > "$OUT/teoria-mac.n" && mv "$OUT/teoria-mac.n" "$OUT/teoria-mac.txt"
    compara teoria-mac "$OUT/teoria-mac.txt" "$T/teoria-mac.esperado.txt" || falhas=$((falhas + 1))
fi
# a passada de uma teoria tipo app no iPhone (etapas/teoria.sh, 2026-11-06), sem iPhone: o xcrun, o afcclient, o
# phone_put, o phone_get e o jogo sao stubs. Confere a ordem de ida e volta, as instalacoes, o caminho do hospede do
# LiveContainer so nas corridas dele, o app da base de volta no fim, e de volta depois de um kill -9

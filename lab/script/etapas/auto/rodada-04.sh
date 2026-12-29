# etapas/auto/rodada-04.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        if [ "$obj" = aviso ]; then
            alvo_aviso "$RUN/scan.json" > "$RUN/alvo.txt"
            [ -s "$RUN/avisos-do-device.txt" ] &&
                rel "objetivo: $(grep -c . "$RUN/avisos-do-device.txt") aviso(s) que o device explica ficam de fora (avisos-do-device.txt, probe _vkcaps)"
            # a linha do log que tem o alvo descreve o aviso (o alvo sozinho pode ser um hash, como o de uma macro do
            # MME, 2026-10-29). O alvo continua o texto que a etapa 9 confere
            # um alvo "area kind what" (what curto): a primeira linha com kind e what como palavras
            python3 -I - "$RUN/alvo.txt" "$RUN/jogo.log" > "$RUN/alvo-linha.txt" <<'PY'
import re, sys
alvo = open(sys.argv[1]).read().strip()
parts = alvo.split()
# an empty goal is in every line: on 2026-11-13 it made the first line of the log the goal of 9 rounds
lines = [] if not alvo else open(sys.argv[2], encoding="utf-8", errors="replace").readlines()
for l in lines:
    hit = alvo in l if len(parts) != 3 or len(parts[2]) >= 6 else \
        re.search(r"\b%s\b.*\b%s\b" % (re.escape(parts[1]), re.escape(parts[2])), l)
    if hit:
        print(re.sub(r"^\[[^]]*\] *", "", l.rstrip("\n")))
        break
else:
    # the goal is the label of the summary, and no line has it (rodadas-switch2/2026-11-06_202140: "gpu texture format 0",
    # and game.log:222 is "vulkan: unsupported texture format 0, ..."). The raw line with the most words of the goal,
    # without the area word and the bare numbers, at least half of them, the first on a tie
    words = set(w.lower() for w in parts[1:] if not re.fullmatch(r"[0-9]+", w))
    best, top = None, 0
    for l in lines:
        n = len(words & set(re.findall(r"\w+", l.lower())))
        if n > top:
            best, top = l, n
    if words and best is not None and top * 2 >= len(words):
        print(re.sub(r"^\[[^]]*\] *", "", best.rstrip("\n")))
PY
            # an empty warning is no goal (2026-11-02, pass 10: a whole level of generators on 'o aviso ""')
            if [ ! -s "$RUN/alvo-linha.txt" ] && [ -z "$(tr -d '[:space:]' < "$RUN/alvo.txt" 2>/dev/null)" ]; then
                rel "PAROU: o objetivo e um aviso vazio (alvo.txt): a etapa 2 nao achou falha nem aviso"
                exit 1
            fi
            # quantas vezes o aviso aparece no game.log da etapa 1 (jogo.log), com o mesmo teste do alvo-linha.txt. Com 0,
            # o aviso sumiu, e a rodada acaba sem o planejador e os geradores. Sem numero (o python falhou), a rodada segue
            local aviso_n
            aviso_n=$(python3 -I - "$RUN/alvo.txt" "$RUN/jogo.log" <<'PY'
import re, sys
alvo = open(sys.argv[1]).read().strip()
parts = alvo.split()
n = 0
lines = open(sys.argv[2], encoding="utf-8", errors="replace").readlines()
for l in lines:
    if (alvo in l) if len(parts) != 3 or len(parts[2]) >= 6 else \
            re.search(r"\b%s\b.*\b%s\b" % (re.escape(parts[1]), re.escape(parts[2])), l):
        n += 1
# the same fallback as alvo-linha.txt: with no line of the label, the lines with the most words of the goal (at least
# half). Without it, "gpu texture format 0" gave 0, and the round ended with "aviso sumiu" before the planner
if n == 0 and alvo:
    words = set(w.lower() for w in parts[1:] if not re.fullmatch(r"[0-9]+", w))
    sc = [len(words & set(re.findall(r"\w+", l.lower()))) for l in lines]
    top = max(sc) if sc else 0
    if words and top and top * 2 >= len(words):
        n = sc.count(top)
print(n)
PY
)
            if [ "$aviso_n" = 0 ]; then
                rel "FIM: aviso sumiu. O aviso \"$(cat "$RUN/alvo.txt")\" nao aparece no game.log desta run (jogo.log)."; exit 0
            fi
            rel "objetivo ($TARGET): o aviso \"$( { [ -s "$RUN/alvo-linha.txt" ] && cat "$RUN/alvo-linha.txt"; } || cat "$RUN/alvo.txt")\" tem de sumir (${aviso_n:-?} vez(es) no game.log desta run)"
        elif [ "$obj" = fps ]; then
            # tempos.tsv:2259: a etapa 2 levou 67 s, e a mediana das ultimas 20 e 2 s. O painel 3 so abre depois desta
            # execucao de 60 s sem limite de fps, entao o tempo dela conta na etapa 2. Uma linha no relatorio diz isso
            local tfps fpsm fpsd qa piso
            tfps=$(date +%s)
            # a base com a probe _frame-time, que conta as quedas (plano explora-60fps 1.3): sem ela, a medida nao vale. No
            # iPhone, o app da base ja tem os patches de lab (instala_base_ios), e uma base sem a probe da PAROU abaixo
            if [ "$TARGET" != ios ] && ! fps_base_build; then
                local falhou_fps
                falhou_fps=$(sed -n 's/^FALHOU: //p' "$RUN/build-fps.txt" 2>/dev/null | tail -1)
                limpa_teste
                rel "PAROU: a base com a probe _frame-time nao montou ou nao compilou${falhou_fps:+ ($falhou_fps)} ($RUN/build-fps.txt): as runs do fps nao contam as quedas"; exit 1
            fi
            piso=$(fps_piso "$gid")
            # 3 runs de 600 s com o roteiro do jogo, a resolution 1 e o teto do alvo (jogar_mac troca o --fps_limit=0),
            # sem capturas (plano explora-60fps 1.2 e 1.4). Cada lado do veredito leva a mediana das quedas e da media
            fps_runs "$RUN/fps-base" "$piso" 'fps_jogo "$gid" "$TESTE"'
            [ "$TARGET" != ios ] && limpa_teste
            fpsm=$FPS_MEDIA qa=$FPS_QUEDAS
            fpsd=$(python3 -I -c 'import math,sys; v=[float(x) for x in sys.argv[1:]]; m=sum(v)/len(v) if v else 0; print("%.2f" % (math.sqrt(sum((x-m)**2 for x in v)/len(v)) if len(v)>1 else 0.0))' $FPS_MEDIAS)
            tfps=$(( $(date +%s) - tfps ))
            rel "2f. a medicao do fps sem patch levou $tfps s (o build da base com a probe e 3 execucoes do jogo de 600 s): o tempo conta na etapa 2"
            rel "2f. quedas abaixo de $piso fps depois dos 60 s, em cada run da base: ${FPS_QUEDAS_RUNS:-nenhuma linha da probe} (fps-base-quedas.txt)"
            if [ -z "$qa" ]; then
                rel "PAROU: nenhuma run da base tem uma linha da probe _frame-time: o fps nao tem medida (fps-base-*.log)"; exit 1
            fi
            printf '%s\n' "$fpsm" > "$RUN/fps-antes.txt"
            printf '%s\n' "$fpsd" > "$RUN/fps-desvio.txt"
            printf '%s\n' "$qa" > "$RUN/fps-quedas-antes.txt"
            # o resumo das quedas para o planejador e os geradores (plan.py, gen_patch.py): o segundo, o tamanho e o frame
            # mais lento de cada queda, com as esperas dele
            { printf 'The base has a median of %s drops (seconds under the floor of %s fps) in 3 runs of 600 s at resolution 1, after the first 60 s. The mean is %s fps. The drops of the base runs, with the slowest frame of each window and its waits:\n' "$qa" "$piso" "$fpsm"
              grep -v '^==' "$RUN/fps-base-quedas.txt" 2>/dev/null | head -12; } > "$RUN/fps-quedas-resumo.txt"
            # uma base sem queda cumpre o objetivo fps (plano explora-60fps 1.4): no exploratorio, a passada segue para a imagem
            if [ "$qa" = 0 ]; then
                [ -n "${SNX_EXPLORA:-}" ] && { fps_feito "$gid" "a base nao tem queda abaixo de $piso fps (media $fpsm fps)"; exit 3; }   # a rodada seguinte: fim
                rel "FIM: a base nao tem queda abaixo de $piso fps em 600 s (media $fpsm fps)."; exit 0
            fi
            rel "objetivo ($TARGET): menos quedas abaixo de $piso fps (mediana $qa, media $fpsm fps, desvio $fpsd, sem o patch, no teto do alvo)"
        elif python3 -I -c "import json,sys;sys.exit(json.load(open(sys.argv[1])).get('outcome')!='no failure logged')" "$RUN/scan.json"; then
            rel "FIM: o log nao tem falha. Nada a corrigir."; exit 0
        fi
        painel 3 "as regras do classify.py classificam o que o log mostra"
        local cat
        if [ "$obj" = aviso ] && python3 -I -c "import json,sys;sys.exit(0 if json.load(open(sys.argv[1])).get('outcome')=='no failure logged' else 1)" "$RUN/scan.json"; then
            python3 -I -c "import json,sys;json.dump({'category':'NO_FAILURE','model':'skip','seconds':0,'votes':{'NO_FAILURE':0},'agree':0,'answered':0},open(sys.argv[1],'w'),ensure_ascii=False,indent=1)" "$RUN/analysis.json"
            rel "3. analista pulado (objetivo é aviso)"
            cat=NO_FAILURE
        else
            etapa_analista
            novo analysis.json || { rel "PAROU: o analista nao respondeu"; exit 1; }
            cat=$(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(d['category'])" "$RUN/analysis.json")
            rel "3. analista: $cat ($(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print('%s de %s modelos' % (d.get('agree','?'), d.get('answered','?')))" "$RUN/analysis.json"))"
        fi
        # 3i (Fernando, 2026-11-04): as issues do GitHub parecidas com a falha (issues.py, a busca e local) vao como
        # dica para o planejador e o gerador desta rodada, depois das dicas de antes (SNX_DICAS). SNX_ISSUES=0 desliga
        if [ "${SNX_ISSUES:-1}" != 0 ]; then
            local iss
            iss=$(python3 -I "$HERE/issues.py" "$RUN" "$RUN/issues.md" "$TARGET" 2>> "$RUN/issues.err")
            if [ -s "$RUN/issues.md" ]; then
                { [ -n "${SNX_DICAS:-}" ] && [ -s "$SNX_DICAS" ] && { cat "$SNX_DICAS"; printf '\n'; }; cat "$RUN/issues.md"; } > "$RUN/dicas.md"
                export SNX_DICAS=$RUN/dicas.md
                rel "3i. issues parecidas, como dica: $iss"
            else
                rel "3i. nenhuma issue parecida com a falha$([ -s "$RUN/issues.err" ] && echo " ($(tail -1 "$RUN/issues.err" | cut -c1-100))")"
            fi
        fi
        # 3e: as chaves de ini de experimentos/<categoria>.txt, uma execucao do jogo sem patch para cada uma, antes dos
        # geradores (2026-11-02). Os resultados vao para o diario da falha e para os fatos do planejador
        if [ "$obj" = falha ] && [ -s "$HERE/experimentos/$cat.txt" ]; then
            painel 3 "os experimentos de ini de experimentos/$cat.txt, uma execucao do jogo sem patch para cada chave"
            experimentos_da_falha "$cat" "$gid"
            rc=$?
            if [ $rc -eq 1 ]; then
                rel "PAROU: o ini do jogo no iPhone nao voltou ao de antes"
                exit 1
            fi
        fi
        # a rodada de feature (2026-11-03): uma morte por memoria que os experimentos e um nivel de geradores nao mudaram
        # precisa de mais memoria livre, e um patch pequeno nao da isso. Uma feature de features/<categoria>.txt toma o
        # lugar das etapas 4 a 6 (rodada_feature). SNX_FEATURES=0 desliga. Uma feature com o estado "passos" (de uma
        # passada de antes) faz a rodada ser de feature ja, sem esperar uma rodada sem mudanca (feature_em_andamento)
        # O objetivo fps usa features/FPS.txt (M081, 2026-11-04): uma rodada de geradores que nao subiu o fps passa para a
        # feature seguinte da lista, como numa morte por memoria
        FEAT_DIFF="" FEAT_ISSUE=""
        local fcat=""
        if [ "$obj" = falha ] && { [ "$cat" = GPU_OOM ] || [ "$cat" = KILLED_BY_SYSTEM ]; }; then fcat=$cat
        elif [ "$obj" = fps ]; then fcat=FPS; fi
        if [ -n "$fcat" ] && [ "${SNX_FEATURES:-1}" != 0 ] && [ "$TARGET" != sim ] && [ -s "$HERE/features/$fcat.txt" ] &&
            { [ "${falhas:-0}" -ge 1 ] || feature_em_andamento "$fcat"; }; then
            rodada_feature "$fcat"
            case $? in
            0) ;;
            4)  # o passo que falhou e o seguinte aos feitos, a causa e a 1a linha do erro dele (rodada_feature) e a
                # contagem e a "falhas do passo" de feature.py marca falhou (rodadas-ios/2026-11-05_070015/relatorio.md:14)
                local fe=$HERE/features/estado/$FEAT_ISSUE fn ff fc
                fn=$(sed -n 's/^- passos feitos: *//p' "$fe.md" 2>/dev/null | head -1); fn=$(( ${fn:-0} + 1 ))
                ff=$(sed -n 's/^- falhas do passo: *//p' "$fe.md" 2>/dev/null | head -1)
                fc=$(grep -m1 'error:' "$fe-erro-$fn.txt" 2>/dev/null | cut -c1-120); fc=${fc:-$(head -1 "$fe-erro-$fn.txt" 2>/dev/null | cut -c1-120)}
                if [ -n "$fc" ]; then
                    rel "PROXIMA: o passo $fn de $(grep -c '^STEP ' "$fe.md" 2>/dev/null) da feature #$FEAT_ISSUE FALHOU ($fc), ${ff:-?} vez(es) ate agora (features/estado/$FEAT_ISSUE.md). Log do build do passo: $RUN/feature-build-$fn-*.txt. A rodada seguinte tenta o passo $fn de novo."
                else
                    rel "PROXIMA: a feature #$FEAT_ISSUE ainda nao tem todos os passos ($(( ${fn:-1} - 1 )) de $(grep -c '^STEP ' "$fe.md" 2>/dev/null) passos feitos, features/estado/$FEAT_ISSUE.md). A rodada seguinte continua. Faltam: $(awk -v f="${fn:-1}" '/^STEP [0-9]+:/{n=$2; sub(":","",n); if (n+0>=f+0) printf "%s; ", substr($0,1,90)}' "$fe.md" 2>/dev/null)"
                fi
                exit 4 ;;
            *) FEAT_DIFF="" FEAT_ISSUE="" ;;
            esac
        fi

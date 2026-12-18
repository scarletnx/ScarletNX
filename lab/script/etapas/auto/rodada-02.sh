# etapas/auto/rodada-02.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
            T0=0   # o que a rodada ja tem vale como novo
            rel "recomeco na etapa 7 (AUTO_FROM=7), com os valores e a investigacao desta rodada"
            cat=$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1]))['category'])" "$RUN/analysis.json")
            # o que o ramo de baixo define, e que o fim da rodada le sob set -u: o objetivo da rodada, e o id e os
            # desistidos que historico (lib/historico.sh) define
            local obj
            obj=$(cat "$RUN/objetivo.txt" 2>/dev/null || echo falha)
            idnow=$(grep -m1 -oE '0[14][0-9A-F]{11}000' "$RUN/jogo.log" | head -1)
            export DESISTIDOS=$HERE/desistidos/$idnow-$TARGET.txt

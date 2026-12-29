# etapas/auto/rodada-10.sh: parte de rodada.sh, carregada no mesmo lugar (M1253)
        # 7q: 3 geradores locais distintos sem patch e nenhum patch na rodada: a causa e o plano. O planejador revisa o
        # plano com essa nota, e os geradores rodam de novo nesta rodada com o plano revisto (uma vez so)
        if [ "$replano" = 1 ]; then
            replano=2
            { printf 'No generator could follow this plan. The first model of 3 generator families gave no patch for it:'
              for gn in $sem_patch; do printf ' %s' "${MODELOS_NOME[$((gn - 1))]}"; done
              printf '.\nWrite a revised plan that a generator can follow: name the exact places and the exact change.\n'; } > "$RUN/replano.txt"
            rel "7q. $(set -- $sem_patch; echo $#) geradores sem patch e nenhum patch na rodada: o planejador revisa o plano (replano.txt), e as variantes restantes ficam de fora"
            export SNX_REVISAO=$RUN/replano.txt
            AUTO_PICK=1 etapa_plano
            unset SNX_REVISAO
            rel "7q. plano revisto: $(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(', '.join('%s:%d' % (x['file'].split('/')[-1], x['first']) for x in d.get('places',[])))" "$RUN/plano.json"). Os geradores rodam de novo com ele"
            geradores=$reais sem_patch=""
            nger=$(set -- $geradores; echo $#)
            continue
        fi
        break

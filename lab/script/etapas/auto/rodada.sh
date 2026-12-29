# etapas/auto/rodada.sh: fase da etapa_auto (M1253)
    # Ctrl+Esc (M544): um pedido de parada, de qualquer nivel, vale no fim da rodada. Antes da rodada 1, RUN ainda e a
    # rodada de outra passada: so a mensagem
    if parar_pedido; then
        if [ $volta -gt 1 ]; then rel "PAROU: Ctrl+Esc, no fim da rodada $((volta - 1))."; else info "Ctrl+Esc: parado antes da rodada 1."; fi
        break
    fi
    info "== rodada automatica $volta$([ "$maxv" -lt 1000000 ] && echo " de $maxv") =="   # sem teto: so o numero
    # as probes mudaram depois do app da base (o hash de probes_hash): a base de novo antes da rodada. Em 2026-11-02 a
    # rodada 3 nao teve a probe nova, porque o app da base era mais velho que ela
    BASE_NOVA=""
    TEMPOS0=$(wc -l < "$HERE/tempos.tsv" 2>/dev/null | tr -d ' ')   # para a regra da etapa lenta do melhorias.py
    # the app of a refused patch stays on the phone after its round, and the etapa 1 of the next round ran it as the
    # base (2026-11-02 night: the "before" of round 2 was the device lost of a refused patch). The base again
    local por=""
    if [ "$TARGET" = ios ] && [ $volta -gt 1 ]; then
        [ "$(probes_hash)" != "$(cat "$RODADAS/.probes-base" 2>/dev/null)" ] && por="as probes mudaram"
        [ "$(cat "$RODADAS/.app-ios" 2>/dev/null)" != base ] && por="${por:+$por, e }o app do iPhone era o de um teste"
    fi
    if [ -n "$por" ]; then
        info "Antes da rodada $volta: $por. Instalando a base de novo..."
        if instala_base_ios "$SRC" "$acum"; then
            BASE_NOVA="o app da base foi refeito antes desta rodada, porque $por (probes $(cat "$RODADAS/.probes-base"))"
        else
            erro "O app da base nao instalou de novo antes da rodada $volta ($por): $RODADAS/base-instalada.txt."
            rel "PAROU: antes da rodada $volta, $por, e o app da base nao instalou de novo. confira $RODADAS/base-instalada.txt e tente de novo."
            pausa; return 1
        fi
    fi
    # an experiment that a stop cut leaves its key in the game ini, and the etapa 1 ran with it (2026-11-03: a stop of
    # the night loop left vk_descriptors=1). The ini of before goes back first
    [ "$TARGET" = ios ] && { exp_restaura || aviso "O ini de um experimento cortado nao voltou ao iPhone ($RODADAS/.exp-ini)."; }
    # Fernando, 2026-10-30: depois de 3 rodadas seguidas que nao mudaram a falha, um modelo gratis do opencode confere o
    # que os modelos locais fizeram (o plano e cada patch). Os modelos locais continuam escrevendo o plano e o codigo
    # Fernando, 2026-10-30 (substitui a conferencia depois de 3 rodadas): a escala dos geradores. Nivel 1: qwen3.8, gpt-oss
# e qwen3.6 locais (um modelo online gratis responde antes, auto.sh:204). Nivel 2: nemotron-3-ultra, kimi-k3 e qwen-3.8-max.
# Nivel 3: o Claude Opus. Depois o ciclo recomeca. Uma rodada que muda a falha volta ao nivel 1
# Desde 2026-11-15 (o plano da sessao automatica, decisao D1): nivel 1 os online, nivel 2 os locais, nivel 3 o Sonnet e
# depois o Opus (geradores_do_nivel, lib/experimentos.sh)
    # Fernando, 2026-10-31: o revisor confere o plano e cada patch em toda rodada, no mesmo nivel dos geradores. Desde
    # 2026-11-15 a mesma ordem dos geradores: 1 os gratis do opencode, 2 um modelo local de outra familia, 3 o Claude
    # Code, e nunca o modelo que escreveu o patch (validate_step.py, SNX_NIVEL)
    VALIDA_OC=1
    NIVEL=$((falhas % 3 + 1))
    # o nome de cada gerador vem da lista MODELOS_NOME, para a mensagem seguir geradores_do_nivel
    local gnomes="" gn
    for gn in $(geradores_do_nivel); do gnomes="${gnomes:+$gnomes, }${MODELOS_NOME[$((gn - 1))]}"; done
    case $NIVEL in
    1) info "== nivel 1: $gnomes ==" ;;
    2) info "== nivel 2, a rodada de antes nao mudou a falha: $gnomes. Um modelo online gratis responde antes, um diferente para cada tentativa (online-usados.txt). O local so roda se nenhum responder ==" ;;
    3) info "== nivel 3, duas rodadas sem mudanca: $gnomes ==" ;;
    esac
    (
        . "$HERE/etapas/auto/rodada-01.sh"
        if [ "${AUTO_FROM:-1}" -ge 7 ] && [ -n "$RUN" ] && [ -s "$RUN/valores.txt" ]; then
            . "$HERE/etapas/auto/rodada-02.sh"
        else
        . "$HERE/etapas/auto/rodada-03.sh"
        . "$HERE/etapas/auto/rodada-04.sh"
        if [ -z "$FEAT_DIFF" ]; then
        . "$HERE/etapas/auto/rodada-05.sh"
        . "$HERE/etapas/auto/rodada-06.sh"
        fi   # fim das etapas 4 a 6 (sem feature)
        fi   # fim das etapas 1 a 6 (AUTO_FROM)
        . "$HERE/etapas/auto/rodada-07.sh"
        while :; do
        for tentativa in $geradores; do
            . "$HERE/etapas/auto/rodada-08.sh"
            . "$HERE/etapas/auto/rodada-09.sh"
        done
        . "$HERE/etapas/auto/rodada-10.sh"
        done
        . "$HERE/etapas/auto/rodada-11.sh"
    )

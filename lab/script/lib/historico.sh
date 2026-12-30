# lib/historico.sh: probes, relatorio, painel (parte 1 de 5)
# lib/historico.sh: the panel, the history of the failure, the diary and the base app. snx-etapas.sh sources this file at this place, so its code runs in the same order as before the split
# (2026-11-04). It is not a program: run snx-etapas.sh.
# lista_probes CATEGORIA: os diagnosticos de probes/ cuja descricao cita a categoria
lista_probes() {
    local f out=""
    for f in "$HERE"/probes/*.patch; do
        case $(basename "$f") in _*) continue ;; esac
        grep -q "$1" "${f%.patch}.txt" 2>/dev/null && out="$out $(basename "$f" .patch)"
    done
    printf '%s' "$out"
}

# idx_probe NOME: o numero de NOME no menu da etapa 6 (os probes/*.patch sem "_" na frente, na ordem do nome). A 6b
# e a 6d escolhem a sua probe com ele: uma categoria sem probe nao tem o numero de uma probe dela (2026-10-30)
idx_probe() {
    local f i=0
    for f in "$HERE"/probes/*.patch; do
        case $(basename "$f") in _*) continue ;; esac
        i=$((i + 1))
        [ "$(basename "$f" .patch)" = "$1" ] && { printf '%s\n' "$i"; return 0; }
    done
    return 1
}

# registra_patch MODELO RESULTADO: cada patch que mudou a falha no jogo vai para $HERE/PATCHES.md (o que foi feito,
# por que, e o que mudou) e para $HERE/aceitos/ (o diff). Nada disso entra no git: a pessoa decide o que vira commit
registra_patch() {
    local modelo=$1 resultado=$2 n copia f
    # o mesmo patch de novo (uma passada nova parte do main sem ele) nao e um patch novo: em 2026-10-30 o ssl:s do
    # Silksong entrou duas vezes
    for f in "$HERE"/aceitos/*.diff; do
        [ -f "$f" ] || continue
        if [ "$(grep -E '^[-+][^-+]' "$f")" = "$(grep -E '^[-+][^-+]' "$RUN/patch.diff")" ]; then
            rel "o mesmo patch de $(basename "$f"): nao registro de novo"; return 0
        fi
    done
    n=$(ls "$HERE/aceitos" 2>/dev/null | grep -c '\.diff$')
    copia=$HERE/aceitos/$(date +%Y-%m-%d_%H%M)-$((n + 1)).diff
    cp "$RUN/patch.diff" "$copia"
    {
        printf '\n## %s, patch %d (%s)\n\n' "$(date '+%Y-%m-%d %H:%M')" $((n + 1)) "$modelo"
        printf -- '- Rodada: `%s`\n' "$RUN"
        printf -- '- Falha antes: %s\n' "$(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(d.get('signature') or d.get('outcome'))" "$RUN/scan.json")"
        printf -- '- Resultado no jogo com o patch: %s\n' "$resultado"
        printf -- '- Teste: %s\n' "$(head -1 "$RUN/teste.txt")"
        [ -s "$RUN/ctest-falhas.txt" ] && printf -- '- %s\n' "$(tr '\n' ' ' < "$RUN/ctest-falhas.txt")"
        printf -- '- Arquivos: %s\n' "$(grep -E '^\+\+\+ b/' "$RUN/patch.diff" | sed 's|^+++ b/||' | tr '\n' ' ')"
        printf -- '- Diff: `%s`\n\n' "$copia"
        printf 'O que o gerador explicou (o mecanismo e as suposicoes, como ele escreveu):\n\n'
        sed -n '/^```diff/q;p' "$RUN/patch-reply.md" | head -40 | sed 's/^/> /'
        printf '\n```diff\n'; cat "$RUN/patch.diff"; printf '```\n'
    } >> "$HERE/PATCHES.md"
    rel "registrado em PATCHES.md (patch $((n + 1)))"
}

# ---- etapa 0: tudo automatico. Roda 1 a 9 em sequencia, com os modelos que ganharam nos bancos de teste de
# 2026-10-29, e para sozinho numa trava (sem diagnostico para a categoria, valores que faltam, patch que nao aplica
# ou nao compila, teste que falha). Cada passo vai para relatorio.md da rodada.
# rel TEXTO: uma linha do relatorio, com a hora. Um PAROU diz tambem a etapa e quanto tempo a etapa levou ate parar
# (M1209, M1205: o relatorio de 2026-11-19 parava sem dizer qual etapa ficou presa)
rel() {
    local m="$*"
    case $m in
    PAROU*) if [[ "${PAINEL_ETAPA:-}" =~ ^[0-9]+$ ]] && [ -n "${PAINEL_T:-}" ]; then
            m="$m (etapa $PAINEL_ETAPA, ${PAINEL_NOMES[$PAINEL_ETAPA]:-?}, parou $(( $(date +%s) - PAINEL_T )) s depois de comecar)"
        fi ;;
    esac
    printf -- '- %s %s\n' "$(date +%H:%M:%S)" "$m" >> "$RUN/relatorio.md"; printf '%s== auto: %s ==%s\n' "$B" "$m" "$N"
}
# rodada_nova_sem_log JOGO: a etapa 1 nao pegou um log novo, e RUN ainda e a rodada de antes, que ja terminou. O PAROU
# entrava no relatorio dela (rodadas-switch2/2026-11-05_000707/relatorio.md:15, 7 h 26 min depois do primeiro PAROU).
# Uma rodada nova, com o cabecalho dela (a hora de inicio e o jogo), recebe o PAROU
rodada_nova_sem_log() {
    novo jogo.log && return 0
    nova_rodada
    printf '# Rodada automatica %s, %s\n\n' "$(date '+%Y-%m-%d %H:%M')" "$1" > "$RUN/relatorio.md"
}
novo() { [ -s "$RUN/$1" ] && [ "$(stat -f %m "$RUN/$1")" -ge "$T0" ]; }
# log_novo_diz ARQUIVO (M646): o log que a etapa 1 esperava e o estado dele contra o inicio da rodada, para o operador
# ver se e um log velho, vazio ou ausente. Chamar antes de rodada_nova_sem_log: ela troca o RUN e o T0
log_novo_diz() {
    local f=$RUN/$1 hora="%H:%M:%S %d/%m"
    if [ ! -e "$f" ]; then echo "Log esperado: $f (nao existe)."
    elif [ ! -s "$f" ]; then echo "Log esperado: $f (vazio, modificado em $(stat -f %Sm -t "$hora" "$f"), inicio da rodada $(date -r "$T0" +"$hora"))."
    else echo "Log esperado: $f (modificado em $(stat -f %Sm -t "$hora" "$f"), antes do inicio da rodada em $(date -r "$T0" +"$hora"))."
    fi
}
# ---- o painel do modo automatico (Fernando, 2026-10-30): antes de cada etapa, a etapa, o que ela verifica, o que
# falta e a hora prevista do fim da rodada. A previsao e a mediana das ultimas 10 vezes de cada etapa nesta plataforma
# (tempos.tsv: plataforma, etapa, segundos), ou um padrao quando ainda nao ha medida
PAINEL_NOMES=("" "Rodar o jogo e pegar o log" "Resumo do log" "Analista" "Planejador" "Investigador" "Medir"
    "Gerador" "Testador" "Jogo com o patch" "Revisao e commit")
painel_padrao() {   # segundos de uma etapa sem medida
    case $1 in
    1) case $TARGET in macos) echo 150 ;; *) echo 300 ;; esac ;;
    2) echo 10 ;; 3) echo 60 ;; 4) echo 120 ;; 5) echo 180 ;; 6) echo 400 ;; 7) echo 150 ;; 8) echo 180 ;;
    9) case $TARGET in macos) echo 90 ;; *) echo 240 ;; esac ;;
    10) echo 60 ;;
    esac
}
painel_tempo() {   # painel_tempo ETAPA: os segundos previstos
    local t
    t=$(awk -F'\t' -v p="$TARGET${SNX_SW2:+$([ "$SNX_SW2" = 1 ] && echo -sw2)}" -v e="$1" '$1 == p && $2 == e {print $3}' "$HERE/tempos.tsv" 2>/dev/null | tail -10 |
        sort -n | awk '{v[NR] = $1} END {if (NR) print v[int((NR + 1) / 2)]}')
    printf '%s' "${t:-$(painel_padrao "$1")}"
}
# painel ETAPA "o que verifica" [MODELOS_DEPOIS]: fecha o tempo da etapa anterior e mostra a nova. MODELOS_DEPOIS: os
# geradores que ainda vem depois deste (as etapas 7 a 9 repetem para cada um)
PAINEL_ETAPA="" PAINEL_T="" PAINEL_SEQ=0
painel() {
    pesado_solta   # uma etapa nova: o trabalho pesado da etapa de antes acabou (pesado.sh)
    local e=$1 o_que=${2:-} depois=${3:-} agora fim s f falta="" n i nome
    agora=$(date +%s)
    if [ -n "$PAINEL_ETAPA" ] && [ -n "$PAINEL_T" ]; then
        printf '%s\t%s\t%s\n' "$TARGET${SNX_SW2:+$([ "$SNX_SW2" = 1 ] && echo -sw2)}" "$PAINEL_ETAPA" $((agora - PAINEL_T)) >> "$HERE/tempos.tsv"
    fi
    # Ctrl+Esc, "no fim da etapa" (M544): a etapa de antes acabou, e a etapa $e nao comeca. Sem PAINEL_ETAPA, o
    # "painel fim" do EXIT nao grava em tempos.tsv uma etapa que nao rodou. Num subshell (a rodada de etapas/auto.sh), o
    # status 5 encerra a rodada, e o laco das rodadas limpa a maquina. Fora de um subshell, o sair parar limpa e sai
    if [ "$e" != fim ] && parar_pedido etapa; then
        rel "PAROU: Ctrl+Esc, no fim da etapa ${PAINEL_ETAPA:-?}. A etapa $e (${PAINEL_NOMES[$e]:-}) nao comecou."
        PAINEL_ETAPA="" PAINEL_T="" PAINEL_SEQ=0
        [ "$BASH_SUBSHELL" -gt 0 ] && exit 5
        sair parar
    fi
    PAINEL_ETAPA=$e PAINEL_T=$agora PAINEL_SEQ=$(( ${PAINEL_SEQ:-0} + 1 ))
    # a hora do inicio de cada etapa no relatorio, para uma parada mostrar qual ficou presa (2026-11-16)
    [ "$e" = fim ] && rel "fim" || rel "$PAINEL_SEQ. inicio$([ "$PAINEL_SEQ" != "$e" ] && echo " (etapa $e)")"
    if [ "$e" = fim ]; then
        # a rodada inteira: T0 vem da rodada (etapas/auto.sh); o recomeco com AUTO_FROM=7 poe T0=0, e ai nao sai a linha
        [ "${T0:-0}" -gt 0 ] && rel "a rodada levou $(( (agora - T0) / 60 )) min (de $(date -r "$T0" +%H:%M))"
        return 0
    fi
    # o que falta: as etapas depois desta. Com um aviso como objetivo, a 5 e a 6 nao rodam
    s=$(painel_tempo "$e")
    for ((i = e + 1; i <= 10; i++)); do
        if [ "$i" -eq 5 ] || [ "$i" -eq 6 ]; then
            local ob
            ob=$(cat "$RUN/objetivo.txt" 2>/dev/null); [ "$TARGET" = ios ] && ob=falha
            [ "$ob" = falha ] || continue
        fi
        falta="$falta, $i ${PAINEL_NOMES[$i]}"
        s=$((s + $(painel_tempo "$i")))
    done
    # os geradores que ainda faltam: cada um passa pelas etapas 7, 8 e 9
    n=${depois:-0}
    [ "$n" -gt 0 ] && { falta="$falta (e mais $n gerador(es))"
        s=$((s + n * ($(painel_tempo 7) + $(painel_tempo 8) + $(painel_tempo 9)))); }
    fim=$(date -r $((agora + s)) +%H:%M)
    nome=${PAINEL_NOMES[$e]}
    TITULO_RODADA="R${volta:-?}"
    titulo_janela "$e/10 $nome"
    printf '\n%s+-- %s | %s | rodada %s%s | %s%s\n' "$B" "${AUTO_JOGO:-?}" "$TARGET" "${volta:-?}" "$([ "${maxv:-10}" -lt 1000000 ] && echo " de ${maxv:-10}")" "$(date +%H:%M)" "$N"
    printf '%s|%s Etapa %s de 10: %s\n' "$B" "$N" "$e" "$nome"
    printf '%s|%s Verificando: %s\n' "$B" "$N" "$o_que"
    printf '%s|%s Falta: %s\n' "$B" "$N" "${falta#, }"
    printf '%s|%s Previsto: esta etapa uns %s min. A rodada termina por volta das %s (uns %s min)\n' "$B" "$N" \
        $(( ($(painel_tempo "$e") + 59) / 60 )) "$fim" $(( (s + 59) / 60 ))
    printf '%s+--%s\n' "$B" "$N"
    # a mesma informacao num arquivo, para quem olha de fora (testes/status.txt)
    { printf '%s %s rodada %s: etapa %s (%s): %s. Fim previsto %s\n' "$(date +%H:%M)" "$TARGET" "${volta:-?}" "$e" "$nome" \
        "$o_que" "$fim"; } > "$STATUS" 2>/dev/null || :
}
# conta_feature ARQ: as entradas de uma rodada de feature ("## HH:MM, feature #N:" de lib/experimentos.sh, "## HH:MM,
# feature-N:" de etapas/auto.sh). O passo da feature nao tenta corrigir a falha: elas nao contam como tentativas
conta_feature() { grep -cE '^## [0-9:]+, feature( #|-)[0-9]' "$1" 2>/dev/null || :; }
# historico: as tentativas de uma rodada antiga com a mesma falha, e os fatos que as medicoes de antes provaram
# (fatos.txt). Fernando, 2026-10-30: tambem no modo semi-automatico, antes do planejador, do investigador e do
# gerador, e so com os fatos medidos no commit desta rodada (base8). Precisa de jogo.log e scan.json na rodada

# lugar_fora PLANO.JSON (M246): a parada do plano diz se ele voltou sem lugares, ou se tem lugares fora do codigo enviado
lugar_fora() {
    python3 -I -c "import json,sys;f=json.load(open(sys.argv[1])).get('fora') or [];print('o plano voltou sem lugares' if not f else 'o plano tem %d lugar(es) fora do codigo enviado: %s' % (len(f), ', '.join('%s:%s-%s' % (x.get('file'), x.get('first'), x.get('last')) for x in f[:4])))" "$1" 2>/dev/null
}
# plano_resumo JSON [SEGUNDOS]: linha resumida do plano (modelo, tempo, lugares e problemas da checagem) para 4. e 4b.
plano_resumo() {
    python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));p=d.get('places',[]);c=d.get('check') or [];sec=sys.argv[2] if len(sys.argv)>2 and sys.argv[2] else d.get('seconds','?');s=', '.join('%s:%d'%(x['file'],x['first']) for x in p[:3]);print('(modelo %s, %s s):'%(d.get('model') or '?',sec),len(p),('lugares: '+s) if s else 'lugares,',len(c),'problemas na checagem'+(': '+' | '.join(str(x)[:160] for x in c) if c else '')+('' if p else ' | hipotese: '+(' '.join(str(d.get('hypothesis') or '').split())[:200] or 'sem hipotese')))" "$1" "${2:-}"
}

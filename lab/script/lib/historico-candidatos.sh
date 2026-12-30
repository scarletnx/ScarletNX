# lib/historico-candidatos.sh: candidatos e base (parte 3 de 5)
diario_junta() {
    local d h nm_motivo nm_valores
    [ -s "$RUN/.diario" ] && [ -s "$RUN/tentativas.txt" ] || return 0
    d=$(cat "$RUN/.diario"); h=$(cat "$RUN/.herdado" 2>/dev/null || echo 0)
    mkdir -p "$(dirname "$d")"
    [ "$(stat -f %z "$RUN/tentativas.txt")" -gt "${h:-0}" ] || return 0
    # a rodada de feature (o "4f. feature #" no relatorio) fica marcada no cabecalho dela no diario
    { printf '\n# rodada %s (%s, base %s%s)\n' "$(basename "$RUN")" "$TARGET" "$(git -C "$SRC" rev-parse --short=8 HEAD 2>/dev/null)" \
        "$(grep -q '4f\. feature #' "$RUN/relatorio.md" 2>/dev/null && echo ', rodada de feature')"
      # o plano que os geradores desta rodada usaram (os lugares do plano.json): cada "## HH:MM, gerador: resultado"
      # abaixo ja tem a hora, o gerador e o resultado, e a rodada seguinte ve o plano ao lado deles (2026-11-07_030037: 15
      # tentativas no mesmo dia, sem o plano de cada uma)
      [ -s "$RUN/plano.json" ] && printf -- '- plano desta rodada: %s\n' \
          "$(python3 -I -c "import json,sys;d=json.load(open(sys.argv[1]));print(', '.join('%s:%d' % (x['file'].split('/')[-1], x['first']) for x in d.get('places',[])) or 'sem lugar')" "$RUN/plano.json" 2>/dev/null)"
      tail -c +$((h + 1)) "$RUN/tentativas.txt"
      # a rodada seguinte parte do patch desta: a objecao do 4v ao plano fica no diario, com o lugar do patch, para a
      # rodada seguinte nao voltar ao mesmo lugar (2026-11-05_070708: o ring explicava 190 de 1390 MiB)
      if grep -q 'A rodada seguinte parte deste patch' "$RUN/relatorio.md" 2>/dev/null && [ -s "$RUN/patch.diff" ] &&
          grep -q '^PROBLEMA' "$RUN/valida-plan.txt" 2>/dev/null; then
          printf -- '- objecao aberta do 4v ao plano da rodada %s, que o patch em %s nao resolveu: %s\n' "$(basename "$RUN")" \
              "$(awk '/^\+\+\+ b\//{f=substr($0,7)} /^@@/{split($3,a,",");printf "%s:%s ",f,substr(a[1],2)}' "$RUN/patch.diff")" \
              "$(tr '\n' ' ' < "$RUN/valida-plan.txt")"
      fi
      # as condicoes que a medicao desta rodada nao mediu (a etapa 6 ou a 6c sem valores): a rodada seguinte com a mesma
      # falha nao as pede de novo (etapas/auto.sh as leva ao investigador, em nao-medido.txt, fora do fatos.txt)
      if [ -s "$RUN/investigacao.json" ]; then
          nm_motivo=$(grep -m1 -E '^- [0-9:]+ (PAROU: a medicao nao gravou|6\. a medicao nao gravou)' "$RUN/relatorio.md" 2>/dev/null |
              sed -E 's/^- [0-9:]+ //' | cut -c1-120)
          if [ -z "$nm_motivo" ] && grep -q '6b\. probe nova' "$RUN/relatorio.md" 2>/dev/null &&
              ! grep -q '6c\. medicao com' "$RUN/relatorio.md" 2>/dev/null; then
              nm_motivo="6c sem valores"
          fi
          nm_valores=$(python3 -I -c "import json,sys;print(' | '.join(str(v) for v in json.load(open(sys.argv[1])).get('values_needed',[])))" "$RUN/investigacao.json" 2>/dev/null)
          if [ -n "$nm_motivo" ] && [ -n "$nm_valores" ]; then
              printf -- '- nao medido: %s (motivo: %s)\n' "$nm_valores" "$nm_motivo"
          fi
      fi
      # guardar resumo curto da resposta dos geradores que não produziram patch
      if [ ! -s "$RUN/patch.diff" ] && [ -s "$RUN/patch-reply.md" ]; then
          # extrai a primeira linha significativa como resumo (motivo e ponto no plano)
          resumo=$(sed -n '/^```/,/^```/!p' "$RUN/patch-reply.md" | head -n1 | tr -d '\n')
          [ -n "$resumo" ] && printf -- '- resumo gerador sem patch: %s\n' "$resumo"
      fi; } >> "$d"
}
# a fila de candidatos: um patch que passou no ctest e ainda nao teve veredito do jogo (o pipeline parou entre a etapa
# 8 e a 9, ou o jogo nao abriu). A rodada seguinte com a mesma falha testa a fila no jogo antes de gerar patch novo.
# Em 2026-11-01 o patch do qwen-3.8-max das 00:44 passou no ctest e se perdeu: o app da etapa 9 nao tinha o autorun
cand_dir() { printf '%s/candidatos/%s-%s' "$HERE" "${idnow:-jogo}" "$TARGET"; }
candidato_guarda() {
    local f
    mkdir -p "$(cand_dir)"
    f="$(cand_dir)/$(basename "$RUN")-$1.diff"
    cp "$RUN/patch.diff" "$f" && assin_de "$RUN/scan.json" > "${f%.diff}.assin"
    # o plano da rodada que gerou o candidato: o 7v da fila julga o candidato por ele, e nao pelo plano novo
    [ ! -s "$RUN/plano.json" ] || cp "$RUN/plano.json" "${f%.diff}.plano.json"
    printf '%s\n' "$f"
}
candidato_tira() { [ -n "${1:-}" ] && rm -f "$1" "${1%.diff}.assin" "${1%.diff}.plano.json"; return 0; }
candidatos_da_falha() {
    local f a lista=""
    a=$(assin_de "$RUN/scan.json")
    for f in "$(cand_dir)"/*.diff; do
        [ -f "$f" ] && [ "$(cat "${f%.diff}.assin" 2>/dev/null)" = "$a" ] && lista="${lista}c:$f "
    done
    # nenhum da mesma falha: os do mesmo jogo e plataforma. Em 2026-11-02 o mesmo mecanismo (o espaco de enderecos)
    # trocou o fatal por um travamento, e a fila do HOST_ROOM, presa na assinatura do fatal, nao rodou
    if [ -z "$lista" ]; then
        for f in "$(cand_dir)"/*.diff; do [ -f "$f" ] && lista="${lista}c:$f "; done
    fi
    printf '%s' "$lista"
}
# aceitos_diff DIFF SRC: the patches of logcls/aceitos (wt-commits) that main does not have yet, as one diff. Each pass
# starts from the newest main with them on top (Fernando, 2026-10-31): before, a pass started from main alone, and the
# Z-A rounds stopped again at the svcBreak that the layout_for patch of 10-30 had fixed. 0 with no patch to give
aceitos_diff() {
    local out=$1 src=$2 c=$ACEITOS_WT mb
    git -C "$c" rev-parse -q --verify "$ACEITOS_BRANCH" > /dev/null 2>&1 || return 1
    mb=$(git -C "$c" merge-base "$ACEITOS_BRANCH" "$(git -C "$src" rev-parse HEAD)" 2>/dev/null) || return 1
    git -C "$c" diff "$mb" "$ACEITOS_BRANCH" -- src tests cmake dist CMakeLists.txt > "$out"
    [ -s "$out" ]
}
# pendentes_na_base ACU ACUM: the patches whose commit is PENDENTE ($PENDENTES/*.diff, by round), each one that
# applies on ACU after the others, into ACU and ACUM. 0 when one went in
# scan_da_base SRC: SCAN_BIN from the base of the pass. The summary ran with wt-main's scarletnx, so a fix of logscan.c in
# the base (pendentes/ext-iphone-b7b8b459-logscan.diff, 2026-11-01) never reached it. snx-logscan is 3 files, built in
# seconds. It takes the log with no --scan-log, so a wrapper keeps the calls of the pipeline
scan_da_base() {
    local src=$1 b=$HERE/bin
    [ "$src" = "$TOOLS" ] && return 0
    mkdir -p "$b"
    if /usr/bin/clang -std=c99 -O2 -I"$src/src" -I"$TOOLS/build/macos/src/common/a64dec" -I"$HOME/Documents/ScarletNX/lab/cpm-cache/yyjson/4aac/src" \
        "$src/src/common/utilities/logscan_main.c" "$src/src/common/utilities/logscan.c" "$src/src/common/utilities/demangle.c" \
        -lc++ -o "$b/snx-logscan-base" > "$RODADAS/scan-base.txt" 2>&1; then
        printf '#!/bin/bash\n# scarletnx --scan-log LOG [...] as snx-logscan LOG [...]: the scan of the base (scan_da_base)\n[ "$1" = --scan-log ] && shift\nexec "%s" "$@"\n' "$b/snx-logscan-base" > "$b/scan-base"
        chmod +x "$b/scan-base"
        SCAN_BIN=$b/scan-base
        info "Base: o resumo do log usa o snx-logscan da base ($SCAN_BIN)."
    else
        aviso "O snx-logscan da base nao compilou ($RODADAS/scan-base.txt): o resumo usa o do wt-main"
    fi
}
# base_estado SRC: o estado dos arquivos do codigo da base (src/, tests/), vazio quando a base esta limpa (M274)
# The hash of the diff too: a file that was already dirty and changes again keeps the same status line
base_estado() {
    local st
    st=$(git -C "$1" status --porcelain -- src tests 2>/dev/null)
    [ -n "$st" ] && printf '%s\n%s\n' "$st" "$(git -C "$1" diff HEAD -- src tests 2>/dev/null | shasum | cut -c1-12)"
    return 0
}
# base_confere SRC ESTADO_ANTES QUEM: QUEM mudou a base? Grava o diff em RUN/base-mudou.diff e avisa. Uma base que
# estava limpa volta a ficar limpa (o codigo da base e so commits). Uma base que ja estava suja fica como esta
base_confere() {
    local src=$1 antes=$2 quem=$3 agora
    agora=$(base_estado "$src")
    [ "$agora" = "$antes" ] && return 0
    # the new files of QUEM go in the diff too: add -N puts them in the index with no content, so diff HEAD shows them.
    # The reset takes them out of the index again, and the clean below removes them from a base that was clean
    local novos
    novos=$(git -C "$src" status --porcelain -uall -- src tests 2>/dev/null | sed -n 's/^?? //p')
    [ -n "$novos" ] && printf '%s\n' "$novos" | while IFS= read -r f; do git -C "$src" add -N -- "$f"; done
    git -C "$src" diff HEAD -- src tests > "$RUN/base-mudou.diff" 2>/dev/null
    [ -n "$novos" ] && printf '%s\n' "$novos" | while IFS= read -r f; do git -C "$src" reset -q -- "$f"; done
    if [ -z "$antes" ]; then
        # file by file: a missing tests/ folder makes "checkout -- src tests" fail and restore nothing
        git -C "$src" diff --name-only -z HEAD -- src tests | xargs -0 git -C "$src" checkout -q HEAD -- 2>/dev/null
        git -C "$src" clean -fdq -- src tests
        rel "AVISO: $quem mudou arquivos na base ($src). O diff esta em base-mudou.diff, e a base voltou ao commit."
    else
        rel "AVISO: $quem mudou arquivos na base ($src), que ja estava suja. O diff esta em base-mudou.diff. Limpe a base a mao."
    fi
}
# base_suja_no_inicio SRC: no inicio da passada, a base com mudancas que nao sao commits (M274). Guarda o diff e avisa:
# as medidas da passada sairiam de um codigo que nenhum commit tem
base_suja_no_inicio() {
    local src=$1 f
    [ -n "$(base_estado "$src")" ] || return 0
    f=$RODADAS/base-suja-$(date +%Y-%m-%d_%H%M).diff
    git -C "$src" diff -- src tests > "$f" 2>/dev/null
    aviso "A base $src tem mudancas que nao sao commits ($(base_estado "$src" | wc -l | tr -d ' ') arquivos, diff em $f)."
    aviso "As medidas desta passada saem desse codigo. Limpe a base (git -C $src checkout -- src tests) se elas nao sao suas."
    # the test tree gets the same changes before each patch (apply_base), so a patch of a dirty file applies there too
    export BASE_SUJA_DIFF=$f
    aviso "O teste aplica esse diff antes de cada patch (apply_base)."
}
pendentes_na_base() {
    local acu=$1 acum=$2 p n=0
    for p in "$PENDENTES"/*.diff; do
        [ -f "$p" ] || continue
        if git -C "$acu" apply --recount "$p" 2>/dev/null; then
            cat "$p" >> "$acum"; n=$((n + 1))
        else
            aviso "$(basename "$p") (commit pendente) nao aplica na base: ficou de fora"
        fi
    done
    [ $n -gt 0 ] && info "Base: mais $n patch(es) com o commit pendente ($PENDENTES)."
    [ $n -gt 0 ]
}
# instala_base_ios SRC DIFF: the app of the pass's base (main + the accepted patches + the lab's _*.patch) on the
# iPhone, before round 1. Step 1 runs the app that is on the iPhone, which can be the build of any earlier pass
# instala_app_ios base|teste|medida: o app da $TESTE no iPhone. SNX_IOS_SEM_JIT=1 (Fernando, 2026-11-02): o app com o
# codigo do jogo dentro (ios_sem_jit.sh), que roda sem JIT, sem StikDebug e sem VPN. O jogo em Mach-O vem da base
# (recompilado so na base e na medida com o gancho pcs-at, que mudam o codigo do jogo)

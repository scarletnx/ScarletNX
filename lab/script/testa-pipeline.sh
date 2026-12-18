#!/bin/bash
# testa-pipeline.sh [--atualiza]: o teste do proprio pipeline, sem iPhone, sem jogo e sem modelo.
# Para cada caso em testes-pipeline/<caso>/ (jogo.log, um trecho de um log de verdade, e duracao.txt quando o caso
# precisa do tempo da execucao), roda as etapas que nao dependem do aparelho: o resumo (--scan-log, travamento.py e
# classify.py --morte), a classificacao so por regra (SNX_SO_REGRAS), o t_falha e o secs_do_teste, o memoria.py, os
# fatos do planejador (memoria_nos_fatos), o plan.py ate o prompt (SNX_PLAN_SO_PROMPT, sem modelo) e o veredito.py.
# Compara o resultado com testes-pipeline/<caso>/esperado.txt
# e sai com 1 numa diferenca. --atualiza grava o resultado de agora como o esperado.
# As funcoes do snx-etapas.sh vem do proprio script (awk), entao o teste confere o codigo que a passada roda.
# Os trechos dos logs (*.log) ficam fora do git (.gitignore). Cada um tem menos de 2 MB. Um log escrito a mao, sem nada
# do jogo, e jogo-sintetico.txt, e esse vai para o git.
set -uo pipefail
# 2026-11-15: the applier runs this test inside an exploratory round. The variables of the round and of the worker
# (SNX_EXPLORA, SNX_NOITE_INICIO, SNX_MELHORIA_WORKER, TARGET, ...) changed the cases noite-wt and juiz-claude, and
# each entry of the first night failed. The test runs in a clean environment, as from a terminal
if [ -z "${SNX_TESTA_LIMPO:-}" ]; then
    exec env -i HOME="$HOME" PATH="$PATH" TMPDIR="${TMPDIR:-/tmp}" USER="${USER:-}" LOGNAME="${LOGNAME:-}" \
        LANG="${LANG:-en_US.UTF-8}" TERM="${TERM:-dumb}" SHELL="${SHELL:-/bin/bash}" ${SCAN_BIN:+SCAN_BIN="$SCAN_BIN"} \
        SNX_TESTA_LIMPO=1 /bin/bash "$0" "$@"
fi
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio testa-pipeline "$(cd "$(dirname "$0")" && pwd)" "$@"; }
. "$HERE/lib/parar.sh"   # parar_pedido: the cases eval etapa_teoria, and it checks the Ctrl+Esc (M544)
T=$HERE/testes-pipeline
SCAN_BIN=${SCAN_BIN:-$HOME/Documents/ScarletNX/lab/main/build/macos/scarletnx}
ATUALIZA=""
[ "${1:-}" = --atualiza ] && ATUALIZA=1
[ -x "$SCAN_BIN" ] || { echo "testa-pipeline: sem o scanner $SCAN_BIN"; exit 2; }
OUT=$(mktemp -d)
trap 'type log_fim >/dev/null 2>&1 && log_fim testa-pipeline $?' EXIT
export SNX_OC_CHAMADAS="$OUT/oc-chamadas.tsv"   # the fake opencode calls of the tests stay out of oc-chamadas.tsv
export SNX_OC_ESGOTADOS="$OUT/cota-esgotada.tsv"   # the breaker of today's real quotas must not change the order of the tests (2026-12-11)
export SNX_OC_SEM_OPENCODE_MODELS=1
export SNX_CLAUDE=1   # the cases with a fake claude in PATH test the Claude paths (Claude is off by default, 2026-11-17)
# as checagens estao em testes/checa/, em partes de ate 300 linhas, na ordem dos nomes (M1254)
for p in "$HERE"/testes/checa/checa-*.sh; do . "$p"; done

mkdir -p "$HERE/testes" && sort -k3 -rn "$OUT/tempos.txt" > "$HERE/testes/tempos-pipeline.txt"   # o $OUT sai no EXIT
if [ "$falhas" -gt 0 ]; then echo "testa-pipeline: $falhas de $casos caso(s) com diferenca"; exit 1; fi
msg="testa-pipeline: $casos caso(s), todos iguais ao esperado"
[ "$pulados" -gt 0 ] && msg="$msg ($pulados pulado(s))"
echo "$msg"
exit 0

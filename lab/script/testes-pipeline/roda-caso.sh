#!/bin/bash
# roda-caso.sh MNNN: runs only the case testes-pipeline/casos/MNNN.sh of this tree, in seconds (plan autonomia, step 4,
# 2026-11-20). aplica_melhoria.py runs it on a copy of the main tree with the new case and no change: the case must
# fail there. The environment is the clean one of testa-pipeline.sh. Prints the line of compara. Exit 0 on OK.
set -uo pipefail
if [ -z "${SNX_TESTA_LIMPO:-}" ]; then
    exec env -i HOME="$HOME" PATH="$PATH" TMPDIR="${TMPDIR:-/tmp}" USER="${USER:-}" LOGNAME="${LOGNAME:-}" \
        LANG="${LANG:-en_US.UTF-8}" TERM="${TERM:-dumb}" SHELL="${SHELL:-/bin/bash}" SNX_TESTA_LIMPO=1 /bin/bash "$0" "$@"
fi
[ $# = 1 ] || { echo "uso: roda-caso.sh MNNN"; exit 2; }
HERE=$(cd "$(dirname "$0")/.." && pwd)
T=$HERE/testes-pipeline
c=$T/casos/$1.sh
[ -f "$c" ] || { echo "roda-caso: sem $c"; exit 2; }
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
export HERE SNX_OC_CHAMADAS="$OUT/oc-chamadas.tsv" SNX_CLAUDE=1 SNX_LLM_LOCAL_TRAVA="$OUT/llm-local.lock"
# Fernando, 2026-11-21: um caso sem o claude falso no PATH nunca chama o Claude Code de verdade
mkdir -p "$OUT/sem-claude" && printf '#!/bin/sh\necho "claude bloqueado no teste" >&2\nexit 97\n' > "$OUT/sem-claude/claude" &&
    chmod +x "$OUT/sem-claude/claude" && export PATH="$OUT/sem-claude:$PATH"
ATUALIZA="" falhas=0 casos=0 _t0=$SECONDS
. "$T/compara.sh"
. "$c"
[ "$falhas" = 0 ]

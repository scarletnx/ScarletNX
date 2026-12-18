#!/bin/bash
# status.sh [INICIO] [WT_DIR] [MAIN_DIR] [OC_CHAMADAS]: status of the pass and git workspaces.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio status "$(cd "$(dirname "$0")" && pwd)" "$@"; }
python3 -I "$HERE/status.py" "$@"
rc=$?
exit $rc

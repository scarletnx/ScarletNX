#!/bin/bash
# valida_item.sh ITEM ARVORE [ARQUIVOS... | DIFF]: checagens mecanicas de uma rodada do implementa.py (M1244, 2026-11-20).
# Aplica o patch numa branch e roda em ordem: build, ctest -R, clang-format --dry-run, grep das regras do CLAUDE.md
# e comando de verificacao. Uma falha manda a saida exata para a proxima rodada (--pula), sem o Claude.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$(cd "$(dirname "$0")" && pwd)/lib/log.sh" ] && { . "$(cd "$(dirname "$0")" && pwd)/lib/log.sh"; log_inicio valida_item "$(cd "$(dirname "$0")" && pwd)" "$@"; }
trap 'type log_fim >/dev/null 2>&1 && log_fim valida_item $?' EXIT
JOBS=${JOBS:-6}
IMPLEMENTA_PY=${SNX_IMPLEMENTA_PY:-$HERE/implementa.py}

extrai_arquivos() {
    grep -iE '^[[:space:]]*(file|files|arquivo|arquivos):' "$1" 2>/dev/null | \
        sed -E 's/^[[:space:]]*(file|files|arquivo|arquivos):[[:space:]]*//' | tr ',' ' '
}

extrai_ctest() {
    local f
    f=$(grep -iE '^[[:space:]]*(check|teste|test|ctest):.*ctest\b' "$1" 2>/dev/null | sed -E 's/.*ctest[[:space:]]+(-R[[:space:]]+)?//' | awk '{print $1}' | head -1)
    [ -n "$f" ] || f=$(grep -iE '^[[:space:]]*ctest:[[:space:]]*' "$1" 2>/dev/null | sed -E 's/^[[:space:]]*ctest:[[:space:]]*//' | awk '{print $1}' | head -1)
    printf '%s' "${SNX_CTEST_FILTER:-$f}"
}

extrai_verif() {
    local cmd chk
    cmd=$(grep -iE '^[[:space:]]*(verificacao|verificação|verify):[[:space:]]*' "$1" 2>/dev/null | sed -E 's/^[[:space:]]*(verificacao|verificação|verify):[[:space:]]*//' | head -1)
    if [ -z "$cmd" ]; then
        chk=$(grep -iE '^[[:space:]]*check:[[:space:]]*' "$1" 2>/dev/null | sed -E 's/^[[:space:]]*check:[[:space:]]*//' | head -1)
        [ "$chk" != "compile" ] && ! [[ "$chk" =~ ^ctest\b ]] && cmd="$chk"
    fi
    printf '%s' "${SNX_VERIF_CMD:-$cmd}"
}

roda_build() {
    local arvore=$1
    if [ -n "${SNX_BUILD_CMD:-}" ]; then eval "$SNX_BUILD_CMD"
    elif [ -d "$arvore/build/macos" ]; then cmake --build "$arvore/build/macos" --parallel "$JOBS"
    elif [ -d "$arvore/build" ]; then cmake --build "$arvore/build" --parallel "$JOBS"
    elif [ -f "$arvore/Makefile" ]; then make -C "$arvore"
    elif [ -f "$arvore/build.sh" ]; then (cd "$arvore" && ./build.sh)
    else cmake --build "$arvore/build" --parallel "$JOBS"; fi
}

roda_ctest() {
    local arvore=$1 filtro=$2
    [ -n "$filtro" ] && [ "$filtro" != "compile" ] && [ "$filtro" != "none" ] || return 0
    [ -n "${SNX_CTEST_CMD:-}" ] && { eval "$SNX_CTEST_CMD"; return $?; }
    local bdir="$arvore"
    [ -d "$arvore/build/macos" ] && bdir="$arvore/build/macos"
    [ -d "$arvore/build" ] && bdir="$arvore/build"
    ctest --test-dir "$bdir" -R "$filtro" --output-on-failure
}

roda_clang_format() {
    local arvore=$1 diff=$2
    command -v clang-format >/dev/null 2>&1 || return 0
    local f out falha=0
    for f in $(sed -nE 's|^\+\+\+ (b/)?||p' "$diff" | grep -v '^/dev/null' | sort -u); do
        case "$f" in
            *.c|*.h|*.cpp|*.hpp|*.inc)
                if [ -f "$arvore/$f" ]; then
                    out=$(clang-format --dry-run --Werror "$arvore/$f" 2>&1) || { printf '%s\n' "$out"; falha=1; }
                fi ;;
        esac
    done
    return $falha
}

checa_regras_claude() {
    local diff=$1 errs="" getenvs wrapv noalias memstruct helpers
    # 1. getenv fora da lista
    getenvs=$(grep -E '^\+[^+].*\bgetenv\s*\(' "$diff" 2>/dev/null | \
        grep -vE '\bgetenv\s*\(\s*"(HOME|USERPROFILE|APPDATA|PATH|TMPDIR|LANG|APPIMAGE|APPDIR|SSL_CERT_FILE|SSL_CERT_DIR|SDL_GAMECONTROLLERCONFIG_FILE|XDG_[A-Z0-9_]+)"\s*\)' || true)
    [ -n "$getenvs" ] && errs="${errs}regra CLAUDE.md: getenv fora da lista:\n$getenvs\n"

    # 2. -fwrapv e 3. -fno-strict-aliasing
    wrapv=$(grep -E '^\+[^+].*(^|[^[:alnum:]_-])-fwrapv([^[:alnum:]_]|$)' "$diff" 2>/dev/null || true)
    [ -n "$wrapv" ] && errs="${errs}regra CLAUDE.md: -fwrapv proibido:\n$wrapv\n"
    noalias=$(grep -E '^\+[^+].*(^|[^[:alnum:]_-])-fno-strict-aliasing([^[:alnum:]_]|$)' "$diff" 2>/dev/null || true)
    [ -n "$noalias" ] && errs="${errs}regra CLAUDE.md: -fno-strict-aliasing proibido:\n$noalias\n"

    # 4. memset ou memcpy de struct inteiro
    memstruct=$(grep -E '^\+[^+].*\b(memset\s*\([^,]+,\s*0,\s*sizeof|memcpy\s*\([^,]+,\s*[^,]+,\s*sizeof)' "$diff" 2>/dev/null || true)
    [ -n "$memstruct" ] && errs="${errs}regra CLAUDE.md: memset ou memcpy de struct inteiro (use = {0} ou copia direta):\n$memstruct\n"

    # 5. helper que ja existe em common/utilities/
    helpers=$(grep -E '^\+[^+].*(#\s*define\s+(align_up|align_down|ALIGN_UP|ALIGN_DOWN|clamp|CLAMP|is_power_of_two|is_pow2|IS_POW2|fnv1a|FNV1A|load_be|load_le|store_be|store_le|swap16|swap32|swap64|bswap)\b|(static\s+[a-zA-Z0-9_*]+\s+(align_up|align_down|clamp|is_power_of_two|fnv1a|load_be|load_le|store_be|store_le))\s*\()' "$diff" 2>/dev/null || true)
    [ -n "$helpers" ] && errs="${errs}regra CLAUDE.md: helper que ja existe em common/utilities/:\n$helpers\n"

    [ -n "$errs" ] && { printf '%b' "$errs"; return 1; }
    return 0
}

roda_verif() {
    local arvore=$1 cmd=$2
    [ -n "$cmd" ] && (cd "$arvore" && eval "$cmd")
}

checa_patch() {
    local item=$1 arvore=$2 diff=$3 base_branch=${4:-}
    local ctest_filtro verif_cmd out item_id branch
    ctest_filtro=$(extrai_ctest "$item")
    verif_cmd=$(extrai_verif "$item")
    item_id=$(basename "$item" | sed 's/\.[^.]*$//')
    branch="valida-${item_id}-$$"

    if [ -n "$base_branch" ]; then
        git -C "$arvore" checkout -q -B "$branch" "$base_branch" 2>/dev/null || git -C "$arvore" checkout -B "$branch" "$base_branch"
    else
        git -C "$arvore" checkout -q -B "$branch" 2>/dev/null || git -C "$arvore" checkout -B "$branch"
    fi
    if ! git -C "$arvore" apply --recount "$diff" 2>&1; then
        echo "recusado antes da revisao: patch nao aplica na branch $branch"
        git -C "$arvore" reset -q --hard HEAD 2>/dev/null || true
        return 1
    fi

    # 1. o build
    if ! out=$(roda_build "$arvore" 2>&1); then
        printf 'recusado antes da revisao: build falhou\n%s\n' "$out"
        git -C "$arvore" reset -q --hard HEAD 2>/dev/null || true; return 1
    fi
    # 2. ctest -R do item
    if [ -n "$ctest_filtro" ] && ! out=$(roda_ctest "$arvore" "$ctest_filtro" 2>&1); then
        printf 'recusado antes da revisao: ctest (%s) falhou\n%s\n' "$ctest_filtro" "$out"
        git -C "$arvore" reset -q --hard HEAD 2>/dev/null || true; return 2
    fi
    # 3. clang-format --dry-run nos arquivos do diff
    if ! out=$(roda_clang_format "$arvore" "$diff" 2>&1); then
        printf 'recusado antes da revisao: clang-format falhou\n%s\n' "$out"
        git -C "$arvore" reset -q --hard HEAD 2>/dev/null || true; return 3
    fi
    # 4. grep das regras do CLAUDE.md do ScarletNX no diff
    if ! out=$(checa_regras_claude "$diff" 2>&1); then
        printf 'recusado antes da revisao: %s\n' "$out"
        git -C "$arvore" reset -q --hard HEAD 2>/dev/null || true; return 4
    fi
    # 5. comando de verificacao do item
    if [ -n "$verif_cmd" ] && ! out=$(roda_verif "$arvore" "$verif_cmd" 2>&1); then
        printf 'recusado antes da revisao: comando de verificacao falhou (%s)\n%s\n' "$verif_cmd" "$out"
        git -C "$arvore" reset -q --hard HEAD 2>/dev/null || true; return 5
    fi
    return 0
}

executa_loop() {
    local item=$1 arvore=$2; shift 2
    local arquivos=("$@") max_rodadas=${SNX_MAX_RODADAS:-5} pula=""
    local dir_tmp pedido_tmp saida_diff saida_log base_branch rodada=1 passou=0
    dir_tmp=$(mktemp -d "${TMPDIR:-/tmp}/valida-item-XXXXXX")
    pedido_tmp="$dir_tmp/pedido.txt"; saida_diff="$dir_tmp/implementa.diff"; saida_log="$dir_tmp/implementa.log"
    cp "$item" "$pedido_tmp"
    base_branch=$(git -C "$arvore" rev-parse --abbrev-ref HEAD 2>/dev/null || echo main)

    while [ "$rodada" -le "$max_rodadas" ]; do
        echo "valida_item: rodada $rodada de $max_rodadas..."
        rm -f "$saida_diff" "$saida_log"
        local args=("$pedido_tmp" "$arvore" "${arquivos[@]}" "--saida=$saida_diff")
        [ -n "$pula" ] && args+=("--pula=$pula")

        if ! python3 "$IMPLEMENTA_PY" "${args[@]}" > "$saida_log" 2>&1; then
            cat "$saida_log"
            echo "valida_item: implementa.py falhou (nenhum modelo deu blocos que aplicam)"
            rm -rf "$dir_tmp"; return 1
        fi
        cat "$saida_log"
        local who diff_path out_check
        who=$(grep -m1 '^modelo: ' "$saida_log" | cut -d' ' -f2-)
        diff_path=$(grep -m1 '^patch: ' "$saida_log" | cut -d' ' -f2-)
        [ -n "$diff_path" ] && [ -f "$diff_path" ] || diff_path="$saida_diff"

        if out_check=$(checa_patch "$item" "$arvore" "$diff_path" "$base_branch" 2>&1); then
            [ -n "$out_check" ] && echo "$out_check"
            echo "valida_item: patch aprovado nas checagens mecanicas (modelo: $who)"
            echo "valida_item: pronto para revisao do Claude"
            passou=1; break
        else
            echo "$out_check"
            pula="${pula:+$pula,}$who"
            printf '\n\nErro da rodada anterior com modelo %s:\n%s\n' "$who" "$out_check" >> "$pedido_tmp"
        fi
        rodada=$((rodada + 1))
    done
    rm -rf "$dir_tmp"
    [ "$passou" -eq 1 ] && return 0
    echo "valida_item: $max_rodadas rodadas falharam antes da revisao"; return 1
}

main() {
    [ $# -ge 2 ] || { echo "uso: valida_item.sh ITEM ARVORE [ARQUIVOS... | DIFF]" >&2; exit 1; }
    local item=$1 arvore=$2; shift 2
    if [ $# -eq 1 ] && [[ "$1" == *.diff || "$1" == *.patch ]] && [ -f "$1" ]; then
        checa_patch "$item" "$arvore" "$1"
        local rc=$?
        [ $rc -eq 0 ] && { echo "valida_item: patch aprovado nas checagens mecanicas"; echo "valida_item: pronto para revisao do Claude"; }
        return $rc
    fi
    local arquivos=("$@")
    if [ ${#arquivos[@]} -eq 0 ]; then
        for f in $(extrai_arquivos "$item"); do [ -n "$f" ] && arquivos+=("$f"); done
    fi
    [ ${#arquivos[@]} -gt 0 ] || { echo "valida_item: nenhum arquivo especificado no item nem na linha de comando" >&2; exit 1; }
    executa_loop "$item" "$arvore" "${arquivos[@]}"
}

main "$@"

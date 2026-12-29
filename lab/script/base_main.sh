# base_main.sh: the base of the passes. Since 2026-12-17 (Fernando) one tree holds the code of ScarletNX for each
# target: ~/Documents/ScarletNX/lab/main, on the branch main. The iPhone, the simulator, the Mac, Switch 2 and the
# mini-server use it. The pipeline itself is the branch script (~/Documents/ScarletNX/lab/script). No other branch.
#
#   atualiza_main LOG   fetches origin, and merges origin/main into main when main is clean and no other pass lives.
#                       A fast-forward when it can, else a merge. A conflict stops the merge, and main stays.
#                       It builds main for macOS when that build is missing or old
#
# To update main by hand: git -C ~/Documents/ScarletNX/lab/main merge origin/main, with no pass running.
# The patches that the rounds accept are commits on main (branch-alvo-<TARGET>.conf, commit_patch.py).
# limpa_runs LOG [DIR...] (M275, 2026-11-16: iphone/runs tinha 153 GB, e o disco 97%): cada pasta de DIR (por padrao
# iphone/runs e shots) com mais de 7 dias sai inteira, e uma com mais de 1 dia fica so com 3 shot_N.ppm (o primeiro, o do
# meio e o ultimo). Uma run tem uns 200 .ppm de 6 MB, e nenhuma etapa le os shots de uma run de outro dia. Fica a pasta que
# o MELHORIAS.md ou um arquivo de aceitos/ cita. Uma vez por processo: a passada chama atualiza_main ou atualiza_branch
limpa_runs() {
    local log=$1 d p n cit velhas=0 finas=0 kb0 kb1
    shift
    [ -n "${LIMPA_FEITO:-}" ] && return 0
    LIMPA_FEITO=1
    # o teste so limpa as pastas que ele mesmo da: sem DIR, o testa-pipeline.sh nao toca nas runs de verdade
    [ $# -gt 0 ] || { [ -n "${SNX_TESTA_LIMPO:-}" ] && return 0; set -- "${RUNS_DIR:-$HOME/Documents/ScarletNX/lab/iphone/runs}" "$HOME/Documents/ScarletNX/lab/shots"; }
    cit=$(cat "$HOME/Documents/ScarletNX/lab/script/MELHORIAS.md" "$HOME/Documents/ScarletNX/lab/script/aceitos/"* 2>/dev/null)
    for d in "$@"; do
        [ -d "$d" ] || continue
        kb0=$(du -sk "$d" | cut -f1)
        while IFS= read -r p; do
            n=${p##*/}
            [ -n "$n" ] && [ "${p%/*}" = "$d" ] || continue   # so uma pasta direto em DIR
            case $cit in *"$n"*) continue ;; esac
            if [ -n "$(find "$p" -maxdepth 0 -mtime +7)" ]; then
                rm -rf -- "$p" && velhas=$((velhas + 1))
            else
                # um glob, nao um laco com < <(...): no bash 3.2 do macOS, cada < <(...) de um laco numa funcao deixa um
                # descritor aberto. Em 2026-11-18, 323 pastas passaram do limite de 256 do Terminal ("Too many open
                # files"), e o fetch da passada falhou. O glob vem em ordem, e sem shot nenhum fica so o padrao (1 item)
                local shots=("$p"/shot_*.ppm) i
                [ ${#shots[@]} -gt 3 ] || continue
                for i in "${!shots[@]}"; do
                    [ "$i" -eq 0 ] || [ "$i" -eq $(( ${#shots[@]} / 2 )) ] || [ "$i" -eq $(( ${#shots[@]} - 1 )) ] || rm -f -- "${shots[$i]}"
                done
                finas=$((finas + 1))
            fi
        done <<< "$(find "$d" -mindepth 1 -maxdepth 1 -type d -mtime +1)"
        kb1=$(du -sk "$d" | cut -f1)
        [ $((velhas + finas)) -gt 0 ] && echo "== $(date +%H:%M) limpeza de $d: $velhas pasta(s) com mais de 7 dias, $finas com so 3 shots, $(( (kb0 - kb1) / 1024 )) MB livres" | tee -a "$log"
        velhas=0 finas=0
    done
    return 0
}
atualiza_main() {
    local log=$1 w=$HOME/Documents/ScarletNX/lab/main t=$HOME/Documents/ScarletNX/lab/script/testes depois atras
    limpa_runs "$log"
    depois=$(git -C "$w" rev-parse --short=8 HEAD)
    # the fetch only moves origin/main. The merge below runs only with no other pass alive
    if git -C "$w" fetch -q origin 2>> "$log"; then
        atras=$(git -C "$w" rev-list --count HEAD..origin/main)
        # main has its own commits (the Apple work, the Metal renderer, the accepted patches), so a checkout of
        # origin/main would drop them. A merge keeps them. The tree must be clean and no other pass may live (a lock
        # with a live PID that is not this pass): a pass that runs reads the files of main
        local d pid outra="" porque=""
        for d in "$t"/.lock "$t"/.lock-*; do
            [ -d "$d" ] || continue
            pid=$(grep -oE 'PID [0-9]+' "$d/dono" 2>/dev/null | head -1 | cut -d' ' -f2)
            [ -n "$pid" ] && [ "$pid" != "$$" ] && kill -0 "$pid" 2>/dev/null && outra=${d##*/}
        done
        if [ "$atras" -gt 0 ]; then
            if [ -n "$outra" ]; then porque="a passada da $outra roda"
            elif [ -n "$(git -C "$w" status --porcelain --untracked-files=no)" ]; then porque="tem mudancas sem commit"
            elif ! git -C "$w" merge -q --ff-only origin/main 2>> "$log" && ! git -C "$w" merge -q --no-edit origin/main >> "$log" 2>&1; then
                git -C "$w" merge --abort 2>> "$log"
                porque="o merge da origin/main tem conflito"
            fi
        fi
        if [ "$atras" -gt 0 ] && [ -z "$porque" ]; then
            echo "== $(date +%H:%M) main: a main foi de $depois para a origin/main ($(git -C "$w" rev-parse --short=8 HEAD), $atras commits)" | tee -a "$log"
            depois=$(git -C "$w" rev-parse --short=8 HEAD)
        elif [ "$atras" -gt 0 ]; then
            echo "== $(date +%H:%M) AVISO: a main ($depois) esta $atras commits atras da origin/main e fica ($porque). A passada usa a main local" | tee -a "$log"
        else
            echo "== $(date +%H:%M) main: a main ($depois) tem a origin/main de agora" | tee -a "$log"
        fi
    else
        echo "== $(date +%H:%M) main: o fetch falhou (rede?), sem a conta de commits atras. A passada usa a main local ($depois)" | tee -a "$log"
    fi
    porta_probes_de "$log" "$w"
    # a build de macOS da main e o recompilador, o --scan-log e os headers gerados que o check_compile.py le. Velha,
    # ela deu "no member named ir_stats" numa probe sem erro (2026-10-31): a medicao parou sem rodar
    if [ ! -x "$w/build/macos/scarletnx" ] || [ "$(cat "$w/build/macos/.base-main" 2>/dev/null)" != "$depois" ]; then
        echo "== $(date +%H:%M) main: compilando a main de macOS ($depois)..." | tee -a "$log"
        if (cd "$w" && . "$HOME/Documents/ScarletNX/lab/iphone/common.sh" > /dev/null 2>&1 && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" > /dev/null &&
            nice -n 10 cmake --build --preset macos --parallel "${JOBS:-6}") > "$t/build-main.txt" 2>&1 < /dev/null; then
            printf '%s\n' "$depois" > "$w/build/macos/.base-main"
        else
            echo "== $(date +%H:%M) main: a build da main falhou ($t/build-main.txt)" | tee -a "$log"
            return 1
        fi
    fi
    BASE_FEITA=1
}

# porta_probes_de LOG TREE: the probes that no longer apply on TREE get a port to its HEAD, or an entry of MELHORIAS.md
# (porta_probes.py, M700, 2026-11-10: a move of the base broke 7 probes at once). Since 2026-12-17 each target uses
# main, so each probe folder follows it: probes/ (Script), probes/ios (iOS), probes/switch2 and probes/switch2-ios
# (SW2). For probes/switch2, also the probes of probes/ with no copy there that do not apply (--main)
porta_probes_de() {
    local log=$1 w=$2 d c out m L=$HOME/Documents/ScarletNX/lab/script par
    [ "$(basename "$w")" = main ] || return 0
    [ -z "${SNX_SEM_PORTA_PROBES:-}" ] || return 0   # 2026-12-18: the pass lost entries between runs and wrote them again
    for par in probes:Script probes/ios:iOS probes/switch2:SW2 probes/switch2-ios:SW2; do
        d=$L/${par%%:*} c=${par#*:} m=""
        [ "${par%%:*}" = probes/switch2 ] && m=$L/probes
        [ -d "$d" ] || continue
        out=$(python3 -I "$L/porta_probes.py" "$w" "$d" --categoria "$c" ${m:+--main "$m"} 2>&1) || :
        [ -n "$out" ] || continue
        printf '%s\n' "$out" | sed "s/^/== $(date +%H:%M) /" | tee -a "$log"
        git -C "$L" add -- "$d" MELHORIAS.md 2> /dev/null &&
            git -C "$L" commit -q -m "probes: porta_probes.py de ${par%%:*} para a main ($(git -C "$w" rev-parse --short=9 HEAD))" -- "$d" MELHORIAS.md 2> /dev/null || :
    done
}

# the old names of the bases of each target (iPhone, simulator, Mac, Switch 2 on the Mac and on iOS). Since
# 2026-12-17 they are all main: one atualiza_main for each process is enough
atualiza_base() { [ -n "${BASE_FEITA:-}" ] || atualiza_main "$1"; }
atualiza_sw2() { atualiza_base "$1"; }
atualiza_sw2_ios() { atualiza_base "$1"; }
atualiza_sim() { atualiza_base "$1"; }
atualiza_iphone() { atualiza_base "$1"; }
atualiza_macos() { atualiza_base "$1"; }

# rebase_alvo SRC BRANCH WT OUT LOG: the commits of BRANCH (worktree WT) on top of the HEAD of SRC, one at a time, in a
# temporary worktree. Each commit goes into the index, with no commit (no signature). A conflict goes to the Opus: the
# file with the markers, with the main code around them. Then check_compile.py and the macOS build. OUT gets the diff of
# all the commits on SRC. On 2026-11-03 main moved 123 commits, 7 of 9 iPhone commits did not apply, and the base without
# the vk_desc_pools fix did not compile. 1 on a conflict that the Opus does not resolve, or on a failed check.
# REBASE_PAROU then has the name of the commit. The worktree stays for a person to look at
rebase_alvo() {
    local src=$1 br=$2 cw=$3 out=$4 log=$5 w=${ACUM:-$HOME/Documents/ScarletNX/lab/wt-acum} base mb c nome f conf one pr res n=0
    # one temporary worktree for each platform (the ACUM of lib/config.sh), so a pass does not remove the worktree of
    # another pass in the middle of its rebase
    w=${w/wt-acum/wt-rebase-alvo}
    REBASE_PAROU=""
    base=$(git -C "$src" rev-parse HEAD)
    mb=$(git -C "$cw" merge-base "$br" "$base") || { REBASE_PAROU="sem merge-base entre $br e a main"; return 1; }
    printf '== %s rebase de %s na main %s\n' "$(date +%H:%M)" "$br" "${base:0:8}" > "$log"
    [ -e "$w" ] && git -C "$cw" worktree remove --force "$w" >> "$log" 2>&1
    git -C "$cw" worktree prune
    git -C "$cw" worktree add -q --detach "$w" "$base" >> "$log" 2>&1 || { REBASE_PAROU="o worktree $w nao foi criado"; return 1; }
    one=$(mktemp); pr=$(mktemp); res=$(mktemp)
    for c in $(git -C "$cw" rev-list --reverse "$mb..$br"); do
        nome=$(git -C "$cw" log -1 --format='%h %s' "$c")
        git -C "$cw" show --format= "$c" -- src tests cmake dist CMakeLists.txt > "$one"
        [ -s "$one" ] || continue
        n=$((n + 1))
        echo "== rebase: $nome" >> "$log"
        git -C "$w" apply --3way --recount "$one" >> "$log" 2>&1 && continue
        conf=$(git -C "$w" diff --name-only --diff-filter=U)
        [ -n "$conf" ] || { REBASE_PAROU="$nome (nao aplica nem com --3way)"; break; }
        for f in $conf; do
            [ -f "$w/$f" ] || { REBASE_PAROU="$nome ($f: o conflito nao e de conteudo)"; break 2; }
            {   printf 'You resolve one git conflict. The commit below comes from the branch %s.\n' "$br"
                printf 'It does not apply on the newest main. Give the full new content of the file %s.\n' "$f"
                printf 'Keep the code of the main. Add the change of the commit to it.\n'
                printf 'Give only the file content. Do not write conflict markers. Do not write prose.\n'
                printf 'If you cannot resolve the conflict with certainty, give only the line NAO RESOLVE.\n\n'
                printf 'The commit message:\n'; git -C "$cw" log -1 --format=%B "$c"
                printf '\nThe diff of the commit:\n'; cat "$one"
                printf '\nThe file %s with the conflict markers ("<<<<<<< ours" is the main, ">>>>>>> theirs" is the commit):\n' "$f"
                cat "$w/$f"; } > "$pr"
            echo "== rebase: $nome, conflito em $f: o Claude resolve (Sonnet, depois Opus)" >> "$log"
            # through oc.py (plan part A, item 9, 2026-11-15): Sonnet then Opus, the read tools in the worktree, the
            # secret places closed, and a line in oc-chamadas.tsv. 1800 s: 900 s for each model
            if ! SNX_ETAPA=rebase limite 1800 python3 -I "$HOME/Documents/ScarletNX/lab/script/oc.py" --ask-claude --tools Read,Grep,Glob \
                    --cwd "$w" < "$pr" > "$res" 2>> "$log" || [ ! -s "$res" ]; then
                REBASE_PAROU="$nome ($f: o Claude nao respondeu)"; break 2
            fi
            if grep -qx 'NAO RESOLVE' "$res"; then REBASE_PAROU="$nome ($f: o Claude nao resolve o conflito)"; break 2; fi
            sed -e '1{/^```/d;}' -e '${/^```/d;}' "$res" > "$w/$f"
            if grep -qE '^(<<<<<<< |=======$|>>>>>>> )' "$w/$f"; then
                REBASE_PAROU="$nome ($f: o Claude deixou marcas de conflito)"; break 2
            fi
            git -C "$w" add -- "$f"
        done
    done
    rm -f "$one" "$pr" "$res"
    [ -z "$REBASE_PAROU" ] || return 1
    if ! python3 -I "$HOME/Documents/ScarletNX/lab/script/check_compile.py" "$w" >> "$log" 2>&1; then
        REBASE_PAROU="o check_compile.py falhou com os $n commits do rebase ($w)"; return 1
    fi
    echo "== $(date +%H:%M) rebase: compilando o worktree de macOS..." >> "$log"
    if ! (cd "$w" && . "$HOME/Documents/ScarletNX/lab/iphone/common.sh" > /dev/null 2>&1 && cmake --preset macos -DLLVM_DIR="$LLVM_MACOS" > /dev/null &&
          nice -n 10 cmake --build --preset macos --parallel "${JOBS:-6}") >> "$log" 2>&1 < /dev/null; then
        REBASE_PAROU="o build de macOS falhou com os $n commits do rebase ($w)"; return 1
    fi
    git -C "$w" diff --cached > "$out"
    [ -s "$out" ] || { REBASE_PAROU="o rebase nao deu diff ($w)"; return 1; }
    git -C "$cw" worktree remove --force "$w" >> "$log" 2>&1 || :
    echo "== $(date +%H:%M) rebase: $n commits de $br na main ${base:0:8}, check_compile.py e build OK" >> "$log"
}

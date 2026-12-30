# caso M1237: fps_base_build grava FALHOU com o nome da probe que nao aplica em build-fps.txt
casos=$((casos + 1))
(   unset SNX_CLAUDE
    export GIT_CONFIG_GLOBAL=/dev/null
    d=$OUT/m1237; mkdir -p "$d/run" "$d/repo"
    git init -q "$d/repo"
    git -C "$d/repo" config user.name t; git -C "$d/repo" config user.email t@t
    : > "$d/repo/a"; git -C "$d/repo" add a; git -C "$d/repo" commit -q -m base
    RUN=$d/run TESTE=$d/repo SRC=$d/repo
    limpa_teste() { echo "limpeza ok"; return 0; }
    apply_base() { echo "base ok"; return 0; }
    probe_patch() { echo "$1.patch"; }
    aplica_lab() { [ "$2" = "_frame-time.patch" ] && { echo "conflito em $2"; return 1; }; echo "ok $2"; return 0; }
    eval "$(awk '/^fps_base_build\(\) *\{/,/^}/' "$HERE/lib/jogar-fps.sh")"
    fps_base_build; echo "rc: $?"
    [ -f "$RUN/build-fps.txt" ] && echo "build-fps existe: sim"
    cat "$RUN/build-fps.txt"
) > "$OUT/M1237.txt" 2>&1
printf '%s\n' "rc: 1" "build-fps existe: sim" "limpeza ok" "base ok" "ok _probe-ns.patch" "conflito em _frame-time.patch" "FALHOU: aplica_lab _frame-time" > "$OUT/M1237.esperado"
compara M1237 "$OUT/M1237.txt" "$OUT/M1237.esperado" || falhas=$((falhas + 1))

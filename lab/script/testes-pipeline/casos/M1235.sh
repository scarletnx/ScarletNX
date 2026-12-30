# caso M1235: confere_stikdebug reassina e instala quando o perfil venceu ou falta, e pula quando ainda vale
casos=$((casos + 1))
(   unset SNX_CLAUDE
    d=$OUT/m1235; mkdir -p "$d/bin" "$d/home/Documents/ScarletNX/lab/lab/stikdebug-nightly-17b1e1d/signed-2026-01-01/StikDebug.app" \
        "$d/home/Documents/ScarletNX/lab/iphone" "$d/runs"
    : > "$d/home/Documents/ScarletNX/lab/lab/stikdebug-nightly-17b1e1d/signed-2026-01-01/StikDebug.app/embedded.mobileprovision"
    cat > "$d/home/Documents/ScarletNX/lab/iphone/reassina-stikdebug.sh" <<'SH'
#!/bin/sh
echo "reassina" >> "$M1235_LOG"
mkdir -p "$HOME/Documents/ScarletNX/lab/lab/stikdebug-nightly-17b1e1d/signed-2099-01-01/StikDebug.app"
: > "$HOME/Documents/ScarletNX/lab/lab/stikdebug-nightly-17b1e1d/signed-2099-01-01/StikDebug.app/embedded.mobileprovision"
SH
    printf '#!/bin/sh\necho "2020-01-01T00:00:00Z"\n' > "$d/bin/security"; chmod +x "$d/bin/security"
    printf '#!/bin/sh\ncat\n' > "$d/bin/plutil"; chmod +x "$d/bin/plutil"
    printf '#!/bin/sh\nif [ "$3" = "install" ]; then echo "install" >> "$M1235_LOG"; else echo "com.stikdebug"; fi\n' > "$d/bin/xcrun"; chmod +x "$d/bin/xcrun"
    export HOME=$d/home PATH=$d/bin:$PATH M1235_LOG=$d/log UDID=u STIK=com.stikdebug RUNS_DIR=$d/runs
    limite() { shift; "$@"; }; info() { :; }; erro() { echo "erro: $*"; }
    eval "$(awk '/^confere_stikdebug\(\) *\{/,/^}/' "$HERE/lib/jogar-ios.sh")"
    confere_stikdebug && echo "rc1: ok"
    printf '#!/bin/sh\necho "2099-01-01T00:00:00Z"\n' > "$d/bin/security"; chmod +x "$d/bin/security"
    _STIK_CONFERIDO=""
    confere_stikdebug && echo "rc2: ok"
    cat "$d/log"
) > "$OUT/M1235.txt" 2>&1
printf '%s\n' "rc1: ok" "rc2: ok" "reassina" "install" > "$OUT/M1235.esperado"
compara M1235 "$OUT/M1235.txt" "$OUT/M1235.esperado" || falhas=$((falhas + 1))

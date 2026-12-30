# caso M1305: o codigo do jogo e velho quando os arquivos do ABI mudaram, tambem com o mesmo SNX_ABI
casos=$((casos + 1))
(   unset SNX_CLAUDE
    cd=$(mktemp -d)
    eval "$(awk '/^CODIGO_ARQS=/; /^codigo_(carimba|velho)\(\) *\{/,/^}/' "$HERE/lib/jogar.sh")"
    r=$cd/repo p=$cd/pack
    mkdir -p "$r/src/common/cpu/aarch64" "$r/src/nx/gpu" "$p"
    git init -q "$r" && git -C "$r" config user.email t@t && git -C "$r" config user.name t
    git -C "$r" config commit.gpgsign false
    echo '#define SNX_ABI 19' > "$r/src/common/cpu/aarch64/cpu.h"; echo a > "$r/src/nx/gpu/x.c"
    git -C "$r" add -A && git -C "$r" commit -q -m um
    v() { if codigo_velho "$p" "$r"; then echo "$1: velho"; else echo "$1: atual"; fi; }
    v "sem carimbo"
    codigo_carimba "$p" "$r"; v "carimbado"
    echo b > "$r/src/nx/gpu/x.c"; git -C "$r" commit -q -am gpu; v "commit fora do ABI"
    echo c > "$r/src/common/cpu/aarch64/helper.c"; git -C "$r" add -A; git -C "$r" commit -q -m cpu; v "commit no ABI, mesmo SNX_ABI"
    codigo_carimba "$p" "$r"; v "recompilado"
    echo d >> "$r/src/common/cpu/aarch64/helper.c"; v "patch sem commit no ABI"
    codigo_carimba "$p" "$r"; v "recompilado com o patch"
    git -C "$r" rev-parse HEAD > "$p/built-from.txt"; rm "$p/built-diff.txt"; git -C "$r" checkout -q -- .
    v "pack do recompile-ios.sh (so o commit)"
    echo 0000000000000000000000000000000000000000 > "$p/built-from.txt"; v "commit que o git nao conhece"
    rm -rf "$cd"
) > "$OUT/M1305.txt" 2>&1
printf '%s\n' "sem carimbo: velho" "carimbado: atual" "commit fora do ABI: atual" "commit no ABI, mesmo SNX_ABI: velho" \
    "recompilado: atual" "patch sem commit no ABI: velho" "recompilado com o patch: atual" \
    "pack do recompile-ios.sh (so o commit): atual" "commit que o git nao conhece: velho" > "$OUT/M1305.esperado"
compara M1305 "$OUT/M1305.txt" "$OUT/M1305.esperado" || falhas=$((falhas + 1))

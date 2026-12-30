# caso M915: diff cortado/quebrado nao deixa patch.diff para o revisor 7v
casos=$((casos + 1))
(   d=$OUT/m915; mkdir -p "$d/run" "$d/src"
    export GIT_CONFIG_GLOBAL=/dev/null
    git -C "$d/src" init -q
    printf 'int a = 1;\nint b = 2;\n' > "$d/src/a.c"
    git -C "$d/src" -c user.name=t -c user.email=t@t add a.c
    git -C "$d/src" -c user.name=t -c user.email=t@t commit -qm init
    printf '{"signature":"sig"}\n' > "$d/run/scan.json"
    printf '{"cause":"c"}\n' > "$d/run/analysis.json"
    cat > "$d/resp.md" <<'MD'
```diff
--- a/a.c
+++ b/a.c
@@ -1,2 +1,2 @@
-int x = 999;
```
MD
    SNX_GEN_RESPOSTA=$d/resp.md python3 -I "$HERE/gen_patch.py" m "$d/run" "$d/src" a.c:1-2 >/dev/null
    [ ! -f "$d/run/patch.diff" ] && echo "sem-patch-diff: sim"
    [ -f "$d/run/patch.diff.broken" ] && echo "broken: sim"
    python3 -I "$HERE/gen_patch.py" --self-test
) > "$OUT/M915.txt" 2>&1
printf '%s\n' "sem-patch-diff: sim" "broken: sim" "self-test OK" > "$OUT/M915.esperado"
compara M915 "$OUT/M915.txt" "$OUT/M915.esperado" || falhas=$((falhas + 1))

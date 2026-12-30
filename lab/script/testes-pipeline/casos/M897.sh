# caso M897: revisor simples do 7v recebe aviso e plano quando o plano e de diagnostico
casos=$((casos + 1))
(   unset SNX_CLAUDE
    d=$OUT/m897; mkdir -p "$d/bin" "$d/run" "$d/src"
    printf '{"signature":"sig"}\n' > "$d/run/scan.json"
    printf '{"diagnostic":true,"hypothesis":"medir vk","steps":["add LOG"]}\n' > "$d/run/plano.json"
    printf '+++ b/a.c\n+LOG("x");\n' > "$d/run/patch.diff"
    printf '#!/bin/sh\necho "$*" >> "%s/args.txt"\necho "OK"\n' "$d" > "$d/bin/opencode"
    chmod +x "$d/bin/opencode"
    cat > "$d/oc.py" <<'PY'
CLAUDE = ["m"]
FREE = ["opencode/m"]
def ordena(ms): return list(ms)
def ask(q, models):
    open(__import__("os").environ["M897_Q"], "w").write(q)
    return "OK", models[0]
def texto_do_env(*a, **k): return ""
PY
    cp "$HERE/validate_step.py" "$d/"
    cp -r "$HERE/validate_step" "$d/"
    M897_Q=$d/q.txt SNX_LENTES=simples SNX_NIVEL=1 python3 -I "$d/validate_step.py" patch "$d/run" "$d/src"
    grep -q "diagnostic" "$d/q.txt" && grep -q "medir vk" "$d/q.txt" && echo "diag-no-prompt: sim"
) > "$OUT/M897.txt" 2>&1
printf '%s\n' "OK (m, simples)" "diag-no-prompt: sim" > "$OUT/M897.esperado"
compara M897 "$OUT/M897.txt" "$OUT/M897.esperado" || falhas=$((falhas + 1))

# caso M1383: remove dead models from FREE list
casos=$((casos + 1))
(   unset SNX_CLAUDE
    python3 -c "
import sys
sys.path.insert(0, '$HERE/oc')
import importlib.util
spec = importlib.util.spec_from_file_location('parte_01', '$HERE/oc/parte-01.py')
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
assert 'opencode/deepseek-v4.1-flash-free' not in mod.FREE, 'dead model still in FREE'
assert 'opencode/nemotron-3.5-lightning-free' in mod.FREE, 'working model missing from FREE'
print('ok')
"
) > "$OUT/M1383.txt" 2>&1
printf '%s\n' "ok" > "$OUT/M1383.esperado"
compara M1383 "$OUT/M1383.txt" "$OUT/M1383.esperado" || falhas=$((falhas + 1))

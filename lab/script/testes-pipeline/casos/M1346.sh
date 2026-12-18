# caso M1346: classify.py regras classifica crash no codigo recompilado do jogo como GUEST_CRASH
casos=$((casos + 1))
(   unset SNX_CLAUDE
    cat > "$OUT/M1346.json" <<'JSON'
{"outcome": "crash", "signature": "crash (invalid memory access) in 0100F43008C44000 main+1b4ecac", "failure": {"kind": "crash", "fatal": "The game crashed (invalid memory access). See the .log for details.", "details": ["invalid memory access", "inside the recompiled code of game function 9b53b44 (+b8c on the host)"], "place": {"kind": "game", "detail": ["9b53b44"]}}}
JSON
    python3 -I "$HERE/classify.py" regras "$OUT/M1346.json" | python3 -I -c 'import json,sys; d=json.load(sys.stdin); print(d["answer"]["category"])'
) > "$OUT/M1346.txt" 2>&1
printf 'GUEST_CRASH\n' > "$OUT/M1346.esperado"
compara M1346 "$OUT/M1346.txt" "$OUT/M1346.esperado" || falhas=$((falhas + 1))

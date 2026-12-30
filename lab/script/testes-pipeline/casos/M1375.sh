# caso M1375: o console com quadros ate o fim desfaz um hang do game.log (que parou de crescer)
casos=$((casos + 1))
(   unset SNX_CLAUDE
    cd=$(mktemp -d)
    printf '%s\n' '{"outcome": "no failure logged"}' > "$cd/scan.json"
    cat > "$cd/game.log" <<'EOF'
[   8.00] perf: 0.0 frames a second over 5.0 s (0 shown in all)
[  13.00] perf: 0.0 frames a second over 5.0 s (0 shown in all)
[console] perf: 8.4 frames a second over 5.0 s (542 shown in all)
[console] perf: 8.4 frames a second over 5.0 s (584 shown in all)
[console] perf: 8.4 frames a second over 5.0 s (626 shown in all)
[console] perf: 8.4 frames a second over 5.0 s (668 shown in all)
[console] perf: 8.4 frames a second over 5.0 s (710 shown in all)
[console] perf: 8.4 frames a second over 5.0 s (742 shown in all)
EOF
    python3 -I "$HERE/travamento.py" "$cd/scan.json" "$cd/game.log"
    rm -rf "$cd"
) > "$OUT/M1375.txt" 2>&1
: > "$OUT/M1375.esperado"
compara M1375 "$OUT/M1375.txt" "$OUT/M1375.esperado" || falhas=$((falhas + 1))

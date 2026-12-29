# caso M1286: o agy.py grava o stderr e o JSON de cada chamada que nao da SUCCESS num arquivo (agy-erros.log)
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1286; rm -rf "$A"; mkdir -p "$A"
    cat > "$A/agy" <<AGY
#!/bin/sh
case "\$FAKE_AGY" in
  ok) printf '%s\n' '{"status":"SUCCESS","response":"ola"}' ;;
  err) printf '%s\n' '{"status":"ERROR","response":"","error":"falha interna"}'; echo "stderr detalhe de erro" >&2; exit 1 ;;
  vazio) printf '%s\n' '{"status":"SUCCESS","response":""}'; echo "sem texto" >&2 ;;
esac
AGY
    chmod +x "$A/agy"
    py='import sys; sys.path.insert(0, sys.argv[1]); import oc
oc.FREE = []
t, q = oc.online_primeiro(None, "", "pergunta")
'
    roda() { FAKE_AGY=$1 SNX_AGY=1 SNX_AGY_BIN=$A/agy SNX_AGY_ERROS=$A/agy-erros.log SNX_OC_CHAMADAS=$A/ch$2 SNX_OC_ESGOTADOS=$A/esg$2 SNX_ETAPA=teste \
        python3 -I -c "$py" "$HERE" 2> /dev/null; }

    roda ok 1
    echo "linhas apos ok: $([ -f "$A/agy-erros.log" ] && wc -l < "$A/agy-erros.log" | tr -d ' ' || echo 0)"

    roda err 2
    echo "linhas apos err: $(wc -l < "$A/agy-erros.log" | tr -d ' ')"
    echo "campos do erro: $(python3 -c "
with open('$A/agy-erros.log') as f:
    line = f.readline().split('\t')
    print(line[3], line[4], line[5], line[7].strip())
")"

    roda vazio 3
    echo "linhas apos vazio: $(wc -l < "$A/agy-erros.log" | tr -d ' ')"
) > "$OUT/M1286.txt" 2>&1
printf '%s\n' "linhas apos ok: 0" "linhas apos err: 3" "campos do erro: teste rc 1 ERROR stderr: stderr detalhe de erro" "linhas apos vazio: 6" > "$OUT/M1286.esperado"
compara M1286 "$OUT/M1286.txt" "$OUT/M1286.esperado" || falhas=$((falhas + 1))

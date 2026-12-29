# caso M1283: 10 entradas com o Claude sem cota param a passada na regra das 10 seguidas; 10 com arquivo preso sao puladas e a passada segue
casos=$((casos + 1))
(   unset SNX_CLAUDE SNX_TESTA_LIMPO
    A=$OUT/M1283; rm -rf "$A"; mkdir -p "$A/lib" "$A/bin"
    cp "$HERE/melhorias-todas.sh" "$A/"
    cp "$HERE/lib/parar.sh" "$A/lib/"
    printf '#!/bin/sh\nexit 0\n' > "$A/bin/curl"
    chmod +x "$A/bin/curl"
    cat > "$A/MELHORIAS.md" << 'LISTA'
# MELHORIAS
- **M901**, aberta: e1
  - arquivo: a.sh
- **M902**, aberta: e2
  - arquivo: a.sh
- **M903**, aberta: e3
  - arquivo: a.sh
- **M904**, aberta: e4
  - arquivo: a.sh
- **M905**, aberta: e5
  - arquivo: a.sh
- **M906**, aberta: e6
  - arquivo: a.sh
- **M907**, aberta: e7
  - arquivo: a.sh
- **M908**, aberta: e8
  - arquivo: a.sh
- **M909**, aberta: e9
  - arquivo: a.sh
- **M910**, aberta: e10
  - arquivo: a.sh
- **M911**, aberta: e11
  - arquivo: a.sh
LISTA
    cat > "$A/aplica_melhoria.py" << 'PY'
import sys, os
args = sys.argv[1:]
lista = args[0]
d = os.path.dirname(lista)
done_file = os.path.join(d, ".done")
is_escolhe = "--escolhe" in args
pulas = ""
if "--pula" in args:
    pulas = args[args.index("--pula") + 1]
pula_set = {x for x in pulas.split(",") if x}
if os.path.isfile(done_file):
    pula_set.update(open(done_file).read().split())

entries = []
for line in open(lista):
    if line.startswith("- **M"):
        entries.append(line.split("**")[1])

if is_escolhe:
    for eid in entries:
        if eid not in pula_set:
            print(f"{eid} a.sh")
            sys.exit(0)
    print("aplica_melhoria: nenhuma entrada aberta para o pipeline")
    sys.exit(0)

eid = None
if "--id" in args:
    eid = f"M{args[args.index('--id') + 1]}"
else:
    for x in entries:
        if x not in pula_set:
            eid = x
            break

mode = os.environ.get("MOCK_MODE", "cota")
if mode == "cota":
    print(f"aplica_melhoria: {eid}: o Claude esta sem cota (Claude desligado (SNX_CLAUDE=1 liga)), fica para outra passada")
elif mode == "preso":
    if eid == "M911":
        open(done_file, "a").write(f"{eid}\n")
        print(f"aplica_melhoria: {eid} feita pelo pipeline, commit 1234567 (a.sh)")
    else:
        print(f"aplica_melhoria: {eid}: o lugar certo (plan.py) esta com outro worker, fica para outra passada")
PY
    PATH=$A/bin:$PATH MOCK_MODE=cota "$A/melhorias-todas.sh" --lista "$A/MELHORIAS.md" < /dev/null > "$A/cota.log" 2>&1
    PATH=$A/bin:$PATH MOCK_MODE=preso "$A/melhorias-todas.sh" --lista "$A/MELHORIAS.md" < /dev/null > "$A/preso.log" 2>&1
    echo "cota: $(grep -o 'parou: 10 entradas seguidas com falha que pode ser do sistema' "$A/cota.log"), comeca: $(grep -c 'comeca' "$A/cota.log"), M911: $(grep -c 'M911' "$A/cota.log")"
    echo "preso: puladas: $(grep -c 'pulada: M[0-9]*, fica para outra passada' "$A/preso.log"), comeca: $(grep -c 'comeca' "$A/preso.log"), segue: $(grep -o 'aplica_melhoria: M911 feita pelo pipeline' "$A/preso.log"), parou 10: $(grep -c 'parou: 10 entradas' "$A/preso.log")"
) > "$OUT/M1283.txt" 2>&1
printf '%s\n' \
    "cota: parou: 10 entradas seguidas com falha que pode ser do sistema, comeca: 10, M911: 0" \
    "preso: puladas: 10, comeca: 11, segue: aplica_melhoria: M911 feita pelo pipeline, parou 10: 0" > "$OUT/M1283.esperado"
compara M1283 "$OUT/M1283.txt" "$OUT/M1283.esperado" || falhas=$((falhas + 1))

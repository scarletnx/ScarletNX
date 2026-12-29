# lib/historico-diario.sh: historico e diario (parte 2 de 5)
historico() {
    # a linha das tentativas da rodada antiga: diario_herda a escreve, junto com a do diario quando o numero e o mesmo
    HIST_N="" HIST_RODADA="" HIST_QUAL="" HIST_F="" HIST_OK=""
    [ -s "$RUN/jogo.log" ] && [ -s "$RUN/scan.json" ] || return 0
    local base8
    base8=$(git -C "$SRC" rev-parse --short=8 HEAD 2>/dev/null)
    local assin velha
    # sem o deslocamento: no Mac o crash do Z-A muda de lugar dentro da mesma funcao (2026-10-29)
    assin=$(python3 -I -c "import json,re,sys;print(re.sub(r'\+[0-9a-f]+\b','',json.load(open(sys.argv[1])).get('signature') or ''))" "$RUN/scan.json")
    # e do mesmo jogo: "no failure logged" e a assinatura de todo jogo que nao falha. Em 2026-10-29 o Mario Odyssey
    # recebeu as tentativas do Super Meat Boy
    # idnow fica global: o fim da rodada o usa (desistidos/<id>)
    idnow=$(grep -m1 -oE '0[14][0-9A-F]{11}000' "$RUN/jogo.log" | head -1)   # -o gives each match of the line: a line with the ID two times split the diary path (2026-11-03)
    # e da mesma plataforma: em 2026-10-30 a primeira rodada do simulador recebeu as tentativas do Mac. Uma rodada
    # antiga nao tem plataforma.txt: ela e do Mac ou do iPhone, nunca do simulador
    printf '%s\n' "$TARGET" > "$RUN/plataforma.txt"
    mesma_plat() { [ "$(cat "$1/plataforma.txt" 2>/dev/null)" = "$TARGET" ] || { [ ! -f "$1/plataforma.txt" ] && [ "$TARGET" != sim ]; }; }
    export DESISTIDOS=$HERE/desistidos/$idnow-$TARGET.txt   # por plataforma: um aviso do simulador pode nao existir no Mac
    # sem falha, a assinatura e a mesma em toda rodada: o historico vem so de uma rodada com o mesmo aviso. Em 2026-10-31
    # o tentativas.txt do simulador levava os avisos anteriores, foi de 14 KB a 61 KB, e o gerador local levou 20 min
    local alvo_agora=""
    if [ "$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('outcome'))" "$RUN/scan.json")" = "no failure logged" ]; then
        alvo_agora=$(alvo_aviso "$RUN/scan.json")
    fi
    for velha in $(ls -1dt "$RODADAS"/*/ | sed 1d); do
        velha=${velha%/}
        [ -s "$velha/tentativas.txt" ] && [ -s "$velha/scan.json" ] || continue
        [ "$(grep -m1 -oE '0[14][0-9A-F]{11}000' "$velha/jogo.log" 2>/dev/null | head -1)" = "$idnow" ] && mesma_plat "$velha" || continue
        if [ -n "$alvo_agora" ]; then
            case $(cat "$velha/alvo.txt" 2>/dev/null) in "$alvo_agora"*) ;; *) continue ;; esac
        fi
        if [ "$(python3 -I -c "import json,re,sys;print(re.sub(r'\+[0-9a-f]+\b','',json.load(open(sys.argv[1])).get('signature') or ''))" "$velha/scan.json")" = "$assin" ]; then
            cp "$velha/tentativas.txt" "$RUN/tentativas.txt"
            # e o que as medicoes de antes provaram: em 2026-10-30 o plano do Z-A apontou a memoria da GPU, que 4
            # medicoes ja tinham descartado (0 GPU-owned range no endereco do crash)
            local v
            for v in $(ls -1dt "$RODADAS"/*/ | sed 1d); do
                [ -s "${v}valores.txt" ] && [ "$(grep -m1 -oE '0[14][0-9A-F]{11}000' "${v}jogo.log" 2>/dev/null | head -1)" = "$idnow" ] && mesma_plat "${v%/}" &&
                # Fernando, 2026-10-30: so os fatos medidos no mesmo commit. O LimitReached do 112db409 sumiu no 254d4cb8
                grep -q -m1 "^# .*, build ${base8} " "${v}valores.txt" &&
                    { grep -hE "probe: (the crash address|page [0-9a-f]+:|svc[A-Za-z]+ .*-> [1-9a-f])" "${v}valores.txt" \
                        | sed -E 's/^\[[^]]*\] *//; s/[0-9a-f]{7,}/ADDR/g' | head -8
                      # o caminho da etapa 6d fica com os enderecos: o codigo do jogo esta no mesmo lugar em cada rodada
                      grep -hE "^- (the instruction at|these listed addresses never ran)" "${v}valores.txt" | head -6
                      grep -hE "^- [A-Za-z]+Region(Address|Size) = " "${v}valores.txt" | head -8; }
            # ">>": depois dos fatos desta rodada (os "hang:" da etapa 2). O ">" os apagava (2026-10-30)
            done | sort | uniq -c | sort -rn | head -30 >> "$RUN/fatos.txt"   # 30: as 8 linhas de regioes, as 6 do caminho e as de probe (12 cortava a alias, 2026-10-30)
            # M833 (2026-11-11): os fatos dos patches de log (log_patch_facts.py, etapa 9) do mesmo jogo, da mesma
            # plataforma e do mesmo commit da base, das 20 rodadas mais novas
            for v in $(ls -1dt "$RODADAS"/*/ | sed 1d | head -20); do
                [ -s "${v}fatos-patch.txt" ] && [ "$(grep -m1 -oE '0[14][0-9A-F]{11}000' "${v}jogo.log" 2>/dev/null | head -1)" = "$idnow" ] &&
                    mesma_plat "${v%/}" && grep -hF "(build ${base8})" "${v}fatos-patch.txt"
            done | sort -u | head -12 >> "$RUN/fatos.txt"
            # os fatos que uma pessoa provou a mao (fatos/<id>.txt) vem primeiro: em 2026-10-30 o replano do Z-A
            # voltou ao LimitReached, que um teste sem a checagem do orcamento tinha descartado
            [ -s "$HERE/fatos/$idnow.txt" ] && { cat "$HERE/fatos/$idnow.txt"; cat "$RUN/fatos.txt"; } > "$RUN/fatos.tmp" &&
                mv "$RUN/fatos.tmp" "$RUN/fatos.txt"
            [ -s "$RUN/fatos.txt" ] && rel "historico: $(wc -l < "$RUN/fatos.txt" | tr -d ' ') fatos medidos antes (fatos.txt)"
            HIST_F=$(conta_feature "$RUN/tentativas.txt"); HIST_OK=$(grep -cE '^## .*: (IGUAL|MUDOU|MELHOROU|PIOROU):' "$RUN/tentativas.txt")  # M534: as com veredito do jogo
            HIST_N=$(( $(grep -c '^## ' "$RUN/tentativas.txt") - HIST_F )) HIST_RODADA=$(basename "$velha")
            HIST_QUAL=$([ -n "$alvo_agora" ] && echo "o mesmo aviso" || echo "a mesma falha")
            break
        fi
    done
    # os fatos de uma pessoa (fatos/<id>.txt) entram tambem sem historico: em 2026-10-30 o Arceus nao tinha rodada
    # antiga, e o fato do RED de 64 bits nao chegava ao gerador
    if [ -s "$HERE/fatos/$idnow.txt" ] && ! grep -qF "$(head -1 "$HERE/fatos/$idnow.txt")" "$RUN/fatos.txt" 2>/dev/null; then
        # o "|| :": sem fatos.txt o cat falha, e o grupo inteiro falhava, sem o mv (2026-10-30)
        { cat "$HERE/fatos/$idnow.txt"; cat "$RUN/fatos.txt" 2>/dev/null || :; } > "$RUN/fatos.tmp" && mv "$RUN/fatos.tmp" "$RUN/fatos.txt"
    fi
    # a regressao de um aviso: as runs antigas do mesmo jogo e da mesma plataforma, com qualquer alvo, cada uma com o
    # commit da base (o "build" do scan.json) e se o aviso esta no jogo.log. Da mais nova para a mais antiga: a ultima
    # base sem o aviso e a primeira base com ele vao para o scan.json ("regressao"), com o git log curto entre as duas,
    # e o plan.py as poe no prompt. O filtro do alvo.txt de cima nao serve aqui: toda run que ele deixa ja tinha o aviso
    if [ -n "$alvo_agora" ]; then
        local reg
        reg=$(python3 -I - "$RUN" "$alvo_agora" "$idnow" "$TARGET" "$SRC" $(ls -1dt "$RODADAS"/*/ | sed 1d) <<'PY'
import json, os, re, subprocess, sys
run, alvo, gid, plat, src = sys.argv[1:6]
parts = alvo.split()
def tem(log):  # the match of etapas/auto.sh on the whole warning (alvo.txt)
    for l in open(log, encoding="utf-8", errors="replace"):
        if (alvo in l) if len(parts) != 3 or len(parts[2]) >= 6 else \
                re.search(r"\b%s\b.*\b%s\b" % (re.escape(parts[1]), re.escape(parts[2])), l):
            return True
    return False
def base(d):  # "ScarletNX detached 88ba927, committed ...": the commit of the build
    try:
        m = re.search(r"ScarletNX \S+ ([0-9a-f]{7,40})\b", json.load(open(os.path.join(d, "scan.json"))).get("build") or "")
    except (OSError, ValueError):
        return None
    return m.group(1) if m else None
com, rcom, sem, rsem = base(run), os.path.basename(run), None, None
for d in [x.rstrip("/") for x in sys.argv[6:]] if com else []:
    log = os.path.join(d, "jogo.log")
    if not os.path.isfile(log):
        continue
    m = re.search(r"0[14][0-9A-F]{11}000", open(log, encoding="utf-8", errors="replace").read())
    pf = os.path.join(d, "plataforma.txt")
    if not m or m.group(0) != gid or (open(pf).read().strip() != plat if os.path.exists(pf) else plat == "sim"):
        continue
    b = base(d)
    if not b:
        continue
    if tem(log):
        com, rcom = b, os.path.basename(d)
    else:
        sem, rsem = b, os.path.basename(d)
        break
if sem and sem != com:
    r = subprocess.run(["git", "-C", src, "log", "--oneline", "-30", "%s..%s" % (sem, com)], capture_output=True, text=True)
    scan = json.load(open(os.path.join(run, "scan.json")))
    scan["regressao"] = {"ultima_sem": sem, "rodada_sem": rsem, "primeira_com": com, "rodada_com": rcom,
                         "commits": r.stdout.strip() if r.returncode == 0 else ""}
    json.dump(scan, open(os.path.join(run, "scan.json"), "w"), ensure_ascii=False)
    print("a ultima base sem o aviso e %s (%s), a primeira com ele e %s (%s), %d commit(s) entre as duas" % (
        sem, rsem, com, rcom, len(r.stdout.split("\n")) if r.returncode == 0 and r.stdout.strip() else 0))
PY
)
        [ -n "$reg" ] && rel "historico: $reg (regressao no scan.json)"
        # o aviso nas outras plataformas: as runs do mesmo jogo em todas as pastas de rodadas (rodadas, rodadas-ios,
        # rodadas-sim, rodadas-switch2, rodadas-ios-switch2), com o mesmo teste do aviso de cima. A plataforma e a do
        # plataforma.txt ($TARGET: ios, sim, macos), ou a da pasta numa run sem ele. A linha vai para os fatos do plan.py,
        # para o planejador saber se o aviso e do caminho de uma plataforma (o MoltenVK do Mac) ou do runtime comum
        local plats
        plats=$(python3 -I - "$RUN" "$alvo_agora" "$idnow" "$TARGET" "$HERE"/rodadas*/ <<'PY'
import os, re, sys
run, alvo, gid, plat = sys.argv[1:5]
parts = alvo.split()
def tem(log):  # the same match as the regression above (alvo.txt)
    for l in open(log, encoding="utf-8", errors="replace"):
        if (alvo in l) if len(parts) != 3 or len(parts[2]) >= 6 else \
                re.search(r"\b%s\b.*\b%s\b" % (re.escape(parts[1]), re.escape(parts[2])), l):
            return True
    return False
def jogo(log):  # the first title ID of the log, as the grep -m1 of historico
    for l in open(log, encoding="utf-8", errors="replace"):
        m = re.search(r"0[14][0-9A-F]{11}000", l)
        if m:
            return m.group(0)
    return None
nomes = {"macos": "mac", "ios": "iphone", "sim": "simulador"}
com = {p: 0 for p in nomes}
total = {p: 0 for p in nomes}
if plat in nomes:
    com[plat], total[plat] = 1, 1   # this run has the warning: it is its goal
eu = os.path.realpath(run)
for pasta in [x.rstrip("/") for x in sys.argv[5:]]:
    if pasta.endswith("-simbolos") or not os.path.isdir(pasta):
        continue
    nome_pasta = os.path.basename(pasta)
    for r in sorted(os.listdir(pasta), reverse=True):
        d = os.path.join(pasta, r)
        log = os.path.join(d, "jogo.log")
        if os.path.realpath(d) == eu or not os.path.isfile(log):
            continue
        pf = os.path.join(d, "plataforma.txt")
        if os.path.exists(pf):
            p = open(pf).read().strip()
        else:
            p = "ios" if "-ios" in nome_pasta else "sim" if "-sim" in nome_pasta else "macos"
        if p not in nomes or total[p] >= 10 or jogo(log) != gid:
            continue
        total[p] += 1
        if tem(log):
            com[p] += 1
sim_ = ["%s (%d de %d runs)" % (nomes[p], com[p], total[p]) for p in nomes if com[p]]
nao = ["%s (%d runs)" % (nomes[p], total[p]) for p in nomes if total[p] and not com[p]]
sem = [nomes[p] for p in nomes if not total[p]]
out = 'o aviso "%s" nas runs do mesmo jogo (as 10 mais novas de cada plataforma): aparece em %s' % (alvo, ", ".join(sim_) or "nenhuma")
if nao:
    out += ". Nao aparece em %s" % ", ".join(nao)
if sem:
    out += ". Sem runs do jogo em %s" % ", ".join(sem)
print(out)
PY
)
        [ -n "$plats" ] && printf '%s\n' "$plats" >> "$RUN/fatos.txt" &&
            rel "historico: ${plats#o aviso * nas runs do mesmo jogo (as 10 mais novas de cada plataforma): } (fatos.txt)"
    fi
    : > "$RUN/.historico"
}
# ajusta_contexto DIFF SRC: DIFF aplica em SRC com uma linha de contexto (git apply -C1), e nao com o contexto todo.
# Os arquivos que ele muda vao para um repositorio temporario, o patch aplica la com -C1, e o git diff de la vira o
# DIFF, com o contexto de verdade. SRC nao muda. 0 quando reescreveu, 1 quando nem assim aplica
ajusta_contexto() {
    local diff=$1 src=$2 tmp f
    # um diff sem as linhas "diff --git" entre os arquivos: com --recount, o git conta o "--- a/<proximo arquivo>" como
    # uma linha removida do hunk de antes (2026-11-01, o patch do qwen3.8 no am.swipc). Cada "--- a/X" seguido de
    # "+++ b/X" ganha o seu "diff --git a/X b/X"
    if ! grep -q '^diff --git ' "$diff"; then
        python3 -I - "$diff" <<'PY'
import re, sys
p = sys.argv[1]
lines = open(p, encoding="utf-8", errors="replace").read().split("\n")
out = []
for i, l in enumerate(lines):
    m = re.match(r"--- a/(\S+)", l)
    if m and i + 1 < len(lines) and lines[i + 1].startswith("+++ b/"):
        out.append("diff --git a/%s b/%s" % (m.group(1), lines[i + 1][6:].split()[0]))
    out.append(l)
open(p + ".cabecalhos", "w").write("\n".join(out))
PY
        if git -C "$src" apply --check --recount "$diff.cabecalhos" 2> /dev/null; then
            mv "$diff" "$diff.antes-do-ajuste" && mv "$diff.cabecalhos" "$diff"
            return 0
        fi
        rm -f "$diff.cabecalhos"
    fi
    if ! git -C "$src" apply --check --recount -C1 "$diff" 2> "$diff.hunk-erro"; then
        # qual hunk falhou: o git diz "error: patch failed: <arquivo>:<linha>" (2026-11-16). Antes, so "nao aplica"
        sed -nE 's/^error: patch failed: (.*)/hunk falhou em \1/p' "$diff.hunk-erro"
        rm -f "$diff.hunk-erro"
        return 1
    fi
    tmp=$(mktemp -d)
    git -C "$tmp" init -q && git -C "$tmp" config user.email lab@localhost && git -C "$tmp" config user.name lab || { rm -rf "$tmp"; return 1; }
    while IFS= read -r f; do
        [ -f "$src/$f" ] || continue
        mkdir -p "$tmp/$(dirname "$f")" && cp "$src/$f" "$tmp/$f"
    done <<< "$(git -C "$src" apply --numstat --recount -C1 "$diff" 2> /dev/null | cut -f3)"
    # --index e diff --cached: um arquivo que o patch cria nao esta no indice, e o git diff sem --cached o deixava fora
    git -C "$tmp" add -A && git -C "$tmp" commit -q -m base &&
        git -C "$tmp" apply --recount -C1 --index "$diff" && git -C "$tmp" diff --cached > "$diff.ajustado" &&
        [ -s "$diff.ajustado" ] && git -C "$src" apply --check "$diff.ajustado" 2> /dev/null &&
        mv "$diff" "$diff.antes-do-ajuste" && mv "$diff.ajustado" "$diff"
    local rc=$?
    rm -rf "$tmp" "$diff.ajustado"
    return $rc
}
# ---- o progresso cumulativo de uma falha (Fernando, 2026-11-01: "etapas separadas, com progresso cumulativo")
# assin_de SCAN_JSON: a assinatura da falha sem os deslocamentos (a mesma do historico)
assin_de() {
    python3 -I -c "import json,re,sys;print(re.sub(r'\+[0-9a-f]+\b','',json.load(open(sys.argv[1])).get('signature') or ''))" "$1" 2>/dev/null
}
# o diario de uma falha: progresso/<jogo>-<plataforma>/<assinatura>.md (e aviso-<hash> quando o objetivo e um aviso).
# Cada rodada com essa falha junta nele as suas tentativas (o que cada gerador tentou e o que o build, o ctest e o
# jogo disseram). Cada rodada entra com um cabecalho "# rodada" (a plataforma, a base e a marca "rodada de feature")
# e a linha "- plano desta rodada" com os lugares do plano.json. A objecao aberta do 4v ao plano tambem entra
# (diario_junta). Ele nunca e sobrescrito, nem quando a main muda, e a rodada seguinte o le inteiro como o
# tentativas.txt (o gen_patch.py manda as ultimas 8)
diario_de() {
    local slug alvo
    alvo=""
    [ "$(python3 -I -c "import json,sys;print(json.load(open(sys.argv[1])).get('outcome'))" "$RUN/scan.json" 2>/dev/null)" = "no failure logged" ] && alvo=$(alvo_aviso "$RUN/scan.json")
    if [ -n "$alvo" ]; then
        # o objetivo e um aviso: a chave leva um hash do texto do aviso, para as tentativas de outros avisos do mesmo
        # jogo nao entrarem na conta deste (2026-11-09). A assinatura fica so para as falhas com crash
        slug=$(printf '%s' "$alvo" | shasum | cut -c1-16)
        printf '%s/progresso/%s-%s/aviso-%s.md' "$HERE" "${idnow:-jogo}" "$TARGET" "${slug:-sem-aviso}"
    else
        slug=$(printf '%s' "$(assin_de "$RUN/scan.json")" | tr -c 'A-Za-z0-9._-' '_' | cut -c1-80)
        printf '%s/progresso/%s-%s/%s.md' "$HERE" "${idnow:-jogo}" "$TARGET" "${slug:-sem-assinatura}"
    fi
}
diario_herda() {
    local d nd nf="" primeira
    d=$(diario_de)
    printf '%s\n' "$d" > "$RUN/.diario"
    # a rodada antiga e o diario com o mesmo numero de tentativas: uma linha so, com a data da primeira tentativa (o
    # primeiro "# rodada" do diario). Sem diario, ou com outro numero, a linha da rodada antiga fica como antes
    nd=""; [ -s "$d" ] && nf=$(conta_feature "$d") && nd=$(( $(grep -c '^## ' "$d") - nf ))
    if [ -n "${HIST_N:-}" ] && [ "$nd" = "$HIST_N" ]; then
        primeira=$(sed -n 's/^# rodada \([^ ]*\) .*/\1/p' "$d" | head -1)
        ultima=$(sed -n 's/^# rodada \([^ ]*\) .*/\1/p' "$d" | tail -1)
        local bases
        bases=$(sed -n 's/^# rodada [^ ]* (.*, base \([^ ,)]*\).*/\1/p' "$d" | sort -u | wc -l | tr -d ' ')
        local ult24
        ult24=$(sed -n 's/^# rodada \([^ ]*\) .*/\1/p' "$d" | awk -v l="$(date -v-24H +%Y-%m-%d_%H%M%S)" '$1 >= l' | wc -l | tr -d ' ')
        cp "$d" "$RUN/tentativas.txt" &&
            rel "historico: $nd tentativas em $(grep -c '^# rodada ' "$d") run(s) distintas, de $bases base(s) (commit) distinta(s), $ult24 nas ultimas 24 h, a primeira em ${primeira:-$HIST_RODADA}, a ultima em ${ultima:-$HIST_RODADA}, com $HIST_QUAL, no diario da falha $(basename "$(dirname "$d")")"
    else
        [ -n "${HIST_N:-}" ] && rel "historico: $HIST_N tentativas (e ${HIST_F:-0} de feature) de $HIST_RODADA, com $HIST_QUAL: ${HIST_OK:-0} com veredito do jogo, $(( HIST_N - ${HIST_OK:-0} )) sem"
        [ -s "$d" ] && cp "$d" "$RUN/tentativas.txt" && rel "historico: o diario da falha ($nd tentativas e $nf de feature, $(basename "$(dirname "$d")"))"
    fi
    # a objecao do 4v que o patch da rodada de antes nao resolveu (diario_junta) entra nos fatos do planejador como
    # hipotese aberta: em 2026-11-05 o patch do ring partiu de um plano com "Look for the other ~1200 MiB first"
    local obj
    [ -s "$d" ] && obj=$(awk '/^# rodada /{o=""} /^- objecao aberta do 4v/{o=$0} END{print o}' "$d")
    [ -n "${obj:-}" ] && printf 'hipotese aberta, nao medida: %s\n' "${obj#- }" >> "$RUN/fatos.txt" &&
        rel "historico: a objecao do 4v que o patch de antes nao resolveu entra nos fatos (hipotese aberta)"
    stat -f %z "$RUN/tentativas.txt" 2>/dev/null > "$RUN/.herdado" || echo 0 > "$RUN/.herdado"
}

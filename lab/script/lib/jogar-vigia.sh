# jogar-vigia.sh (parte 4)
alvo_aviso() {
    python3 -I - "$1" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
# an MME macro that runs in the interpreter runs correctly: the line is a hint for speed, not a defect. The local
# models gave no native macro in 2 runs of 3 generators (2026-10-29, 2026-10-30), so it is no goal here
def skip(x):  # the scan gives such a line as {"area": "mme", "kind": "macro", "what": <hash>}
    return (x.get("area"), x.get("kind")) == ("mme", "macro") or "interpreted" in str(x.get("message", ""))
# a short "what" ("0" for "gpu class 0", 2026-10-30) matches any line: the goal is then "area kind what"
def name(x):
    t = str(x.get("what", ""))
    return t if len(t) >= 6 else "%s %s %s" % (x.get("area", ""), x.get("kind", ""), t)
# a warning that 3 generators could not remove is given up (desistidos/<id>-<TARGET>.txt, written at the round's end): on
# 2026-10-30 the Mac's Z-A stopped twice at the FP64 warning, and the warnings after it got no round
# a host pointer ("image 0x11f9ba080") changes from run to run: the goal is the text before it. On 2026-10-31 the
# storage image warning was in desistidos 9 times, each with a new pointer, and took 8 of 10 rounds. The prefix also
# keeps "alvo in texts" of the verdict true while the warning stays (the full text with the old pointer never matched)
import os, re
def cut(t):
    t = str(t).strip()
    h = re.search(r"\b0x[0-9a-f]{6,}\b", t)
    return (t[:h.start()].rstrip() if h else t) or t
_d = os.environ.get("DESISTIDOS", "")
# M210: a blank line of desistidos is no warning (a "" there came from a round whose goal was the empty warning)
gone = set(cut(l) for l in open(_d) if l.strip()) if _d and os.path.exists(_d) else set()
# a warning that the Vulkan device of the platform explains (probe _vkcaps in jogo.log) is no goal: no patch of the code
# gives the device the feature. On 2026-11-01 the 3 levels spent 50 min on "subgroup ballot/shuffle unavailable", and
# the simulator GPU had only the basic subgroup operation (ops 0x1)
_caps = ""
_log = os.path.join(os.path.dirname(os.path.abspath(sys.argv[1])), "jogo.log")
if os.path.exists(_log):
    _m = re.search(r"probe: vkcaps .*", open(_log, encoding="utf-8", errors="replace").read())
    _caps = _m.group(0) if _m else ""
def _cap(rx):
    m = re.search(rx, _caps)
    return int(m.group(1), 0) if m else None
_device = []   # (part of the warning, why the device explains it)
if _caps:
    if _cap(r"translator subgroup stages (0x[0-9a-f]+)") == 0:
        _device.append(("subgroup ballot/shuffle unavailable", "the device gives no subgroup stage with ballot, shuffle and arithmetic"))
    if (_cap(r"translator subgroup stages (0x[0-9a-f]+)") or 0) & 0x10 == 0:
        _device.append(("fragment derivative convergence unavailable", "the device gives no subgroup operations in the fragment stage"))
    if _cap(r"infnan64 (\d)") == 0:
        _device.append(("FP64 float controls unavailable", "the device does not preserve inf and NaN in 64-bit floats"))
    if _cap(r"shaderFloat64 (\d)") == 0:
        _device.append(("shaderFloat64 is unavailable", "the device has no shaderFloat64"))
def device(t):
    return next((w for k, w in _device if k in t), None)
_skipped = []
def keep(t):
    w = device(t)
    if w:
        _skipped.append("%s: %s" % (cut(t), w))
    return not w
# M198: a warning with no text is no goal. On 2026-11-05 the warning "" was the goal of 15 rounds, and no patch can
# remove a text that is not there
m = [x for x in d.get("missed") or [] if not skip(x) and cut(name(x)).strip() and cut(name(x)) not in gone and keep(name(x))]
w = [x for x in d.get("warnings") or [] if not skip(x) and cut(x.get("message", "")).strip() and
     cut(x.get("message", "")) not in gone and keep(x.get("message", ""))]
if _skipped:
    with open(os.path.join(os.path.dirname(os.path.abspath(sys.argv[1])), "avisos-do-device.txt"), "w") as f:
        f.write("\n".join(dict.fromkeys(_skipped)) + "\n")
print(cut(name(m[0])) if m else (cut(w[0].get("message", "")) if w else ""))
PY
}
# vigia_mac DIR GID LOG: o vigia do Mac, em segundo plano enquanto o jogo roda. A cada 10 s le LOG (vigia_jogo). No
# primeiro problema grava DIR/vigia.txt e manda SIGTERM ao jogo: o SDL faz dele um quit, e o jogo sai limpo em 1 s (fase 0
# do plano modos-de-teste). O jogo e o processo GID com --shot=DIR/shot nos argumentos: so o desta execucao
vigia_mac() {
    local dir=$1 gid=$2 log=$3 motivo p pj t
    while sleep 10; do
        pj=""
        for p in $(pgrep -x "$gid"); do
            ps -o args= -p "$p" 2>/dev/null | grep -qF -- "--shot=$dir/shot" && pj=$p
        done
        [ -n "$pj" ] || continue   # o jogo ainda nao abriu, ou ja saiu: jogar_mac para este vigia
        motivo=$(vigia_jogo "$dir" "$log" "$dir") && continue
        vigia_para "$motivo" "$dir"
        kill -TERM "$pj"
        for t in 1 2 3 4 5 6 7 8 9 10; do kill -0 "$pj" 2>/dev/null || return 0; sleep 1; done
        kill -KILL "$pj"
        return 0
    done
}
# vigia_para MOTIVO DIR: o motivo do vigia em DIR/vigia.txt, a pasta da execucao. A etapa 2 le o arquivo pela pasta de
# fonte.txt, e nao toma uma parada do vigia por morte ou travamento
vigia_para() { printf '%s\n' "$1" > "$2/vigia.txt"; info "O vigia parou o jogo: $1"; }
# vigia_jogo RUNDIR LOG [SHOTS]: o vigia do modo "Ate o erro" (Fernando, 2026-11-18). Le o log de uma execucao que ainda
# roda. Uma falha, ou um aviso que o objetivo pegaria: imprime "falha <assinatura>" ou "aviso <texto>" e sai com 1. Nada:
# sai com 0. O mesmo resumo da etapa 2 e o mesmo alvo_aviso: o objetivo da rodada e o problema que parou o jogo. Com
# SHOTS (as capturas: o Mac e o iPhone, nao o simulador), tambem a imagem (plano vigia-fps-imagem, parte A): a cada 30 s
# vigia_imagem roda em segundo plano, e uma linha dele em vigia/imagem.txt e o problema "imagem <texto>"
vigia_jogo() {
    local v=$1/vigia id o
    mkdir -p "$v" && cp "$2" "$v/jogo.log" 2>/dev/null || return 0
    "$SCAN_BIN" --scan-log "$v/jogo.log" > "$v/scan.json" 2>/dev/null || return 0
    o=$(python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); print("" if d.get("outcome") == "no failure logged" else d.get("signature") or d.get("outcome"))' "$v/scan.json" 2>/dev/null)
    [ -n "$o" ] && { printf 'falha %s\n' "$o"; return 1; }
    id=$(grep -m1 -aoE '0[14][0-9A-F]{11}000' "$v/jogo.log" | head -1)
    o=$(DESISTIDOS=$HERE/desistidos/$id-$TARGET.txt alvo_aviso "$v/scan.json")
    [ -n "$o" ] && { printf 'aviso %s\n' "$o"; return 1; }
    [ -n "${3:-}" ] || return 0
    [ -s "$v/imagem.txt" ] && { cat "$v/imagem.txt"; return 1; }
    if [ "${SNX_BASE_MODO:-}" = erro ] && [ ! -e "$(fps_feito_arq "${AUTO_JOGO:-}")" ] && ! grep -qi 'draw skipped' "$v/jogo.log"; then
        vigia_fps "$v/jogo.log" "$(fps_piso "${AUTO_JOGO:-}")" || return 1
    fi
    # uma checagem por vez, 30 s depois do fim da ultima. A saida vai para /dev/null: o $(...) de quem chama nao espera
    if [ ! -e "$v/imagem.rodando" ] && [ $(( $(date +%s) - $(cat "$v/imagem-t" 2>/dev/null || echo 0) )) -ge 30 ]; then
        : > "$v/imagem.rodando"
        ( vigia_imagem "$1" "$3"; rm -f "$v/imagem.rodando" ) > /dev/null 2>&1 &
    fi
    return 0
}
# vigia_imagem RUNDIR SHOTS: a checagem da imagem do vigia, sobre uma copia do resumo (vigia/imagem-scan.json): imagem.py
# (a tela branca ou preta) e, com o video de referencia do jogo, referencia.py (o cache dele deixa a chamada em segundos).
# --estaveis deixa de fora a captura mais nova e as de menos de 2 s, que o jogo ainda pode escrever. Um "image wrong" ou
# "image differs" vai para vigia/imagem.txt. vigia/imagem-t tem a hora do fim. Os erros dos dois vao para
# vigia/imagem.err: em 2026-11-18 o referencia.py nao escreveu nada numa run do Pokopia com 14 capturas diferentes, e
# o /dev/null nao disse por que
vigia_imagem() {
    local v=$1/vigia s=$2 tid o rc
    cp "$v/scan.json" "$v/imagem-scan.json" 2>/dev/null || return 0
    python3 -I "$HERE/imagem.py" "$v/imagem-scan.json" "$s" --estaveis > /dev/null 2>> "$v/imagem.err" ||
        { rc=$?; printf '%s imagem.py saiu com %s\n' "$(date +%T)" "$rc" >> "$v/imagem.err"; }
    tid=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("title_id", ""))' "$v/imagem-scan.json" 2>/dev/null)
    if [ -n "$tid" ] && [ -s "$HERE/referencias/$tid/index.json" ]; then
        python3 -I "$HERE/referencia.py" compara "$v/imagem-scan.json" "$s" "$HERE/referencias/$tid" --estaveis > /dev/null \
            2>> "$v/imagem.err" || { rc=$?; printf '%s referencia.py saiu com %s\n' "$(date +%T)" "$rc" >> "$v/imagem.err"; }
    fi
    o=$(python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["failure"]["fatal"] if d.get("outcome") in ("image wrong", "image differs") else "")' "$v/imagem-scan.json" 2>/dev/null)
    [ -n "$o" ] && printf 'imagem %s\n' "$o" > "$v/imagem.txt"
    date +%s > "$v/imagem-t"
}
# vigia_fps LOG PISO (M1215): depois de 60 s, 3 linhas perf seguidas abaixo de PISO param o jogo no modo Ate o erro
vigia_fps() {
    python3 -I - "$1" "${2:-60}" <<'PY'
import re, sys
piso = float(sys.argv[2])
perf = []
last_t = 0.0
for l in open(sys.argv[1], encoding="utf-8", errors="replace"):
    mt = re.match(r"^\[\s*(\d+(?:\.\d+)?)\]", l)
    if mt:
        last_t = float(mt.group(1))
    mp = re.match(r"^\[\s*(\d+(?:\.\d+)?)\]\s+perf:\s+(\d+(?:\.\d+)?)\s+frames a second", l)
    if mp:
        perf.append((float(mp.group(1)), float(mp.group(2))))
if len(perf) >= 3 and perf[-1][0] >= 60.0 and last_t - perf[-1][0] <= 20.0:
    u3 = [f for _, f in perf[-3:]]
    if all(f < piso for f in u3):
        print("fps %.1f under %g at %.1f s" % (sum(u3) / 3.0, piso, perf[-1][0]))
        sys.exit(1)
PY
}
# o fps medio do log (linhas "perf:" do --stats), ou vazio

# jogar-mac.sh (parte 3)
base_modo() { [ "${SNX_MODO:-}" = manual ] && [ "$1" != 1 ] && return 0; printf '%s\n' "${SNX_MODO:-}"; }
# secs_base SECS: o tempo da run da base. O modo "Por X minutos": SNX_MINUTOS * 60. Os outros: SECS
secs_base() { if [ "${SNX_MODO:-}" = minutos ]; then echo $((${SNX_MINUTOS:-1} * 60)); else echo "$1"; fi; }
# secs_roteiro SCRIPT SECS FPS: o tempo de uma execucao com o script= SCRIPT. Um script em frames (Nf) dura o roteiro todo:
# o ultimo frame dividido por FPS (o fps_limit da execucao) mais 20 s de boot, se for maior que SECS. Com roteiro, um
# jogo vai ate 15 min (Fernando, 2026-11-10). O roteiro do Z-A vai ao frame 13000 (13000 / 15 fps + 20 s = 887 s): o
# teto sobe para 900 s (2026-11-16). Outro script: SECS
secs_roteiro() {
    local s=$2 nf
    if [[ "$1" == *f:* ]]; then
        nf=$(printf '%s' "$1" | grep -oE '[0-9]+f:' | tr -d 'f:' | tail -1)
        [ $((nf / $3 + 20)) -gt "$s" ] && s=$((nf / $3 + 20))
        [ "$s" -gt 900 ] && s=900
    fi
    printf '%s\n' "$s"
}
_mac_tas_rec() {
    local gid=$1 lim=$2 replay=$3
    if [ "${SNX_BASE_MODO:-}" = manual ]; then
        segs=0 teto=86400 rec=(--input_record=9)
        info "Jogue no Mac. Feche a janela do jogo quando terminar."
    elif [ -n "$replay" ]; then
        rec=(--input_replay=9)
        local _tas_av
        _tas_av=$(python3 -I "$HERE/tas.py" check-fps "$DATA/recompiled/$gid/tas/$gid.9.snxtas" "${lim:-15}" 2>/dev/null)
        [ -n "$_tas_av" ] && { aviso "$_tas_av"; rel "$_tas_av" 2>/dev/null || :; }
    elif [[ " ${*:4} " != *" --input_record="* ]] && [[ " ${*:4} " != *" --input_replay="* ]]; then
        rec=(--input_record=8)
    fi
}
_mac_tas_tag() {
    local g=$1 gid=$2 lim=$3 r0=$4
    if [ "${SNX_BASE_MODO:-}" = manual ] && [ -f "$g/tas/$gid.9.snxtas" ]; then
        python3 -I "$HERE/tas.py" tag-fps "$g/tas/$gid.9.snxtas" "${lim:-15}" 2>/dev/null || :
    elif [ "$r0" = "--input_record=8" ] && [ -f "$g/tas/$gid.8.snxtas" ]; then
        python3 -I "$HERE/tas.py" tag-fps "$g/tas/$gid.8.snxtas" "${lim:-15}" 2>/dev/null || :
    fi
}
jogar_mac() {
    # SNX_TOQUES=1: o botao A (bit 0 da mascara do npad) a cada 3 s, dos 6 s ate 3 s antes do fim. Sem entrada, 60 s
    # mostram so os menus (o Wonder e o Odyssey ficaram limpos ali, 2026-10-30). Cada rodada usa a mesma entrada
    local toques="" t nome="" press=300
    export JOGO_DIR=""
    if [ "${SNX_TOQUES:-0}" = 1 ]; then
        for ((t = 6000; t < ${2:-60} * 1000 - 3000; t += 3000)); do toques="${toques:+$toques,}$t:1"; done
    fi
    # SNX_JOGA=1 (o exploratorio jogando sozinho): o roteiro do jogo, os botoes e o nome, como no iPhone (2026-11-02)
    # SNX_ROTEIRO (a theory's roteiro: field, 2026-11-06): that file in place of the game's own
    # SNX_KOSMIC=1: the game runs on KosmicKrisp in place of MoltenVK, set by environment variables only, no build.
    local rot=${SNX_ROTEIRO:-$HERE/roteiros/$1.ini}
    if [ "${SNX_JOGA:-}" = 1 ] && [ -s "$rot" ]; then
        toques=$(grep -m1 '^script=' "$rot" | cut -d= -f2-)
        nome=$(grep -m1 '^tipo=' "$rot" | cut -d= -f2-)
        press=$(grep -m1 '^press=' "$rot" | cut -d= -f2-)
        press=${press:-300}
    fi
    # SNX_BASE_MODO=manual (o modo "Eu jogo", so a run da base): sem roteiro e sem nome, a pessoa joga. As outras runs desse
    # modo (o patch, o fps, a imagem) tocam a entrada gravada da run manual, quando ela existe (plano modos-de-teste)
    local replay=""
    [ "${SNX_MODO:-}" = manual ] && [ -z "${SNX_BASE_MODO:-}" ] && [ -s "$DATA/recompiled/$1/tas/$1.9.snxtas" ] && replay=1
    # sem a gravacao da pessoa, o modo "Eu jogo" nao toca o roteiro no lugar dela (2026-11-19: a run manual nao abriu, e
    # a run da imagem tocou o roteiro, como se fosse o jogo dela)
    if [ "${SNX_MODO:-}" = manual ] && [ -z "${SNX_BASE_MODO:-}" ] && [ -z "$replay" ]; then
        erro "Modo Eu jogo: sem a gravacao $DATA/recompiled/$1/tas/$1.9.snxtas. Jogue a run da base primeiro."
        printf '%s\n' "modo Eu jogo sem a gravacao da run da base" > "$RUNS_DIR/.parou"
        return 1
    fi
    if [ "${SNX_BASE_MODO:-}" = manual ] || [ -n "$replay" ]; then toques="" nome=""; fi
    local gid=$1 secs=$2 rt=$3 g dir abi_game abi_src a
    shift 3
    # o objetivo fps: --fps_limit=0 vira o teto do alvo, SNX_FPS_ALVO (120, testar-macos.sh), e --vsync=0, para a tela de
    # 60 Hz nao ser o teto (Fernando, 2026-11-13). Sem SNX_FPS_ALVO, o jogo roda sem limite (plano explora-60fps 1.2)
    # 2026-11-16: o Switch 2 segue a regra do Switch 1 (o fps_limit, o tempo, as capturas e a qualidade). So o jogo diz
    # qual console ele e
    local fpsrun="" lim
    case " $* " in *" --fps_limit=0 "*) fpsrun=1 ;; esac
    if [ -n "$fpsrun" ] && [ -n "${SNX_FPS_ALVO:-}" ]; then
        local s1=()
        lim=$SNX_FPS_ALVO
        for a in "$@"; do case $a in --fps_limit=0) s1+=("--fps_limit=$lim" --vsync=0) ;; *) s1+=("$a") ;; esac; done
        set -- "${s1[@]}"
    fi
    # um jogo de Switch 2: memory_fit_mode=1 (Off), como no iPhone (ios_fps). Com Auto, o jogo ve so a memoria livre do Mac.
    # Em 2026-11-11 o jogo teve 6011 MiB e nao 10240, e saiu aos 5.7 s. log=2: o maximo de logs do Switch 2 (Fernando,
    # 2026-11-06). Uma chave que quem chama da (uma variante de teoria) vence esta
    local extra; extra=$(chaves_apple | sed 's/^[^.]*\./--/'); is_sw2 "$gid" && extra="--memory_fit_mode=1 --log=2 $extra"   # chaves_apple
    for a in $extra; do case " $* " in *" ${a%%=*}="*) ;; *) set -- "$@" "$a" ;; esac; done
    # o roteiro com script= em frames (Nf): a execucao dura o roteiro todo, nao os 60 s padrao. O ultimo frame dividido
    # pelo fps_limit da execucao (lim, 15 por padrao) mais 20 s de boot, se for maior que o secs dado
    # o modo "Por X minutos" (SNX_BASE_MODO=minutos): o tempo e o que a pessoa deu, nao o do roteiro
    [ "${SNX_BASE_MODO:-}" != minutos ] && secs=$(secs_roteiro "$toques" "$secs" "${lim:-15}")
    # o exploratorio compara as capturas com um video de gameplay (referencia.py, etapa 2): uma captura a cada 15
    # presents (1 s a 15 fps), nos jogos de Switch 1 e de Switch 2
    if [ -n "${SNX_EXPLORA:-}" ] && [ -z "${SNX_SEM_CAPTURAS:-}" ] && [[ " $* " != *" --shot_every="* ]]; then
        set -- "$@" --shot_every=15
    fi
    g=$DATA/recompiled/$gid
    [ -n "${SNX_EXPLORA:-}" ] && sem_save "$gid"
    abi_game=$(head -1 "$g/$gid.abi" 2>/dev/null)
    abi_src=$(sed -nE 's/^#define SNX_ABI ([0-9]+).*/\1/p' "$TOOLS/src/common/cpu/aarch64/cpu.h")
    local porque=""
    if [ ! -x "$g/$gid" ] || [ ! -f "$g/${gid}_code.so" ]; then porque="sem o jogo de macOS em $g"
    elif [ "$abi_game" != "$abi_src" ]; then porque="o codigo do jogo e do ABI $abi_game e o runtime e do $abi_src"
    elif codigo_velho "$g" "${SRC:-$TOOLS}"; then
        porque="os arquivos do ABI mudaram desde o codigo do jogo ($(head -1 "$g/built-from.txt" 2>/dev/null | cut -c1-9 | grep . || echo sem carimbo))"
    fi
    if [ -n "$porque" ]; then
        info "$porque: recompilando (de 4 a 60 minutos)..."
        nice -n 10 "$HERE/recompila-mac.sh" "$gid" > "$RODADAS/recompile-$gid.txt" 2>&1 ||
            { erro "A recompilacao falhou ($RODADAS/recompile-$gid.txt)."; return 1; }
        codigo_carimba "$g" "${SRC:-$TOOLS}"
    fi
    # SNX_KOSMIC=1: the game runs on KosmicKrisp in place of MoltenVK, set by environment variables only, no build. It
    # tells a MoltenVK bug from a bug of the runtime when an image fails (investigacoes/2026-11-13-za-paredes-moltenvk.md)
    local vk_lib=$L/lab/mvk-macos/libMoltenVK.dylib vk_dyld=$L/lab/mvk-macos vk_icd="" vk_nome=MoltenVK
    if [ "${SNX_KOSMIC:-}" = 1 ]; then
        vk_dyld=$HOME/VulkanSDK/1.4.363.0/macOS/lib
        vk_lib=$vk_dyld/libvulkan.1.dylib
        vk_icd=$HOME/VulkanSDK/1.4.363.0/macOS/share/vulkan/icd.d/libkosmickrisp_icd.json
        vk_nome=KosmicKrisp
        [ -f "$vk_lib" ] && [ -f "$vk_icd" ] || { erro "Sem o KosmicKrisp em $vk_dyld."; return 1; }
    fi
    dir=$RUNS_DIR/$(date +%Y-%m-%d_%H%M%S)-$gid-mac
    mkdir -p "$dir"
    export JOGO_DIR=$dir
    # uma copia so, sobrescrita: uma copia de 88 MB por rodada encheu 4,9 GiB em uma noite (2026-10-30)
    # com a marca deste jogo e a copia la, uma run parada no meio deixou o runtime trocado em $g/$gid: a copia de antes fica
    if [ "$(cat "$RODADAS/.runtime-trocado" 2>/dev/null)" != "$gid" ] || [ ! -f "$HOME/Documents/ScarletNX/lab/iphone/runtime-de-antes-$gid" ]; then
        cp -p "$g/$gid" "$HOME/Documents/ScarletNX/lab/iphone/runtime-de-antes-$gid"
    fi
    printf '%s\n' "$gid" > "$RODADAS/.runtime-trocado"   # sair() devolve o runtime de antes se a passada parar aqui
    # um arquivo novo e um mv, nunca um cp por cima: o macOS guarda a assinatura do executavel pelo vnode, e um cp no
    # mesmo inode logo depois de outro deu "Killed: 9" na 2a execucao da etapa 1 (2026-11-04 23:19, 2026-11-05 08:05)
    cp "$rt" "$g/$gid.novo" && mv -f "$g/$gid.novo" "$g/$gid" ||
        { erro 'A copia do runtime falhou'; rm -f "$g/$gid.novo" "$RODADAS/.runtime-trocado"; return 1; }
    : > "$DATA/state/recompiled/$gid/$gid.log" 2>/dev/null || :
    # os modelos do Ollama saem da memoria antes do jogo: eles ocupam de 12 a 24 GB da memoria unificada, e o
    # orcamento de memoria do runtime pode depender do que o Mac tem livre (2026-10-29, um MapPhysicalMemory com
    # LimitReached no Z-A). O jogo roda com a memoria de um uso normal. O Ollama carrega de novo quando precisa
    # o fps quer o Mac livre (Q1 do plano explora-60fps): sem outro build nem recompile, e sem os modelos locais
    [ -n "$fpsrun" ] && wait_machine_free
    antes_de_pesar "o jogo"
    # o modo "Eu jogo": sem tempo (--seconds=0), ate a pessoa fechar a janela, com a entrada gravada no slot 9
    # (tas/<id>.9.snxtas na pasta do jogo). As outras runs do modo tocam essa entrada. Um dia de teto no limite
    local segs=$secs teto=$((secs + 120)) rec=() sa=()
    _mac_tas_rec "$gid" "${lim:-15}" "$replay" "$@"
    # sem --seconds, a run nao tem limite: o runtime recusa --seconds=0 ("requires a positive number", 2026-11-19)
    [ "$segs" = 0 ] || sa=(--seconds="$segs")
    info "Rodando $gid no Mac por $([ "$segs" = 0 ] && echo "quanto voce jogar" || echo "$secs s") com $rt..."
    # o modo "Ate o erro" (SNX_BASE_MODO=erro): o vigia roda em segundo plano, e o jogo na frente (o Ctrl+C chega a ele)
    local vpid=""
    if [ "${SNX_BASE_MODO:-}" = erro ]; then vigia_mac "$dir" "$gid" "$DATA/state/recompiled/$gid/$gid.log" & vpid=$!; fi
    ( cd "$g" && { [ -z "$vk_icd" ] || export VK_DRIVER_FILES=$vk_icd; } &&
        HOME=$LAB_HOME SDL_VULKAN_LIBRARY=$vk_lib DYLD_LIBRARY_PATH=$vk_dyld \
        limite "$teto" nice -n 10 "./$gid" ${sa[@]+"${sa[@]}"} --shot="$dir/shot" --stats=2 ${toques:+--script="$toques"} ${toques:+--press_len=$press} \
            ${nome:+--swkbd_text="$nome"} ${rec[@]+"${rec[@]}"} "$@" > "$dir/run.log" 2>&1 ) || { local rc_j=$?; [ -s "$dir/vigia.txt" ]; } || {
        # 142 = o SIGALRM do limite. Outro codigo e o jogo que saiu sozinho (um crash em 0,4 s dizia "estourou o limite")
        local por="estourou o limite de $teto s"; [ "$rc_j" = 142 ] || por="saiu com o codigo $rc_j"
        erro "O jogo $por no Mac"
        printf '%s\n' "o jogo $por no Mac" > "$RUNS_DIR/.parou"
    }
    if [ -n "$vpid" ]; then kill "$vpid" 2>/dev/null; wait "$vpid" 2>/dev/null; fi
    cp -p "$HOME/Documents/ScarletNX/lab/iphone/runtime-de-antes-$gid" "$g/$gid.novo" && mv -f "$g/$gid.novo" "$g/$gid"   # o runtime de antes volta sempre
    rm -f "$RODADAS/.runtime-trocado"
    _mac_tas_tag "$g" "$gid" "${lim:-15}" "${rec[0]:-}"
    cp "$DATA/state/recompiled/$gid/$gid.log" "$dir/game.log" 2>/dev/null || :
    [ -s "$dir/game.log" ] || cp "$dir/run.log" "$dir/game.log"
    [ "$vk_nome" = KosmicKrisp ] && printf 'the driver that runs: %s\n' "$vk_nome" >> "$dir/game.log"
    info "Resultado no Mac: $(grep -c . "$dir/game.log") linhas de log (pasta $dir)"
    return 0
}
# o objetivo de uma rodada no Mac, do resumo: falha (o jogo caiu), aviso (o log tem missed ou warnings), fps ou imagem.
# No exploratorio a ordem e falha, aviso, fps, imagem (plano explora-60fps, Fernando, 2026-11-13). Uma cena de 20 ou
# mais capturas erradas seguidas vem antes do fps (2026-11-17): o "image differs" da
# comparacao com o video (referencia.py, etapa 2) espera o objetivo imagem, e ate la o resumo volta a "no failure
# logged" (imagem_adia). O fps acaba com o arquivo de fps_feito, e so entao vem a imagem
objetivo() {
    local o r
    o=$(python3 -I - "$RUN/scan.json" <<'PY'
import json, os, sys
d = json.load(open(sys.argv[1]))
if d.get("outcome") == "image differs" and os.environ.get("SNX_EXPLORA"):
    # Fernando, 2026-11-17: a scene of LONGA bad captures in a row goes before the fps (the Pokopia's dark Pokedex, 20
    # captures, waited behind an fps goal that never ended)
    cenas = (d.get("referencia") or {}).get("cenas") or []
    print("imagem!" if max([c.get("capturas", 0) for c in cenas] or [0]) >= 20 else "imagem?")
elif d.get("outcome") != "no failure logged":
    print("falha")
else:
    print("aviso?")
PY
)
    # the same list as alvo_aviso, with the warnings given up (desistidos/<id>-<TARGET>.txt) left out. The etapa 2 calls
    # this before historico exports DESISTIDOS, so the path comes from the log of this run. On 2026-11-13 the Z-A of the
    # Mac had its 2 warnings in desistidos: this saw them and said "aviso", alvo_aviso then gave "", and 9 rounds tried to
    # remove the first line of the log
    local id
    id=$(grep -m1 -oE '0[14][0-9A-F]{11}000' "$RUN/jogo.log" 2>/dev/null | head -1)
    # a imagem antes do fps (Fernando, 2026-11-18, plano vigia-fps-imagem): um jogo que desenha errado roda mais rapido
    # (uma tela preta, um draw pulado), e o fps de uma imagem errada mede a coisa errada. No exploratorio: aviso, imagem
    # (ate imagem_feito), fps (ate fps_feito), e depois fim. Fora dele, o fps como antes
    if [ "$o" = "aviso?" ] || [ "$o" = "imagem?" ] || [ "$o" = "imagem!" ]; then
        local _iarq _ibase _curbase
        _iarq=$(imagem_feito_arq "${AUTO_JOGO:-}")
        if [ -f "$_iarq" ]; then
            _ibase=$(sed -n 's/^base://p' "$_iarq" | head -1)
            _curbase=$(git -C "${SRC:-${TOOLS:-.}}" rev-parse --short HEAD 2>/dev/null || :)
            [ -n "$_ibase" ] && [ -n "$_curbase" ] && [ "$_ibase" != "$_curbase" ] && rm -f "$_iarq"
        fi
        if [ -n "$(DESISTIDOS=$HERE/desistidos/$id-$TARGET.txt alvo_aviso "$RUN/scan.json")" ]; then r=aviso
        elif [ -z "${SNX_EXPLORA:-}" ]; then r=fps
        # o simulador fica sem o objetivo imagem: o Metal dele desenha preto num drawIndexed com base vertex (jogar_sim)
        elif [ "${TARGET:-}" != sim ] && [ ! -e "$_iarq" ]; then r=imagem
        elif [ ! -e "$(fps_feito_arq "${AUTO_JOGO:-}")" ]; then r=fps
        elif [ ! -e "$(estavel_feito_arq "${AUTO_JOGO:-}")" ]; then r=estavel
        else r=fim; fi
        case $o in imagem?|imagem!) [ "$r" != imagem ] && imagem_adia "$RUN/scan.json" ;; esac
        o=$r
    fi
    printf '%s\n' "$o"
}
# imagem_feito_arq ID: o arquivo que marca o objetivo imagem como feito nesta passada exploratoria (sem diferenca, ou
# SNX_SEM_PATCH rodadas sem patch aceito). Depois dele vem o fps
imagem_feito_arq() { printf '%s/.imagem-feita-%s-%s\n' "$RODADAS" "$1" "$TARGET"; }
# imagem_numeros SCAN (M1234): quantas capturas a referencia comparou, quantas casaram e ate que segundo do video, para
# um "600 s sem diferir" nao passar com uma ou duas capturas. Vazio sem o campo referencia
imagem_numeros() {
    python3 -I -c '
import json, sys
try:
    r = json.load(open(sys.argv[1])).get("referencia") or {}
except (OSError, ValueError):
    r = {}
if "capturas" in r:
    print("%s capturas, %s julgadas, %s casadas, video ate %s s" % (
        r["capturas"], r.get("julgadas", "?"), r.get("casadas", "?"), r.get("ultimo_tempo_casado_s", "?")))
' "$1" 2>/dev/null
}
# imagem_feito ID MOTIVO [NUMEROS]: o objetivo imagem acabou, e a passada segue para o fps. NUMEROS (M1234) vai no motivo.
# A linha cita o piso do fps do jogo (fps_piso, M1233): o objetivo seguinte tem uma meta, e o numero dela vem aqui
imagem_feito() {
    local motivo=$2${3:+ ($3)} sha
    sha=$(git -C "${SRC:-${TOOLS:-.}}" rev-parse --short HEAD 2>/dev/null || :)
    { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M')" "$motivo"; [ -n "$sha" ] && printf 'base:%s\n' "$sha"; } > "$(imagem_feito_arq "$1")"
    rel "PROXIMA: o objetivo imagem esta feito ($motivo). A rodada seguinte parte para o fps, piso de $(fps_piso "$1") fps ($(imagem_feito_arq "$1"))."
}
# fps_feito_arq ID: o arquivo que marca o objetivo fps como feito nesta passada exploratoria (rodadas*/.fps-feito-<id>-<alvo>)
fps_feito_arq() { printf '%s/.fps-feito-%s-%s\n' "$RODADAS" "$1" "$TARGET"; }
# fps_feito ID MOTIVO: o objetivo fps acabou (a meta, ou SNX_FPS_RODADAS rodadas sem patch). Ele vem depois da imagem
# (2026-11-18): com os dois feitos, o objetivo segue para estabilidade
fps_feito() {
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M')" "$2" > "$(fps_feito_arq "$1")"
    rel "PROXIMA: o objetivo fps esta feito ($2). A rodada seguinte parte para a estabilidade ($(fps_feito_arq "$1"))."
}
# estavel_feito_arq ID: o objetivo estabilidade (M1239), N runs seguidas sem falha apos o fps
estavel_feito_arq() { printf '%s/.estavel-feito-%s-%s\n' "$RODADAS" "$1" "$TARGET"; }
estavel_feito() {
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M')" "$2" > "$(estavel_feito_arq "$1")"
    rel "PROXIMA: o objetivo estabilidade esta feito ($2). A rodada seguinte acaba o jogo ($(estavel_feito_arq "$1"))."
}
# imagem_adia SCAN: o "image differs" de SCAN espera o objetivo imagem. O resumo volta a "no failure logged", e a falha da
# imagem fica em referencia.adiada: o veredito do aviso e do fps nao a conta como uma falha do patch
imagem_adia() {
    python3 -I - "$1" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
if d.get("outcome") == "image differs":
    d.setdefault("referencia", {})["adiada"] = {k: d.get(k) for k in ("outcome", "failure", "signature")}
    d.update(outcome="no failure logged", failure=None, signature=None)
    json.dump(d, open(sys.argv[1], "w"), ensure_ascii=False)
PY
}
# imagem_sem_juiz SCAN: a causa, quando o juiz de imagem (referencia.py --juiz) nao rodou e o resumo nao tem falha de
# imagem. Vazio quando o juiz rodou, quando ha falha, ou quando o jogo nao tem video de referencia (sem referencia.juiz)
imagem_sem_juiz() {
    python3 -I -c "import json,sys
d=json.load(open(sys.argv[1]))
j=(d.get('referencia') or {}).get('juiz')
print(j.get('causa') or 'sem causa' if j is not None and not j.get('rodou') and d.get('outcome') not in ('image differs', 'image wrong') else '')" "$1" 2>/dev/null
}
# o alvo de um aviso: o primeiro "missed" ou "warning" do resumo, o texto que tem de sumir

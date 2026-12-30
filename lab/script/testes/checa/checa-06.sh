# testa-pipeline.sh, parte 06: as linhas 1417 a 1706 do script de antes (M1254).
# O testa-pipeline.sh carrega esta parte com `.`, na ordem dos nomes. Nao rodar sozinha.

( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  L=$HERE HERE=$OUT/vi TARGET=macos SCAN_BIN=$OUT/vi/scan.sh
  cp "$L/imagem.py" "$HERE/imagem.py"
  printf '#!/bin/sh\necho %s\n' "'{\"outcome\": \"no failure logged\", \"title_id\": \"0100A00000000000\"}'" > "$SCAN_BIN"
  chmod +x "$SCAN_BIN"; : > "$OUT/vi/j.log"
  cenas() {   # cenas PASTA LETRAS: uma captura de 10x10 por letra (c conteudo, b preta), com 1 min de idade
      mkdir -p "$1"; python3 -I - "$1" "$2" <<'PY'
import os, sys, time
for i, c in enumerate(sys.argv[2]):
    p = os.path.join(sys.argv[1], "shot_%04d.ppm" % i)
    px = b"".join(bytes((120, 60, 200) if c == "c" and j % 2 else (0, 0, 0)) for j in range(100))
    open(p, "wb").write(b"P6\n10 10\n255\n" + px)
    os.utime(p, (time.time() - 60, time.time() - 60))
PY
  }
  caso() {    # caso NOME [SHOTS]: duas chamadas do vigia, com a espera da checagem em segundo plano entre elas
      local d=$OUT/vi/run-$1 r n=0
      vigia_jogo "$d" "$OUT/vi/j.log" ${2:+"$2"} > /dev/null
      while [ -e "$d/vigia/imagem.rodando" ] && [ $n -lt 100 ]; do sleep 0.2; n=$((n + 1)); done
      rm -f "$d/vigia/imagem-t"
      r=$(vigia_jogo "$d" "$OUT/vi/j.log" ${2:+"$2"}); echo "$1: rc $? ${r:-nada}"
  }
  cenas "$OUT/vi/run-dez" c$(printf 'b%.0s' 1 2 3 4 5 6 7 8 9 10 11); caso dez "$OUT/vi/run-dez"
  cenas "$OUT/vi/run-nove" c$(printf 'b%.0s' 1 2 3 4 5 6 7 8 9 10); caso nove "$OUT/vi/run-nove"
  cenas "$OUT/vi/run-sem" c$(printf 'b%.0s' 1 2 3 4 5 6 7 8 9 10 11); caso sem
  [ -e "$OUT/vi/run-sem/vigia/imagem-t" ] && echo "sem: checou a imagem"
  # o video de referencia: um referencia.py falso que da "image differs"
  printf '{}\n' > "$HERE/referencias/0100A00000000000/index.json"
  cat > "$HERE/referencia.py" <<'PY'
import json, sys
d = json.load(open(sys.argv[2])); d["outcome"] = "image differs"; d["failure"] = {"fatal": "image differs: 12 s"}
json.dump(d, open(sys.argv[2], "w"))
PY
  cenas "$OUT/vi/run-ref" cccc; caso ref "$OUT/vi/run-ref"
) > "$OUT/vigia-imagem.txt" 2>&1
printf '%s\n' "dez: rc 1 imagem image wrong: 10 captures in a row almost all black (shot_0001.ppm to shot_0010.ppm, of 11), no failure in the log" \
    "nove: rc 0 nada" "sem: rc 0 nada" "ref: rc 1 imagem image differs: 12 s" > "$OUT/vigia-imagem.esperado"
compara vigia-imagem "$OUT/vigia-imagem.txt" "$OUT/vigia-imagem.esperado" || falhas=$((falhas + 1))
# o juiz de imagem (plano juiz-imagem v2, 2026-11-18): a imagem que o juiz nao julgou nao esta feita (imagem_sem_juiz),
# e a run com o patch que ele nao julgou, contra uma base que ele reprovou, e INVALIDA (veredito.py)
casos=$((casos + 1))
rm -rf "$OUT/jz"; mkdir -p "$OUT/jz"
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  j() { printf '%s\n' "$1" > "$OUT/jz/s.json"; echo "$2: [$(imagem_sem_juiz "$OUT/jz/s.json")]"; }
  j '{"outcome": "no failure logged", "referencia": {"juiz": {"rodou": false, "causa": "sem memoria em 2 janelas"}}}' "nao rodou"
  j '{"outcome": "no failure logged", "referencia": {"juiz": {"rodou": true, "sim": 1}}}' "rodou"
  j '{"outcome": "image differs", "referencia": {"juiz": {"rodou": false, "causa": "x"}}}' "falha das miniaturas"
  j '{"outcome": "no failure logged", "referencia": {}}' "sem video de referencia"
  b='{"outcome": "image differs", "signature": "image differs from the reference video", "failure": {"kind": "image", "fatal": "image differs from the reference: the image judge (m) saw a wrong drawing"}, "referencia": {"juiz": {"rodou": true, "sim": 2}}}'
  printf '%s\n' "$b" > "$OUT/jz/scan.json"
  printf '%s\n' '{"outcome": "no failure logged", "referencia": {"juiz": {"rodou": false, "causa": "sem o modelo"}}}' > "$OUT/jz/jogo-com-patch.scan.json"
  HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/jz" falha "" "" "" | grep -m1 INVALIDA
  printf '%s\n' '{"outcome": "no failure logged", "referencia": {"juiz": {"rodou": true, "sim": 0}}}' > "$OUT/jz/jogo-com-patch.scan.json"
  HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/jz" falha "" "" "" | grep -c INVALIDA
) > "$OUT/juiz.txt" 2>&1
printf '%s\n' "nao rodou: [sem memoria em 2 janelas]" "rodou: []" "falha das miniaturas: []" "sem video de referencia: []" \
    "INVALIDA: o juiz de imagem nao julgou a run com o patch: sem o modelo" "0" > "$OUT/juiz.esperado"
compara juiz "$OUT/juiz.txt" "$OUT/juiz.esperado" || falhas=$((falhas + 1))
# os 3 modos (plano modos-de-teste, 2026-11-18): o menu, o tempo da base e os argumentos do jogo no Mac em cada modo
casos=$((casos + 1))
rm -rf "$OUT/md"; mkdir -p "$OUT/md/tools/src/common/cpu/aarch64" "$OUT/md/rod"
printf '#define SNX_ABI 7\n' > "$OUT/md/tools/src/common/cpu/aarch64/cpu.h"
printf '#!/bin/sh\necho "args: $*"\n' > "$OUT/md/rt"; chmod +x "$OUT/md/rt"
( eval "$(awk '/^escolhe_loop\(\) *\{/,/^}/' "$HERE/snx-etapas.sh")"
  . "$HERE/lib/jogar.sh" 2>/dev/null
  . "$HERE/lib/jogar-mac.sh" 2>/dev/null
  RESP=()   # as respostas da pessoa, uma por pergunta
  le() { REPLY=${RESP[0]}; RESP=("${RESP[@]:1}"); }
  menu() { le; ESCOLHA=$REPLY; [ "$ESCOLHA" = 99 ] && ESCOLHA=$(($# - 1)); }
  pergunta() { le; [ "$REPLY" = 99 ] && return 1; return 0; }
  titulo_mais() { :; }; erro() { echo "erro: $*"; }
  for r in "1" "2 10" "2 0 121 abc 5" "2 99 3" "3" "99"; do
      read -ra RESP <<< "$r"; MODO="" MINUTOS="" LOOP="" EXPLORA="" JOGA=""
      escolhe_loop; echo "respostas $r: rc $? MODO=$MODO MINUTOS=$MINUTOS LOOP=$LOOP EXPLORA=$EXPLORA JOGA=$JOGA"
  done
  for m in "" erro minutos manual; do
      echo "SNX_MODO=$m: base 1 '$(SNX_MODO=$m base_modo 1)', base 2 '$(SNX_MODO=$m base_modo 2)', secs $(SNX_MODO=$m SNX_MINUTOS=3 secs_base 60)"
  done
  echo "secs_roteiro: $(secs_roteiro '600f:1,1500f:2' 60 15) $(secs_roteiro '600f:1' 60 15) $(secs_roteiro '20000f:1' 60 15) $(secs_roteiro '1000:1' 60 15)"
  info() { :; }; aviso() { echo "aviso: $*"; }; limite() { shift; "$@"; }
  antes_de_pesar() { :; }; wait_machine_free() { :; }; sem_save() { :; }; is_sw2() { return 1; }
  codigo_velho() { return 1; }   # M1305: o jogo de mentira e do codigo de agora; o caso M1305 testa o carimbo
  HOME=$OUT/md/home DATA=$OUT/md/data TOOLS=$OUT/md/tools RODADAS=$OUT/md/rod L=/nenhum LAB_HOME=/nenhum RUNS_DIR=$OUT/md/home/Documents/ScarletNX/lab/iphone/runs
  HERE=$OUT/md; mkdir -p "$HERE/roteiros" "$HOME/Documents/ScarletNX/lab/iphone"; printf 'script=600f:1,1500f:2\ntipo=Ana\n' > "$HERE/roteiros/0100A00000000000.ini"
  joga() {   # joga MODO_DA_BASE: os argumentos que o runtime recebeu, sem --shot
      local id=0100A00000000000
      mkdir -p "$DATA/recompiled/$id" "$DATA/state/recompiled/$id"; cp "$OUT/md/rt" "$DATA/recompiled/$id/$id"; : > "$DATA/recompiled/$id/${id}_code.so"
      echo 7 > "$DATA/recompiled/$id/$id.abi"
      # o modo Eu jogo sem a gravacao para com erro (jogar.sh, 2026-11-19): sem game.log, so o rc. O caminho temporario sai
      local rc=0
      SNX_JOGA=1 SNX_BASE_MODO=$1 jogar_mac "$id" 60 "$OUT/md/rt" --fps_limit=15 > "$OUT/md/joga.txt" 2>&1 || rc=$?
      sed "s|$DATA|DATA|g" "$OUT/md/joga.txt"
      [ "$rc" = 0 ] || { echo "rc $rc"; return 0; }
      sed -E 's/ --shot=[^ ]*//' "$JOGO_DIR/game.log"
  }
  echo "== sem modo"; joga ""
  echo "== minutos (3)"; SNX_MODO=minutos joga minutos 2>&1 | sed 's/--seconds=60/--seconds=60 (o secs da base)/'
  echo "== manual"; SNX_MODO=manual joga manual
  echo "== manual, a run do patch sem a gravacao"; SNX_MODO=manual joga ""
  mkdir -p "$DATA/recompiled/0100A00000000000/tas"; : > "$DATA/recompiled/0100A00000000000/tas/0100A00000000000.9.snxtas"
  echo "== manual, a gravacao vazia"; SNX_MODO=manual joga ""
  echo x > "$DATA/recompiled/0100A00000000000/tas/0100A00000000000.9.snxtas"
  echo "== manual, a run do patch com a gravacao"; SNX_MODO=manual joga ""
) > "$OUT/modos.txt" 2>&1
cat > "$OUT/modos.esperado" <<'EOF'
respostas 1: rc 0 MODO=erro MINUTOS= LOOP=1 EXPLORA=1 JOGA=1
respostas 2 10: rc 0 MODO=minutos MINUTOS=10 LOOP=1 EXPLORA=1 JOGA=1
erro: Um numero de 1 a 120.
erro: Um numero de 1 a 120.
erro: Um numero de 1 a 120.
respostas 2 0 121 abc 5: rc 0 MODO=minutos MINUTOS=5 LOOP=1 EXPLORA=1 JOGA=1
respostas 2 99 3: rc 0 MODO=manual MINUTOS= LOOP=1 EXPLORA=1 JOGA=1
respostas 3: rc 0 MODO=manual MINUTOS= LOOP=1 EXPLORA=1 JOGA=1
respostas 99: rc 1 MODO= MINUTOS= LOOP= EXPLORA= JOGA=
SNX_MODO=: base 1 '', base 2 '', secs 60
SNX_MODO=erro: base 1 'erro', base 2 'erro', secs 60
SNX_MODO=minutos: base 1 'minutos', base 2 'minutos', secs 180
SNX_MODO=manual: base 1 'manual', base 2 '', secs 60
secs_roteiro: 120 60 900 60
== sem modo
args: --seconds=120 --stats=2 --script=600f:1,1500f:2 --press_len=300 --swkbd_text=Ana --input_record=8 --fps_limit=15 --volume=0 --metal_renderer=1
== minutos (3)
args: --seconds=60 (o secs da base) --stats=2 --script=600f:1,1500f:2 --press_len=300 --swkbd_text=Ana --input_record=8 --fps_limit=15 --volume=0 --metal_renderer=1
== manual
args: --stats=2 --input_record=9 --fps_limit=15 --volume=0 --metal_renderer=1
== manual, a run do patch sem a gravacao
erro: Modo Eu jogo: sem a gravacao DATA/recompiled/0100A00000000000/tas/0100A00000000000.9.snxtas. Jogue a run da base primeiro.
rc 1
== manual, a gravacao vazia
erro: Modo Eu jogo: sem a gravacao DATA/recompiled/0100A00000000000/tas/0100A00000000000.9.snxtas. Jogue a run da base primeiro.
rc 1
== manual, a run do patch com a gravacao
args: --seconds=60 --stats=2 --input_replay=9 --fps_limit=15 --volume=0 --metal_renderer=1
EOF
compara modos "$OUT/modos.txt" "$OUT/modos.esperado" || falhas=$((falhas + 1))
# plano explora-60fps passo 2 (2026-11-13): os argumentos do jogo no Mac (um runtime falso que escreve os seus), os inis
# que o ios_fps escreve num iPhone falso, e a INVALIDA de uma run com outra resolution
casos=$((casos + 1))
rm -rf "$OUT/fa"; mkdir -p "$OUT/fa/tools/src/common/cpu/aarch64" "$OUT/fa/home/Documents/ScarletNX/lab/iphone" "$OUT/fa/rod"
printf '#define SNX_ABI 7\n' > "$OUT/fa/tools/src/common/cpu/aarch64/cpu.h"
printf '#!/bin/sh\necho "args: $*"\n' > "$OUT/fa/rt"; chmod +x "$OUT/fa/rt"
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  info() { :; }; aviso() { echo "aviso: $*"; }; erro() { echo "erro: $*"; }; limite() { shift; "$@"; }
  antes_de_pesar() { :; }; wait_machine_free() { echo "wait_machine_free"; }
  codigo_velho() { return 1; }   # M1305, como no caso modos
  is_sw2() { case $1 in 04*) return 0 ;; esac; return 1; }
  SW2_ARGS="--resolution=0.25 --docked=0 --shadows=0 --anisotropy=0 --log=2"
  HOME=$OUT/fa/home DATA=$OUT/fa/data TOOLS=$OUT/fa/tools RODADAS=$OUT/fa/rod L=/nenhum LAB_HOME=/nenhum SNX_JOGA="" RUNS_DIR=$OUT/fa/home/Documents/ScarletNX/lab/iphone/runs
  joga() {   # joga ID ARGS...: os argumentos que o runtime recebeu, sem --seconds e --shot
      local id=$1; shift
      mkdir -p "$DATA/recompiled/$id" "$DATA/state/recompiled/$id"; cp "$OUT/fa/rt" "$DATA/recompiled/$id/$id"; : > "$DATA/recompiled/$id/${id}_code.so"
      echo 7 > "$DATA/recompiled/$id/$id.abi"
      jogar_mac "$id" 60 "$OUT/fa/rt" "$@"; sed -E 's/ --seconds=[0-9]+ --shot=[^ ]*//' "$JOGO_DIR/game.log"
  }
  echo "== Switch 1, fps"; SNX_FPS_ALVO=60 SNX_EXPLORA=1 SNX_SEM_CAPTURAS=1 joga 0100A00000000000 --fps_limit=0 --resolution=1
  echo "== Switch 1, aviso"; SNX_FPS_ALVO=60 SNX_EXPLORA=1 joga 0100A00000000000 --fps_limit=15
  # 2026-11-16: o Switch 2 com os argumentos do Switch 1, sem o SW2_ARGS, mais memory_fit_mode=1 e log=2
  echo "== Switch 2, fps"; SNX_FPS_ALVO=60 SNX_EXPLORA=1 SNX_SEM_CAPTURAS=1 joga 0400A00000000000 --fps_limit=0 --resolution=1
  echo "== Switch 2, aviso"; SNX_FPS_ALVO=60 SNX_EXPLORA=1 joga 0400A00000000000 --fps_limit=15
  # o iPhone falso: ini_le e phone_put leem e escrevem em PH
  PH=$OUT/fa/ph
  ini_le() { if [ -f "$PH/$1" ]; then cp "$PH/$1" "$2"; else : > "$2"; fi; }
  phone_put() { mkdir -p "$(dirname "$PH/$2")" && cp "$1" "$PH/$2"; }
  for id in 0100A00000000000 0400A00000000000; do
      rm -rf "$PH"; mkdir -p "$PH/Library/scarletnx/config/recompiled/$id"
      printf '[Graphics]\nresolution=0.25\n[Performance]\nfps_limit=10\n' > "$PH/Library/scarletnx/config/settings.ini"
      printf 'script=1000:1\n[Graphics]\nresolution=0.5\n' > "$PH/Library/scarletnx/config/recompiled/$id/$id.ini"
      ios_fps 30 "$id" 1; echo "== ios_fps 30 $id 1: rc $?"
      for f in Library/scarletnx/config/settings.ini "Library/scarletnx/config/recompiled/$id/$id.ini" "Documents/recompiled/$id/$id.ini"; do
          echo "-- ${f%%/*}/.../${f##*/}"; grep . "$PH/$f"
      done
  done
  echo "copias de antes: $([ -n "$(ls "$HOME/Documents/ScarletNX/lab/iphone/ini-backups")" ] && echo sim || echo nao)"
) > "$OUT/fps-args.txt" 2>&1
mkdir -p "$OUT/fa/v"
printf '{"outcome": "no failure logged", "seconds": 600}\n' > "$OUT/fa/v/scan.json"; cp "$OUT/fa/v/scan.json" "$OUT/fa/v/jogo-com-patch.scan.json"
: > "$OUT/fa/v/jogo.log"
{   printf '[  14.94] settings: fullscreen=1 (default 0), resolution=0.25 (default 1), fps_limit=30 (default "game")\n' > "$OUT/fa/v/jogo-com-patch.log"
    SNX_RESOLUCAO=1 HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/fa/v" fps "" 30 30
    printf '[  14.94] settings: fullscreen=1 (default 0), ctr_top_resolution=2 (default 1)\n' > "$OUT/fa/v/jogo-com-patch.log"
    SNX_RESOLUCAO=1 HERE="$HERE" python3 -I "$HERE/veredito.py" "$OUT/fa/v" fps "" 30 30; } >> "$OUT/fps-args.txt" 2>&1
# fps_jogo imagem (plano explora-60fps 1.1, ca6f713): as capturas, 1 por segundo, so no modo imagem
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  wait_machine_free() { :; }; antes_de_pesar() { :; }; phone_put() { :; }
  is_sw2() { case $1 in 04*) return 0 ;; esac; return 1; }
  jogar_local() { echo "local $* sem=${SNX_SEM_CAPTURAS:-}"; }
  jogar_com_toques() { echo "toques $* sem=${SNX_SEM_CAPTURAS:-} shot=$SNX_IOS_SHOT_S fps=$SNX_IOS_FPS res=$SNX_IOS_RES"; }
  for TARGET in macos ios; do for id in 0100A00000000000 0400A00000000000; do for m in "" imagem; do
      echo "== $TARGET $id ${m:-fps}"; SNX_FPS_ALVO=60 SNX_JOGA=1 fps_jogo "$id" RAIZ $m
  done; done; done
) >> "$OUT/fps-args.txt" 2>&1
cat > "$OUT/fps-args.esperado" <<'EOF'
== Switch 1, fps
wait_machine_free
args: --stats=2 --input_record=8 --fps_limit=60 --vsync=0 --resolution=1 --volume=0 --metal_renderer=1
== Switch 1, aviso
args: --stats=2 --input_record=8 --fps_limit=15 --volume=0 --metal_renderer=1 --shot_every=15
== Switch 2, fps
wait_machine_free
args: --stats=2 --input_record=8 --fps_limit=60 --vsync=0 --resolution=1 --memory_fit_mode=1 --log=2 --volume=0 --metal_renderer=1
== Switch 2, aviso
args: --stats=2 --input_record=8 --fps_limit=15 --memory_fit_mode=1 --log=2 --volume=0 --metal_renderer=1 --shot_every=15
== ios_fps 30 0100A00000000000 1: rc 0
-- Library/.../settings.ini
[Graphics]
[Performance]
fps_limit=30
-- Library/.../0100A00000000000.ini
script=1000:1
[Graphics]
resolution=1
[Performance]
fps_limit=30
@APPLE@
[Graphics]
vsync=0
-- Documents/.../0100A00000000000.ini
[Performance]
fps_limit=30
@APPLE@
[Graphics]
resolution=1
[Graphics]
vsync=0
== ios_fps 30 0400A00000000000 1: rc 0
-- Library/.../settings.ini
[Graphics]
[Performance]
fps_limit=30
-- Library/.../0400A00000000000.ini
script=1000:1
[Graphics]
resolution=1
[Performance]
fps_limit=30
[Performance]
memory_fit_mode=1
[Debug]
log=2
@APPLE@
[Graphics]
vsync=0
-- Documents/.../0400A00000000000.ini
[Performance]
fps_limit=30
[Performance]
memory_fit_mode=1
[Debug]
log=2
@APPLE@
[Graphics]
resolution=1
[Graphics]
vsync=0
copias de antes: sim
INVALIDA: a run jogo-com-patch.log rodou com resolution=0.25, e o objetivo fps pede 1 (o settings.ini global do iPhone vence o ini do jogo)
IGUAL: 30 fps para 30 fps (menos de 5%)
== macos 0100A00000000000 fps
local 0100A00000000000 600 RAIZ --fps_limit=0 --resolution=1 sem=1
== macos 0100A00000000000 imagem
local 0100A00000000000 600 RAIZ --fps_limit=0 --resolution=1 --shot_every=60 sem=
== macos 0400A00000000000 fps
local 0400A00000000000 600 RAIZ --fps_limit=0 --resolution=1 sem=1
== macos 0400A00000000000 imagem
local 0400A00000000000 600 RAIZ --fps_limit=0 --resolution=1 --shot_every=60 sem=
== ios 0100A00000000000 fps
toques 0100A00000000000 600 sem=1 shot=10 fps=60 res=1
== ios 0100A00000000000 imagem
toques 0100A00000000000 600 sem= shot=1 fps=60 res=1
== ios 0400A00000000000 fps
toques 0400A00000000000 600 sem=1 shot=10 fps=60 res=1
== ios 0400A00000000000 imagem
toques 0400A00000000000 600 sem= shot=1 fps=60 res=1
EOF
perl -0pi -e 's/^\@APPLE\@\n/[Audio]\nvolume=0\n[Performance]\nmetal_renderer=1\n/mg' "$OUT/fps-args.esperado"   # chaves_apple
compara fps-args "$OUT/fps-args.txt" "$OUT/fps-args.esperado" || falhas=$((falhas + 1))
# plano explora-60fps passo 3 (2026-11-13): as quedas da probe _frame-time (uma linha por janela de 1 s). Uma parada de
# 3 s depois dos 60 s sao 3 quedas, uma janela lenta antes dos 60 s fica de fora, e um log sem a probe nao mede nada
casos=$((casos + 1))
ftl() {   # ftl SEGUNDO JANELA_MS FRAMES LENTO_MS: uma linha da probe
    printf '[ %6.2f] probe: frame-time %s ms (present 9, the game had the buffer 1.0 ms): GPU thread cpu 1.0 ms, idle 1.0 ms, waits for the GPU: recycle 0.0, finish 0.0, submit 0.0 ms, vk_finish 0.0 ms, compute 80.0 ms; pace waits 0.0 ms, process cpu 1.0 ms, 300 draws, 2 submits. In the last %s ms: %s frames, 1 above 40 ms, 1 above 22.2 ms, the slowest %s ms, GPU thread cpu 1 ms, idle 1 ms, waits 1 ms, pace waits 1 ms, process cpu 1 ms\n' "$1" "$4" "$2" "$3" "$4"
}
{ ftl 10.00 1000 2 600.0; ftl 70.00 1001 60 17.0; ftl 74.02 3020 2 3005.0; ftl 75.02 1000 50 25.0; } > "$OUT/quedas.log"
printf '[  70.00] perf: 60.0 frames a second over 5.0 s\n' > "$OUT/sem-probe.log"
( . "$HERE/lib/jogar.sh" 2>/dev/null; . "$HERE/lib/jogar-sim.sh" 2>/dev/null; . "$HERE/lib/jogar-mac.sh" 2>/dev/null; . "$HERE/lib/jogar-vigia.sh" 2>/dev/null; . "$HERE/lib/jogar-fps.sh" 2>/dev/null; . "$HERE/lib/jogar-ios.sh" 2>/dev/null; . "$HERE/lib/jogar-toques.sh" 2>/dev/null
  echo "quedas a 45: $(fps_quedas "$OUT/quedas.log" 45 "$OUT/quedas.txt")"; cut -c1-60 "$OUT/quedas.txt"
  echo "quedas a 25: $(fps_quedas "$OUT/quedas.log" 25)"
  echo "sem a probe: [$(fps_quedas "$OUT/sem-probe.log" 45)]"
  python3 -I "$HERE/travamento.py" --self-test
  python3 -I "$HERE/tamanho.py" --self-test
  for p in "$HERE"/probes/_frame-time.patch "$HERE"/probes/switch2/_frame-time.patch "$HERE"/probes/switch2-ios/_frame-time.patch; do
      grep -c 'said < 3600' "$p"; done
) > "$OUT/quedas-res.txt" 2>&1
printf '%s\n' "quedas a 45: 3" "at 71 s: 3 s under 45 fps (2 frames in 3020 ms), the slowest" "quedas a 25: 3" \
    "sem a probe: []" "self-test OK" "self-test OK" 1 1 1 > "$OUT/quedas-res.esperado"
compara quedas "$OUT/quedas-res.txt" "$OUT/quedas-res.esperado" || falhas=$((falhas + 1))

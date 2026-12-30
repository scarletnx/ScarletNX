#!/bin/bash
# snx-etapas.sh: assistente interativo das etapas log -> analise -> patch -> teste do ScarletNX.
# Cada rodada fica numa pasta em ~/Documents/ScarletNX/lab/script/rodadas/<data>/. O menu mostra o que a rodada atual ja tem.
# Uso: ~/Documents/ScarletNX/lab/script/snx-etapas.sh   (ou o app "ScarletNX Etapas" em ~/Applications)
set -uo pipefail
# Fernando, 2026-11-21: o script nunca chama o Claude Code. So uma sessao liga o SNX_CLAUDE, quando ele pede no chat
unset SNX_CLAUDE

# O script inteiro fica dentro de { }: o bash le tudo antes de executar.
# Assim, editar este arquivo com uma rodada aberta nao quebra a rodada.
{

HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/lib/log.sh"; log_inicio snx-etapas "$@"; trap 'type log_fim >/dev/null 2>&1 && log_fim snx-etapas $?' EXIT   # logs/ ao lado do script
# o Terminal do Dock da 256 descritores por processo. Em 2026-11-18 a limpa_runs passou disso ("Too many open files"), e
# o fetch da passada falhou. A causa saiu (sem < <(...) em lacos), e o teto sobe para 4096 para os filhos tambem
ulimit -n 4096 2>/dev/null || :
# o Mac acordado enquanto o script roda, tambem no menu e nas etapas uma por uma (Fernando, 2026-11-04). -w: o
# caffeinate sai junto com o script. Os testar-*.sh ja tem o deles, e dois juntos nao fazem mal
# 2026-11-12: o caffeinate numa janela "☕ acordado", como nos outros apps do Scripts (acordado.sh). Sem permissao,
# o helper roda o mesmo caffeinate -w $$ em segundo plano. O titulo da aba continua com titulo_mais
# so o primeiro snx-etapas.sh abre a janela: os de dentro (--auto) rodam enquanto o primeiro espera
if [ -z "${SNX_ACORDADO:-}" ]; then export SNX_ACORDADO=1; sh ~/Downloads/02-Pessoal/scripts/lib/acordado.sh $$ "ScarletNX Etapas"; fi
# HH:MM no comeco de cada linha da tela e dos logs dos testar-*.sh (Fernando, 2026-11-04: saber se roda ou se travou).
# So o primeiro snx-etapas.sh liga o filtro, e os de dentro herdam SNX_HORA. O filtro passa na hora um texto sem fim de
# linha (as perguntas dos menus), e a hora entra quando a linha seguinte comeca
# o receptor do log por HTTP (logsink.py) sai junto com o primeiro snx-etapas.sh
export SNX_SINK_PID=${SNX_SINK_PID:-$$}
if [ -z "${SNX_HORA:-}" ]; then
    export SNX_HORA=1
    # o titulo da janela sem o tamanho e sem o caminho do shell (Fernando, 2026-11-05): so a aba deste tty. O nome do
    # processo e a pasta so saem no perfil do Terminal (Ajustes > Perfis > Janela > Titulo)
    T_TTY=$(tty 2>/dev/null)
    case $T_TTY in /dev/*) osascript -e 'on run a' -e 'tell application "Terminal"' -e 'repeat with w in windows' \
        -e 'repeat with t in tabs of w' -e 'if tty of t is item 1 of a then' -e 'set title displays window size of t to false' \
        -e 'set title displays shell path of t to false' -e 'set title displays device name of t to false' \
        -e 'set title displays custom title of t to true' -e 'end if' -e 'end repeat' -e 'end repeat' -e 'end tell' -e 'end run' \
        "$T_TTY" > /dev/null 2>&1 & ;; esac
    # uma linha sem fim (uma pergunta) e meio segundo sem texto: a pessoa respondeu, e o Enter dela foi direto para o
    # Terminal. O texto seguinte comeca uma linha nova. A hora vai so na primeira linha de um bloco (um menu, um painel):
    # as linhas que chegam no mesmo segundo levam espacos no lugar dela (Fernando, 2026-11-04)
    export SNX_ANDAMENTO=${TMPDIR:-/tmp}/snx-andamento.$$
    : > "$SNX_ANDAMENTO"
    exec > >(perl "$HERE/lib/hora.pl") 2>&1
fi
# a tecla j na espera da trava de memoria (memoria_mac.py): este arquivo desliga a trava ate este script sair. So o
# primeiro snx-etapas.sh cria o nome, e os de dentro (--auto, os testar-*.sh) herdam. Os de um script que ja saiu vao
if [ -z "${SNX_MEM_PULA:-}" ]; then
    for f in "$HERE"/testes/.memoria-pulada-*; do
        [ -e "$f" ] && ! kill -0 "${f##*-}" 2>/dev/null && rm -f "$f"
    done
    export SNX_MEM_PULA="$HERE/testes/.memoria-pulada-$$"
    # o j que valia para este Terminal (memoria_mac.py, PULA_TTY) e de um script de antes
    rm -f "$HERE/testes/.memoria-pulada-tty-$(ps -o tty= -p $$ | tr -d ' ?')"
fi
. "$HERE/lib/config.sh"
. "$HERE/lib/parar.sh"
. "$HERE/lib/menu.sh"
. "$HERE/externa.sh"
. "$HERE/etapas/log-scan.sh"
. "$HERE/etapas/analista-plano.sh"
. "$HERE/etapas/investigar.sh"
. "$HERE/lib/jogar.sh"
. "$HERE/lib/jogar-sim.sh"
. "$HERE/lib/jogar-mac.sh"
. "$HERE/lib/jogar-vigia.sh"
. "$HERE/lib/jogar-fps.sh"
. "$HERE/lib/jogar-ios.sh"
. "$HERE/lib/jogar-toques.sh"
. "$HERE/lib/jogar-dados.sh"
. "$HERE/lib/jogar-medicao.sh"
. "$HERE/etapas/medir.sh"
. "$HERE/lib/historico.sh"
. "$HERE/lib/historico-diario.sh"
. "$HERE/lib/historico-candidatos.sh"
. "$HERE/lib/historico-ios.sh"
. "$HERE/lib/historico-final.sh"
. "$HERE/lib/experimentos.sh"
. "$HERE/lib/experimentos-feature.sh"
. "$HERE/etapas/auto.sh"
. "$HERE/etapas/patch-teste.sh"
. "$HERE/etapas/jogo.sh"
. "$HERE/etapas/teoria.sh"
. "$HERE/etapas/teoria-parte2.sh"
. "$HERE/etapas/pr.sh"
. "$HERE/etapas/issue.sh"
# escolhe_loop: como testar (Fernando, 2026-11-18, plano modos-de-teste). Os 3 modos rodam sem teto de rodadas, ate o
# Ctrl+Esc ou o Ctrl+C, e o mesmo laco de antes: LOOP=1 (SNX_ATE_CORRIGIR, as rodadas sem mudanca tentam de novo),
# EXPLORA=1 (capturas, imagem, aplicador), JOGA=1. MODO diz como a base joga (SNX_MODO): erro (o roteiro, e o vigia para
# o jogo no primeiro erro do log), minutos (o roteiro por MINUTOS) ou manual (a pessoa joga). 99 = voltar
escolhe_loop() {
  while true; do
    menu "Como testar?" \
        "Ate o erro: o roteiro joga, o jogo para no primeiro erro do log, a rodada corrige ou abre uma melhoria, e joga de novo" \
        "Por X minutos: o roteiro joga X minutos, e a passada corrige os problemas um por um (ou abre melhorias)" \
        "Eu jogo: o script abre o jogo, voce joga, e depois a passada corrige os problemas um por um (ou abre melhorias)" \
        "Voltar"
    [ "$ESCOLHA" = 4 ] && return 1
    LOOP=1 EXPLORA=1 JOGA=1 MINUTOS="" RODADAS=""
    case $ESCOLHA in
    1) MODO=erro
       while true; do
           pergunta "Quantas rodadas? (1 a 999)" 50 || continue 2
           case $REPLY in '' | *[!0-9]*) ;; *) [ "$REPLY" -ge 1 ] && [ "$REPLY" -le 999 ] && break ;; esac
           erro "Um numero de 1 a 999."
       done
       RODADAS=$REPLY; titulo_mais "Until Error x$RODADAS" ;;
    2) MODO=minutos
       while true; do
           pergunta "Quantos minutos? (1 a 120; cada rodada roda a base por esse tempo)" || continue 2
           case $REPLY in '' | *[!0-9]*) ;; *) [ "$REPLY" -ge 1 ] && [ "$REPLY" -le 120 ] && break ;; esac
           erro "Um numero de 1 a 120."
       done
       MINUTOS=$REPLY; titulo_mais "$MINUTOS Minutes" ;;
    3) MODO=manual; titulo_mais "Manual Play" ;;
    esac
    return 0
  done
}
# escolhe_senha: no iPhone, como o script abre o jogo -> SEM_SENHA (Fernando, 2026-10-31). O driver de UI pede o codigo
# do iPhone a cada sessao, 3 vezes por execucao do jogo: sem ele, a passada roda a noite toda sozinha
# um jogo de Switch 2 (JOGO 04...) nao tem o item 3: no iOS ele roda so com JIT (Fernando, 2026-11-06)
escolhe_senha() {
    local itens=("Digitando a senha: o driver de UI confere a VPN, toca no JIT e no jogo (pede o codigo do iPhone a cada sessao)"
        "Sem senha: o link do JIT e o autorun.txt, sem driver de UI (a VPN tem de estar ligada; roda a noite toda)")
    is_sw2 "${JOGO:-}" ||
        itens+=("Sem JIT: o codigo do jogo dentro do app (sem StikDebug, sem VPN, sem senha; o app e refeito a cada patch)")
    menu "Como abrir o jogo no iPhone?" "${itens[@]}" "Voltar"
    [ "$ESCOLHA" = $((${#itens[@]} + 1)) ] && return 1
    SEM_SENHA="" SEM_JIT=""
    [ "$ESCOLHA" = 2 ] && SEM_SENHA=1
    [ "$ESCOLHA" = 3 ] && SEM_SENHA=1 SEM_JIT=1
    case $ESCOLHA in 2) titulo_mais "No Passcode" ;; 3) titulo_mais "No JIT" ;; *) titulo_mais Passcode ;; esac
    return 0
}
# M1260: o resto do script (plataforma e o que roda depois) esta em snx-etapas-parte2.sh, lido aqui no mesmo ponto, ainda dentro do { }.
. "$HERE/snx-etapas-parte2.sh"
}

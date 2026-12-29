# Pendências: Z-A no macOS (worcester, 2026-11-06)

O relatório completo da noite e da tarde está em
`$HOME/conductor/workspaces/ScarletNX/worcester/.context/za60/RELATORIO.md`.

## Já no pipeline

- `features/FPS.txt`: #812 (transform feedback por stores, no topo), #777 (comparar dois reports na fila na GPU, e
  um lote de predicados por frame) e #710 (menos render passes por frame), antes das que já estavam.
- `teorias/nvn-storage-order.txt` e `teorias/async-pipelines.txt` (opção 7 do menu). As corridas de teoria duram 90 s
  desde o início, então medem os menus, não a cutscene.

## Código pronto, sem commit (o 1Password estava travado)

| O quê | Onde | Estado |
|---|---|---|
| Port da #812 para a main 57a0e6c69, com a correção do controle (testada: 0 avisos, modelos inteiros, cidade a 50 fps nos dois drivers) | `~/snx-lab/wt-812`, branch `lab/xfb-stores-port`, patch `worcester/.context/za60/812-port.diff` | compila, `shader_direct` passa. A árvore tem também a #1206 aplicada só para o teste no KosmicKrisp: tirar antes de um PR |
| Comparação de dois reports na fila (lab `SNX_LAB_CMPQ`) | `~/snx-lab/wt-60` e `wt-60b`, `release.c` | medido, falta virar mudança de verdade com teste |
| Merge da combinação (#1267 + #1261/#1269/#1263/#1268) | `~/snx-lab/wt-60b`, branch `lab/combo` | merge sem commit, conflito de `cmd.c` resolvido como a #1267 diz |
| Correção da #777 com o shader lendo o predicado | `~/snx-lab/wt-777` e `wt-60c` | não ajuda no MoltenVK (GPU a 99%) |

## Teorias e ideias para testar depois

As ideias 1 a 4 e 6 viraram teorias da opção 7 (`teorias/za-*.txt`, dry run com `teorias.py plano NOME`). Elas pedem a
`wt-main` na main atual: hoje ela está 202 commits atrás, e os patches não aplicam nela.


A lista abaixo fica como registro de cada ideia.

1. Por que 2 de 10 corridas no MoltenVK fizeram 59 fps na cutscene (série da bishkek), contra 1 a 2 nas outras 8.
   Comparar os logs das corridas rápidas e lentas. Se for achado, vale também para o iPhone.
2. A variação de GPU entre corridas no KosmicKrisp: o mesmo trabalho levou 11.6 ms numa corrida e 22.2 ms em outra
   (do release ao present). Medir o clock da GPU e o uso dela por outros programas junto com cada corrida.
3. O profiler de GPU (`vk_gpu_profile=1`) não escreve nada no KosmicKrisp. Descobrir por quê (talvez timestamps
   calibrados) antes de usar ele para achar as quedas que sobram.
4. A barreira de fragmento do jogo (method_barrier kind 0, `renderer.c`) encerra de 36 a 54% dos render passes, até
   num menu parado (cerca de 53 por frame). Ordenar dentro do pass em vez de encerrar.
5. FEITO em 2026-11-06 (singapore, branch iphone): nenhuma variante de #1267 e #1268 passa da primeira cutscene no
   iPhone (kill a 50-58 s, 3,6 a 4,2 GiB). Resultado em `worcester/.context/za60/RESULTADO-singapore-iphone.md`.
6. Um driver por cena no macOS: o KosmicKrisp ganha na cutscene (55 contra 2 fps), o MoltenVK ganha na estação
   (48-52 contra 27). Ver se dá para escolher por jogo.


## PR #1306 (singapore, branch iphone, 2026-11-07)

7. Push do `ccdbc204a` no #1306 (fork `vk-xfb-stores`, sem force), depois do build e do ctest do `~/snx-lab/wt-pr-xfb`.
   Atualizar o corpo do PR: o fix da memória de controle saiu e é um limite conhecido. Rascunho de comentário com os
   resultados do Mac e do iPhone, para o Fernando aprovar.
8. O `d9f38d258` quebra os modelos em 3 de 4 caminhadas no MoltenVK. Sem as gravações da CPU na memória de controle
   (`xfb_control_stores`), 2 de 2 inteiras. Mais corridas: `teorias/za-xfb-stores-cpu-writes.txt` (opção 7). Depois,
   achar por que a gravação quebra (página da GPU? o jogo lê os contadores?) e trazer de volta A3 a A6 do review
   (`singapore/.context/egm/review-1306-1307.md`).
9. iPhone com o `ccdbc204a` + probes: kill aos 146,6 s, pico 3723 MiB, só Begin e End. Falta o Fernando dizer se os
   personagens apareceram inteiros na cutscene.
10. O processo ficou parado 74 s no boot no iPhone com o StikDebug (de 29 a 103 s do log). Ver se repete sem o
   StikDebug. M431 no MELHORIAS.md.
11. Perguntas abertas do #1307: a troca de `.item` por `.data` no `Frontend.swift:56`, e se as linhas de lifecycle
   voltam a mostrar o estado do menu.

## Regras que esta tarde ensinou

- Corrida noturna no Mac precisa de `caffeinate -dimsu`: o Mac entrou em sleep às 01:57 e as corridas seguintes não
  valeram.
- Corrida do Z-A para a cutscene começa de um jogo novo, sem save (`~/snx-lab/home-777`). O save das 21:22 no lab home
  compartilhado começa depois da cutscene.
- O `--script` do runtime aceita no máximo 4095 bytes. Um roteiro maior é ignorado inteiro.
- Gravar a carga da máquina junto com cada corrida (`load.txt`): outras sessões mudam o fps.

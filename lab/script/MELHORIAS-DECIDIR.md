# Melhorias a decidir

As entradas abertas que comecam com "decidir". Elas esperam o Fernando: a opcao 10 do menu, "Decidir melhorias" (decidir.py), da as abordagens e volta a escolhida para o MELHORIAS.md.

- **M1251**, aberta: decidir (2 tentativas): no iPhone, o Z-A (app ed4a179d1, ABI 19) fica na tela preta: mostra 1 quadro e para. Causa provavel (outra sessao, 2026-11-20): o StikDebug pos a arena de codigo em 0x7c00000000, onde o codigo nao roda (KERN_CODESIGN_ERROR em 0x7c000075ac, logs em ~/snx-lab/iphone/logs/2026-11-20_223748/). A captura Metal do .ini e so uma segunda hipotese, mais fraca
  - data: 2026-11-20
  - rodada: sessao Claude Code raleigh, teste do item 4 do perf gate (frame_log no iPhone), runs 2026-11-20_222628 e 2026-11-20_232007 em ~/snx-lab/iphone/runs/
  - arquivo: $HOME/snx-lab/packs-ios/0100F43008C44000/0100F43008C44000.ini (renderdoc=snx e renderdoc_frames=3), o mesmo .ini no iPhone (Library/scarletnx/config/recompiled/0100F43008C44000/), $HOME/snx-lab/iphone/push-game-ios.sh (o --code-only copia o .ini do pack)
  - evidencia: em $HOME/snx-lab/iphone/runs/2026-11-20_232007-0100F43008C44000/game.log, a linha 15 diz "renderdoc=snx, renderdoc_frames=3" e a linha 535 "renderdoc: Metal capture". Depois, "perf: 0.0 frames a second (1 shown in all)" aos 18 s, e o log para ai, numa run de 228 s. A run 222628 deixou o game.log com 0 bytes. Nao confirmado: nenhuma run sem a captura foi feita. O .ini do iPhone tambem ficou com frame_log=frames.txt (linha 1168), sobra de uma run com FRAME_LOG=1 que nao devolveu o .ini.
  - espera: a mudanca sem commit em src/common/cpu/recompiler/llvm/code_loader.c (ios_low_runs, IOS_EXEC_TOP) no raleigh, da sessao 05dfe6f2. Primeiro o build com ela e a leitura da maior faixa baixa livre. So depois testar sem renderdoc
  - mudanca: (1) tirar renderdoc e renderdoc_frames do .ini do pack e do iPhone, e rodar o Z-A de novo com FRAME_LOG=1 play-ios.sh ZA 300. Se ele passar do quadro 1, a causa e a captura. (2) O recompile-ios.sh ou o push-game-ios.sh avisa quando o .ini do pack tem renderdoc ligado. (3) Com o Z-A rodando, fechar o teste do item 4: o frames.txt aparece ao lado do log do jogo e o frame_gate.py julga ele.
  - origem: Fernando, 2026-11-20
  - categoria: iOS
  - prioridade: 2
  - falta: $HOME/snx-lab/iphone/push-game-ios.sh is read-only
  - decisao antes: Criar script próprio que remove renderdoc/renderdoc_frames e frame_log do .ini do pack antes de cada push; custo: mais um script pequeno para manter e lembrar de rodar.
  - decisao antes: Criar script separado que modifica cópia temporária do .ini antes de enviar para iPhone; custo: gerenciar arquivos temporários.
  - decisao antes (Gemini): liberar a escrita (Fernando faz o chmod)
  - decisao (Fernando): liberar a escrita (Fernando faz o chmod)
  - tentativas: 2 (a ultima: o modelo precisa de: o pipeline precisa fornecer o arquivo `$HOME/snx-lab/iphone/push-game-ios.sh` (gravável, presente na árvor, M1385 aberta)
- **M1378**, aberta: decidir (2 tentativas): O planejador acha a hipotese certa, mas aponta o arquivo errado. Em 5 rodadas do iPhone o revisor recusou o plano por causa do lugar.
  - data: 2026-12-11
  - rodada: rodadas-ios/2026-12-11_022234 a 2026-12-11_035101
  - arquivo: plan.py
  - evidencia: a hipotese do primitive restart apontou module_pipeline de src/common/gpu/vk/vk_common.c, que so cria pipelines de compute. O revisor 4v2 disse que as pipelines graficas sao montadas em outro lugar. A hipotese do heap apontou svc_mem.c:223, e a mudanca real (heap_budget) fica em svc_mem.c:204.
  - mudanca: quando o revisor diz que a funcao do plano nao faz a operacao da hipotese, o plan.py busca no codigo a funcao que faz (por exemplo VkGraphicsPipelineCreateInfo em src/nx/gpu/vk/) e manda essas linhas ao planejador na nova tentativa.
  - origem: sessao do Claude Code (2026-12-11)
  - prioridade: 1
  - categoria: Script
  - tentativas antes da decisao: 2 (a ultima: no usable answer, the last one was refused: the answer has no block)
  - decisao antes (auto): Implementar busca por símbolos no plan.py para localizar a função correta antes de enviar ao planejador, evitando erros de arquivo.
  - tentativas antes da decisao: 2 (a ultima: testa-pipeline: testa-pipeline: 1 de 144 caso(s) com diferenca (tamanho): FALHOU tamanho: | -tamanho: ok | +plan/parte-04.py: 305 linhas (limite 300))
  - decisoes: 2
  - falha: testa-pipeline: testa-pipeline: 1 de 144 caso(s) com diferenca (tamanho): FALHOU tamanho: | -tamanho: ok | +plan/parte-04.py: 305 linhas (limite 300
  - decisao (auto): Dividir plan.py em módulos menores, mantendo cada parte <300 linhas, e atualizar o buscador de símbolos para usar os novos arquivos.
  - tentativas: 2 (a ultima: no answer from opencode, qwen3.8:27b)

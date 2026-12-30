# Z-A no macOS: paredes somem no MoltenVK (2026-11-13, sessao singapore)

Base: wt-macos f062ba746, MoltenVK 1.4.2 do lab, Apple M4 Max. Cena: plataforma da estacao, apos o trem, olhando
para a direita (o cartaz fica "no ar", sem a parede do predio).

## Provado

- O bug e do caminho MoltenVK. Com o KosmicKrisp (VulkanSDK 1.4.363, loader do SDK), o mesmo runtime desenha o
  predio e o cartaz na parede.
- Os draws culpados sao os de fragment shader com mais de 16 slots de textura (`si.ntex > 16`). No KosmicKrisp,
  descartar so esses draws (probe ntex, SNX_PROBE_DROP_TEX=16) reproduz o bug igual.
- No MoltenVK eles sao 3,3% dos draws da run (233.720 de 7.047.392). Nenhum usa textura indexada.
- O MSL que o MoltenVK gera para eles esta correto: as 64 texturas e samplers combinados ficam no argument buffer
  (`spvDescriptorSetBuffer1`, ids ate ~70), e o shader de 17 texturas amostra cada uma com o seu sampler.

## Descartado (com teste)

| Hipotese | Teste | Resultado |
|---|---|---|
| Draw descartado por FP64 | contador `vulkan: N draws, M skipped` | nenhum descarte depois dos 48 s |
| Textura nula (header zerado) | probe tex-null | 0,28% na estacao, 0,40% no trem que desenha certo |
| Valor das occlusion queries | probe qvis, tudo "visivel" | paredes continuam sumidas |
| Render enable comparado na CPU (MoltenVK sem conditional rendering) | probe render-enable, forcado a desenhar | idem |
| Limite de 16 samplers do Vulkan | spike uab (UPDATE_AFTER_BIND: o MoltenVK passa a dizer 500.000) | idem |
| Numero de objetos sampler diferentes | probe onesampler (um VkSampler para todos os slots) | idem |
| Argument buffers | MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=0 | tela toda preta (o padrao 1 e o certo) |
| Erro do MoltenVK ou da conversao MSL | stderr da run | nenhum [mvk-error] de shader |
| Validacao do Metal | MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1 ate o present 4000 | nenhum erro (a estacao nao entrou) |

## Pistas abertas

- Um shader culpado (`shader-fs-dc7f2d3f031bc811`) escreve em color(1) a color(4), com color(0) sem uso
  (G-buffer, `rts8` com o slot 0 vazio). Testar se o problema e a combinacao de muitos slots com o slot 0 vazio.
- A validacao do Metal ate a estacao nao terminou: a ultima run saiu aos 6 s, sem causa vista.
- Ideia de correcao barata: compactar os bindings, ligando so os slots usados em sequencia, para os ids do argument
  buffer ficarem baixos.

## Arquivos

- Patches das probes (fora de probes/, que o ios_sem_jit.sh aplica todos): investigacoes/2026-11-13-za-paredes/probes/tex-null.patch, draw-log.patch, qvis.patch, render-enable.patch, ntex.patch,
  uab-spike.patch, onesampler.patch. Binarios em ~/snx-lab/bins/macos-*.
- Runs e capturas: conductor/workspaces/ScarletNX/singapore/.context/ (fps-livre, tex-null*, draw-log*, qvis, ab/).
  O MSL dos shaders esta em .context/ab/mslrun2/msl (dados do jogo: nunca sai da maquina).
- Roteiro com camera girando: investigacoes/2026-11-13-za-paredes/roteiro2.ini (L = analogico direito para a direita, bit 46,
  0x400000000000, a cada 50 presents do 10500 ao 13000). Script de run com ENVX/EXTRA/RT_BIN: investigacoes/2026-11-13-za-paredes/run2.sh. Capturas: base.png (MoltenVK), kk.png (KosmicKrisp), kkdrop16-grade.png.

# ScarletNX no iPhone: o Pokémon Legends: Z-A aborta no startup. A leitura abaixo faz sentido?

Este documento é autocontido. Não depende de nenhum arquivo local. As evidências estão coladas na seção 3.

## 1. Pedido ao leitor

Revise a interpretação (seção 4) e o plano (seção 5). Diga:
1. Se a leitura do crash está certa ou tem furo.
2. Se o plano está na ordem certa.
3. O que falta no log para fechar o diagnóstico.

Não é preciso rodar nada. É uma revisão de raciocínio. Nada será postado em issue ou PR sem o aval do Fernando.

## 2. Contexto

- **Projeto:** [ScarletNX](https://github.com/scarletnx/ScarletNX), recompilador estático ARM64→host com HLE de Switch. O build iOS roda jogos recompilados no iPhone.
- **Aparelho:** iPhone 14 Pro (`iPhone15,2`, chip A16), 6 GB de RAM (5662 MiB visíveis), iOS 26.6.1 (23G83).
- **App:** instalado via SideStore (bundle `org.scarletnx.FGRPN8FPCD`), build `ScarletNX detached 4fcdba6-dirty (clang 21.0.0, iOS arm64)`. JIT por debugger anexado (`get-task-allow: yes`).
- **Entitlements relevantes:** `com.apple.developer.kernel.increased-memory-limit: yes`, `extended-virtual-addressing: no`, `increased-debugging-memory-limit: no`.
- **Limite de memória do app:** 4096 MiB. O log diz: `memory: the game may have 3396 MiB (the app's limit is 4096 MiB, 700 MiB go to the rest)`.
- **Como o log foi obtido:** copiado do app com `afcclient --container org.scarletnx.FGRPN8FPCD` (`Documents/logs/scarletnx-console.log`, 6,7 MB, 153.459 linhas, e `scarletnx-error.log`). O arquivo tem **2 execuções seguidas**, uma depois da outra.
- **Regra do repo:** nada do jogo (dumps, keys) sai da máquina. O que está aqui é só log do app, sem conteúdo do jogo.

`scarletnx-error.log` (conteúdo inteiro, 1 linha):

```
The game stopped (svcBreak, reason 0). See the .log for details.
```

## 3. Evidência (trechos literais do log)

### 3.1 Execução 1: Animal Crossing: New Horizons (sem crash)

- Início `23:43:44`, fim `23:54:3x`. Cerca de 10 minutos jogando.
- Terminou limpo, com `Exit.` como última linha da execução.
- Desempenho: `perf: 4.2 frames a second over 5.0 s (1804 shown in all)`, ~4,2 a 4,4 FPS, 1890 frames no total.
- Memória estável: `resources: footprint 2526 MiB, may still take 1569 MiB, cpu 168.7 s user 56.6 s system, thermal 2, low power 0`.
- `thermal 2` durante quase toda a execução.
- Fechamento do JIT: `jit: 0 AOT variants, 0 leaders, 0 hits, 105 misses, 4 images`.
- Resumo do Vulkan no fim: `215933 draws, 0 skipped`, `142 pipelines made (0 from the cache, 28378 ms making, 18552 ms waited for)`, `600 frames over 50 ms in the last 600`.

### 3.2 Execução 2: Pokémon Legends: Z-A (crash)

Início `23:54:32`. O aparelho já estava quente: `system: iOS Version 26.6.1 (Build 23G83), physical memory 5662 MiB, thermal state 2, low power 0`.

Setup de memória e JIT:

```
memory: the task's address space is 0x100f60000 to 0xfc0000000, its largest free run 52224 MiB at 0x300000000
memory: 128 GiB of address space: skipped (no free run that large)
memory: 64 GiB of address space: skipped (no free run that large)
memory: 48 GiB of address space: reserved
jit arena: the pack's sections need code 339, read-only data 56, data 47 MiB
jit arena: debugger attached, asking it for 443 MiB (CODE 339, RODATA 56, DATA 47 MiB)
[23:54:41] app: footprint 747 MiB
[23:54:42] app: footprint 1128 MiB
ScarletNX - Pokémon Legends: Z-A
fs: 24 RomFS/ExeFS files mapped for the whole run
fs: 2 RomFS/ExeFS files could not be mapped, they are read on demand
memory: the game may have 3396 MiB (the app's limit is 4096 MiB, 700 MiB go to the rest)
memory: 48 GiB of address space reserved (a smaller layout: this app has no extended virtual addressing)
memory: 16 KiB host pages, views are copies (no alias pool)
Loaded rtld at 0x8000000
Loaded main at 0x8006000
Loaded sdk at 0xdf81000
symbols: 19293 functions named
jit: 4 compile threads, 2 pcs of earlier runs queued
npdm: system resource 16 MB, cores 7, priorities ffffffff0000000
```

Aviso de GPU e cache (a execução 2 começou com cache de shader vazio):

```
vulkan: a stage's descriptor set (22 uniform and 17 storage buffers, 576 textures, 8 images) is past this GPU's per-stage limits (31, 31, 16, 256): pipelines may fail
vulkan: <container>/Library/scarletnx/cache/recompiled/0100F43008C44000/shader_cache/0100F43008C44000.vkshipped is of another build, GPU or driver: started over
vulkan: <container>/Library/scarletnx/cache/recompiled/0100F43008C44000/shader_cache/0100F43008C44000.vkshaders is of another build, GPU or driver, or unreadable: started over
vulkan: main.data: 40 shaders found
vulkan: vertex 00390e6199105cba not translated: a jump table in a constant buffer
vulkan: vertex e3254ed816e5f387 not translated: a jump table in a constant buffer
vulkan: vertex eac525323cc50875 not translated: unknown opcode 00000318000002e0
vulkan: vertex 4df568162fcd34b0 not translated: a jump table in a constant buffer
vulkan: vertex 00382b411189b634 not translated: a jump table in a constant buffer
vulkan: 40 programs: 35 translated, 0 already translated, 0 left out, 5 failed
prepare: 154 ms before the game started (35 shaders translated from its files, 0 of 0 pipelines of earlier runs made), not shown, as it was quick
main thread: entry 8000000, stack 500001000 (1024 KiB), priority 44, core 0
memory: the address space (the game's first thread starts): 451410 MiB mapped
```

Serviços pedidos pelo jogo antes do abort, na ordem (`sm: GetServiceHandle`): `lm`, `apm`, `appletOE`, `aoc:u`, `ectx:aw`, `pctl`, `pctl:s`, `pctl:a`, `pctl:r`, `time:u`. Depois do `time:u`, as últimas chamadas IPC foram, nesta ordem:

```
IPC nn::timesrv::detail::service::IStaticService cmd 3
IPC nn::timesrv::detail::service::IStaticService cmd 20
IPC nn::am::service::IApplicationFunctions cmd 22
```

O abort, literal:

```
*** The game called svcBreak (reason 0, info 500100d2c, 4 bytes) ***
  info+00: 0000dc01
  x0 = 0000000000000000  x1 = 0000000500100d2c  x2 = 0000000000000004  x3 = 0000000000000000
  x19= 0000000500100d2c
  pc=e0f1190 lr=e01d578 sp=500100b60 fp=500100b60 tls=bc0000000
  pc <sdk+170190>  lr <_ZN2nn4diag6detail5AbortEPKNS_6ResultE+18>
   #0 e01d578 <_ZN2nn4diag6detail5AbortEPKNS_6ResultE+18>
   #1 e01bb48 <sdk+9ab48>
   #2 e01bbf8 <sdk+9abf8>
   #3 e01bcd8 <sdk+9acd8>
   #4 e0c3db4 <sdk+142db4>
   #5 e0a5fcc <nnmem_nlib_physical_alloc+7c>
   #6 e0adfa8 <_ZN2nn7nlibsdk4heap14TlsHeapCentral9AllocPhy_EPvm+c4>
   #7 e0af03c <_ZN2nn7nlibsdk4heap14TlsHeapCentral10SplitSpan_EPNS1_4SpanEmS4_+1fc>
   #8 e0acbe0 <_ZN2nn7nlibsdk4heap12TlsHeapCache18AllocFuncAlgnMode0INSt3__117integral_constantIbLb1EEEEEPvPS2_mm+e0>
   #9 e0b52c8 <_ZN2nn3mem17StandardAllocator8AllocateEmm+58>
   #10 9656238 <main+1650238>
   #11 99ee7c0 <nninitStartup+a0>
   #12 e08ea98 <_ZN2nn4init5StartEmmPFvvES2_S2_+48>
   #13 800008c <rtld+8c>
  mem x1 500100d2c: 0000dc01 00100d60 00000005 0e0a5fcc
```

Últimos SVCs antes do abort (formato `svc <num hex> (args) -> resultado, retorno`):

```
svc 21 (7800c bc0000000 7800c 500100d50) -> f601, bc0000000  lr=e0d3d94
svc 06 (500100db8 500100db4 461c5000 0) -> 0, 0  lr=e0c6ea0
svc 13 (8800d 461c9000 1000 1) -> 0, 461c9000  lr=e0c4c78
svc 29 (500100ee8 16 ffff8001 0) -> 0, 6cde000  lr=e0c4888
svc 2c (140000000 1000 1000 0) -> 0, 1000  lr=e0c3d10
svc 2c (140000000 1e02000 1e02000 1) -> 0, 1e02000  lr=e0c3d10
svc 2c (141e02000 1000 1000 1) -> 0, 1000  lr=e0c3d10
svc 2c (141e03000 3000 3000 141e02090) -> 0, 3000  lr=e0c3d10
svc 2c (141e06000 40000 40000 141e02100) -> 0, 40000  lr=e0c3d10
svc 29 (500100c38 10 ffff8001 0) -> 0, 1000000  lr=e0c33d0
```

Observação: o `svc 21` com resultado `f601` está mais acima na lista, não é o último. O último SVC logado é um `svc 29` com resultado 0.

Depois do bloco acima, o log da execução 2 termina com `Destroyed VkDevice` (o app fechou a GPU). O abort aconteceu cerca de 10 s depois do início.

## 4. Interpretação (revisada)

**Correção de uma hipótese anterior.** A primeira leitura desta análise apontava o serviço `time:u` como suspeito, só porque foi o último `GetServiceHandle` antes do abort. O backtrace refuta isso. O abort sai de dentro do **alocador do próprio jogo**, não de uma chamada de serviço.

O que o backtrace diz:
- A pilha vem de `nninitStartup` → `main+0x1650238` → `nn::mem::StandardAllocator::Allocate` → `TlsHeapCache::AllocFunc...` → `TlsHeapCentral::SplitSpan_` → `TlsHeapCentral::AllocPhy_` → `nnmem_nlib_physical_alloc` → `nn::diag::detail::Abort(Result)`.
- Ou seja, no startup o jogo tenta alocar memória física (heap) e recebe uma falha. O SDK trata isso como fatal e chama `Abort` com o Result `0x0000DC01` (valor visto em `info+00` e em `mem x1`).
- Os `svc 2c` logo antes do abort (`MapPhysicalMemory`, se a numeração estiver certa) todos retornaram 0. Então a falha provavelmente **não** é um erro devolvido por esses SVCs. O Result pode vir de outro caminho (um limite do HLE, uma contagem de páginas, um mapeamento recusado ou um SVC que o log não mostra).
- O `IApplicationFunctions cmd 22` logo antes do abort é, pelo meu conhecimento do Switchbrew, `SetTerminateResult` (não verifiquei). Se for isso, ele é consequência (o jogo registrando o motivo de terminar), não causa.

Hipótese principal: **o jogo pede mais memória física no startup do que o ScarletNX deixa disponível no iPhone.** Os números que sustentam isso:
- O app tem `memory: the game may have 3396 MiB` (limite 4096 MiB menos 700 MiB para o resto), `extended-virtual-addressing: no`.
- O espaço de endereços reservado é o menor layout (`48 GiB (a smaller layout: this app has no extended virtual addressing)`).
- O Animal Crossing roda nesse mesmo limite e usa cerca de 2,5 GB, então o limite não é zero. O Pokémon pode simplesmente querer mais.

Alternativas que o log não descarta:
- Um valor de heap pedido pelo `npdm` ou por `SetHeapSize` que o HLE calcula errado no iOS (page size de 16 KiB, "views are copies").
- Diferença de layout de memória entre o 1º jogo e o 2º dentro do mesmo processo do app (execuções seguidas, sem reiniciar o app). Isso é só uma suspeita: o log mostra um novo `ScarletNX starts`, mas não dá para saber se o processo do iOS foi reiniciado.

O que provavelmente **não** é a causa:
- Os 5 shaders de vértice não traduzidos e o aviso de limite de descriptors da A16. Eles aparecem antes do primeiro frame e o jogo ainda nem desenhou. Um abort do alocador do SDK não vem de shader. (Podem ser problema depois, se o jogo passar do startup.)
- Cache de shader vazio ("another build"): explica só a compilação lenta, não o abort.
- Calor (`thermal 2`): o Animal Crossing rodou 10 min no mesmo estado térmico sem crash.

## 5. Plano de ação (ordem a seguir)

1. **Decodificar o Result `0xDC01`.** Pela convenção do Switch, módulo = bits 0-8 (= 1), descrição = bits 9-21 (= 110). Confirmar em tabela de erros (Switchbrew) se módulo 1 / descrição 110 é falha de memória/recurso do kernel.
2. **Descobrir qual chamada devolve esse Result.** No código do ScarletNX (HLE de memória: `SetHeapSize`, `MapPhysicalMemory`, limites de recurso do processo), procurar onde um `0xDC01` pode ser produzido. Ver também por que o log mostra um `svc 21 ... -> f601` (outro Result de kernel) pouco antes.
3. **Comparar o pedido de memória do Pokémon com o limite.** Ver o que o `npdm` do jogo declara (`system resource 16 MB`, heap) contra os 3396 MiB que o app oferece, e quanto o `nninitStartup` tenta mapear.
4. **Reproduzir com o app recém-aberto.** Fechar o app por completo (forçar encerramento), abrir direto no Pokémon, sem rodar o Animal Crossing antes. Isso separa "o jogo pede demais" de "sobra estado da execução anterior".
5. **Só depois**, olhar os 5 shaders (jump table em constant buffer, opcode desconhecido) e o limite de descriptors. Isso importa quando o jogo passar do startup.

Escopo: nada disso exige mexer em código agora. Os passos 1 a 3 são leitura. O passo 4 é um teste de 5 minutos no aparelho.

## 6. O que o log não permite concluir

- Qual SVC ou verificação produz o `0xDC01`.
- Se o app iOS foi reiniciado entre as duas execuções.
- Se o Pokémon pede mais memória do que o iPhone consegue dar, ou se é erro de cálculo do HLE.
- Os nomes de função do ScarletNX envolvidos. O log só traz símbolos do SDK do jogo.
- O decodificador exato de cada SVC (`svc 21`, `svc 29`, `svc 06`, `svc 13`). Eu suponho `2c = MapPhysicalMemory` e não verifiquei os demais.

## 7. Anexo: análise por modelos locais (para calibrar a confiança)

Cinco modelos locais (Ollama, Mac M4 Max 36 GB) receberam um resumo do log (~12,7K tokens) e foram pedidos para analisar. **Nenhum citou o backtrace do alocador** (o resumo limitava a execução 2 a 150 linhas e o bloco do crash saiu truncado, no máximo com o frame #0). Por isso três apontaram `time:u`/shaders/calor como causa, o que o backtrace desmente. Use o anexo só como lembrete de que essas leituras de resumo erraram.

| Modelo | Leitura | Avaliação |
|---|---|---|
| `qwen3.8:27b` | Shaders, descriptors, calor, cache | Separou certo as 2 execuções. Causa errada, sugeriu flag inexistente `--no-shader-cache` |
| `qwen3.6:35b` | Abort de SDK + shaders + layout de memória | Chegou perto (citou memória/JIT arena), plano útil de debugger |
| `qwen3-coder:30b` | Genérica | Errou: disse que o Animal Crossing parou com `svcBreak` |
| `qwen2.5-coder:7b` | Genérica | Inventou durações |
| `gpt-oss:20b` | Nada | Gastou 4.000 tokens raciocinando, sem resposta |

Lição para a próxima rodada com modelos locais: o resumo precisa incluir o bloco do `svcBreak` inteiro (registradores, backtrace, `last SVCs`) e a lista de serviços/IPC do fim da execução, não só as linhas "diagnósticas" deduplicadas.

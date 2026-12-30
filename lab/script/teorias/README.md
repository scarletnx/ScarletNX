# Ideias e testes (opcao 7 do menu ScarletNX Etapas)

Ate 2026-11-06 a opcao se chamava "Teorias". Os arquivos, a pasta `teorias/` e o `testar-teorias.sh` mantem o nome.

Uma teoria e uma ideia, uma coisa a fazer ou um teste: o jogo roda com cada variante, e o relatorio compara as variantes com a base.
So relatorio: nada vai ao `MELHORIAS.md`, ao `PATCHES.md` nem a uma branch.

## O arquivo

Um arquivo por teoria, `teorias/<nome>.txt`. Uma linha com `#` no comeco e comentario.

```
titulo: Nivel de otimizacao do LLVM no codigo do jogo
tipo: recompile
variantes: opt=2 | opt=3 | opt=s | opt=z
desempenho: 1
corridas: 5
```

- `titulo`: a linha do menu.
- `tipo`: `ini` (settings do runtime), `recompile` (settings do recompile, cada variante recompila o jogo uma vez),
  `app` (os jeitos de rodar no iPhone, abaixo) ou `runtime` (patch, ambiente e gancho, abaixo).
- `variantes`: separadas por ` | `. Uma variante pode ter mais de um `chave=valor`, separados por espaco. A primeira e a
  base. Cada chave tem de estar no `settings.txt` da wt-main ou da wt-switch2.
- `desempenho`: 1 = teste de velocidade (sem limite de fps, 90 s, o fps sem os primeiros 30 s). 0 (padrao) = os limites
  de sempre (15 no Mac, 10 no iPhone) e 60 s.
- `corridas`: corridas por variante, 5 por padrao, no minimo 3.
- `segundos` (opcional): a duracao de cada corrida, de 20 a 1800. Sem ele, 60 ou 90 s.
- `sinal` (opcional): uma regex. Cada corrida conta as linhas do game.log que casam, e o relatorio compara a conta com
  a da base. Serve para medir progresso, como as texturas e os shaders novos de uma cena depois do loading.
- `screenshots` (opcional, so no Mac): N, um numero de presents (1 ou mais). Cada corrida roda com `--shot_every=N`, e
  as capturas ficam na pasta da corrida (`rN/`).

- `roteiro` (opcional, 2026-11-06): o nome de um `roteiros/NOME.ini` (os campos `script=`, `press=` e `tipo=`), no
  lugar do roteiro do jogo. Serve para uma teoria que precisa da propria entrada, como chegar na cutscene a partir de um
  jogo novo (`za-cutscene`) ou andar pela cidade (`za-explore`). O runtime ignora um `script` com mais de 4095 bytes.
- `save` (opcional, so `novo`): no Mac, cada corrida comeca sem save. O save do lab home sai de lado no comeco da
  passada e volta no fim (tambem no Ctrl+C e na proxima passada depois de um `kill -9`).
- `base` (opcional, so no tipo `runtime`, 2026-11-06): um commit do repo da wt-main (`3468cf241`, `origin/main`) no
  lugar do HEAD da wt-main. As variantes compilam nessa base. Serve para uma ideia que precisa de uma main mais nova
  que a wt-main, sem mover a wt-main.
- Uma chave de setting que um `patch:` da propria variante cria no `settings.txt` tambem vale (por exemplo
  `vulkan_driver`, da PR #1206, com `patch:pr1206`).

Toda corrida grava `carga.txt` (a carga e o uso da GPU a cada 5 s), e o relatorio mostra a coluna `carga`, porque
outras sessoes no mesmo Mac mudam o fps. `SNX_TEO_CARGA=0` desliga.

`python3 teorias.py lista` mostra as teorias validas e o erro de cada uma que nao e.

`python3 teorias.py plano NOME [ARVORE]` e o teste a seco de uma teoria, sem build e sem jogo: o que cada variante faria
(o runtime, os settings, o ambiente, o roteiro e o save), se os patches de cada variante aplicam em ordem na arvore
(a `wt-main` por padrao) e se o roteiro cabe nos 4095 bytes. Sai com 1 quando a passada pararia.

## A passada

`testar-teorias.sh TARGET JOGO TEORIA` (TARGET `ios` ou `macos`). A opcao 7 do menu chama esse script. As corridas
alternam entre as variantes. O relatorio fica em `teorias/resultados/<nome>/<data>-<TARGET>-<title ID>/RELATORIO.md`.

Uma celula ganha marca so com 3 corridas boas nos dois lados, faixas que nao se cruzam e 5% de diferenca no fps ou
100 MiB no footprint. O resto e "dentro do ruido".

O codigo e o ini da base sempre voltam: no fim, no Ctrl+C, e no comeco da proxima passada depois de um `kill -9`.
No tipo `app`, o app da base tambem volta. Se a instalacao dele falhar, a marca `rodadas-ios/.teoria-app` fica, e a
proxima passada do iPhone tenta de novo.

## O tipo app: os jeitos de rodar o jogo no iPhone

```
titulo: App no iOS: JIT com o pack, estatico e LiveContainer
tipo: app
variantes: modo=jit | modo=estatico | modo=livecontainer
desempenho: 1
corridas: 4
```

- Cada variante tem so `modo`: `jit` (o app de `~/Documents/ScarletNX/lab/ios-signed/` mais novo, com o pack e o StikDebug), `estatico`
  (o app de `~/Documents/ScarletNX/lab/ios-signed-static/` mais novo, o codigo do jogo dentro dele) ou `livecontainer` (o app estatico
  como hospede do LiveContainer). Nao tem `nce`: o runtime nao liga o NCE no iOS.
- So no iPhone. A opcao 7 nao pergunta a plataforma nem a senha: todas as variantes abrem sem o driver de UI.
- `corridas` par. As corridas vao e voltam (v0 v1 v2, v2 v1 v0). Na virada o mesmo modo roda duas vezes, e o app nao
  muda. Com 3 modos e 4 corridas sao 4 instalacoes.
- O relatorio ganha o build de cada corrida e a memoria livre no inicio, e avisa quando duas variantes tem builds ou
  inis diferentes.

Antes da passada, uma vez:
1. O app da base no iPhone, com `rodadas-ios/.app-ios` = `base` e `rodadas-ios/.app-ios-pasta` (uma passada do iPhone
   escreve os dois). Sem o `.app-ios-pasta`, a teoria diz o comando que escreve o arquivo.
2. O app estatico: `ios_sem_jit.sh ZA`. Ele tambem instala o app estatico no iPhone, entao ponha o da base de volta:
   `xcrun devicectl device install app --device $UDID "$(cat rodadas-ios/.app-ios-pasta)"`.
3. Para `livecontainer`: o IPA estatico instalado no LiveContainer (Apps, +), e o jogo copiado uma vez para a pasta do
   ScarletNX dentro dele (`Documents/Data/Application/<UUID>/Documents/recompiled/<title ID>/`).

A passada confere tudo isso antes da primeira corrida, e tambem a validade da assinatura de cada app. A assinatura do
LiveContainer nao entra na conferencia: com ela vencida, as corridas dele saem "sem log".

## O tipo runtime: patch, ambiente e gancho (2026-11-06)

No Mac (macOS e Switch 2) e no iPhone. Cada item de uma variante e um destes:

- `base`: nada.
- `chave=valor`: um setting do runtime, como no tipo `ini`.
- `env:NOME=VALOR`: uma variavel de ambiente so daquela corrida (`env:SDL_AUDIO_DRIVER=dummy`).
- `patch:NOME`: o `teorias/patches/NOME.patch` (um `git diff` do codigo do ScarletNX) na base. Com um `patch:` ou um
  `pcs:` na teoria, cada variante ganha um build do runtime na wt-test da plataforma, a base tambem. Um patch que muda o
  `SNX_ABI` e recusado: isso e o tipo `recompile`.
- `pcs:ENDERECO[,ENDERECO]`: o gancho da etapa 6d. O build leva o `pcs-at.patch` (`probes/switch2/` no Switch 2), e o
  jogo e recompilado com `SNX_PROBE_PCS` (uns 4 min no Pokopia). O runtime loga os registradores antes de cada endereco
  (`probe: at pc ...`). As outras variantes rodam com o codigo da base, e o codigo sem o gancho volta no fim.

No iPhone (2026-11-06, singapore):

- So `base`, `chave=valor` e `patch:NOME`. Sem `env:` (o app nao tem ambiente proprio) e sem `pcs:`.
- Cada variante vira um diff (`variante.diff` na pasta dela). Cada corrida que troca de variante instala o app sem JIT
  dela (`instala_base_ios` com `SNX_IOS_SEM_JIT=1`), com as probes das passadas. A primeira instalacao recompila o
  jogo com a base, as outras mantem esse codigo (`SNX_IOS_NO_RECOMPILE=1`). Um patch que muda o `SNX_ABI` e recusado.
- As corridas vao e voltam (v0 v1, v1 v0), como no tipo `app`, para instalar menos.
- No fim, `rodadas-ios/.app-ios` fica `desconhecido`: a proxima passada do iPhone instala o app da base dela.
- Um `chave=valor` vai para o ini do jogo so naquela corrida (`teo_ini_ios`).

```
titulo: Switch 2: AudioOut comeca no primeiro append (sem Start)
tipo: runtime
variantes: base | patch:sw2-audout-start-no-append
segundos: 120
corridas: 3
sinal: nvn: the first texture of format|shaders found|\[undeclared\]
```

## O Switch 2

No menu, escolha macOS e um jogo de Switch 2 (desde 2026-11-16 o menu nao tem "Switch 2 (no Mac)"). A teoria usa a
base wt-switch2, o home-sw2 e a trava `.lock-sw2`, como a opcao 4 com um jogo de Switch 2, e nao atualiza a wt-main. O
jogo roda com os settings de um jogo de Switch 1, mais `memory_fit_mode=1` e `log=2`, e um setting da variante vence
estes dois. As teorias `sw2-*.txt` sao os leads do loading de um jogo de Switch 2. Elas tem
`base: sw2`, a branch mais nova do Switch 2 (o workspace nukualofa), e o item "Todas as do Switch 2 em fila" roda
todas, uma depois da outra.

## Fora da versao 1

O tipo `branch`, o simulador, o mini-server e a memoria no Mac (o log do Mac nao tem
footprint).

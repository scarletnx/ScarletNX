# Teste de modelos locais (Ollama) na issue #627 do ScarletNX

Issue: [scarletnx/ScarletNX#627](https://github.com/scarletnx/ScarletNX/issues/627), `read_cie` lê além da imagem quando o tamanho do CIE é menor que 5. Sem PR concorrente em 2026-10-23.

Fix de referência (meu plano, igual ao do issue): `if (length < 6) return "truncated CIE";` depois do `inside(cie, 4 + length, size)` em `src/nx/loader/loader.c`.

## Como foi medido
- Braço A: só o issue (sem o conserto sugerido) mais o código de `read_cie`.
- Braço B: o mesmo, mais o plano do Claude (4 passos).
- Avaliador: aplica o diff, compila `read_cie` com ASan e roda tamanhos de CIE de 0 a 12 e um CIE válido. A base sem patch quebra nos tamanhos 1 a 4. O conserto de referência tira 5/5.
- Temperatura 0, uma rodada por caso.

## Resultado

| Modelo | A (só issue) | B (com plano) |
|---|---|---|
| gpt-oss:20b (13 GB) | 5/5 lógica, diff inválido | 5/5 lógica, diff inválido |
| qwen3-coder:30b (18 GB) | 4/5, ainda quebra no tamanho 4 | lógica correta, indentação trocada nas linhas de contexto |
| qwen2.5-coder:7b (4,7 GB) | 4/5, mexeu na linha errada, não corrige | 5/5, diff válido |

## Leitura
1. Com o plano, os 3 modelos chegaram a um conserto equivalente ao meu. Sem o plano, só o gpt-oss:20b achou um conserto correto sozinho (`end <= cie + 9`, outra forma, mesmo efeito).
2. O mais parecido com a minha proposta: qwen2.5-coder:7b B (linha idêntica, diff aplicável) e gpt-oss:20b B (mesma linha e posição, mas hunk sem número e uma troca de linha por ela mesma).
3. Falhas de formato: gpt-oss escreve `@@` sem números de linha. qwen3-coder muda a indentação do contexto. Num agente real, trocar o diff por uma ferramenta de edição (texto antigo → texto novo) evita as duas.
4. Tempo por tentativa: 1 a 11 s nos qwen, 14 a 39 s no gpt-oss (ele "pensa" mais, 967 a 1886 tokens de saída).

## Limites do teste
Uma issue, uma amostra por caso, temperatura 0. É anedota, não benchmark. Issue de uma linha é o caso mais fácil que existe: o resultado não vale para tarefas de vários arquivos.

## Onde está
- Scripts e saídas: `~/lab-ollama/bench627/` (`run.py`, `grade.py`, `out/`).
- Worktree do repo: `~/Documents/ScarletNX-wt/ollama-bench` (main 4bb29063).
- Modelos baixados: ~36 GB em `~/.ollama`.
- Ollama: parado, sem LaunchAgent novo.

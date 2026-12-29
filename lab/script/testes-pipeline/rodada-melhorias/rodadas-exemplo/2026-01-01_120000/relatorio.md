# Rodada automatica sintetica (testa-pipeline.sh)

- 12:00:01 1. log da execucao de agora: exemplo
- 12:01:00 4b. plano com os valores: cmd.c:10, surface.c:20
- 12:02:00 7. gen-a: patch de 2+ 1- linhas
- 12:02:30 7v. revisor nivel 1, patch do gen-a: PROBLEMA (revisor-x): a razao
- 12:03:00 7. gen-b: patch de 3+ 0- linhas
- 12:03:30 7v. revisor nivel 1, patch do gen-b: PROBLEMA (revisor-x): outra razao
- 12:04:00 8a. gen-b: o patch nao aplica em src/nx/gpu/vk/cmd.c:12: o gerador escreve de novo com as linhas reais
- 12:05:00 6. probe vma-heaps nao aplica na base: ficou de fora
- 12:06:00 PAROU: o planejador nao respondeu

# logcls

This folder holds a test of small local models that classify ScarletNX run logs. The models run in Ollama.

- `classify.py MODEL SCAN...`: sends one `scarletnx --scan-log` JSON to the model. The output is a category, evidence and a next step.
- `eval.py MODEL`: runs `classify.py` on the 24 labeled logs in `set.json`, and prints the score.
- `set.json`: the test set (id, label, path of the original log). Each label comes from the scan-log signature.
- `scan/<id>.json`: the scan-log output of each log. `index.tsv` lists all 432 logs found on 2026-10-29.

The result on 2026-10-29: hermes3:8b 24/24 (4.5 s), qwen3.5-abliterated:9b 24/24 (8.5 s), qwen3.5-abliterated:4B 18/24 (3.2 s).

Run: start `ollama serve`, then `cd ~/Documents/ScarletNX/lab/script && python3 -I eval.py hermes3:8b`.

## The step assistant

`snx-etapas.sh` (the app "ScarletNX Etapas" in ~/Applications opens it in Terminal) runs the steps one at a time.
[`pipeline.html`](pipeline.html) draws one round of the automatic mode.

The menu asks where to test: 1 iPhone (`testar-iphone.sh`), 2 iOS Simulator (`testar-simulador.sh`), 3 macOS (`testar-macos.sh`), 4 pull requests, 5 issues, 6 improvements. Options 1 to 3 ask for the game and the loop mode first. No option is for Switch 1 or Switch 2: the game list has the Switch 1 dumps and the extracted Switch 2 games, and the title ID tells if a game is a Switch 2 game (`is_sw2`, `04...`). Then the script sets `SNX_SW2=1`. Since 2026-11-21 the menu has no semi-automatic mode (the steps one at a time) and no ideas option.
Each run has a folder in `rodadas/<date>/` (macOS), `rodadas-ios/` (iPhone) or `rodadas-switch2/` (Switch 2). The patch worktree is `wt-test`, `wt-test-ios` or `wt-test-switch2`.

**Claude Code: never.** Since 2026-11-21 the entry scripts (`snx-etapas.sh`, `noite.sh`, `melhorias-paralelo.sh`, the `testar-*.sh`) unset `SNX_CLAUDE`, so `oc.ask_claude` gives no answer and each step asks the online and local models only. Only a session sets `SNX_CLAUDE=1`, when Fernando asks for it. `testa-pipeline.sh` puts a fake `claude` first in `PATH`.

A round has these steps:

1. Get the log.
2. Summary: `scarletnx --scan-log` writes `scan.json` and `scan.md`.
3. Analyst: the rules of `classify.py` classify the failure, with no model. A summary with no failure line gives `NO_FAILURE`. A summary that no rule matches gives `UNCLASSIFIED`, and `melhorias.py` writes an entry for a new rule. The menu still offers each model. `analysis.json` keeps the answer.
4. Planner: finds the source lines that print the log (no model), and a model writes `plano.json`. The online models answer first, then the local models (Claude Code is off). The two critic models (qwen3.6 and Gemma4) are off by default (`SNX_CRITIC=off`). `SNX_CRITIC=on` turns them on: when enabled, they read the final plan once when the first generator starts, and flag it only when both find a contradiction with the log.
5. Investigator: disassembles the functions of the frames (`tools/disasm.py`) and lists the conditions and the missing values (`investigacao.json`).
6. Measure: applies a diagnostic patch from `probes/` in the test worktree, runs the game and writes the `probe:` lines to `valores.txt`. In the automatic mode, when the step-1 log already has `probe:` lines, they are the measure.
7. Patch generator: a model writes `patch.diff` (`gen_patch.py`). `regras.py` then checks the diff against the hard rules of AGENTS.md (title ID, sleep, retry, SPDX, game data), with no model.
8. Tester: `regras.py` again, then applies the patch, runs `check_compile.py`, builds and runs ctest. It writes `teste.txt`.
   Then `write_test.py` writes one new test for the mechanism of the plan (`tests/lab_novo.c`, kept in `teste-novo.diff`). A patch that only adds LOG lines skips the new test (`teste-novo.txt` says so, and the game measures). Any other patch gets the test. It must fail without the patch and pass with it (`teste-novo.txt`). A fail with the patch sends the patch back to the same generator once. Sonnet writes the test, and then Opus (`SNX_TESTADOR_MODELO` changes the model), not the local generator, which looped in this step. `SNX_TESTADOR=off` turns it off.
   Before the diff, `clang -fsyntax-only` compiles the test with the flags of the neighbor test from `build/macos/compile_commands.json`. A compiler error goes back to the model with the error text, for one more answer (`teste-novo-compila.txt`). With no `compile_commands.json` or no clang, one line says that the check does not run.
9. Install the test build on the iPhone (the game does not open).
10. Run the game with the test build: on the iPhone with `play-ios.sh`, on macOS and the simulator locally.
11. Evaluate the analyst models (`eval.py`).
12. Change the run. 13. Quit.

`LICOES.md` lists each failure of the process, its cause and the change. Read it before you change a step.
`logcls` is a git repository. Undo a change with git, not with a copy of the file.

## The automatic mode (menu option 0)

Option 0 and the menu of each target ask how to test first. All 3 modes run with no round limit, until Ctrl+Esc or Ctrl+C. Each accepted patch becomes the base of the next round.

- **Ate o erro** (`SNX_MODO=erro`): the roteiro plays. Every 10 s, `vigia_jogo` (`lib/jogar.sh`) scans the log. At the first failure or warning that `objetivo()` keeps, it stops the game and writes `vigia.txt` in the run folder. The round fixes that problem or writes a MELHORIAS.md entry, and the next round plays again. On the Mac and the iPhone, the base runs uncapped (`--fps_limit=0 --resolution=1`) and `vigia_fps` stops when 3 consecutive `perf:` lines after 60 s fall below `fps_piso` (unless `draw skipped` or an image problem is present). Also on the Mac and the iPhone, every 30 s `vigia_imagem` runs `imagem.py` (a white or black screen for 10 captures) and `referencia.py` (the reference video, when the game has one) in the background. A cache in the capture folder keeps the thumbnail and the OCR text of each capture, so each check reads only the new captures. The iPhone takes one capture each second in this mode. The simulator has no image or fps watcher.

The goal order of a round is: failure, warning, image, fps, then stability (`.estavel-feito-<id>-<target>`, 8 consecutive clean runs by default), then end. A game draws faster when it draws wrong, so the fps goal waits until the image goal is done or given up (`.imagem-feita-<id>-<target>` in the round folder, invalidated if the base commit changes).

The image goal also asks a local image judge (`referencia.py --juiz`). The 64x36 thumbnails of `referencia.py` do not show a small wrong drawing, such as a player with no hair and a hat that floats. The judge takes up to 20 captures that match a dialog line of the reference video, one each 10 s of video. It puts each capture and its video frame side by side in one PNG, and asks `gemma4:31b` (`SNX_JUIZ_MODELO`) if the capture draws something wrong. Two YES answers in a row make "image differs". `referencias/<id>/juiz.txt` adds text to the question, for differences that the game allows. The model loads only through the memory lock (`memoria_mac.py`), and a pair takes about 9 s. When the judge cannot run (no memory, no Ollama, no model, no dialog match), the image is not done, and the next pass tries again. The patch run of an image round uses the judge too, and `veredito.py` gives INVALIDA when the judge did not judge it. The judge does not run in the live watcher or outside the image goal.
- **Por X minutos** (`SNX_MODO=minutos`, `SNX_MINUTOS`): the base run takes X minutes on each target, and the rounds take its problems one at a time.
- **Eu jogo** (`SNX_MODO=manual`): the script opens the game and you play. On the Mac, close the game window to end the run. On the iPhone and the Simulator, press Enter. The Mac records the input (`--input_record=9`), and the later runs of the pass replay it. The iPhone and the Simulator play the roteiro in the later runs.

On the iPhone it also asks how to launch: with the passcode, without it (`SNX_IOS_SEM_SENHA`) or without JIT (`SNX_IOS_SEM_JIT`).
Each round writes its steps to `relatorio.md`. It waits for free memory (up to 2 minutes), and then goes on. Since 2026-11-05 no heavy-job lock exists. Only a large local model waits, at the memory gate (`memoria_mac.py`).

The models climb a ladder of levels (`SNX_NIVEL`): a round that does not change the failure moves up one level.

| Level | Generators | Reviewer of the plan (4v) and of each patch (7v) |
|---|---|---|
| 1 | kilo auto, OVH Qwen3.5-397B, OVH gpt-oss-120b (free, online) | free opencode models, plus the "causa" question: does the change fix the cause or hide the symptom |
| 2 | qwen3.8, gpt-oss, qwen3.6 (local) | devstral-small-2:24b (local, `SNX_REVISOR_LOCAL`), one question |
| 3 | Claude Code (off since 2026-11-21: no answer, the online and local models only) | the online and local models |

Each AI step asks the models in one order. First the free online models (opencode, OpenRouter and the others), then the local models (Ollama). Claude Code is off. A check that fails on the answer of one model asks the next model. The online models read a copy of the tree with the `so-leitura` agent. The local models have no tools. A reviewer never reviews a plan or a patch that it wrote (`online-usados.txt`). `oc-chamadas.tsv` records each call, with the step name in the sixth column (`SNX_PASSO`).
A reviewer PROBLEMA, or a `regras.py` fault, sends the step back to the same generator once.
A round tries up to 3 generators, with the ctest filter `memory`. Patches that passed ctest with no game verdict wait in a queue (`candidatos/`), and the next round with the same failure tests them first.
After the game says MELHOROU or MUDOU, 3 free models review the patch at the same time (`review_patch.py`, `SNX_CONSELHO`). One RECUSA refuses it, and the round goes to the next generator. An approved patch becomes a local commit on `logcls/aceitos` (`commit_patch.py`, 1Password must be unlocked, or the patch waits in `pendentes/`).

The round stops when:

- the log has no failure, or no diagnostic in `probes/` names the category and the log has no `probe:` lines
- the measure did not write values (the game did not open)
- every generator of the round fails (no patch, a fault, no build, a failed test, a refusal). The next round starts one level up
- no opencode model could review an approved patch (the patch stays in `PATCHES.md`, with no review)

The iPhone must be unlocked, on Wi-Fi, with LocalDevVPN on and no iOS alert on the screen. An iOS alert (for example "Apple Account Sign In Requested") stops the JIT tap, and only the user can answer it.
Switch 2 (`SNX_SW2=1`) uses its own base (`wt-switch2`, branch `apple`), its own rounds, worktrees, locks and probes, and the hints of `dicas/switch2.md` (`SNX_DICAS`). A Switch 2 game runs with the settings of a Switch 1 game: the same `fps_limit`, time limits, captures and quality, plus `memory_fit_mode=1` (without it, the game stops after 3 s) and `log=2`. The fps goal on each target is 120 fps at resolution 1 (`SNX_FPS_ALVO`), or per-game/target `fps-alvo/<id>-<target>.txt`, with a floor of 60 fps (`fps_piso`) and stop rule `SNX_FPS_RODADAS` (default 3), for Switch 1 and Switch 2.

## The improvement entries (`MELHORIAS.md`)

An entry has the fields `arquivo:` (the files), `mudanca:` (the change), `decisao:` (the approach of a decision) and `tentativas:` (the tries). The applier (`aplica_melhoria.py`) takes one open entry, asks a model for a change, runs the checks and commits to `main` of logcls.

- In the exploratory mode, the applier runs at the end of each round, in a worker worktree (`melhorias-paralelo.sh 1 --cada=3 --todas`). It stops at 3 entries or after 30 minutes (`SNX_MELHORIA_ATE`), the first limit that occurs. It does not stop an entry that runs. `aplicador.txt` in the run folder keeps its output, and `relatorio.md` gets one line. An error does not stop the round.
- The judge is `aplica_melhoria.py` and the files of its `GATE` tuple (`commit_patch.py`, `regras.py`, `review_patch.py`, `veredito.py`, `etapas/patch-teste.sh`, `testa-pipeline.sh`). `juiz_ok` reads the file names of the diff. It refuses a diff that changes the judge, a `.md` file or a file outside logcls, when Claude did not write it. The message is "o juiz so muda pelo Claude". The entry then goes to Sonnet and Opus. A judge change also runs the `testa-pipeline.sh` of the base commit, and the other Claude model reviews it.
- A failed entry with a `decisao:` line gets a new decision with no person (`decidir.py`). It gets the fields `decisoes: N` and `falha: <the reason of the last try>`, and the question for the new approaches includes the `falha:` text. At `decisoes: 2`, the entry goes to `MELHORIAS-DESCARTADAS.md` with its reasons. An entry with `sem abordagem:` gets one more question, and then goes there too. Only an entry with a `falta:` line waits for Fernando.
- Before the workers, `melhorias-paralelo.sh` runs `testa-pipeline.sh` on `main` (about 4 min). If a case fails, the pass stops with one `PAROU:` line, and `teste_main.py` writes one entry of priority 10 for it. `testes/.teste-main-ok` keeps the `HEAD` of the last test that passed, so the same `HEAD` does not run the test again.
- At the end of a pass (also after Ctrl+C), `relatorio_passada.py` writes `testes/passadas/<date>_<HHMM>.md` and prints its first lines: the commits, the tries for each hour, the 3 most common failure classes, the commits for each origin, and the models with the most used and unused answers. It writes no entry.
- `testa-pipeline.sh` writes the seconds of each case to `testes/tempos-pipeline.txt`, the slowest first.
- With Claude off, the answer of the model starts with a new case, `testes-pipeline/casos/MNNN.sh`, in the fixed form of `forma_do_caso` (`aplica_melhoria.py`). The applier refuses a case that breaks the form. It runs the case alone (`testes-pipeline/roda-caso.sh MNNN`) on a copy of `HEAD` with no change, and refuses a case that passes there. Then the whole test runs with the change, and the case goes into the commit. An entry with `teste: nenhum` has no case. Only a person or a session writes that field.
- `SNX_CLAUDE_MAX` (300 by default) limits the calls of Claude in a night. At the limit, the Claude steps give no answer, and the night continues with the online and local models.

## The night (`noite.sh`)

`noite.sh [ALVO] [HH:MM|sempre] [JOGO] [--dry]` runs the exploratory pass of ALVO (`macos`, `iphone` or `simulador`) in a loop until HH:MM (08:00 by default), with no questions. With no ALVO, it runs the old night: the iPhone, with no passcode and no JIT. No menu item starts it now (2026-11-18): run it from the command line.

- The default answers go to the top of `noite.log`: the games of the target, "Jogar sozinho?: Sim", "Sem senha" on the iPhone, and the end time. `--dry` prints them and the command, and stops.
- The iPhone check runs before each game. With no answer, it waits 10 minutes and tries 3 times. Then it stops with "desbloqueie o iPhone e deixe o Bloqueio Automatico em Nunca". Set Auto-Lock to Never before the night. The Simulator check (`xcrun simctl bootstatus`) also runs before each game.
- Each exploratory pass runs from a second worktree, `~/Documents/ScarletNX/lab/script-noite-<target>` (`lib/noite-wt.sh`), one for each target. Before each game, it does `merge --ff-only main`, so a commit of the applier starts at the next game. A failed fast-forward keeps the old version and writes one line to `noite.log`. Links in the worktree keep the files that a pass writes (`rodadas*`, `testes/`, `noites/`, `MELHORIAS*.md`, `oc-chamadas.tsv`, the `jogo.log` files) in the main tree.
- The report of the night is `noites/<date>_<HHMM>/RELATORIO.md`.

## The open issues (menu option 6)

Option 6, "Issues abertas", tries the open GitHub issues of ScarletNX that this lab can test. `issues_plataforma.py` gives each issue a platform category (iOS, Simulador, macOS, SW2 or Qualquer, and the platforms that this lab cannot run). The menu reads that cache, and you choose a category, one issue or all of them, the automatic mode or a confirmation before each, and a game for each platform. `testar-issues.sh` runs each issue on each platform of its category (`snx-etapas.sh --issue`, `etapas/issue.sh`). The first platform makes the Elephant-Goldfish design (`feature.py desenho-issue`) and the steps (`rodada_feature`). Each platform then runs the build, ctest, the game and the review. Version 1 accepts a fix when there is no regression and the check of each step passed. An accepted fix becomes a local commit on `issue-<N>-<date>` (`issue_commit.sh`), with `(partial)` when some platforms did not accept it. Each issue gets `issues/runs/<date>-issue<N>/RELATORIO.md` and an English draft, `rascunho-pr.md`. Nothing goes to GitHub. The pass skips the issues with `preview-effort: large` (`SNX_ISSUES_GRANDES=1` keeps them), the issues that an open PR names, and the issues that it tried before on the same base (`issues/tentadas.tsv`). It stops after `SNX_ISSUES_MAX` issues (10) or `SNX_ISSUES_HORAS` hours (8).

## Limits that save rounds and calls (2026-11-21)

- `melhorias.py` writes an entry only for a candidate that another round saw before (`SNX_MELHORIAS_VEZES`, 2), and at most `SNX_MELHORIAS_TETO` (5) entries in a night. The state is `testes/melhorias-vistas.tsv` and `testes/melhorias-novas.tsv`.
- `SNX_SEM_IGUAL` (3) rounds in a row of one failure, each with a patch in the game and the verdict IGUAL, end the pass of the game. `decidir_sem_jogo.py --tipo igual` writes a "decidir" entry with the files of the refuted patches.
- `oc.py` skips a model until tomorrow after `SNX_OC_TIMEOUTS_DIA` (3) timeouts today (the mark "disjuntor" in `cota-esgotada.tsv`).
- The `RELATORIO.md` of a night starts with the result: the accepted game patches, the model calls, the calls for each patch and the new entries.

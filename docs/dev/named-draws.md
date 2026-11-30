<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Draws that the CPU only names (design, not built)

Status: a design for review, from one profile. Nothing is built. Step 0 (the probes) comes first, and it can change
the order or the size of each step.

## Index

* [The problem](#the-problem)
* [Why caches in front of the full path did not help](#why-caches-in-front-of-the-full-path-did-not-help)
* [The design](#the-design)
  * [A. Fragment programs that do not depend on texture kinds](#a-fragment-programs-that-do-not-depend-on-texture-kinds)
  * [B. No stage sets for each draw](#b-no-stage-sets-for-each-draw)
  * [C. The GPU expands the draws](#c-the-gpu-expands-the-draws)
  * [D. State found by content ID on the front end](#d-state-found-by-content-id-on-the-front-end)
  * [E. Runs across pipeline changes](#e-runs-across-pipeline-changes)
* [Extensions](#extensions)
* [The gain and the next limit](#the-gain-and-the-next-limit)
* [Steps and gates](#steps-and-gates)
* [Risks](#risks)

## The problem

The profile is of one Switch 2 world on Windows (RTX 4090, `draw_batches=0`, `fps_limit=0`, `vsync=0`), with
`profile=1`, `vk_gpu_profile=1` and `draw_timing=1`, after the draw path of [gpu-draw-path.md](gpu-draw-path.md) and
[draw-templates.md](draw-templates.md) became the only path. The profilers cost about 12 fps (61 to 65 fps without
them, 51.6 fps in the window below), so the times are high. Read them as shares.

In that window, 19.4 ms a present:

- The renderer thread is the limit. It is busy 18.1 ms a present on 8,247 records. The front end never waits for it
  (a full ring 0 times, drains 0, queued writes 0).
- The draw records take 16.8 ms of it: 6,954 draws at 2,410 ns each. The other records are about 1.3 ms.
- The GPU works about 8.4 ms a frame: 4.41 ms in passes and 3.94 ms in dispatches, copies and clears. It waits for
  the next submission for the rest of the span.
- The front end ("GPU" thread) waits 67% of its samples, and the game's threads 85%.

The draws by path:

| Path | Draws a present | ns a draw | ms a present |
| --- | --- | --- | --- |
| Resolved in full | 2,784 (40%) | 4,475 | 12.5 |
| Continuation, short setup | 3,944 (57%) | 588 | 2.3 |
| Kept resolve | 225 (3%) | 1,884 | 0.4 |

The full path, in ns a draw:

| Part | ns | ms a present |
| --- | --- | --- |
| Resolve: the entry's find and the kept resolve's check | 1,197 | 3.3 |
| Resolve: `fs_key` (its `tex_resolve` 383) | 488 | 1.4 |
| Resolve: the shaders, the targets and the blend, the fragment variant and the pipeline key | 272 | 0.8 |
| Setup: the stage sets (2.16 a draw: constants 198, storage 104, textures 219, images and the set 51 each) | 1,214 | 3.4 |
| Setup: vertex buffers 311, storage 258, the indices and the pass 254 | 823 | 2.3 |
| Binds and record | 481 | 1.3 |

The kept resolve missed for 585,503 draws with none kept, 726,627 with another entry, 601,508 with other fragment
handles, 116,144 with other groups and 109,812 with stamps that moved, in 600 presents. 316,185 more resolves were not
kept for the textures before the fragment program. The short setup missed for 793,576 with none kept and 630,288 with
another resolve.

## Why caches in front of the full path did not help

The kept resolve for each template and for each entry, `draw_kept_entries` and the pool map's skip each kept more
draws, and none saved time ([draw-templates.md, Tried and dropped](draw-templates.md#tried-and-dropped)). The draws
they moved were the ones that the memos had made cheap already. So this design does not add a cache. It removes the
work that makes a full draw cost 4.5 us, so that no draw needs a fast path.

## The design

A draw becomes a probe of its state by content ID and a packet of its numbers. Each part below names the measured
cost that it removes.

### A. Fragment programs that do not depend on texture kinds

`FsKey` (`src/nx/gpu/vk/render.c`) picks a variant of the fragment program from the textures that the draw binds:
which are integer and signed (`tm`, `ts`), compared as depth and their functions (`dm`, `df`), rect (`rect`), reduced
by min or max (`minmax`), and the dimensions of those that only a TXQ names (`query`). So the CPU reads each texture
(`fs_key`, `tex_resolve`) to pick the program, and a draw with other handles cannot keep the draw before's resolve.

The pool map gives each program its TIC record on the GPU already, in Maxwell and SM86 programs (214a08d3d). The
program can read the class of each texture from it, and sample through the array of its class in the texture table:
float, signed or unsigned integer, or a sampler that compares. The branch is uniform in a draw. In a merged run the
indices are NonUniform already (50e8811a9). Then:

- `fs_key` and `tex_resolve` leave the draw path (488 ns, about 1.4 ms a present).
- Other fragment handles no longer end a kept resolve (601,508 draws), nor do the textures before the fragment program
  (316,185).
- Fewer pipelines, so fewer pipeline changes end a run.

### B. No stage sets for each draw

After A, each texture goes through the table and the pool map, and each bank by address. The draw's descriptors are
then the global table or heap, and what is left for each draw is its block, which the short setup writes already. The
stage sets (1,214 ns, 3.4 ms a present) become a block write.

### C. The GPU expands the draws

This is slice 3b of [draw-templates.md](draw-templates.md#phase-3-in-slices-with-the-extension-of-each). The CPU
writes a packet of about 64 bytes for each draw: the banks' addresses or handles, the vertex and index ranges, the
counts and the place of its inline blocks. A compute pass at the start of the submission resolves the banks through
the GPU MMU table (as `gpu_resolve` does now), the streams and the storage through the mirror, and writes the blocks
and the indirect commands. Each run of one pipeline becomes one `vkCmdDrawIndexedIndirectCount`. This takes the
vertex buffers, the storage, the indices (823 ns) and most of the binds (481 ns) off the CPU.

### D. State found by content ID on the front end

The front end writes the registers, and it waits 67% of its samples. It interns each state group into a small ID by
its bytes, not by its generation, when the group changes. The renderer thread then finds a draw's state with one
probe of a few `u32`s. A pattern of A, B, A finds A again, which a generation never does
([the probe of a kept resolve for each entry](draw-templates.md#tried-and-dropped)). The checks of the shader code
(`draw_code_quiet`) and of the constant buffer specialization (`vk_shader_cb_hold`) move to one check for each entry
and epoch. Step 0 must first show which part of the 1,197 ns each of these is.

### E. Runs across pipeline changes

`VK_EXT_device_generated_commands` with an indirect execution set lets one call draw a run of more than one
pipeline. A device without it keeps one indirect call for each run of one pipeline. The same extension also gives the
vertex buffers of programs that do not fetch their attributes (slice 3d).

## Extensions

| Extension | For | State on the test device (RTX 4090) | Without it |
| --- | --- | --- | --- |
| `bufferDeviceAddress`, `shaderInt64` | packets, banks and streams by address | in use | the current path |
| `VK_KHR_draw_indirect_count` | a run as one call | core, in use | one indirect call for each draw |
| `VK_EXT_descriptor_heap` | the global table of A and B | on, not used (Automatic gives sets) | descriptor buffers, then sets with update after bind |
| `VK_EXT_descriptor_buffer` | the fallback of A and B | on, not used | sets with update after bind |
| `VK_EXT_device_generated_commands` | E, and 3d | listed, not used | one call for each run of one pipeline |

## The gain and the next limit

A draw becomes a content ID probe and a packet write, estimated at 200 to 400 ns, so 1.4 to 2.8 ms for 6,954 draws
against 16.8 ms now. The renderer thread would take about 3 to 5 ms a present.

The GPU is then the limit: about 8.4 ms of work a frame. Its copy gaps are large too (8.45 ms a frame of gaps with
copies, about 150,000 image copies a frame), and they are the next cut. That puts the scene near 110 to 120 fps in
theory, if the game's own threads keep up.

## Steps and gates

0. Probes, with no profiler but `draw_timing=1`:
   - the split of the 1,197 ns: the key, the table, `draw_holds`, `draw_code_quiet`, `vk_shader_cb_hold` and the kept
     resolve's check;
   - which fields of `FsKey` vary in the scene, and on how many draws. This gives the size of A.
1. A, then B, C, D and E. Each step has a setting of its own while it is measured, `draw_state_check=1` with no
   difference, an A/B against main on one route with two runs a side, and the same change for Maxwell and SM86
   programs.

## Risks

- A adds a branch on the texture class at each sample. Measure the GPU's time of the main pass before and after.
- A must give TXQ, depth compare and integer reads the same results as the variants. The shader corpus with
  `--validate`, and a compare of the variants' output on the corpus, come before any game run.
- D moves work to the front end. Its waits must stay above the added time.
- C reads the packets on the GPU in the submission that draws them. A packet that the CPU writes after the pass began
  is a hazard, as the GPU resolve's records are now.

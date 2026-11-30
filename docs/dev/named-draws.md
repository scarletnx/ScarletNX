<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Draws that the CPU only names (design, not built)

Status: a design for review. Nothing is built. The probes of steps 0 and 0b are done, and they changed the plan:

- [Step 0](#step-0-the-probes-2026-11-30): the lookups that D removes are small (about 0.65 ms a present). The idle
  submits of the frame checks are larger (about 1.2 ms). `FsKey` never varies by texture kind in this scene.
- The profile ran with `pool_map=0`. With the map on, the renderer thread works about 1 ms more a present, because the
  CPU still does each slot's work and the map's work too. So A alone only moves `fs_key`'s resolves into the stage
  set.
- [A and B come as one step](#a-and-b-as-one-step-the-work-of-a-tic-not-of-a-slot): the CPU does a texture's work once
  for each TIC, and a draw compares a few words for each slot. C builds on it.

The sections A to E below are the first form of the design. The section on A and B as one step, and its table of
further cuts, replace them where they differ.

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
  * [Step 0: the probes (2026-11-30)](#step-0-the-probes-2026-11-30)
* [A and B as one step: the work of a TIC, not of a slot](#a-and-b-as-one-step-the-work-of-a-tic-not-of-a-slot)
  * [What step 0b measured (2026-11-30)](#what-step-0b-measured-2026-11-30)
  * [Further cuts after A and B](#further-cuts-after-a-and-b)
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

After the probes, the parts in order: A and B as one step about 1 to 1.5 ms a present against main, C about 3.5 ms,
cheaper submits up to 1.2 ms (after a mirror that stays correct over long submissions), D about 0.65 ms. Those come to
about 6.5 to 7 ms of the renderer thread's 14 to 15 ms a present with `draw_timing=1`. The draws that stay hot, the
continuation draws and the records that are not draws make most of the rest.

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

After the probes, the order is: A and B as one step (`tic_state`, with `pool_map=1`), then C, then the targets marked
at each pass. The cheaper submits wait for the mirror's fix, and D and E come last. The A/B of A and B compares
`tic_state=1` with `pool_map=1` against main with `pool_map=0`, as main runs now.

The steps after the probes, each with the gates of item 1:

1. **A and B as one step** ([the design](#a-and-b-as-one-step-the-work-of-a-tic-not-of-a-slot)). The CPU does a
   texture's work once for each TIC, and a draw compares a few words for each slot.
2. **C, the GPU expands the draws.** After A and B, a draw whose slots are all cold has nothing on the CPU that
   depends on its textures. It is only its numbers and addresses, so the CPU writes a packet of about 64 bytes for it:
   the banks' addresses, the vertex and index ranges, the counts and the place of its inline blocks. A compute pass at
   the start of the submission writes the blocks and the indirect draws, and each run of one pipeline becomes one
   `vkCmdDrawIndexedIndirectCount`. This removes the vertex buffers, the storage, the indices and most binds of a
   full draw: about 1.3 us, about 3.5 ms a present. A packet cannot hold the resolves of a slot, so C needs A and B
   first. A draw with a hot slot keeps the path of today and ends the run. Gate also: the draws that become packets,
   a present, and the GPU's time of the compute pass.
3. **Targets marked at each pass, and no handle reads.** After A and B, the CPU reads each slot's handle only to find
   its TIC's state and compare its surface with the draw's targets. The draw's targets change only at a pass. So at
   each pass the CPU marks the TICs that name its targets, through an index from a surface to its TICs. A draw reads
   no handles unless its program can sample a marked TIC, and that test is for each program and pass, not for each
   slot. The states still need their stamps, so the test also asks whether any state of the program's TICs moved
   (one generation for each pass). The probe of step 0b put the handle read at 24 ns a set, so this step saves at most
   about 0.2 ms a present. Build it only when a profile after C shows the handle reads.
4. **Cheaper submits.** The idle submits of `vk_frame_check` cost about 1.2 ms a present (37.5 a present, 28 to 41 us
   each, with the pass end, the mirror sync and the landings), and more when the landings are slow. With
   `vk_submit_every=0` the world ran slower and drew wrong. The mirror syncs once for each submission, so a CPU write
   between two draws of one long submission may reach the draw late. This step first finds that mechanism, then makes
   the mirror correct over long submissions, and then measures fewer idle submits. It does not depend on A and B.
5. **D, then E**, as above, if a profile still shows their parts.

### Step 0: the probes (2026-11-30)

Two runs of the same world, from one save, with `draw_timing=1` and no other profiler (50.5 and 54.7 fps). The probe
(not committed) put marks in the first part of the resolve, timed the calls inside it, and counted the fields of each
`FsKey` that `fs_key` made. The windows are of 600 presents in the world, with about 2,840 full draws a present.

**The first part of the resolve is not the lookups.** The part that the profile called "the entry's find and the
kept resolve's check" begins where `render_draw` starts the draw. So it also holds the try of the continuation draw
(`cont_draw`) and the frame check (`vk_frame_check`) of both paths. In ns a full draw, in the window at 47 s (850 ns in
all):

| Part | ns | What it is |
| --- | --- | --- |
| `cont_draw`'s try | 383 | its `draw_find` 42 (`draw_memo_key` 6, `draw_holds` 22), its `kr_holds` 21, and its frame check and other checks about 320 |
| The call of `render_draw_main` | 8 | its stack probe is not a cost |
| To `draw_find` | 263 | `vk_frame_check` 235 |
| `draw_find` | 152 | `draw_memo_key` 22, `draw_holds` 78 (`draw_code_quiet` 25, `vk_shader_cb_hold` and `vk_shader_chosen` 9), the table and the generations about 52 |
| `kr_holds` and to the mark | 30 | `kr_holds` 14 |

`render_draw_main`'s `draw_find` found the last draw's entry for 43% of the full draws, a table entry for 40%, and none
for 17%. It called `draw_memo_key` 0.57 times and `draw_holds` 2.1 times a draw.

The frame checks of all draws, a present, in the same window:

| What the check did | A present | Each | ms a present |
| --- | --- | --- | --- |
| Nothing | 8,130 | 14 to 15 ns | 0.12 |
| An idle submit (`gpu_starved`) | 37.5 (24.8 from `cont_draw`) | 28 to 41 us | 1.21 |
| A periodic submit | 4.0 | 22 to 24 us | 0.09 |
| A new frame | 0 | | |

A submit lands the results of the submissions that are done (`land_through`). The landings took 223 ms over the 600
presents of this window. In a window of the first run they took 1,218 ms, and the first part of the resolve was 1,459
ns a full draw against 850. So the part that changes between runs is the submits and their landings.

So the lookups that D removes (`draw_find` and `kr_holds` on both paths) are about 230 ns a full draw, 0.65 ms a
present, not 3.3 ms. The submits from the frame checks are the larger part: about 1.3 ms a present, and more when the
landings are slow. They are renderer thread time that no draw needs. The idle submit came from a game where the GPU
went idle between submissions (`gpu_starved` in `cmd.c`). Here the GPU works about 8 ms a frame, and the renderer
thread is the limit. A cut of the idle submits on this host is a separate change, with its own A/B.

**`FsKey` never varies by texture kind.** In four windows (1.70 to 1.73 million keys each, 97% of them of programs that
read textures), `tm`, `ts`, `dm`, `df`, `rect`, `minmax` and `query` were 0 in each key, and no program's key changed
from its last. So in this scene each draw takes the float variant with no compare. A removes `fs_key` (460 to 480 ns a
full draw, about 1.3 ms a present) and adds no branch that a draw in this scene takes. The branch on the texture class
is for other games.

A, B and C keep their order. D gains at most about 0.65 ms a present in this scene.

**The profile ran with the pool map off.** The test copy has `pool_map=0`, the setting's default. A and B read the TIC
record through the map, so the map's cost in this scene is their base. Two runs a side with `draw_timing=1`, one window
of 600 presents in the world each (the runs closed at 39 to 58 s):

| | `pool_map=0` | `pool_map=1` |
| --- | --- | --- |
| Frames a second | 53.2, 53.0 | 53.6, 51.2 |
| The renderer thread a present | 14.23, 14.32 ms | 15.03, 15.45 ms |
| A full draw: resolve, setup, binds (ns) | 1,527 to 1,575, 1,754 to 1,772, 454 to 460 | 1,578 to 1,785, 1,949 to 1,951, 460 to 468 |
| A stage set: constants, textures (ns) | 192, 206 to 215 | 206 to 212, 260 to 261 |

The map adds about 50 ns to the textures part of each stage set and about 180 ns to the setup of a full draw, and the
renderer thread works about 1 ms more a present. The stage set still resolves, binds and notes each texture on the
CPU, and then also takes or learns the map's words. So the map gains only when the CPU stops its own work for the
slots that the map serves. A alone does not do that: `fs_key`'s resolves (about 370 ns of its 470) move into the
fragment stage set, which reads them from `fres` now. A and B must come as one step, in which a slot that the map
serves and that cannot be a render target gets no resolve, view, sampler or note on the CPU.

## A and B as one step: the work of a TIC, not of a slot

Status: a design (2026-11-30), not built. It replaces A and B above as the first step.

### What the CPU does for each slot now

With `pool_map=1`, a plain slot of a fragment or vertex program goes through `fs_key` (fragment only) and the textures
part of `stage_set_` (`render.c`). Each draw that takes the full path does this for each slot:

| Work | Why | Depends on |
| --- | --- | --- |
| `tex_handles`, then `tex_resolve` | find the `Surf` of the TIC, and check that the guest did not write its memory (`tex_quiet_now`) | the TIC, the pools, the write tracking |
| The `FsKey` bits (`tm`, `ts`, `dm`, `df`, `rect`, `minmax`, `query`) | pick the fragment variant | the TIC, the TSC, the slot's `ShTex` |
| The checks against the targets (feedback, `vk_rt_snapshot`, read-only depth, `predraw_choose`, the blend check) | a slot that samples a target of the draw | the `Surf`, the draw's targets |
| `vk_surf_use`, or no barrier where `vk_surf_read_covered` | the order after a write of the surface | the `Surf` |
| `note_read` / `vk_rt_note_read` | keep the surface off the ended list, and order the reads of targets | the `Surf`, once a present |
| `tex_bind_view`, `tex_bind_sampler` | the view and sampler | the TIC, the TSC, the `Surf` |
| `vk_pool_gpu_take` or `_learn`, `vk_table_touch` | the record's slot, kept for the frame | the TIC, once a frame |
| The scaled bits | a target drawn at another scale | the `Surf` |

Each row depends on the TIC (and its TSC, its `Surf`), not on the draw, except the checks against the draw's targets.
In the 39 s window of the `pool_map=1` run, a present had 10,312 plain slots but only 904 TIC indices, so each TIC was
handled about 11 times a present. 669 slots a present took a copy of a bound target, 57 a read-only depth target, and
757 their own words for a view of another surface or layout. The other 93% took the map.

### What step 0b measured (2026-11-30)

One run with `pool_map=1` and `draw_timing=1`, the window of 600 presents at 54 s (52.1 fps). The probe (not
committed) looked at each guest stage set of a vertex or fragment program. A present had:

- 3,562 sets and 11,766 slots. `tex_handles` cost 24 ns a set.
- 2,788 slots (24%) that the first rules called hot: 1,057 a surface that is a target (of this draw or of an earlier
  one), 860 the own path of today (a copy of a bound target, read-only depth, a layout that is not GENERAL), and 596 a
  view of another surface. None was integer, a color compare, min/max, rect or TXQ-only, and none lacked the map.
- 2,845 full draws: 74 with no textures, and 1,783 (63%) with all slots cold. Of the 2,769 with fragment textures,
  1,823 (66%) had all fragment slots cold.
- A stamp of the epoch moved at 285 of the sets: `gpu_mem_generation` 195 times, `vk_rt_take_gen` 80, submissions 48,
  the pending results 37, the surface epoch 34, the frame, the present and `vk_ww_epoch` once each.

So the handle read and the bit test are cheap, and two of three full draws are all cold. But the global stamps move
about every 12 sets, mostly `gpu_mem_generation`, so a state keyed on them would be made again about 285 times a
present. And most of the 1,057 target slots sample a target of an earlier pass, which the draw itself does not write.

### The design

1. **A state for each TIC index**, next to the pool map's record (`pool_map.c`). When a draw meets a TIC whose state
   does not hold, the CPU does the work of the table above once: the resolve, the quiet check, the note, the view, the
   sampler, the take and the touch. Then it stores the result with the stamps of the TIC's own surface:
   - the TIC and TSC words that the resolve read (the pools' write watch already marks a written header page);
   - the surface's image and lowest level (`vk_tex_coarser` changes them);
   - the last GPU write to the surface's pages (`write_pages.c`), in place of the global `gpu_mem_generation`;
   - the CPU write epoch of its pages that `tex_quiet_now` reads, in place of `vk_ww_epoch`;
   - the frame, for `vk_table_touch` and the note of a texture that is not a target (once a frame each).

   A state holds while these are the same. A slot of a TIC whose state holds compares a few words.
2. **Hot TICs**: a TIC whose slots each need the path of today. A TIC is hot when its surface is scaled, when its
   class sets a bit of `FsKey` (integer, signed, unnormalized, a color compare with its TSC, a min/max TSC, a TXQ-only
   type), when its record does not hold its view and sampler, or when the map refused its slot.
3. **Targets are a compare, not a hot mark.** A TIC whose surface is a target is not hot by that. The slot compares
   the state's surface with the draw's targets (at most 8 colors and the depth target), as `is_target` does. Only a
   slot that samples a target of its own draw takes the path of today (feedback, a copy, read-only depth). A target of
   an earlier pass needs the note of `vk_rt_note_read`. `note_read` keeps one for each present, GPU write generation
   and surface epoch, so the state takes it again only when those move.
4. **The draw.** For each plain slot, the CPU reads the handle (one load from the bank, as `tex_handles` does), finds
   the TIC's state, checks that it holds and is not hot, and compares its surface with the draw's targets. Such a slot
   gets no resolve, view, sampler or note. The map serves it, as it does now. Every other slot takes the path of
   today.
5. **A comes with it.** A fragment program whose slots are all cold has an `FsKey` with no texture bits, as each key
   of step 0 had. It skips `fs_key`, and takes the variant of the bits that do not come from textures (targets, blend,
   varyings). A program with hot slots runs `fs_key` for those slots only.
6. **The kept resolve and the continuation draws.** `kr_handles_hold` and the fragment memo (`g_fs_last`) compare the
   handles. When the slots are cold, other handles no longer end a kept resolve (601,508 draws a window in the
   profile), and cold textures before the fragment program no longer stop a keep (316,185).
7. **The GPU route for hot classes (later).** The TIC record has a flags word (`SH_MAP_FLAG_INT`, `SINT`,
   `UNNORMALIZED`, `SCALED` in `shader.h`), which no code fills now. With integer arrays in the texture table, a
   program reads the class and takes the integer array, and those TICs stop being hot. This scene has none, so it
   comes after the CPU part shows its gain.

The setting `tic_state` (0 off, 1 on) holds the step while it is measured. With `draw_state_check=1`, each cold slot
is also made in full and compared.

### The gain

A full draw with `pool_map=1` spends `fs_key` 460 ns and the textures parts of 2.18 stage sets at about 260 ns, about
1,030 ns. If 76% of the slots are cold (the first rules), and a cold slot costs about 10 ns plus 24 ns a set for the
handles, a full draw saves about 690 ns, about 2 ms a present. Item 3 moves most of the 1,057 target slots to cold
too, so the share can be near 85%. `pool_map=0` is about 1 ms faster than `pool_map=1` now, so against main the
estimate is about 1 to 1.5 ms a present, and more where item 6 keeps more resolves.

The larger value is what comes after: a cold draw has no CPU work that depends on its textures, so it can become a
packet (C).

### What step 0c measured (2026-11-30)

A cold slot must still show that its resolve gives the same surface. The only check for each surface is the hit of
the texture memo (`tex_resolve_memo`), about 65 ns. The per-handle memo in front of it (`TexRecent`) keys on global
stamps. So before the build, a probe (not committed) split the textures part of a stage set. It was one run with
`pool_map=1` and `draw_timing=1`, three windows of 600 presents at 49 to 50 fps. The probe's own clock reads add
about 50 ns a set (the part reads 311 ns, against 261 ns without them).

| Part of a set | ns |
| --- | --- |
| The indexed tables | 9 |
| The handles (`tex_handles` and the slot handles) | 61 |
| The kept part's key and its check | 24 |
| The slot loop of a made part (84% of the sets, 1.81 slots each) | 205 |
| of which: the pool map take (1.65 takes) | 14 |
| of which: the layout barrier (`vk_surf_use`) | 17 |
| After the loop: the words and the memos | 13 |
| A kept part's copy (16% of the sets) | 25 |
| `table_words` | 28 |

The lookup gate of the same windows gives, a draw in the stage sets: `tex_resolve` 30, `tex_bind_view` 35,
`tex_bind_sampler` 28 ns. `fs_key` took 445 to 466 ns a full draw, and its `tex_resolve` 342 to 362 ns of that.

So:

- The slot loop is 113 ns a slot. The resolve, the view, the sampler, the take and the barrier are about 70 ns of
  it (with the clock reads). The rest is the checks of the loop: the capture, the samples, the feedback and target
  compares, the scale of the surface, and the misses on the `Surf` that they read.
- The fragment resolves in `fs_key` are the largest part: about 350 ns a full draw, near 190 ns a slot. A resolve in a
  stage set costs much less, because most of them hit `TexRecent`. `tex_resolve` also waits for the other half
  (`rdep_wait`) and flushes the join (`jn_flush`) when it meets a target that they write. Those waits are in this
  number.
- The take, the barrier, the handles and `table_words` stay on a cold slot. They are about 130 ns a set.

The next probe splits the resolves of `fs_key` by outcome: a `TexRecent` hit, a memo hit, a full resolve, and the
waits of `rdep_wait` and `jn_flush`. If most of the 350 ns is waits or memo hits, then a per-TIC state does not remove
it. Then the cut goes to that cause first.

### What step 0d measured (2026-11-30)

The probe (not committed) put each resolve of `fs_key` in one class, by the way that `tex_resolve_` answered it. It
was one run with `pool_map=1` and `draw_timing=1`. In the steady window (600 presents, 52.9 fps), a draw with a
fragment key had:

| Outcome | Resolves a draw | ns each | ns a draw |
| --- | --- | --- | --- |
| A `TexRecent` hit | 1.69 | 19 | 32 |
| A `TexRecent` recheck (`vk_tex_recheck`) | 0.01 | 77 | 1 |
| The texture memo (`tex_resolve_memo`) | 0.66 | 423 | 279 |
| A full resolve | 0.04 | 891 | 36 |
| A wait for the other half or the join | 0.000 | | 0 |

`fs_key` took 460 ns a draw and its resolves 366 ns. The memo was asked 2,070 times a present (all stages), and it
missed about 110 times (55 no way, 35 a target drawn under a texture over it, 13 a surface epoch, 7 a GPU write). So
about 1,960 memo hits a present cost about 420 ns each, not the 65 ns that the comment of `TexRecent` gives. That is
about 0.8 ms a present.

So:

- The waits are not the cost. The `TexRecent` hits are cheap.
- The cost is a memo hit after a `TexRecent` miss. The next probe splits a hit into its checks: the way's find, the
  surface epoch, the headers, the pending results, the GPU write, the target under the texture (`vk_rt_find` and
  `gpu_mem_dirty_since` over the texture), and `tex_recheck_judged`. It also counts why `TexRecent` missed.
- A per-TIC state would replace this path with a check of its own surface, and that check reads the same state. So
  the cut that comes first is the slow check in a memo hit, with no new setting for the TIC. It also helps
  `pool_map=0`. The TIC state stays in the plan, and its gain is measured again after that cut.

### What step 0e measured (2026-11-30)

The probe (not committed) timed each check of a memo hit in `tex_resolve_memo`, for all stages. It also counted
why `TexRecent` missed before the memo. It was one run with `pool_map=1` and `draw_timing=1`. In the steady window
(600 presents, 52.9 fps), the memo had 1,101,665 hits, 1,836 a present (37,327 of them over a target):

| Check of a hit | ns |
| --- | --- |
| The way's find and the stamps | 38 |
| The surface epoch of the bucket | 8 |
| The headers unwritten (`tex_memo_unwritten`) | 58 |
| A storage image pending | 8 |
| The results pending (`tex_memo_unpended`) | 48 |
| A GPU write to the headers | 12 |
| The target under a texture over it | 2 |
| `tex_recheck_judged` (`vk_tex_recheck`: `tex_check`, `tex_take_drawn`) | 212 |
| The whole hit | 419 |

`TexRecent` missed 1,242,000 times in the window:

| Why `TexRecent` missed | Misses | Share |
| --- | --- | --- |
| `gpu_mem_generation` moved | 681,885 | 55% |
| The entry is empty or holds another handle | 448,367 | 36% |
| A result was added (`adds`) | 106,823 | 9% |
| The surface table's epoch moved | 5,374 | 0.4% |
| The kind's own check failed | 3,958 | 0.3% |

So:

- The recheck of the texture is half of a hit. The headers and the pending check are a quarter.
- A GPU write anywhere drops each entry of `TexRecent`, but the memo hit after it finds the same texture. The
  memo answers a GPU write with `gpu_mem_dirty_since` over the two headers, at 12 ns. So `TexRecent` can do the
  same. On a move of `gw`, it asks if the GPU wrote the headers or the texture's own range since its stamp. If not,
  the entry holds, and it takes the new `gw`. This keeps 55% of the misses as hits of about 20 to 40 ns.
- 36% of the misses are an entry that another handle took. `TexRecent` has 1,024 entries with one way each, and a
  present names about 1,020 TIC indices. More entries, or two ways, keep most of them.
- The results added (9%) can take the per-range check of the memo (`tex_memo_unpended`) the same way.

The estimate is about 0.6 ms a present, from 1,836 hits at about 420 ns that become hits of `TexRecent`. It is
the same on `pool_map=0`. This is the step that comes before A and B.

### Step 1: `tex_recent_ranges` (2026-11-30)

The setting `tex_recent_ranges` (0 off, 1 on, default 0) holds the cut of step 0e:

- On a move of `gpu_mem_generation`, an entry of `TexRecent` holds when the GPU wrote neither its two headers nor the
  memory of its texture (and of the target that a texture over one is kept over) since its stamp. Then the entry
  takes the new stamp (`tex_recent_unwritten`).
- Each set of `TexRecent` has two ways. A handle that misses fills the way that the set did not use last.

The check run (`pool_map=1`, `draw_state_check=1`) compared each entry that held over a GPU write elsewhere with the
answer of the memo. Of about 285,000 entries in four windows, 0 differed. No entry was dropped by a write to its
own ranges.

The A/B ran with `pool_map=0` after a warm-up, 0, 1, 0. The runs were short, so each side has one window of 600
presents in play, and the two windows of the off side differ by 11 fps:

| Run | fps | Renderer thread, ms a present | Memo lookups for each 100 kept resolves |
| --- | --- | --- | --- |
| off 1 | 53.0 | 14.11 | 7.8 |
| on 1 | 67.1 | 9.88 | 6.8 |
| off 2 | 64.2 | 10.72 | 9.7 |

Against the near window (off 2), the memo lookups fall by 32% and the renderer thread by 0.84 ms. One window a side
does not prove the gain. A longer A/B on one save comes before the default changes.

### The next step: writers mark, draws compare

`TexRecent` and the memo still prove at each draw that a texture is current. The proof reads the state of the
texture (`vk_tex_recheck`, 212 ns), the headers (58 ns) and the pending results (48 ns). The cut that removes it
turns the direction around:

- Each write that can make a texture stale goes through one place: the CPU write epochs, the publish of GPU writes
  (`gpu_mem`, with its generations of watched granules), the results added and the targets taken. Each writer
  moves a generation of the surfaces over the pages it wrote.
- A draw compares one number for each texture, or for each TIC, and runs the full check only when it moved. A draw
  with no moved number does no texture check. The same mark tells the pool map which TICs need work, so A and B
  become "no mark on this TIC".
- `tex_events_shadow` already reads the generations by address at each kept texture and counts the claims that the
  check contradicts. Its run gives the claims, the misses (which must be 0) and why a texture has no answer. Then
  the writers push the generations in place of the draw that reads them.

### Further cuts after A and B

| Cut | What it removes | Estimate | Needs |
| --- | --- | --- | --- |
| C, the GPU expands the draws | vertex buffers, storage, indices and most binds of a cold draw (about 1.3 us a full draw) | about 3.5 ms a present | A and B; `VK_KHR_draw_indirect_count` |
| Targets marked at each pass | the handle reads of A and B: at each pass the CPU marks the TICs that name its targets, and a draw reads no handles unless its program can sample a marked TIC | about 24 ns a set, so at most 0.2 ms | A and B; a reverse index from a surface to its TICs |
| Cheaper submits | the idle submits of `vk_frame_check` (37.5 a present, 28 to 41 us each, about 1.2 ms) | up to 1.2 ms, more when landings are slow | a mirror that stays correct over long submissions: `vk_submit_every=0` drew wrong |
| D, state by content ID | `draw_find` and `kr_holds` on both paths (about 230 ns a full draw) | about 0.65 ms | the front end interns its groups |
| E, runs across pipelines | the calls between runs of one pipeline | not measured | `VK_EXT_device_generated_commands` |

### Risks of this step

- **A write that moves no stamp of the state.** The quiet check runs when the state's stamps move, not at each draw.
  If a write reaches a surface's memory and moves neither its pages' GPU write nor their CPU epoch, the TIC keeps a
  stale surface. `draw_state_check=1` makes each cold slot again in full and compares.
- **A surface that becomes a target of this draw.** Item 3 compares at each slot, so this needs no stamp.
- **Writes to the pools.** A guest write to a TIC or TSC page must drop the states of its headers. The pool map
  already drops its records on such writes (`vk_pool_gpu_gen`), and the states follow it.
- **Maxwell and SM86.** Both read the map (`map_slots` in `emit_texture.c` and `sm86_translate.c`). The CPU part is
  the same for both. Maxwell needs bank 2 for its bound slots, and a draw of another bank keeps the path of today.

## Risks

- The GPU route of A (item 7 of A and B as one step) adds a branch on the texture class at each sample. Measure the
  GPU's time of the main pass before and after. The CPU part of A and B adds no branch to a program.
- The GPU route must give TXQ, depth compare and integer reads the same results as the variants. The shader corpus with
  `--validate`, and a compare of the variants' output on the corpus, come before any game run.
- D moves work to the front end. Its waits must stay above the added time.
- C reads the packets on the GPU in the submission that draws them. A packet that the CPU writes after the pass began
  is a hazard, as the GPU resolve's records are now.

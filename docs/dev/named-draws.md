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

## Roadmap (2026-11-30)

The renderer thread sets the frame rate on the test route: about 17.5 ms a present at 52 fps (`pool_map=0`). The
steps in order, with the gain that each measured or that its probe estimates:

| # | Step | State | Gain a present |
| --- | --- | --- | --- |
| 0 | Probes 0 to 0e: where the textures' time goes | done | none (measurements) |
| 1 | `tex_recent_ranges`: a handle's last answer holds over GPU writes elsewhere | done, on by default since step 4 | measured: none visible (estimated 0.25 ms, under the spread of the windows) |
| 2 | `tex_events`: a kept texture with no write over its memory gets no check | built, on by default since step 4; check passed before and after the bump fix (0 wrong claims) | first 7.4 ms slower (a bump of each target at each draw); with the fix 1 ms faster in the mean, inside the spread |
| 3a | Read marks for each 2 MiB region: a target bumps again only after a read of its range | built, no setting; check passed | commits after a draw 340 → 100 ns (off: 71 ns); fps not conclusive (2 windows a side) |
| 3b | `tex_event_epochs`: the CPU part of the read kept inside a write epoch | tried, check passed, not kept | about 0.07 ms a present: only 24 % of the reads in play are in an epoch that already took the texture in (3 epochs a present) |
| 3 | The writers push marks to the surfaces (an index from memory to surfaces) | designed, set aside; the probe of the take (2026-11-30) found little left | at most about 0.3 ms a present with the scanner order (0.2 ms of real takes on the renderer thread); step 4 goes first |
| 4 | A and B (`tic_state`): cold slots get no resolve, view or sampler, and `fs_key` is skipped | slice 1 built (items 1 to 4), on by default with `pool_map`; check passed, 74 % of the map's slots cold. Slice 2 (`fs_cold`, items 5 and 6) built, off: it cost 2.8 ms because its cold slots let memo ways age out. Fixed: 16.99 ms on against 16.68 to 17.06 off, inside the spread; shelved, off | alone and `tex_events` alone: no gain against `pool_map=1`; the two together: 2.0 ms a present faster than `pool_map=1`, 0.85 ms faster than main (ranges overlap); a repeat is next | estimated 1 to 1.5 ms |
| 5 | C: the GPU expands the cold draws | slice 5.1 built (the stage sets from a template), check passed; 1,030 packet draws a present, global memory refuses 3,438; pair: 0.24 ms, inside the spread. Slice 5.3 (global memory by address) built, with Maxwell for parity, not run. Then 5.2 | estimate from the probe: about 2 to 3 ms a present |
| 5b | Another key: two states for each TIC, one for each shape (`tic_how`) | after step 5 | estimate: about 0.4 ms a present now (871 slots made again); up to about 0.7 to 0.9 ms more with step 5 |
| 5c | The other leaks before a packet: targets drawn over a texture, the surface table, textures that the memo does not keep | from the probe (2026-11-30) | part of the 1,200 slots a present; measured after 5b |
| 5d | Continuation draws as packets: the GPU looks up their banks and indices, and writes their blocks | designed (2026-11-30), a probe first; after 5.2 | 4,040 draws a present at 595 ns, 2.4 ms; estimate 1.4 to 1.8 ms |
| 11 | The landings that finish the GPU: inside a landing the mirror cannot publish, and each touch finishes the GPU | built (`land_mirror`, held landings), check and validation passed, on by default since 2026-12-01; finishes inside a landing 1,400 to 1,800 a window → 0; landing 2.0 to 2.6 → 0.4 ms a present | up to about 2 ms a present in that state, about 0.4 ms more with 11c |
| 6 | Targets marked at each pass | dropped from the queue (2026-11-30): no later step needs it | at most 0.2 ms |
| 7 | Cheaper submits (after the mirror works with `vk_submit_every=0`) | blocked | up to 1.2 ms |
| 8 | D: state found by content ID | designed | about 0.65 ms |
| 9 | E: runs across pipeline changes | an idea | not measured |
| 10 | The game's wait for a syncpoint in each frame | ideas, a probe first | estimate: up to +5 fps (57 fps cap) while the renderer thread is the limit; up to 3.4 ms a frame after the renderer cuts |

### Step 10: the game's syncpoint wait (ideas)

On 2026-11-29 the race demo at 45 fps had the game's main thread waiting about 12.9 ms a frame for a syncpoint, and
the renderer thread's 17 ms of CPU work set the end of the frame. So most of the wait is the renderer thread behind
the game. Each step above shortens it. These ideas attack the wait itself:

1. **A probe first.** For each wait: which syncpoint and threshold, which call waits (`NvHostCtrl` wait, an event,
   `nvnSyncWait`), which record increments it (the end of a GPFIFO entry, a semaphore release, a present), and where
   that record was when the wait started (in the front end, queued for the renderer thread, recorded, submitted, or
   on the GPU). This tells which part of the pipe the game waits for.
2. **Increment at the right stage.** A syncpoint that the guest only uses to reuse a CPU-side resource (a command
   memory chunk, a constant buffer ring) needs only that the renderer read the guest's bytes, not that the host GPU
   finished. If the probe shows such waits, the increment can come when the renderer thread takes the record. A
   syncpoint for a readback or a guest-visible result keeps the increment at the host fence.
3. **More frames ahead.** If the game waits on the syncpoint of the frame before the last (a buffer that the game
   reuses after N frames), the wait comes from the depth of the queue between the front end and the renderer
   thread. A deeper queue, or more images in the swapchain, lets the game go on one more frame.
4. **Less work on the renderer thread, not more threads.** The record of a frame runs on one thread. The work of
   C (packets that the GPU expands) moves most of it to the GPU, and that shortens the time from the game's submit
   to the increment. The plan adds no thread: since 2026-11-28 all of this work is with `draw_batches=0`, and
   `draw_batches=2` (a second draw thread) is not developed further.
5. **The wait on the host fence.** Where the increment waits for the host GPU, a timeline semaphore that the
   renderer polls at each record (not at the end of a submission) gives it as soon as the GPU passes the point.

Done when the probe of item 1 names the stage, and the cut of that stage is measured.

**The gain to expect (estimate, 2026-11-30).** The chain probe of 2026-11-29 already gives most of item 1. The game
waits one time a present, on syncpoint 22. The increment goes into the renderer's queue before the wait starts, and
it stays there for 16.4 ms. After the renderer thread runs it, the GPU and the release thread need about 3.4 ms. A
submit when the GPU was idle cut the GPU's part from 2.5 to 1.2 ms, and the fps did not change.

- **While the renderer thread is the limit, the gain is small.** Today the renderer thread works about 17.5 ms a
  present at about 52 fps (19.2 ms a frame). So it has about 1.7 ms with no work. If the game did not wait for its
  frame, the frame rate is at most 1000 / 17.5, about 57 fps. That is up to about +5 fps (10 %), and only items 2 or
  3 can give it. Items 4 and 5 shorten the part after the renderer thread, and the idle submit showed 0 fps from it.
- **After the renderer cuts, the gain grows.** If steps 3 to 9 bring the renderer thread near 10.5 ms, the chain
  after it (about 3.4 ms of GPU and release, and the game's own 5 ms between its wake and its next submit) sets the
  frame. Then an increment when the renderer thread takes the record (item 2) can save up to about 3.4 ms a frame,
  and the wait on the host fence (item 5) about 1 to 2 ms of it.
- **The risk of item 2.** If syncpoint 22 guards a result that the game reads, an early increment gives the game
  bytes that the GPU has not written. The probe must find what the game does after the wait before item 2 is built.

So step 10 comes after the renderer cuts, not before them.

Together the estimates are about 7 ms, so the renderer thread could come near 10.5 ms a present. The game also waits
for a syncpoint in each frame, so the frame rate gain is less than that. Step 1 shows how far an estimate can miss:
a step counts only with its A/B.

## Index

* [Roadmap (2026-11-30)](#roadmap-2026-11-30)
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
3. **Targets marked at each pass, and no handle reads.** Dropped from the queue on 2026-11-30: C, the cheaper
   submits, D and E do not need it, and it saves at most 0.2 ms. After A and B, the CPU reads each slot's handle only to find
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

## Step 5: the probe of the packets (2026-11-30)

The setting `probe_packets` (0 or 1, default 0) counts, for each draw of the full path, how far it can go toward a
packet, and times the parts of the draws that can. One run with all new settings on, `fs_cold=1` and
`draw_timing=1`. The window at 72 s (49.1 fps, the renderer thread 19.36 ms a present, with the probe and the
timers) had, a present:

| Draws of the full path | A present | Lost at this item, a present |
| --- | --- | --- |
| All | 4,405 | |
| Each texture slot cold, or no textures | 3,075 (70 %) | 752 a TIC state made again, 472 not kept by the memo, 74 a target of the draw, 31 not quiet |
| The vertex program fetches its attributes | 3,075 (all) | 0: no draw needs slice 3d |
| The mirror serves the streams and the index range | 3,029 | 44 a stream, 2 the index range |

The window at 60 s had the same shape (2,967 a present of 4,228). The draws that can become packets spent, in ns a
draw:

| Part | ns a draw |
| --- | --- |
| Vertex buffers | 167 |
| Storage | 86 |
| Constants (the stage sets' constants part) | 323 |
| Indices to the pass (also the pipeline get and the layout uses) | 91 |
| Binds and record (of them, vertex input and buffers 94) | 415 |
| The setup and binds, whole | 1,576 |

So:

- The gate of slice 3d is open: each cold draw fetches its attributes, so no draw needs its vertex buffers bound.
- The parts that move to the GPU pass are the vertex buffers, the storage, the constants, most of the index part
  and part of the binds: about 800 to 1,000 ns of the 1,576. For 3,029 draws, that is about 2.4 to 3 ms a present.
  The packet write and the run's indirect call stay on the CPU, so the net estimate is about 2 to 3 ms, below the
  3.5 ms of the first estimate.
- The largest loss before a packet is the TIC states made again (752 a present) and the textures that the memo does
  not keep (472). A cut there adds draws to the packets, up to about 1,200 a present more.

### Step 5: the design of the packets (2026-11-30)

The packet path starts at `resolved:` in `render_draw_main`. The resolve and the pipeline get stay as they are. A
draw whose texture slots are all cold, whose vertex program fetches, and whose ranges the mirror serves skips
`draw_vbufs`, `draw_storage_read`, `stage_set_` and the set binds. It writes a packet in their place.

**The packet.** A head of 64 bytes:

- the index of the entry's template, the places of the block and of the vertex record in their windows;
- the value of `cont_pc0`, the place of the copies of the inline banks;
- the counts of banks and streams, and flags.

After the head, 16 bytes for each range: the mirror address, the size in words, the stage and bank (or the stream),
and a served bit. A draw with about 5 banks and 2 streams has a packet of about 150 to 200 bytes. The served test
(`vk_mirror_served`, its memo) gives the mirror offset, so the packet holds addresses, not GPU virtual addresses.

**The template (`PacketTmpl`, in the kept resolve's `DrawKept`).** The last full setup of the entry makes it: the
block image (pc, map and size words), the vertex record image (gbuf, scratch and texture words), the fetch formats
and divisors, the window IDs and the run's push.

**The GPU pass.** A new `MODE_PACKETS` of `vk/gmmu_resolve.comp`, which `vk_gmmu_resolve_blocks` (`gmmu_table.c`)
dispatches after `MODE_BLOCKS`. One workgroup of 64 lanes does one packet. It copies the template's block, writes
the bank bases and then the size words, writes `pc0` and the place of the words, and writes the record and attribute
words where the streams moved. The pass reads no MMU table for packets: the memo's offset is correct when the draw
is set up, and a walk at the start of the submission can see a mapping that changed after the draw.

**The order on the GPU.** In the upload command buffer, which runs first in the submission: the mirror's first
copies, a barrier from the copies to compute reads, `MODE_BLOCKS`, `MODE_PACKETS`, then the barrier of today from
compute storage writes to all later reads. The render passes come after, in the frame's command buffer. The CPU
records the pass at the submit, after the last packet. The submit makes the host writes visible. The ring areas are
new for each submission, and the frame fence keeps them.

**Runs.** A packet draw calls `run_draw` with its counts from the CPU, as `cont_draw` does. These end a run:
a recorded command, another pipeline, set or window chunk, dynamic state or viewports, another index type, a block
that is not the next one, `RUN_MAX` (256), and a Maxwell program without `dx` (a direct draw with its push). The pass
drops no draw, so a count from the CPU is sufficient and `VK_KHR_draw_indirect_count` is not necessary.

**What stays on the CPU (estimate).** The cold slot test (30 to 50 ns), the served probes (60 to 90), `cb_get` for
inline banks as today, the block take (15), the packet write (30), the run join (15 to 30), and the commit, notes
and query tags (50 to 80): about 200 to 300 ns against 1,576. So the estimate is about 1.2 us a draw saved, 2.5 to
3.5 ms a present for 3,029 draws. Slice 5.1 alone, with the expansion on the CPU, is near the cost of `cont_draw`
without its resolve, about 350 to 450 ns.

**The setting and the check.** `packet_draws` (0 off, 1 the expansion on the CPU, 2 the GPU pass; startup, default
0). With `draw_state_check=1`, the packet path writes a shadow block and record, as `cont_draw` does
(`g_cont_shadow_block`), and the full path draws. `packet_compare` compares the pc, size, map and words words, the
run's push and the indirect numbers. The check compares the address words by content (`vk_gmmu_rec` with the full
path's copy). With the GPU pass, a `MODE_PACKET_CHECK` dispatch compares the GPU's shadow block with the full path's
block, and counts the differences in `GtCounts`.

**Slices.**

| Slice | What | Gate | Gain (estimate) |
| --- | --- | --- | --- |
| 5.1 | `packet_draws=1`: the gate, the template, and the expansion on the CPU | check 0 differences over 180 s; at least 2,500 packet draws a present; no new validation message | stage sets, storage, streams and binds: about 1 us a draw, about 3 ms |
| 5.2 | `packet_draws=2`: `MODE_PACKETS`, the CPU writes only the packet | `MODE_PACKET_CHECK` 0 differences; the pass under 50 us of GPU time a submission | the block and record writes: 150 to 250 ns a draw, 0.5 to 0.75 ms |
| 5.3 | global memory by address in the packet (`packet_draws=3`); built, Maxwell added for parity | check 0 differences on a Maxwell and an SM86 game | 0.5 to 0.6 ms on the CPU expansion, 2 to 3 ms after 5.2 |

Steps 5b and 5c (below) add draws to the packets after 5.1.

**Risks and their tests.**

- A CPU write to a bank or stream after the served test: the memo sees it through `dirty` and `pend`. A check run
  with 0 differences.
- A packet in a submission with no pass: at the submit, the packets staged must equal the packets dispatched. A run
  with sync validation.
- A template that is not current: the pc words of `packet_compare`.
- Short runs when the window chunk moves: counts of the refused packets by reason, and the run lengths.
- Writes out of bounds in the pass: one run with GPU-assisted validation.
- `draw_batches=2`: packets only on the renderer thread (`t_rc == 0`).
- Device loss: 8 runs of the route.

**Extensions (RTX 4090).**

| Extension | For | State | Without it |
| --- | --- | --- | --- |
| `bufferDeviceAddress`, `shaderInt64` | the packet's addresses | in use | `packet_draws` stays off |
| `multiDrawIndirect`, `drawIndirectFirstInstance` | the runs | core, in use | each draw alone |
| `shaderDrawParameters` (DrawIndex) | the block of each draw in a run | in use | a direct draw for each packet |
| `VK_KHR_copy_memory_indirect` | the mirror's first copies | in use | no mirror sync, so no packets |
| `VK_KHR_draw_indirect_count` | a later served test on the GPU | core, not needed now | |
| `VK_EXT_descriptor_heap` or `_buffer` | no set binds, longer runs | on, not used | sets |

**Maxwell and SM86.** The two translators read the same block (`SH_DRAW_*` in `shader.h`) and record, and share
`vertex_fetch.c`, so one pass serves both. The push differs, and `run_draw` handles it (`run_off`, `at_word`). The
check runs on a Maxwell game and on an SM86 game.

**Not yet proved.** That the templates hold for most of the 3,029 draws (5.1 counts this first; if few hold, the CPU
must make the pc words for each draw). The ns of what stays on the CPU. Whether staging is coherent on the test GPU.
The GPU time of the pass.

### Slice 5.1 as built (2026-11-30, not committed)

The build is smaller than the design. The packet path replaces only the two `stage_set` calls: the vertex and
fragment sets and their texture sets come from the template (`PacketTmpl` in `DrawKept`). The code of the full path
still writes the block, the bank addresses, the vertex record and the indices, and joins the run. So the slice saves
at most the stage sets of the packet draws. The template holds while the submission, the frame, the scale, the
programs, `vs_bind` and the block window stay the same.

The check run (all new settings on, `fs_cold=1`, `packet_draws=1`, `draw_state_check=1`, 180 s) passed: 952,849
packet draws compared with their full setup in its last window, 0 different, no warning, and 0 draws that came out
other in 10 windows. In that window (7,033 full setups a present, with the check), the gate refused:

| Reason | A present |
| --- | --- |
| Global memory (storage buffers, `ngbuf`) | 3,438 |
| Banks not by address | 966 |
| The template: none yet 830, another submission, frame or scale 135 | 965 |
| A slot not cold | 77 |

The probe of step 5 did not test global memory, so it counted these draws as packets. They need slice 5.3.

The pair (all new settings on, `draw_timing=1`, 100 s a side) ended at 52 s and 60 s, with 1 and 2 windows in play,
so its fps does not compare: 47.7 fps and 19.97 ms off; 49.2 and 47.9 fps, 19.36 and 17.21 ms on. Without the check,
922 of 4,455 full setups a present were packet draws. So the gain of 5.1 is at most the stage sets of 922 draws,
about 0.9 ms a present. The larger shares come with global memory in the packet (5.3, now first after 5.1) and the
banks that are not by address.

The second pair ran to the end on both sides, with 6 windows a side after 40 s:

| Side | fps (mean, range) | Renderer thread, ms a present (mean, range) | Stage sets, ns a draw |
| --- | --- | --- | --- |
| `packet_draws=0` | 48.8 (46.6 to 50.1) | 18.70 (16.41 to 20.71) | 1,028 |
| `packet_draws=1` | 49.2 (48.4 to 50.8) | 18.46 (16.89 to 19.49) | 975 |

With 1,030 packet draws a present of 4,788 full setups, the on side is 0.24 ms a present faster in the mean, well
inside the spread. So 5.1 alone gives no gain that a pair can show. Both sides are about 2 ms slower than the full
side of step 4 (16.36 ms) on the same settings except `fs_cold=1`. The pair below shows that `fs_cold` is the cause,
so 5.1 needs a pair again with `fs_cold=0`.

### `fs_cold` costs 2.8 ms (2026-11-30)

A pair of `fs_cold` (all other new settings on, `packet_draws=0`, `draw_timing=1`, 100 s a side):

| Side | Windows | fps (mean) | Renderer thread, ms a present (mean, range) |
| --- | --- | --- | --- |
| `fs_cold=0` | 7 | 53.5 | 16.68 (15.08 to 17.93) |
| `fs_cold=1` | 6 | 48.1 | 19.47 (17.53 to 20.09) |

The ranges do not overlap. `fs_key` itself is cheaper (446 to 333 ns a draw, its `tex_resolve` 342 to 88 ns), but
nearly twice as many draws take the full resolve (2.68 M against 1.51 M a window). The cause, in the same windows:

| Count over a window | `fs_cold=0` | `fs_cold=1` |
| --- | --- | --- |
| Kept resolves not taken: other fragment handles | 590,624 | 2,458,241 |
| Kept resolves taken | 146,000 | 56,348 |
| Continuation draws (the short setup) | 2,436,931 | 1,547,602 |
| Continuation draws refused: the resolve | 622,100 | 1,501,703 |

So item 6 of slice 2 (the rule of `kr_handles_hold` for cold handles) makes the kept resolve fail far more often on
other fragment handles, and the continuation draws lose their resolve. A likely cause: a change of a cold slot
writes the new handles into the kept resolve or `g_fs_last`, and a later failure in the same draw marks them not
valid, or the `TexRes` that `fs_slot_cold` gives differs from the one that the kept resolve compares. The probe of
the fix counts the failures of `kr_handles_hold` by reason, with `fs_cold` off and on. `fs_cold` stays off by default
until then.

**The cause and the fix (2026-11-30).** The guess above was wrong. The fragment keys line of the `fs_cold=1` side
said "not kept for 3,460.6 textures the memo doesn't keep" a present, against 0 at `fs_cold=0`. A cold slot gives
the memo way that the TIC state's make filled (`st->memo`). The cold path never looked that way up, so its LRU stamp
aged, and another texture took the way. Then `fs_last_keepable` found another texture in the way, `g_fs_last` was
not kept, and the next draw's fragment handles did not match the kept resolve. The fix: `fs_slot_cold` touches the
way's `used` stamp as a lookup does, and sends the slot to the full path when the way holds another texture. The
full path fills a way again. `fs_cold_swap` also judges all changed slots before it takes any of them.

The on side again (100 s asked, the run stopped at 71 s, 3 windows with play):

| Count | `fs_cold=0` (before) | `fs_cold=1` (before) | `fs_cold=1` (fixed) |
| --- | --- | --- | --- |
| Textures the memo does not keep, a present | 0 | 3,460.6 | 0 |
| Kept resolves not taken: other fragment handles, a window | 590,624 | 2,458,241 | 595,739 |
| Continuation draws, a window | 2,436,931 | 1,547,602 | 2,424,245 |
| Renderer thread, ms a present (mean) | 16.68 and 17.06 | 19.47 and 18.19 | 16.99 (16.07 to 18.50) |

The cost is gone. The gain against `fs_cold=0` is inside the spread. **Shelved (2026-11-30):** `fs_cold` stays a
setting, off by default, and the plan does not use it. Before it comes back, it needs a check run with
`draw_state_check=1` and a longer pair.

### Slice 5.3 as built, and Maxwell (2026-12-01, not committed, not run)

`packet_draws=3` puts the global memory of a program that reads it by device address (`ShaderInfo.gbuf_address`)
into the packet. The packet draw takes each slot with the code of the full path (`stage_gbuf`), and writes the slot's
words into its own record. The template holds while each stage binds the same storage map. New refusals: global
memory by descriptor (`GBUF_DESC`), and a pointer table or an aliased binding (`GBUF_TABLE`).

The test route is the Switch 2 Edition of the test game, and its programs are SM86. Its log says "SM86 global memory
by device address". So 5.3 covers the 3,438 draws a present that 5.1 refused for global memory. (A note of
2026-11-30 said that the route was Maxwell and that 5.3 gained 0 ms there. That was wrong.) The estimate, from the
5.1 pair (0.24 ms for 1,030 packet draws, about 230 ns a draw): about 2,000 to 2,500 more packet draws a present, so
0.5 to 0.6 ms a present with the expansion on the CPU, and 2 to 3 ms after 5.2.

**The check (2026-12-01).** All new settings on, `fs_cold=0`, `packet_draws=3`, `draw_state_check=1`, 180 s, into
the world: in each of the last three windows about 1.9 M packet draws compared with their full setup (about 3,150 a
present), 0 different. Global memory refused 0 draws (3,438 a present with 5.1), and so did the new reasons. The
gate now refuses for the template (about 2,880 a present, 2,690 of them with no template yet in the check, where
each packet draw also runs the full setup), banks not by address (about 970) and a slot not cold (about 130). The
other `draw_state_check` warnings are the kinds and counts of the check runs of 5.1 and step 4. No validation
message, no crash.

**The on run (2026-12-01).** All new settings on, `fs_cold=0`, `packet_draws=3`, `draw_timing=1`, 100 s, in the
same scene as the off runs (about 7,150 draws and 2.43 M continuation draws a window on each side): about 985 packet
draws a present of 3,120 full setups, 419 of them with global memory. The gate refused 1,090 for the template, 985
for banks not by address and 54 for a slot not cold. The renderer thread took 18.4 to 19.2 ms a present, against
16.68 and 17.06 ms on the off runs of `fs_cold`.

That difference is not the packets. "The entry's find and the kept resolve's check" grew from 807 to 1,460 ns a
draw, and that part holds the frame check with its submits. The landings of finished submissions ("landing them")
took 1,373 ms over 600 presents, about 2.3 ms a present, against about 250 ms on the off runs. The landing time has
two levels in every run: about 0.4 ms a present, or about 2.0 to 2.4 ms a present later in the run. The level
changes in runs with `packet_draws=0` too (`fs_cold` off side: 2.37 ms in its last window). Without the landings,
the on side is 16.70 to 18.01 ms a present in its windows in the world, and the off side 14.66 to 17.49 ms. So
5.3 shows no gain that these runs can separate from the spread. The landing level is a cut of its own (step 11).

**Maxwell, for parity.** Before this change only the SM86 translator read global memory by address. The Maxwell
translator now has the same mode for vertex and fragment programs (`shader_gbuf_pointer`, `shader_gbuf_load` and
`shader_gbuf_store` in `emit_memory.c`, `gbuf_addr` in `spirv_translate.c`), under the same conditions. Compute
programs, the other stages, the shared memory spill and the xfb stores keep their storage buffers. The caps word of
the shader cache key changes, so the first run makes the shaders again. The test route does not run this code. A
check on a Maxwell game is still due: a corpus with `snx-shaderc --tex-table --gbuf-address --validate`, and a game
run with `vk_validation=1` and `packet_draws=3` with `draw_state_check=1`.

**The 5.2 estimate again (2026-12-01).** The on side of 5.3 again (`draw_timing=1`, `packet_draws=3`,
`land_mirror=1`, 53 fps): 1,014 to 1,016 packet draws a present of 3,090 full setups, 423 to 428 of them with global
memory. The gate refused 1,062 to 1,069 a present for the template (874 to 883 with no template yet, 170 for another
submission, frame or scale, 16 for a record outside its window), 960 to 976 for banks not by address, and 43 for a
slot not cold. So 5.2 alone saves 150 to 250 ns for about 1,015 draws, 0.15 to 0.25 ms a present, not 0.5 to 0.75.
More packet draws come first from the templates (about 1,060 a present) and the banks not by address (about 970).

(Two probe runs before this one had `tex_events`, `tex_recent_ranges`, `tic_state` and `pool_map` at 0 in the
game's `.ini`. Their gate refused about 2,020 draws a present for the fragment program, and made about 105 packet
draws. Their continuation draw split is the same as with the defaults.)

**Why the templates do not hold (2026-12-01).** A probe in `packet_keep` (`draw_timing=1`) counts why a full setup
made no template, a present: 983 because the draw itself was refused for banks not by address, 584 because the full
path found a slot that is not cold, and 414 draws found no template in an entry with no keep yet. Each of the first
two ended the entry's template, so the entry's next packet-ready draw found none.

`packet_tmpl_keep=1` leaves the entry's template when a draw cannot make one for its own reason. Its check run
(`draw_state_check=1`, 150 s): 2,075,448 packet draws compared in the world window, 0 different, no warning. Its on
run (120 s, five windows in the world): 1,062 to 1,078 packet draws a present, against 1,005 to 1,016 without it.
The draws with no template fell from 892 to 492 to 518 a present, but those from another submission, frame or scale
rose from 174 to 495: the kept template is mostly from an earlier frame. So the setting gains about 60 packet draws
a present, about 0.015 ms, and a pair cannot show it. **Shelved:** it stays a setting, off by default.

What limits the templates is their time: a template holds only in its submission and frame, because its sets bind
the frame's block and words windows. About 500 draws a present are the first of their entry in a frame, and about
990 are refused for banks not by address. These two are the next levers of step 5, before 5.2.

**Frame templates: the estimate (2026-12-01), not built.** A template that a new frame binds again would serve about
495 draws a present (another submission, frame or scale, with `packet_tmpl_keep=1`). The 414 draws in a new entry
stay out. A packet draw of 5.1 saves only its stage sets, about 230 ns (the 5.1 pair). So frame templates give about
0.1 ms a present. The larger lever is what a packet draw still does: the full setups take 1,984 ns a draw from the
setup to the binds, and a packet draw skips only the stage sets of that. The design of step 5 also skips
`draw_vbufs`, `draw_storage_read` and the set binds (about 1.2 us a draw). A probe first: the setup of packet draws
against the other full setups, by part (the streams, the storage, the block with the banks and the record, the stage
sets, the binds).

**The setup of a packet draw (probe, 2026-12-01).** `draw_timing=1`, `packet_draws=3`, three windows in the world at
53.6 fps, about 1,100 packet draws a present. The draw phases, ns a draw:

| Part | Packet draws | The other full setups |
| --- | --- | --- |
| The resolve | 635 | 1,927 to 1,973 |
| Vertex buffers (`draw_vbufs`) | 182 to 188 | 349 to 350 |
| Storage (`draw_storage_read`) | 72 | 174 to 176 |
| Stage sets (`packet_sets` in a packet draw) | 630 to 634 | 1,544 to 1,583 |
| The rest to the binds (indices, the pass) | 133 to 134 | 321 to 327 |
| Binds and record | 431 to 433 | 574 to 581 |
| Sum | about 2,090 | about 4,920 |

So a packet draw still costs about 2.1 us, 2.3 ms a present. Its `packet_sets` alone is 630 ns: the cold slot
checks, the banks by address (about 190 ns in the continuation draws) and the records. What the design of step 5
takes off the CPU (the streams, the storage, the stage sets but the packet write, and most of the binds) is about
1,100 to 1,200 ns of the 1,455 ns after the resolve: about 1.2 to 1.3 ms a present for 1,100 draws. The next probe
splits `packet_sets` into those parts.

**`packet_sets` split (2026-12-01).** The same route and settings, three windows at 54 to 55 fps, about 1,015 packet
draws a present (another worktree's build loaded the CPU during the run, so read the shares). Of 650 to 660 ns:

| Part | ns a draw |
| --- | --- |
| The gate and the cold slot checks | 123 to 124 |
| The records | 15 to 16 |
| Their places in the windows | 28 |
| **The banks (`cb_address`)** | **371 to 375** |
| The slots' work (takes, touches, layouts) | 47 to 48 |
| The global buffers | 19 |
| The end | 12 |

So the banks are 57 % of `packet_sets`, as they are the largest part of a continuation draw (190 ns). Together:
about 375 ns for 1,015 packet draws and 190 ns for 4,050 continuation draws, about 1.15 ms a present. The GPU
already writes the bank words from the GMMU table (`vk_gmmu_resolve_on`), but the CPU still asks the mirror for each
bank (`vk_mirror_bank`) and records it (`vk_gmmu_rec`). The next probe splits `cb_address` into those parts. The
GPU route: the CPU writes only the guest address and size of each bank into the packet, and the pass serves it, as
step 5d designs it for the continuation draws.

**`cb_address` split (2026-12-01).** The same route and settings, three windows at 52 to 53 fps. A window has about
28.5 million banks on the renderer thread, about 47,500 a present: 20.7 million (73 %) that the mirror served,
7.7 million (27 %) copied (`cb_get`), and 21.3 million (75 %) with a block word that the GPU writes. Ns a bank: the
start 7, the mirror's answer (`vk_mirror_bank`) 23 to 24, the record of a served bank (`vk_gmmu_rec`) 7, the copy and
the record of a copied bank 27 to 28, the end 8. The probe's own clock reads add about 25 ns a bank (the banks of a
continuation draw went from 190 to 313 ns, of a packet draw from 375 to 471 ns), so a bank costs about 35 to 40 ns
without it, about 1.7 to 1.9 ms a present.

No part is large alone: the cost is the count of banks, about 6.8 a draw. A cut must take the CPU's work for each
bank away, not make one part cheaper. Two routes:

- The GPU route (5.2 and 5d): the CPU writes the guest address and size of each bank (a store), and the pass
  translates them through the GMMU table. The mirror's answer is also what makes the mirror serve the bank's pages,
  so the pass needs a rule for a bank that the mirror does not serve (27 % now): the CPU must still find those.
- The slots of PR 3161: a bank whose address and size did not move, and that no event touched, keeps its answer. In
  the continuation draws 57 % of the banks in guest memory did not move.

### Step 5e: GPU banks (design, 2026-12-01)

**What is there now.** For each bank in guest memory, `cb_address` does three things on the renderer thread:

1. It asks the mirror (`vk_mirror_bank`, which is `vk_mirror_served`). A hit in the bank memo (`BankMemo`) is
   the short path: `memo_gen()` (three counter reads: `gmmu_changes`, `own_adds`, `vk_uma_writes`), a hash, and
   `memo_valid` (the granule's clock and its synced, dirty and pending bits). A miss syncs the pages
   (`vk_mirror_read`), and this sync is what makes the mirror hold the bank's bytes.
2. It finds the address: the mirror's address plus the offset that the mirror gave, or a copy (`cb_get`).
3. When the draw has a block word for the bank (`vk_gmmu_resolve_on`, one block), it pushes a 40-byte `GtRec`
   (`gva`, `expect`, `block`, `size`, `log`, `served`, `flags`). At submit, `MODE_BLOCKS` of `gmmu_resolve.comp`
   translates `gva` through the GPU's copy of the GMMU table and writes the address into the block word. The CPU
   writes 0 into that word.

So the GPU already writes 75 % of the bank words, but the CPU computes the same address before it, and it uses that
address only for `expect` (the compare of `draw_state_check`) and for `g_cb_base`.

**What the GPU cannot do.** The GPU cannot make the mirror hold the bytes. The sync copies the pages that the game's
CPU wrote into the mirror, and only the CPU knows these pages (the write tracking). A copied bank (27 %) has bytes
that the mirror does not hold, or does not hold yet. Thus the CPU must keep a test for each bank that says "the
mirror holds these bytes in this epoch". The design makes this test cheaper, and moves the rest to the GPU.

**The design.**

- **5e.1, the served test once for each draw.** `memo_gen()` reads three counters for each bank. Read them once for
  each draw, and give the generation to `vk_mirror_served`. Keep the memo hit as it is. This is a CPU change of a
  few lines. Build it only if the probe shows that `memo_gen` is a large part of the 23 ns.
- **5e.2, bank records with no CPU address.** For a bank with a block word, the CPU skips step 2. It pushes a
  short record (`gva`, `block`, `size` and a served bit, 24 bytes) in place of the `GtRec`. The pass translates it
  as `MODE_BLOCKS` does now. `g_cb_base` gets the address only where a reader needs it (the draws of many blocks,
  the descriptor path). `draw_state_check=1` keeps the full record and the compare (`MODE_COMPARE`), so the check
  of each step stays the same.
- **5e.3, the served test by granule.** A bank whose pages are all in one sync granule (`SyncG`), with the
  granule's clock and synced bits unchanged since the last served answer in this epoch, is served. Keep one entry
  for each granule (its clock, epoch and the pages served) in place of one entry for each bank. A draw that reads
  six banks of one granule then does one test, not six. The dirty and pending bits still stop a hit, as
  `memo_valid` does now.
- **5e.4, the copied banks by reason.** The probe counts why the mirror refused each copied bank: no guest page, no
  mirror copy yet, a GPU owner that holds more parts than the log takes, `g_draw_depth`, or a bank over the limit.
  A reason with a large share gets its own design. An example is a GPU-owned page: the pass can read it from the
  owner's buffer, as the step 7f log does now.

**The probe first (5e.0).** All counters go in the `cb_address` line, so one run gives them:

- The time of `memo_gen()` in the 23 ns of the mirror's answer, and the share of memo hits, of stale entries and of
  misses.
- The count of banks for each draw that are in the same granule as the bank before them.
- The reason for each copied bank (5e.4).
- The share of draws whose block holds all their banks (the draws that 5e.2 can serve with no CPU address).

**The estimate.** A served bank costs about 30 ns now (the answer 23, the record 7). With 5e.1 to 5e.3, a served
bank with a block word costs a granule test and a short record, about 8 to 12 ns. For about 34,700 served banks a
present, that is about 0.6 to 0.8 ms. The copied banks (about 12,800 a present, about 27 ns each, 0.35 ms) stay
until 5e.4 gives the reasons. These numbers come from the probe's split, not from a run of the change.

**Maxwell and SM86.** The two back ends read banks through `cb_address` and the same block layout
(`SH_DRAW_CB_BASE`), so each step applies to the two. A Maxwell game must still run each step once.

**Extensions.** None new. The pass already uses `bufferDeviceAddress` (`GL_EXT_buffer_reference`) and `shaderInt64`,
and the test GPU has the two.

**Overlap with PR 3161.** The slots of 3161 keep a bank's answer while no event moves its guest state. That is a
memo for each slot, and this plan does not build it. 5e.1 and 5e.3 make the answer itself cheaper, and 5e.2 moves the
address to the GPU. These parts stay useful after the merge, for the banks whose slot an event moved. Measure them
again after the merge.

**What the probe 5e.0 measured (2026-12-01).** The route at 48 to 52 fps, `draw_timing=1`, seven windows from
100 s to 183 s. The windows agree within 3 %. A window has about 28.6 million banks (about 47,700 a present):

| Banks | A window | Share |
| --- | --- | --- |
| Served by the mirror | 20.8 million | 73 % |
| Not in guest memory (inline banks, `cb_get` from the inline blocks) | 7.2 million | 25 % |
| Refused by the mirror | 0.58 million | 2 % |
| In guest memory with no block word | 0 | 0 % |

- The "copied" banks of the `cb_address` split are nearly all inline banks. The mirror refuses only 2 %: the
  runtime wrote since the sync (about 560 a present), the first copy at the submission's end (170), the CPU wrote
  (90). So 5e.4 has nothing large to cut. Drop it.
- Each bank in guest memory has a block word that the GPU writes. 5e.2 needs no rule for draws of many blocks.
- The mirror's answer for a bank: about 15.8 million memo hits at 14.8 ns, and 5.6 million misses at 73 to 79 ns
  (about 9,300 a present). `memo_gen` costs 7.2 ns of each call. Thus for each present: memo_gen 0.26 ms, the hits
  0.39 ms (with memo_gen), and the misses 0.70 ms. **The misses are 64 % of the mirror's time.**
- Of the misses, the memo log tells only a few hundred a present as "changed since" (stale). It does not tell why
  the others miss: a new bank, another bank in the same entry (16,384 entries), or a new `memo_gen` (a change of the
  GMMU, the owners or the writes in place makes all entries old).
- After a served bank, 32 % of the served banks are in the same word of sync bits, and 34 % are in the same
  granule. So a granule test (5e.3) saves at most about 0.1 ms a present. It goes after the others.

**The new order.**

1. **5e.0b, why the memo misses.** Count the misses by reason: an empty entry, another bank in the entry, the same
   bank with an older `memo_gen` (and which of the three counters moved), and a stale entry. If most come from a new
   `memo_gen`, keep a generation for each granule in place of one for all (the owners and the writes in place
   name their ranges). If most come from other banks in the same entry, make the memo two-way. A cut of half the
   misses is about 0.35 ms a present.
2. **5e.1, `memo_gen` once for each draw:** about 0.26 ms a present, a CPU change of a few lines.
3. **5e.2, records with no CPU address.** The record of a served bank is 7 ns, about 0.25 ms a present. The CPU
   address that it skips is part of the hit. Measure it after 5e.1.
4. **5e.3, the granule test:** at most about 0.1 ms.

**What the probe 5e.0b measured (2026-12-01).** The same route at 51 to 52 fps, nine windows from 106 s to 198 s.
The windows agree within 3 %. A window has about 5.55 million misses of banks (kind 0):

| Why the bank missed | A window | Share |
| --- | --- | --- |
| The same bank, kept in an older generation | 2.46 million | 44 % |
| Another bank in the entry, of an older generation | 1.58 million | 28 % |
| Another bank in the entry, of this generation | 1.12 million | 20 % |
| The same bank, stale (its pages changed) | 0.39 million | 7 % |
| An empty entry | 0 | 0 % |

- A window has about 2,410 new generations, about 4 a present. **All come from the owners (`own_adds`).** The GMMU
  made none, and the writes in place made 0 to 3. So each time a GPU owner adds a range, the whole memo becomes
  old, and the next draws ask the mirror again for each bank that they read.
- 48 % of the misses find another bank in their entry. The memo has 16,384 entries with one way. A present reads
  about 35,600 banks in guest memory, so many banks share an entry and push each other out.
- Only 7 % are real changes (stale).

**The cut (5e.1, new).** Two changes to the memo, under one setting while they are measured:

1. **The owners by granule.** An owner add makes old only the entries in the granules of its range, not all
   entries. `own_adds()` leaves `memo_gen`, and each `SyncG` (or a table by granule) gets a count of the owner adds
   in it. An entry keeps the count of its granule, and `memo_valid` compares it. The GMMU and the writes in place
   stay in `memo_gen`, because they changed nearly never.
2. **Two ways for each entry** (or a larger table), with the older way replaced first. The probe does not tell the
   count of different banks, so the run of the change measures it: the share of "another bank" must fall.

If these two remove the misses that are not stale, about 4.5 million misses of 5.2 million become hits. A miss
costs about 74 ns and a hit about 15 ns, so the cut is about 4.5 million × 59 ns = 265 ms a window, **about
0.44 ms a present**. The old 5e.1 (`memo_gen` once for each draw, 0.26 ms) comes after it, as 5e.1b.
`draw_state_check=1` already compares each memo hit with the full answer (`g_memo.wrong`), so the check of the
change is the same as for the memo now.

### Step 5d: continuation draws as packets (design, 2026-11-30)

**What the run shows.** The on side of the `fs_cold` fix (window at 67.7 s, 600 presents, 18.5 ms a present on the
renderer thread): 2,424,245 continuation draws took the short setup (`cont_draw`), 595 ns each. That is about 4,040
draws and 2.4 ms a present, nearly as many draws as the full setups (about 4,400). Step 5 makes packets only of full
setups, so no step of the plan cut these draws.

**What a continuation draw does on the CPU now** (`cont_draw`, in order):

1. The checks: the record is next to the draw before's (`gpu_ds_adjacent`), only the banks, the inline blocks and
   the inputs moved, the same call shape, the same pass (`cont_pass_same`), the index range.
2. The resolve again: `draw_find` and `kr_holds` (about 150 to 230 ns a draw in the probe of step 0).
3. The pool map's words (`vk_pool_gpu_draw`) and the storage (`cont_storage_same`).
4. The streams again when they moved (`cont_streams`, `cont_words`).
5. The block window (`draw_block_take`), the address of each bank (`cb_address`) and the indices (`vin_get`).
6. The block: a copy of the draw before's with this draw's first instance, bank sizes and bank addresses.
7. The record: `vk_query_draw`, `rec_draw_tag`, the dynamic state when it moved, `index_bind` and `run_draw`.

**The probe first (5d.0).** Split the 595 ns into the parts above, with the counter ticks that `cont_draw` already
takes (`g_cont.ticks`), at the ends of parts 1, 2, 3, 5, 6 and 7. Count the draws that bind new streams, new
dynamic state and new indices. Decide from the split. The lesson of the kept entries applies: time the draws that a
change moves before the build.

**The fix: the GPU does parts 5 and 6.** A continuation draw becomes a packet of the `MODE_PACKETS` pass of 5.2
(`gmmu_resolve.comp`). The CPU keeps parts 1 to 3 and writes only the packet:

| Word | What it holds |
| --- | --- |
| 0 | the block's place in the window, and the kind (a continuation draw) |
| 1 | the place of the draw before's block, which the GPU copies |
| 2 to 3 | the index address (guest GPU), the index size and the count |
| 4 | the first instance, the instances, the base vertex |
| 5 to 22 | the guest GPU address and size of each bank of the two stages that the draw changed (a mask in word 5) |

The pass translates each guest address through the GMMU table of 5.2 into a device address of the mirror. It writes
the bank addresses and sizes into the block, copies the rest of the draw before's block, and writes a
`VkDrawIndexedIndirectCommand` with the first index from the index address. A run of continuation draws then
becomes one `vkCmdDrawIndexedIndirect` (or one with a count), in place of one `run_draw` call for each draw.

**What ends a run on the CPU.** The parts that bind: new streams, new dynamic state, a new index buffer, another
index type, a pass end, a query (`vk_query_draw` with an occlusion query open). These draws stay on the short setup.
The probe of 5d.0 counts them.

**Conditions.**

- The index range and each bank must be in the mirror (the GMMU table of the pass gives no address for the rest).
  An address that the table does not have makes the pass write a zero instance count, and the CPU learns it at the
  landing. A draw that the CPU cannot prove served stays on the short setup, as the served probes of step 5 do.
- The indices must come from one buffer for the run (the mirror). `vin_get` serves them in place now, so the probe
  counts the draws whose indices the mirror serves.
- Maxwell and SM86: the block has the same words, but the place of the block word in the push constants differs
  (`push_at`). The packet carries the place, so both back ends take one pass. The check runs on a Maxwell game and
  on an SM86 game.

**The check (`draw_state_check=1`).** The CPU also does parts 5 and 6, and `MODE_PACKET_CHECK` compares the block
and the indirect command that the pass wrote with them, word by word.

**The estimate.** What stays on the CPU: parts 1 to 3 and the packet write, about 150 to 250 ns. So about 350 to
450 ns a draw saved, 1.4 to 1.8 ms a present for 4,040 draws, and fewer Vulkan calls on the record. A cut on the
CPU alone (5d.1, before 5.2): skip part 2 when the moved groups cannot change the resolve. The probe of 5d.0 shows
if this is safe. The texture handles are in a bank, so a move of the banks can change the textures. Estimate: up to
150 to 230 ns a draw, 0.6 to 0.9 ms a present.

**Extensions (RTX 4090).** `multiDrawIndirect` and `drawIndirectCount` (core, in use) for the runs.
`bufferDeviceAddress` (core) for the bank addresses in the block. No new extension.

**Order.** 5d comes after 5.2, because it uses the pass and the GMMU table of 5.2. The probe 5d.0 can run now.

**The probe 5d.0 (2026-12-01).** Test route, `draw_timing=1`, `packet_draws=3`, `land_mirror=1`, three windows of 600
presents at 55 to 57 fps. Each window: 2.39 to 2.45 million continuation draws (about 4,050 a present), 590 to 622 ns
each. The parts, ns a draw:

| Part | ns |
| --- | --- |
| 1, the checks | 46 to 49 |
| 2, the resolve (`draw_find`, `kr_holds`) | 123 to 129 |
| 3, the pool map and the storage | 27 to 29 |
| 4, the streams and the fetch record | 49 to 53 |
| the notes (`targets_note`, `fs_last_notes`, the fold) | 10 to 12 |
| 5, the block window, the banks (`cb_address`) and the indices (`vin_get`) | 220 to 234 |
| 6, the block | 15 to 16 |
| 7, the record (`vk_query_draw`, `run_draw`, `draw_commit`) | 97 to 101 |

The binds in a window: new streams 0, a fetch record 358,000 to 365,000 (15 %), dynamic state 453,000 to 462,000
(19 %), an index buffer about 26,000 (1 %). Runs that bind nothing inside: 757,000 to 773,000, 3.2 draws a run.

What this changes in the estimate. Part 5 is the largest part, not part 2. The GPU fix takes parts 5 and 6 (about
235 ns) and about two thirds of part 7 (one indirect draw a run of 3.2), about 300 ns a draw, 1.2 ms a present. The
design estimated 1.4 to 1.8 ms. The runs are short, because a fetch record or new dynamic state ends a run at one
draw in three. A CPU cut of part 5 comes first: split it into `draw_block_take`, `cb_address` and `vin_get`, and keep
what a bank or an index range that did not move gives again.

**Part 5 split (2026-12-01, the same route and settings, three windows).** The block window 9 ns, the banks 188 to
192 ns, the indices (`vin_get`) 34 to 35 ns. A window has about 13.0 million banks (5.3 a draw, about 36 ns each),
11.4 million of them in guest memory, and 6.5 million of those at the address and size of the draw before's. So the
banks are the cost of part 5, and 57 % of the banks in guest memory did not move.

**Overlap with PR 3161 (draw path rewrite A, open, from `main`).** That PR keeps constant buffer slots, vertex and
index slots, texture slots and the fragment key valid until an event moves their guest state. It does not touch
`cont_draw`, but its slots do the CPU cut above (keep a bank or an index range that did not move), and its holds
(`HOLD_KEY`, `HOLD_CHOSEN`) do the resolve skip of 5d.1. So this plan does not build these two CPU cuts. After the
two branches meet, `cont_draw` takes its banks and indices from those slots. The GPU part of 5d (the packets, the
GMMU pass and the indirect runs) is not in PR 3161 and stays in this plan.

### Step 11: the landings that finish the GPU (probe and design, 2026-12-01)

**The probe.** `draw_timing=1` now splits the landings of finished submissions (`vk_buf_frame_done`, buffer.c) by
path, times the parts of `vk_write_changed_runs` (writeback.c), and counts the finishes of `vk_mirror_mem_need`
(mirror.c) that come inside a landing. Four runs of 150 s, all new settings on, `packet_draws=3`:

| Window in the world | Landing, ms a window | Compared outputs | MB compared / changed | Finishes inside a landing |
| --- | --- | --- | --- | --- |
| cheap (two runs, all windows) | 290 to 350 | about 30,000 | 910 / 7.9 | not counted |
| expensive (run 4, from about 100 s) | 1,450 to 1,580 | (as run 1: about 67,000) | (as run 1: about 957) | 1,730 to 1,800, 1,160 to 1,270 ms |

In the cheap windows the landing time is the compare of the results with their original bytes (about 235 ms), the
writes (53 ms), the page stamps (1.6 ms) and the target flushes (0.4 ms). No result copy is in memory that is not
cached. In run 4 every finish of `vk_mirror_mem_need` came inside a landing, and their count grew from 469 to about
1,800 a window over the first 100 s. Their time (about 2 ms a present) is the difference between the two levels.
Two of the four runs stayed cheap for the whole run, so the state depends on the route or on the time in the world.

**The mechanism.** A storage result of a finished submission lands on the renderer thread. The landing reads guest
memory where the shader changed bytes (`cur` in `vk_write_changed_runs`), and writes the changed runs. Some of those
pages are pending in the GPU mirror, in the batch that is now being recorded (`g_mir_now`). The CPU touch of such a
page calls `vk_mirror_mem_need`, which cannot publish a batch that is not submitted, and so finishes all the work of
the GPU (`vk_finish_letting_go`, about 0.7 ms each). The comment over `land_through` in cmd.c already names the case.
The two results are the 128.5 KB range at `22949fb000` and the one at `2294a42000`. The draws of the same frames read
these ranges through the mirror.

**Main.** The landing and the finish are main's code, and the expensive level came in runs with `packet_draws=0`.
No run of main's own build has measured it yet.

**The first 11a build disproved the mechanism above (2026-12-01).** It landed a result into the mirror on the GPU
when its pages met the open batch (`g_mir_now`). Over two runs it took 0 results, and the finishes inside a landing
stayed at 1,400 to 1,770 a window. A probe at the finish of `vk_mirror_mem_need` (`g_mir_fin_why`) gave, for each
window: the open batch 0, no batch about 1,400, a batch not submitted 0, a batch submitted 300. The pages wait in the
publish queue (`g_mir_q`), and no batch holds them. `vk_mirror_publish` returns at once when `vk_rec_unsafe()` is set,
and `land_through` sets it for each landing. So inside a landing the queue cannot publish, the touch finishes the GPU,
and the pages stay pending after the finish. The fix now goes at that refusal (a landing that waits for the publish,
or a publish that is safe inside a landing). The text below is the first design, kept for the record.

**The fix as built: held landings (`land_mirror=1`, 2026-12-01).** Inside a landing, a result over pages that the
mirror holds pending (its publish queue, or a submitted batch) goes into `g_defer`, as a result inside a publish
did. A later result over a held one's pages is held too, so the order stays. When the outer `land_through` ends
(`vk_buf_land_held`), the queue publishes, and then the held results land by the rule of `vk_write_changed_runs`.
The old path also had a wrong base: after the finish it compared with guest memory without the queued bytes of the
mirror, so a result's byte won over a newer byte of a mirror program. The GPU pass of the first 11a build is gone.

| Run (all new settings on, `packet_draws=3`) | Landing, ms a present | Finishes inside a landing, a window | Renderer thread, ms a present | fps |
| --- | --- | --- | --- | --- |
| `land_mirror=0`, expensive state (two runs) | 2.0 to 2.6 | 1,400 to 1,800 | 17.2 to 19.9 | 48.0 to 50.1 |
| `land_mirror=0`, cheap state (one run) | 0.56 to 0.58 | not counted | 15.7 to 17.6 | 52.3 to 54.7 |
| `land_mirror=1` (one run, 150 s) | 0.40 to 0.42 | 0 | 15.9 to 18.5 | 51.2 to 52.9 |

The check run (`draw_state_check=1`, 150 s): 0 finishes inside a landing, held landings 21 to 97 ms a window, and 100
of 129,942 changed bytes differ from a landing at the old time. All 100 are of the kind where the old landing wrote
the result's byte over a newer byte of a mirror program. The other `draw_state_check` warnings are the usual ones.

The validation pair (`vk_validation=1` with sync validation, `draw_timing=1`, `packet_draws=3`, 120 s each, test
route): the two sides have the same 5 kinds of message, all older than this step (the barriers and source flags of the
indirect copy, and one depth-compare view in a dispatch). No side has a `SYNC-HAZARD`. With `land_mirror=1` the run held
746 results (22.9 MB) in a window, with 0 finishes inside a landing.

**The fix, on the GPU first (11a).** A result over pages that the mirror holds lands into the mirror on the GPU, not
into guest memory on the CPU. A compute pass takes the result, its original bytes and the mirror's bytes, and writes
each byte that the shader changed where the mirror still holds the original byte (the rule of
`vk_write_changed_runs`). The pages then stay the mirror's, pending, and publish to the CPU at its next touch, as the
mirror's other GPU writes do. Order: the pass records in the batch now being recorded, after the draws of the
result's submission and before later draws, so a later read sees the result. No CPU touch, no finish, and no CPU
compare for these results.

Later (11c): a program that writes global memory by address writes into the mirror itself, as it reads, and its
result never lands on the CPU. That also removes the compare of the cheap level (about 0.4 ms a present). It needs the
rule for CPU writes during the GPU's work (the mirror's compares of CPU-written pages already have it).

**The fix on the CPU (11b), if 11a cannot hold.** A result over pages pending in the batch now being recorded waits
for that batch: it lands at the batch's landing (as the deferred results of a publish do, `g_defer`), with the same
compare against guest memory at that time. A byte that the mirror's batch wrote after the result then differs from
the original byte, so the newer byte stays. No finish. The result keeps a copy of its bytes until then.

**Check.** `draw_state_check=1`: the pass's bytes against the CPU landing's, word by word, over the mirror's pages,
at the next publish. A count of the finishes inside a landing, which must fall to 0.

**Estimate.** Up to about 2 ms a present in the expensive state (the finishes), and with 11c about 0.4 ms more in each
state (the compare). **Extensions (RTX 4090):** `bufferDeviceAddress` (core, in use) for the mirror's addresses in
the pass, `synchronization2` (core, in use) for the barrier before the pass. No new extension.

### Steps 5b and 5c: the leaks before a packet

The same run's "tic state" lines split the two leaks, in slots a present (a draw has more than one slot):

| Cause | Slots a present | What it means |
| --- | --- | --- |
| Made again: another key | 871 | the same TIC sampled with another `tic_how` (view type, count, shadow compare, min or max, class). A TIC keeps one state, so two shapes push each other out |
| Made again: a target drawn over it | 251 | a draw or copy into a surface over the texture's memory moved `ADDR_GENS_WRITE` |
| Made again: the surface table | 114 | a surface made or freed in the texture's bucket |
| Made again: the texture's check | 62 | `vk_tex_recheck` gave another Surf, or the texture was not quiet |
| Hot: not kept by the memo | 582 | `x->over` (a texture over a target) or no memo way |
| Hot: a target of the draw | 202 | the draw samples its own target: it stays on the path of today |

The cuts, each with a probe count first and the gates of each step. Cut 1 is step 5b, after step 5. Cuts 2 and 3
are step 5c, after 5b:

1. **Two shapes for each TIC (step 5b).** A cost estimate now: each of the 871 slots takes the full path again
   (a lookup of about 420 ns, the view and the sampler), about 0.4 ms a present with no time of `tic_make`. After
   step 5, each such slot also keeps its draw out of the packets: up to 871 draws at 800 to 1,000 ns. Keep a state for each pair of TIC and `tic_how`, in two ways a TIC (as `TexRecent` keeps two
   answers a handle). This is the largest cause, and it needs no new stamp. A probe first times `tic_make` and the
   full path of the slots that it makes again.
2. **A target drawn over a texture of another surface.** Find which draws bump the texture's range: the texture's
   own surface, an alias, or a granule that the two share. If the granule is shared, bump only the surfaces that
   overlap the written range (the 256 KiB granule is larger than many textures).
3. **Not kept by the memo.** Find why `x->over` or no way: a texture over a target that changes, or a memo way that
   another handle pushed out.

The gain is the draws that these cuts move to the packets, at about 800 to 1,000 ns each, after step 5. Without
step 5, each cut saves only the resolve of its slots.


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

### Step 4, slice 1: `tic_state` (2026-11-30, built, not committed)

Slice 1 is items 1 to 4 of the design. A state for each TIC index (`TicState` in `render.c`) holds the Surf, the
view, the sampler and the stamps of the TIC's own memory. A plain slot of a mapped program whose state holds is cold.
It gets no resolve, view or sampler, and still does the layout use, the table touch, the notes and the map count.

The first check run had 0 cold slots. The gate wanted `sampled_general`, which only a draw with storage images sets.
The map serves a slot when its layout is GENERAL, and `VK_LAYOUT` gives GENERAL with unified layouts. The gate now
takes either.

The check run (`pool_map=1`, `tic_state=1`, `tex_events=1`, `tex_recent_ranges=1`, `draw_state_check=1`, 180 s) passed.
In its window in play (8.7 fps with the check), a present had:

- 25,793 slots through the map, of which 19,136 cold (74 %) and 6,029 hot: 3,496 not kept by the memo, 2,533 not
  quiet, and 0 a target of the draw.
- 19,136 cold slots compared in full, 0.00 different. No warning, and 0 draws that came out other in 7 windows.
- States made again: 326 another key, 221 hot in an earlier present, 117 a target drawn over the texture.

The pair (100 s a side, `draw_timing=1`; off: `pool_map=0`; on: `pool_map=1` with the new settings) ended early on
both sides, at 70 s and 51 s, with 2 and 1 windows in play. So the fps does not compare: 52.4 and 51.0 fps off
(17.45 and 16.28 ms), 52.6 fps on (17.20 ms). In those windows, the textures part of a stage set was 213 ns off and
310 ns on. The off side has no pool map, so this does not isolate the state. The next pair adds a side with
`pool_map=1` and `tic_state=0`.

The three sides (100 s each, `draw_timing=1`, one save and route), in the windows in play after 40 s:

| Side | Windows | fps (mean, range) | Renderer thread, ms a present (mean, range) | Textures part of a set | Commits after a draw |
| --- | --- | --- | --- | --- | --- |
| main: `pool_map=0` | 6 | 52.6 (50.7 to 54.7) | 17.21 (16.02 to 18.36) | 209 ns | 78 ns |
| map: `pool_map=1`, `tic_state=0` | 5 | 50.8 (49.0 to 54.4) | 17.96 (16.35 to 19.09) | 258 ns | 76 ns |
| on: `pool_map=1`, `tic_state=1`, `tex_events=1`, `tex_recent_ranges=1` | 7 | 53.5 (51.5 to 54.3) | 16.42 (14.82 to 17.36) | 294 ns | 121 ns |

The on side had 7,590 cold slots and 755 hot a present. So:

- Against the pool map alone, the on side is 2.7 fps and 1.5 ms a present faster. Against main, it is 0.9 fps and
  0.8 ms faster, but the ranges overlap.
- The on side also has `tex_events`, which was about 1 ms faster in the mean in its own pair. So this pair does not
  split the gain of `tic_state` from that of `tex_events`.
- The textures part of a set is longer on the on side (294 ns against 258 ns), and the renderer thread is shorter.
  A possible cause: with `tic_state`, other draws take the cheap paths, so the sets that the phase line times are
  the costly ones. The counts of the sets on each side do not show this yet.
- `pool_map=1` alone is slower than main, as step 0 found. With the state, the pool map becomes the faster path.

A fourth side split the gain: `pool_map=1`, `tic_state=1`, with `tex_events=0` and `tex_recent_ranges=0` (100 s). Its
window at 42 s was still in the load (67 fps), so the table takes the windows after 50 s for each side:

| Side | Windows | fps (mean) | Renderer thread, ms a present (mean, range) |
| --- | --- | --- | --- |
| main: `pool_map=0` | 6 | 52.6 | 17.21 (16.02 to 18.36) |
| map: `pool_map=1` | 4 | 49.9 | 18.37 (16.82 to 19.09) |
| `tic_state` alone | 5 | 49.7 | 18.51 (16.91 to 19.65) |
| `tic_state` with `tex_events` and `tex_recent_ranges` | 6 | 53.4 | 16.36 (14.82 to 17.36) |

`tic_state` alone made 7,420 slots a present cold, as on the full side, but it gave no gain against the pool map
alone. So the gain of the full side comes from the texture events, or from the two together.

The fourth corner (`pool_map=1`, `tex_events=1`, `tex_recent_ranges=1`, `tic_state=0`, 100 s) had 6 windows after
50 s: 49.9 fps in the mean, 18.30 ms a present (15.56 to 19.13). So:

| `pool_map=1` and | ms a present (mean) |
| --- | --- |
| nothing | 18.37 |
| `tic_state` | 18.51 |
| `tex_events`, `tex_recent_ranges` | 18.30 |
| all three | 16.36 |

Each one alone gives nothing against the pool map. Together they give about 2 ms a present, and 0.85 ms against
main. But each other `pool_map=1` side has a window or two as low as most windows of the full side (15.56, 16.82,
16.91 ms). The sides ran one after the other in one session, so a repeat of the full side is the test of this result.

On 2026-11-30 the user chose to turn on the four settings by default: `pool_map`, `tic_state`, `tex_events` and
`tex_recent_ranges`. No run checked the new defaults themselves. The full side above used the same values. Each
setting stays, so a run can still turn one off.

A default reaches only an `.ini` that does not list the setting. The `.ini` of the test copy lists each setting
with its value, so it keeps the four at 0. The runs of this plan give them on the command line.

### Step 4, slice 2: `fs_cold` (2026-11-30, built, not committed)

Slice 2 is items 5 and 6 of the design, behind the setting `fs_cold` (0 or 1, default 0, member
`fragment_cold_slots`).

- `fs_key` takes a fragment slot whose TIC state holds (`tic_holds`, the checks of slice 1 before the target and
  the take) from that state, with no resolve. The `TexRes` gets the Surf and the header words of the state, so the
  code that reads it after `fs_key` (the blend check, `predraw_choose`, `stage_set_`) needs no change. The bits of
  the key come from the same code (`fs_slot_bits`) on those words.
- A slot that samples a target of the draw, a split surface, and a program with a TXQ mask take the path of today.
- Item 6: other handles do not end the memo of `fs_key` (`g_fs_last`) or the kept resolve (`kr_handles_hold`) when
  each changed slot is cold, keys no bit, and is not a target of the draw.

The check run (all new settings on, `fs_cold=1`, `draw_state_check=1`) ended at 59 s, in the load, with no window in
play. In its last window, a present had 152 fragment slots from their TIC state, 0.00 different, 83 of 122 fragment
keys with each slot so, and 25 memo ends kept for cold handles (23 of them of the kept resolve). No warning, and 0
draws that came out other in 5 windows. A check in play and an A/B pair against `fs_cold=0` are still to come.

The first pair (all new settings on, `draw_timing=1`) ended at 49 s and 51 s, with one window a side that started in
the load. So it does not compare. In those windows, with `fs_cold=1`, `fs_key` fell from 471 to 344 ns a draw, the
entry's find and check from 804 to 624 ns, and the stage sets from 1,348 to 979 ns. But the on window resolved
twice as many draws in full (2.88 M against 1.49 M), and its renderer thread took 19.13 ms against 15.20 ms. In
play, 14,549 fragment slots a present came from their TIC state. The work stopped here on 2026-11-30.

Why the cold slots save nothing alone is not known. Possible causes, in the order to probe:

- The checks of a state cost about what they save. When a global stamp moves, the state reads the address sums of
  the TIC's ranges, or the 64 bytes of headers and one `vk_tex_recheck`.
- The hot slots (717 a present, 521 not kept by the memo) and the states made again take the full path, and without
  `tex_events` each of their memo hits runs `vk_tex_recheck`.
- `tic_state` turns on the bumps of the targets (`vk_tex_events_on`). They cost 118 ns against 76 ns of commits after
  a draw.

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

The longer pair (one save, the same route, 100 s a side, five windows of 600 presents in play after 45 s each):

| Side | fps (mean of 5) | Renderer thread, ms a present (mean, range) | Memo lookups a window |
| --- | --- | --- | --- |
| off | 52.4 | 17.49 (16.16 to 18.16) | 1,120,000 to 1,268,000 |
| on | 50.7 | 18.30 (17.45 to 19.01) | 895,000 |

With the setting on, about 340,000 entries a window held over a GPU write elsewhere, and 400 to 1,600 were dropped
by a write to their own ranges. The memo lookups fell by 28%, about 600 a present. At 420 ns each that is about
0.25 ms a present, which is less than the spread of the windows on one side. The renderer thread came out 0.8 ms
slower, within that spread. So the pair shows no gain, and the setting stays off.

- 1,490 memo lookups a present remain. Two ways and the range check removed less than a third of the misses, not the
  91% that step 0e counted for those causes. The causes of the misses that remain are not measured.
- A cut of the memo hit itself (the recheck, 212 ns) or the design below removes more than this step can.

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

### What the shadow run of the texture events measured (2026-11-30)

One run with `tex_events_shadow=1` and `pool_map=0`, on the same save and route. The run ended at 45 s, so the
data comes from the window at 45 s (600 presents in play, 37.6 fps with the shadow's own cost):

| A kept texture at its check | A present |
| --- | --- |
| The events claimed it current | 1,463.7 |
| of which: the check changed it (missed events) | 0.00 |
| Not claimed: the check changed it | 0.0 |
| Not claimed: the check found it the same (a needless check) | 228.1 |
| No generations to tell: too many granules | 80.8 |
| No generations to tell: the first check of the memo's way | 18.6 |

The window before it (at 29 s) had the same shape: 736 claimed, 0 missed, 113 needless and 62 with no answer. So:

- The events claim 82% of the checks, and no claim was wrong. No check in the window found a change.
- 13% are needless: a generation over the texture's memory moved, but its texels did not. The granules are larger
  than the writes.
- 6% have no answer, mostly textures over more granules than the read takes.

### The design: writers mark the surfaces

The shadow reads the generations at the draw (`tex_texel_gens` walks the runs of the texture's memory), so it costs
more than it saves. The design moves the work to the writers:

1. **An index from memory to surfaces.** The surface table finds a surface by its first address only (`hkey`). A
   second index holds each surface's whole range, for example a list for each 2 MB region of GPU addresses. It
   changes when a surface is made or freed.
2. **A generation for each surface (`Surf.ev_gen`).** Each writer moves the generation of each surface that its
   range touches, through the index:
   - the GPU's writes, where `gpu_mem` publishes them;
   - the CPU's writes, where the runtime takes the pages of a write tracking epoch (once for each epoch, not at a
     draw);
   - the results added (`g_pend_any`) and the writes in place;
   - a target drawn or taken over the surface (`wgen`, `takes`).

   The cost is at the writes, and it does not grow with the draws.
3. **The draw compares.** A memo hit compares the generation that it kept with `t->ev_gen` and the bucket's
   surface epoch. If they are the same, the hit gives the texture with no recheck, no header check and no pending
   check (318 of its 419 ns). Only a moved generation runs the full check.
4. **The headers.** A write to a TIC or TSC page moves the generation of the pool through the same index. The pool
   map already drops its records on such a write (`vk_pool_gpu_gen`).
5. **The TIC follows.** The pool map's record keeps the `ev_gen` of its surface. A slot whose record and surface
   agree is cold (A and B): no resolve, no view, no sampler.

The gate is the same as for each step: a setting (`texture_events`, 0 or 1) while it is measured, and with
`draw_state_check=1`, the full check runs too and the two answers are compared. The gain to expect is the memo
hit's checks for the 1,490 lookups a present that remain (about 0.47 ms), and the recheck of each `TexRecent` hit
that the global stamps now drop. More comes after, when A and B use the marks.

The risk is a writer that the index does not see: a write through a path that neither `gpu_mem` nor the write
tracking publishes. `draw_state_check` names each claim that the full check contradicts, as the shadow did.

### Step 2: `tex_events` (2026-11-30)

The setting `tex_events` (0 off, 1 on, default 0) is the pull form of the design: at a memo hit,
`tex_recheck_judged` reads the generations by address of the texture (`tex_texel_gens`). If they did not move since
the last check, the hit gives the texture with no `vk_tex_recheck`. The writers bump the generations of targets and
surfaces when either `tex_events` or `tex_events_shadow` is on.

The check run (`tex_events=1`, `draw_state_check=1`, 100 s) checked each claim in full too. The windows had 1,160 to
20,800 claims a present (`draw_state_check` stops the hits of `TexRecent`, so more go to the memo), and 0 were wrong.
"Too many granules" (34 to 1,204 a present) are the textures that no generation covers.

The first A/B pair ended early (38 s off, 32 s on). Each side has one window in play, and the window of the on side
starts in the load. So it does not compare: 53.5 fps and 14.31 ms off, 49.5 fps and 15.48 ms on.

The full pair (one save, the same route, 100 s a side, the windows in play after 40 s):

| Side | Windows | fps (mean) | Renderer thread, ms a present (mean, range) | Memo lookups a window |
| --- | --- | --- | --- | --- |
| off | 7 | 52.3 | 17.33 (15.65 to 18.96) | 1,114,000 to 1,265,000 |
| on | 4 | 38.1 | 24.70 (22.47 to 25.54) | 1,107,000 to 1,253,000 |

The pull form costs about 7.4 ms a present, so it stays off. The shadow run (37.6 fps) had the same cost, and the
shadow skips no check. So the cost is the generations themselves: the read of `tex_texel_gens` at about 2,000 memo
hits a present (the CPU runs of the texture and a sum over its granules), or the bumps of the GPU writes through the
watch (`tex_events_gva`), or both. The cost is not measured by part.

So:

- The events are correct (0 wrong claims in all runs), but a read at the draw costs far more than the check that it
  replaces. Step 3 (the writers push to the surfaces, and a draw compares one number) is the form to build, not a
  faster pull.
- Before step 3, a probe times the bumps on the writers' side and the read on the draw's side. If the bumps of the
  GPU watch cost most of the 7.4 ms, step 3 must bump less often, for example once for each surface and submission
  in place of each write.

The probe (not committed) ran with `tex_events=1`, 100 s. Three windows of 600 presents at 34.6 to 35.6 fps, with
the renderer thread at 27.5 to 28.3 ms a present, had:

| Part, a present | Count | ns each | ms a present |
| --- | --- | --- | --- |
| The bumps of the GPU watch (`tex_events_gva`) | 1,290 | 25 | 0.03 |
| The read of `tex_texel_gens`, whole | 1,860 | 366 | 0.68 |
| of which: the generations by GPU address | 1,860 | 32 | |
| of which: the runs and host pointers | 1,780 | 76 | |
| of which: `vk_ww_take` | 1,780 | 154 | |
| of which: `vk_ww_gen` | 1,780 | 26 | |

So the read and the watch's bumps are about 0.7 ms (with the probe's clock), not the 7.4 to 10 ms that the setting
costs. The write scans were the same on both sides of the pair (1,000 leaves a present, 2.7 ms on the scanner). With
the setting on, the renderer thread ran 12% more records a present (8,391 against 7,502), and it took 50% more
time. The cause is not found. Parts that the probe did not time:

- the bumps of each target's whole range at each draw or copy into it (`vk_rt_drawn`, `vk_surf_wrote`, about 32
  atomic adds for an 8 MB target);
- the watch on the front end, which runs `gmmu_aliases` for each write by guest address under the publish lock
  (`g_wlk`);
- the work that a claim moves: a claim skips `tex_check`, so it does not set `q_present`, and the next `TexRecent`
  hit of the texture runs `vk_tex_recheck` again.

The next probe runs `draw_timing=1` on both sides to find which phase of the renderer thread grows, and times the
target bumps.

The pair with `draw_timing=1` found the cause. With `tex_events=1`, "the commits after it" (the end of a draw's
record) grew from 71 to 1,488 ns a draw. There, `vk_rt_drawn` and `vk_surf_wrote` bumped the whole range of each
target at each draw into it: 41,676 bumps a present of 57.8 granules each, at 248 ns, 10.3 ms a present.

The fix (`ev_bump` in `surface.c`): a bump that comes after the target's last bump, with no read of the generations
between them, changes nothing that a reader can see. The last bump is still newer than each sum that a reader kept.
So `addr_gens_read` counts the reads of its space (`addr_gens_reads`), and a target bumps again only when the count
moved since its last bump. The run with the fix (`tex_events=1`, `draw_timing=1`, 100 s), against the off side of
the pair, in the windows after 38 s:

| Side | Windows | fps (mean) | Renderer thread, ms a present (mean, range) | Target bumps a present | Commits after a draw |
| --- | --- | --- | --- | --- | --- |
| off | 8 | 50.4 | 17.95 (14.68 to 19.51) | | 71 ns |
| on, with the fix | 7 | 52.7 | 16.98 (15.28 to 18.04) | 3,000 at 237 ns (0.71 ms) | 340 ns |

The events claimed 1,400 to 1,430 kept textures a present current, with 0 missed. The on side is 1 ms faster in the
mean, but the ranges of the two sides overlap. The bumps that remain (0.71 ms) and the reads (0.68 ms) cost about as
much as the checks that the claims skip. So step 3 still matters: a target that marks its surfaces once for each
pass, and a draw that compares one number, remove both.

The check run of the fix (`tex_events=1`, `draw_state_check=1`, 100 s) checked each claim in full too. In all 13
windows, 0.00 claims a present were wrong, with 87 to 6,928 claims a present (a sum of 11,481 over the windows).
No warning named a claim that a check contradicted.

### Step 3a: read marks for each region (2026-11-30)

The count of `ev_bump` is global. A read of any texture lets each target bump again. So step 3a keeps a mark for
each 2 MiB region of a space (`mark` in `addr_gens.c`, 4096 regions that wrap). `addr_gens_read` stores its read
count into the mark of each region of its range. `addr_gens_read_since` tells if a read of the range came after a
given count. A range of more than 64 regions answers yes. A target bumps again only when a read touched its own
range since its last bump. This is the first part of step 3. It changes no setting, because it only cuts bumps that
no reader could see.

The check run (`tex_events=1`, `tex_recent_ranges=1`, `draw_state_check=1`, 100 s) passed. In 6 windows, 0.00
claims a present were wrong. In 5 windows, 0 draws came out other. No warning was in the log.

The pair (100 s a side, `draw_timing=1`; the on side has `tex_events=1` and `tex_recent_ranges=1`), in the windows
after 38 s:

| Side | Windows | fps | Renderer thread, ms a present | Commits after a draw | Lookups through the memo |
| --- | --- | --- | --- | --- | --- |
| off | 2 | 52.1, 49.9 | 18.17, 16.58 | 70 to 71 ns | 1,126,605 |
| on, step 3a | 2 | 52.4, 49.2 | 16.89, 19.37 | 100 ns | 902,445 |

The commits after a draw fell from 340 ns (with the fix of step 2) to 100 ns. That is 30 ns a draw above the off
side, so most target bumps are gone. The on side did 20 % fewer lookups through the memo. The fps result is not
conclusive, because each side has only 2 windows and their ranges overlap. The reads (0.68 ms in step 2) remain.
The full step 3 (a mark for each pass, and one compare in the draw) removes them.

### Step 3b: the CPU part of the read once for each epoch (2026-11-30, not kept)

The probe of step 2 split the read of 366 ns: the take of the write tracking (154 ns) and the walk of the runs
(76 ns) are 230 ns of it. The reads of the generations are only about 60 ns. So an index from memory to surfaces
(the full design of step 3) can save at most about 60 ns a read more than a cut of the CPU part, and it needs locks
between the writers' threads and the renderer thread. Step 3b tried the cut of the CPU part first.

The setting `tex_event_epochs` (0 or 1) keeps, for each memo, the host run of the texture and the fact that the
write tracking took it in. A read uses them while the write epoch (`vk_ww_epoch`) and the GPU's page table
(`gmmu_changes`) did not change, and the tracking has no change noted and no alias (`vk_ww_quiet`). Then the read is
the three generations only.

The check run (all new settings at 1, `draw_state_check=1`, 100 s) passed: 0.00 wrong claims a present in all
windows, and 0 draws that came out other in 9 windows. There, 94 % of the reads used the kept part, because
`draw_state_check` sends each lookup to the memo.

In the pair, the on side ended at 58 s (a normal exit, with 2 windows in play), so its fps does not compare. Its
counters tell enough. In play, a present had only 237 to 302 reads with the kept part, and 762 to 964 that walked.
The write tracking moves 3 epochs a present, and most kept textures are read about once in an epoch. So the cut
saves about 300 × 230 ns, about 0.07 ms a present. That is far below the spread of a pair.

So:

- The CPU part of the read is a cost for each epoch, not for each draw. A cache inside the epoch cannot remove it.
- The full step 3 has the same limit: a writer that marks the surfaces must still learn of the CPU's writes, and the
  write tracking learns of them only at the take of each epoch. The writers can mark the GPU side, but the CPU side
  stays a take for each texture and epoch, unless the scanner marks the surfaces when it scans a leaf.
- The step 3b code is not kept. The next cut of this path is the scanner side: the scanner (`ww_scanner`) bumps the
  generations of the pages that it finds written, so a draw needs no take for a range whose leaves the scanner
  already took in. This needs a probe first: how many of the 154 ns are the settled check
  (`vk_ww_settled`, with `mem_alias_clear` and `vk_uma_import_in`) and how many are a real scan.

### What the probe of the take measured (2026-11-30)

The probe (not committed, `tex_events=1`, `tex_recent_ranges=1`, 100 s) timed each part of the take on the texture
path. The windows in play (49.6 to 51.4 fps) had, a present:

| Part | Count a present | ns each | ms a present |
| --- | --- | --- | --- |
| The takes of a texture's runs | 1,255 | | |
| of which: the settled check (atomics, aliases, imports, leaves) | 1,255 | about 18 to 20 for each of 4 parts | |
| of which: not settled, so a real take (`ww_take`) | 167 | 1,100 to 1,400 | 0.18 to 0.23 |

Each part of the settled check costs about the same as the probe's clock (`plat_ns`, about 18 ns), so the check
itself costs a few ns. No range failed on the atomics, the aliases or the imports. Each range that was not settled
had a leaf (1.28 leaves a range) that the scanner had not taken in for the epoch yet. So the take that step 2
measured (154 ns in the mean) is almost all 167 real takes a present, at about 1.2 µs each: about 0.2 ms a present.

So:

- The draw does scans that the scanner thread did not do yet. A scanner that takes in the leaves of the kept
  textures first, at the start of an epoch, moves about 0.2 ms a present off the renderer thread. That is about
  1 % of the renderer thread's 17.5 ms.
- The texture check path has little left to cut. Its whole read is about 0.5 ms a present, and the claims of step 2
  already skip about 0.3 ms of rechecks. Step 3 (an index from memory to surfaces) and the scanner order can save at
  most about 0.3 ms together.
- The larger gains are in step 4 (A and B: no resolve, view or sampler for a cold slot) and after it. The plan goes
  to step 4 next. The scanner order stays as a small item for later.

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

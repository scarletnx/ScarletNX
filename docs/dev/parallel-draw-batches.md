# Parallel draw batches (design, not built)

## Index

* [The problem](#the-problem)
* [Prior art](#prior-art)
* [Two forms](#two-forms)
  * [Form A: lookups serial, encoding on workers (the Ryujinx and Eden split)](#form-a-lookups-serial-encoding-on-workers-the-ryujinx-and-eden-split)
  * [Form B: whole batches on workers](#form-b-whole-batches-on-workers)
* [Form B in detail](#form-b-in-detail)
  * [Batches](#batches)
  * [Workers and the order](#workers-and-the-order)
  * [The state each thread owns](#the-state-each-thread-owns)
  * [Shared caches](#shared-caches)
  * [Batches that depend on others](#batches-that-depend-on-others)
* [Gain](#gain)
* [Build steps, each with a gate](#build-steps-each-with-a-gate)
* [Risks](#risks)
* [Built so far (uncommitted)](#built-so-far-uncommitted)
  * [Shared calls of a batch's draws (measured)](#shared-calls-of-a-batchs-draws-measured)
  * [The buffer cache's hit path (mapped)](#the-buffer-caches-hit-path-mapped)
* [Barriers at the splice: predict and check](#barriers-at-the-splice-predict-and-check)
  * [The deferral, one funnel](#the-deferral-one-funnel)
  * [Rewrite progress (serial batches, the picture right after each)](#rewrite-progress-serial-batches-the-picture-right-after-each)
  * [Split runs (`draw_batches` at 2): what the validation runs showed](#split-runs-draw_batches-at-2-what-the-validation-runs-showed)
  * [Split runs: the measured cost (one build, one scene of about 6,860 draws a present)](#split-runs-the-measured-cost-one-build-one-scene-of-about-6860-draws-a-present)
  * [Split runs: the renderer thread is the limit of this scene](#split-runs-the-renderer-thread-is-the-limit-of-this-scene)
  * [Split runs: the changes that made the split gain](#split-runs-the-changes-that-made-the-split-gain)
  * [Split runs: fewer takes of the share lock](#split-runs-fewer-takes-of-the-share-lock)
  * [The search for a scene that the renderer thread limits](#the-search-for-a-scene-that-the-renderer-thread-limits)
  * [A scene that the renderer thread limits: game-0f645a44 (2026-11-29)](#a-scene-that-the-renderer-thread-limits-game-0f645a44-2026-11-29)
  * [The ceiling of a split with no waits (2026-11-29)](#the-ceiling-of-a-split-with-no-waits-2026-11-29)
  * [The second round of cuts to a draw's setup (2026-11-29)](#the-second-round-of-cuts-to-a-draws-setup-2026-11-29)
* [Split runs: who owns the state of a draw (design)](#split-runs-who-owns-the-state-of-a-draw-design)
  * [What a draw shares today](#what-a-draw-shares-today)
  * [Two faults of order](#two-faults-of-order)
  * [The design: journals applied at the join](#the-design-journals-applied-at-the-join)
  * [Split points with no dependency](#split-points-with-no-dependency)
  * [Build steps](#build-steps)
  * [Where the build stands](#where-the-build-stands)

Status: a design for review. Nothing here is built. The numbers come from one game's open world on Windows (RTX 4090,
`gpu_split=2`, fps unlocked), from probes in the uncommitted work of `parallel-draw-prep.md` and `draw-fast-path.md`.

## The problem

The renderer thread sets the frame rate. It runs about 11,800 records a present in about 11 ms. The draws take 10.1 ms
of that: about 6,840 a present at about 1.47 us each. Records that are not draws take about 1.3 ms, constant buffer
writes 0.5 ms of it. The path around a draw (the record's state, `vk_lock`, the call) takes about 100 ns of a draw.

`render_draw_main` takes about 1.37 us a draw, in many steps:

| Phase | ns a draw |
| --- | --- |
| The resolve (draw table, targets, fragment key, textures, pipeline key) | 360 |
| Vertex buffers | 133 |
| Storage | 87 |
| Stage sets: constants 96, storage 19, textures 33, images and the set 43, two a draw | 414 |
| Indices and the pass | 117 |
| Binds 68, vertex input and dynamic state 96, push constants 42, the draw 19, commits 30 | 255 |

Six small changes measured no gain, and part D (buffers by address, device-generated commands, textures on the GPU)
measured or estimated 2% to 4% net. The per-draw work stays. The only change that removes the bottleneck is to set up
draws on more than one thread.

A per-draw pipeline (`draw_prep`, two threads in lock step) lost 15%: a hand-off and a wait at each draw (about 400 ns),
and the memos' cache lines that moved between two cores (the renderer's own draws got about twice as slow).

## Prior art

No emulator that we know sets up the draws of one frame on more than one thread (a review of Ryujinx, Eden and the yuzu
family, Cemu, Dolphin, Citra, RPCS3 and PCSX2):

- Ryujinx (`Ryujinx.Graphics.GAL/Multithreading/ThreadedRenderer.cs`, MIT upstream): the GPU thread sets up the draws.
  A backend thread makes the Vulkan calls from a ring of fixed-size commands. A resource gets a handle at once and its
  object later ("handle first, resource later"). A wake-up goes only at a ring's change from empty.
- Eden and yuzu (`vk_scheduler.cpp`, GPL-3.0-or-later and GPL-2.0-or-later): the GPU thread sets up the draws and records
  lambdas into command chunks. One worker runs the chunks in order. `PrepareDraw` locks the buffer and texture caches
  against the CPU threads, not for setup on more than one thread. ASTC decodes and pipeline compiles go to workers.
- Cemu (MPL-2.0): one thread does the command processor, the setup and the recording. Only pipeline compiles go to
  other threads. No secondary command buffers.
- PCSX2's software renderer (GPL-3.0-or-later) divides a frame by screen bands: each worker sees all draws in order and
  owns its bands. It divides pixels, not draws.

So the design below has no prior art. Two ideas apply: deferred commands in order (yuzu's chunks, our record ring), and
generation stamps to check work done out of order (as `vk_submit_number()` already does in a draw's setup).

## Two forms

### Form A: lookups serial, encoding on workers (the Ryujinx and Eden split)

The renderer thread does each batch's lookups (phase 1): the memos, the surface table, the texture and buffer caches,
the pipeline, the staging copies. Workers do phase 2: the hashes, the descriptor writes, the binds and dynamic state,
the push constants and the record into a list of their own.

Phase 2 is about the images and sets (86 ns), the binds and record (255 ns) and part of the constants: about 25% of a
draw. That is the ceiling of form A, the same share that the per-draw pipeline overlapped. Not recommended as the
target. It is the safe first step of form B.

### Form B: whole batches on workers

A worker sets up whole draws: the resolve, the lookups and the encoding. The renderer thread forms the batches, keeps
their order, and does what a worker must not do. This form can remove the bottleneck. It needs caches that more than one
thread can use.

## Form B in detail

### Batches

The renderer thread cuts the records into batches. A batch ends at a new pass and at a record that is not a draw,
except constant buffer writes, which stay inside it in their order. Measured over 600 presents: 480,000 batches, 8.6
draws each, 88% of the draws in batches of 16 or more. A batch of fewer than 16 draws (12% of the draws) runs on the
renderer thread, as today.

### Workers and the order

- A pool of workers (2 or 3), each with a single-producer ring of batches and a slot for each batch's result. A
  worker wakes once for each batch.
- A worker writes its batch's commands into a command list of its own, in the format of the record ring
  (`record.c`). The recording thread replays the lists in batch order. No secondary command buffers.
- The commits of a batch (targets written, results added, images, queries, transform feedback) go to the renderer
  thread with the list, which applies them in batch order.

### The state each thread owns

- Per worker: the per-draw memos (`g_draw.last`, `g_targets`, `g_fs_last`, `g_tex_recent`, `g_dyn`, the stage-set
  caches `g_cb_windows`, `g_storage_recent`, `g_table_words`, `g_dset`), a staging arena, the command list, the
  statistics. A batch starts with the memos of the last batch the worker ran. The draws of one pass are mostly the
  same state, so the memos stay warm on that core.
- Shared, read on the hit path by all: the draw table (`g_draw.e`), the surface table and the surfaces, the texture
  memo (`g_tex_memo`), the buffer cache, the pipeline cache, the descriptor set cache. Today none of these has a lock
  of its own: `vk_lock` guards them all (`texture.c`, `surface.c` and `descriptors.c` take no lock of their own).
- Renderer thread only: submits, landings of results, waits for the GPU, presents, the records that are not draws,
  render pass begins and ends.

### Shared caches

43% of the draws are in batches with a miss of the draw table, the targets or the texture cache. So a worker must handle
misses, not only hits. Each shared cache gets a rule:

1. Reads on the hit path without a lock: entries that are written whole and published with a release store (a
   generation word last), and entries freed only when no batch of an older generation runs (epoch reclamation, as the
   frames in flight already keep descriptor sets and views alive).
2. Misses under a lock of that cache. A miss that needs the GPU (an upload, a reload of a target, a decode) records
   its copy into the worker's list, before the draw, as the commands of an upload do today.
3. A miss that needs a submit, a wait or a landing stops the batch. The renderer thread runs the rest of the batch.

The LRU lists and the statistics become per worker, merged at a present.

### Batches that depend on others

19% of the draws are in batches that sample a target that an earlier batch of the present wrote. The command order of
the replay keeps the GPU's order correct. The CPU's view must also be correct: a texture memo that checks a target's
`wgen`, a copy of a target that a draw samples, the layout and the barriers.

- Each batch notes the surfaces it samples and writes, with the generation it saw.
- Before the renderer thread replays a batch's list, it compares those with the commits of the earlier batches. A
  mismatch discards the batch's list, and the renderer thread sets the batch up again, in order.
- A batch that is known to depend on an earlier one (the same pass's targets sampled, a pass that follows a target's
  pass) waits for it instead of running at the same time.

## Gain

With 81% of the draws in batches that depend on no earlier batch, two to three workers, and the shared caches' cost
unknown: the renderer thread's 10 to 11 ms a present could go to about 4 to 6 ms. The frame then waits for the next
limit: the front end at about 4 ms a present, or the recording thread at about 2.4 ms, or the GPU. This estimate holds
only if the hit paths stay free of locks and the memos stay on their worker's core.

## Build steps, each with a gate

1. Measure what form A would leave serial: a timer around the lookups of each phase. Gate: if the lookups are more
   than about 75% of a draw, form A can't pass about 25%, and only form B is worth building. Measured (all timers on,
   about 1,460 ns a draw): the lookups are about 910 ns (62%): the resolve 386, vertex buffers 138, storage 94,
   `cb_get` 104, the texture lookups 33, the stage sets' storage 38, the indices about 94, the pass's begin 21. The
   encoding is about 510 ns (35%): the binds and record 263, `desc_set_cached` 56, the constants' windows and writes
   about 90, the textures' descriptors and target checks about 51, the images and the rest of the set about 50. The
   gate passes: form A's ceiling is about a third of a draw, less the copy of each draw's lookups to its worker.
2. One worker, form A: the encoding of whole batches into a list, the replay in order. Gate: lists equal to the
   renderer's own (a check mode, as `draw_state_check`), and no loss against today.
3. The per-worker state: the memos, the staging arena, the statistics, moved out of globals into a context that each
   draw gets (today they are globals of `render.c`).
4. The shared caches, one at a time, with their rules and a stress test in `tests/`: the draw table, the surface table,
   the texture memo, the buffer cache, the descriptor set cache, the pipeline cache.
5. Form B with one worker, then two and three. Gate at each: `draw_state_check=1` reports no difference, and an A/B
   of at least three runs of 100 s a side shows the renderer thread's time a present.
6. The dependency check, and the stats line: batches given, run, discarded and set up again.

## Risks

1. The size: `render.c` is about 8,300 lines of code written for one thread, with its state in globals, and the
   callees in `surface.c`, `texture.c`, `buffer.c` and `pipeline.c` rely on `vk_lock`. Step 3 alone touches most of it.
2. Locks on the hit path, or cache lines shared by the workers, can take what the threads give, as the per-draw
   pipeline showed. Each shared cache needs a measurement under two workers.
3. A dependency that the check misses gives a wrong frame, not a crash: a stale texture over a target, a missing
   barrier. The check mode must compare each batch with a serial setup.
4. A small CPU: the workers compete with the game's threads. The setting must choose by measurement, as `gpu_split=2`
   does.

## Built so far (uncommitted)

- Step 3, the per-thread state: the per-draw memos of `render.c` (the draw table, the targets, the fragment key, the
  recent textures, the texture memo, the constant buffer memos and windows, the storage and set caches, the index and
  quad buffers, the per-draw block, and the command buffer's bind state `g_dyn`) hold an entry for each slot
  (`RC_SLOTS`), which a thread takes by `t_rc`. The functions that forget them clear every slot. Cost, three runs of 100
  s a side with a shader cache for each build: the renderer thread 11.54 ms a present at 79.2 fps without, 11.79 ms at
  77.2 fps with (about 2%).
- The command lists (`record.c`, `VkRecList`): a thread's packets go to its list, and `vk_rec_list_splice` puts a list
  into the ring. Each thread has its own batch of barriers and its own draw tags. Descriptor set ids come from an
  atomic count. A command that works on the ring itself (a command buffer's begin, a submit, a drain) first puts the
  thread's list into the ring.
- Batches in turn (`draw_batches` at 1): after a draw, the draw records that follow it go to the worker thread
  (`prep.c`), which sets them up into its list with slot 1 and its own copies of the draw state
  (`gpu_ds_batch_draw`), while the renderer thread waits. The renderer thread then splices the list and passes over
  those draws (`gpu_ds_batch_done`). The picture is right. A first run showed wrong draws: both threads record into one
  command buffer, so the bind state of the slot that did not record last was stale. Each side now binds everything
  again after the other recorded. Speed: 72 fps, the renderer thread 12.6 to 13.7 ms a present, slower than without (as
  expected: the renderer thread waits for each batch).

Next is step 4: the shared state that a batch and the renderer thread would touch at the same time. Besides the caches
above, that is the render pass (`g_rp`), the surfaces' layouts and write counts, the staging ring, the buffer cache, the
queries, the statistics, and the descriptor pools' counts.

### Shared calls of a batch's draws (measured)

A probe counted the calls of shared functions from the worker's draws in serial batches (600 presents, 155,000
batches of about 20 draws, 3.14 million draws, 76% of all draws). For each draw in a batch: the buffer cache about 14
calls (`vk_buf_prefetch` 11.8, `vk_buf_get_input` 2.3, `vk_buf_draw_prepare` 0.24), the surfaces about 7
(`vk_surf_touch` 2.2, `vk_rt_note_read` 2.2, `vk_surf_wrote` 1.5, `vk_surf_use` 1.0), the page order tracking 2.0
(`vk_pages_read`), the queries 1.0 (`vk_query_draw`), the staging ring 0.38 (`vk_stage_upload`), the texture checks,
views and samplers about 0.09, the pipelines and descriptor sets under 0.01.

So step 4 starts with the four structures that every draw uses: the buffer cache, the surfaces, the page tracking and
the queries. Each must take two threads at once, or keep a part for each thread that the renderer thread merges in
batch order (the page tracking and the queries record an order, and the surfaces' write counts and layouts decide
barriers and the texture memos' freshness).

### The buffer cache's hit path (mapped)

A map of `vk_buf_prefetch`, `vk_buf_get_input`, `vk_buf_get_uniform_at` and `vk_buf_draw_prepare` (`buffer.c`, with
`uma.c` and `pagespace.c`) found that a hit is not only a lookup. Where guest memory is read in place (the unified
memory hybrid, the default on a discrete GPU with resizable BAR on Windows), a hit also:

1. writes memos, counters and statistics of the last lookup (`g_buffer.got`, `g_buffer.lk`, `g_buf_kind`,
   `g_buf_sources`, `g_uma.memo`, `g_uma.rmemo`, `g_uma.hits`) and LRU stamps (`Vb.used`, the own buffers' list,
   `g_uma.imp[].used`);
2. records a barrier, and ends the render pass for it, where a page was written in place since the last barrier
   (`order` in `uma.c`, `order_use` in `pagespace.c`). That choice depends on the order of all writes and barriers
   before the draw;
3. takes `vk_lock` in `vk_release_pending` on the page cache's path, and where image or compute results wait, in
   `vk_gfx_image_read_need` and `vk_compute_mem_need`, which can land them.

So the buffer cache needs three things: a part for each thread for (1), a lock for each draw's buffer phase for the
entries and their LRU, and for (2) a change of where barriers are chosen. A worker notes the pages its batch reads and
writes, and the renderer thread chooses the barriers when it splices the batch, in batch order. The surfaces' layouts and
write counts choose barriers the same way. That change is the core of form B, and larger than the build steps above
said. Results land only on miss paths and in rare checks, so an asynchronous download of results does not change the
renderer thread's time in this scene (its waits are about 0.2 ms a present).

## Barriers at the splice: predict and check

The calls that choose barriers and passes by the order of all earlier work (`vk_surf_use`, `render_begin`, the unified
memory's `order`, the page cache's `order_use`) do not run on a worker. Each becomes a deferred call in the worker's
list (`vk_rec_defer`), which the renderer thread runs when it splices the list, at the call's place, with the state
of all earlier batches applied. Its barriers then go into the ring there, in batch order.

A worker's later draws in the batch read the state that those calls change (a surface's layout, stage and access).
So the worker keeps a view of its batch's changes (an overlay of the surfaces it used), and the readers ask the
overlay first (`vk_surf_layout` and the like).

A deferred call can also end the render pass (a barrier needs the pass ended), and the commands after it in the list
assume the pass the worker saw. Dropping the rest of a list is not safe: it can hold uploads that the CPU's caches
already count as done. So a deferred call corrects in place. It records the barriers that the real state needs at the
splice, and where that ended the pass, the splice opens the same pass again (with its loads) before the draws that
follow. For that, the worker records with each draw a deferred pass call with the draw's targets. A batch still ends
where the worker sees a new pass: it hands back the draws from there, and their uploads so far stay in the list. In
batches in turn (serial), the splice never corrects. In batches in parallel, a correction is a batch that depends on
an earlier one, and the checks of its sampled surfaces (above) decide whether it is set up again.

The steps: deferred calls in the lists, then `vk_surf_use` with the overlay and the check, then `render_begin` (a
batch ends at a new pass, and the worker hands back the draws from there), then the unified memory's and the page
cache's order.

### The deferral, one funnel

Every change of a surface's layout, stage and access in use goes through `vk_surf_use` (about 78 calls in 13 files:
the pass's begin, uploads, copies, the copies of targets, blits). The other writes set a surface to UNDEFINED where it
is made, loaded again, swapped or moved. So the deferral does not need the paths one by one:

1. On a worker, `vk_surf_use` changes the worker's overlay and defers the real call to the splice. The commands that
   follow it in the list (an upload's copy, the draw) stay after it, so the order holds.
2. The readers of a surface's layout, stage and access on the draw's path ask the overlay.
3. A surface made, loaded again, swapped or moved on a worker, and a new pass, stop the batch at that draw. The renderer
   thread sets up that draw and the rest. The commands that the worker recorded for it so far stay in the list.

Built so far: the deferred calls in the lists (`vk_rec_defer`, run by `vk_rec_list_splice`), not yet used.

### Rewrite progress (serial batches, the picture right after each)

1. Deferred calls in the lists (`vk_rec_defer`), run at the splice.
2. `vk_surf_use` on a worker: the worker's view of the surface (layout, stage, access), the pass ended where its
   prediction needs a barrier, the real use at the splice (`surf_use_splice`, which counts mispredictions: none in
   the runs). 24 readers of a surface's layout on the draw's path ask `vk_surf_layout`. A surface in the view is never
   made over, loaded again, moved, swapped or freed before the list's calls run (`vk_surf_before_reset`).
3. The pass state `g_rp` for each slot: a worker starts from the renderer thread's, and the renderer thread takes the
   worker's after the splice.
4. The buffer cache's lookup state for each thread (`t_lookup`: the last lookup, its kind and sources, the patch
   scratch, the staged map of a draw with nothing aliased). The unified memory's memos (`g_uma.memo`, `g_uma.rmemo`)
   and the descriptor set cache for each slot (`vk_render_slot`).

Left: the surfaces' other state that draws change (write counts `wgen`, `gw`, recency, discards, `pred_undefined`),
the buffer cache's entries and recency under a lock, the page tracking and the queries for each batch, the memory
order's barriers deferred with the same prediction, the staging ring and the statistics for each thread, then batches
in parallel with the check of the dependencies.

### Split runs (`draw_batches` at 2): what the validation runs showed

- The worker applies the records before its half (`gpu_ds_batch_apply`) while the renderer thread runs the same
  records. The draw queue frees a record when the renderer thread is done with it, so the front end could put new
  records over bytes that the worker still reads. The renderer thread now keeps those records in the queue from the
  split to the join (`gq_keep`, `gq_keep_end`).
- The validation layer reports `VUID-vkCmdBindVertexBuffers2-pStrides-06209` (stride 6, attribute extent 8) only in
  runs whose shader objects come from SPIR-V. This occurs in the first run after each build, because the binaries of
  the shader objects are not used then. The base build draws the same layouts: a 6-byte stream with an 8-byte
  attribute is valid, and `vkCmdBindVertexBuffers2` gets no strides. With no pipeline bound, the layer (SDK 1.4.341)
  takes the binding stride as dynamic and compares the stride of `vkCmdSetVertexInputEXT`. With binaries, it has no
  SPIR-V to reflect and skips the check. A split run with a warm cache shows no error of this kind. Compare
  validation runs only at the same cache state.

### Split runs: the measured cost (one build, one scene of about 6,860 draws a present)

| | The renderer thread a present | fps | Its own draws a present | ns a draw (resolve, setup, binds) |
| --- | --- | --- | --- | --- |
| `draw_batches` at 0 | 12.70 ms | 72.6 | 6,851 | 394, 874, 300 |
| `draw_batches` at 2 | 12.73 ms | 72.6 | 4,448 | 542, 1,303, 471 |

The worker draws about 2,400 draws a present, at about 2.1 µs each. But each draw that stays on the renderer thread
costs about 750 ns more, and that cancels the gain.

- The share lock: at first, 90,000 takes a present on each side, and each side waited 3.9 ms. The lock's cache line
  moves between the two cores at each take. One take for each group of calls, no lock for an atomic getter, no
  prefetch hint during a split, and a `vk_cmd` with no lock during a split brought it to 41,000 takes and 1.5 ms
  of wait on each side. That is still about 360 ns of each draw of the renderer thread.
- The rest of the 750 ns (about 390 ns) is not measured yet. The likely cause is shared data that both threads write
  in each draw: statistics counters, the recency stamps of cache entries, and per-slot arrays with small entries
  whose slots share a cache line.

To gain, a draw must not write a cache line that the other thread also writes. The hit paths of the buffer cache,
the surfaces and the unified memory tables must then read with no lock and write nothing that is shared. That is a
larger change than the steps so far.

### Split runs: the renderer thread is the limit of this scene

An earlier version of this section said that the guest's threads limit the depths scene of game-11ccd5f3. That was wrong. It read the
line "the GPU thread over the last 600 presents: busy", which is the front end's GPU thread (`gpu.c`,
`gpu_thread_busy_ns`). The renderer thread is the GPU renderer thread of `gpu_queue.c`, and its line is "the renderer
thread ran N records a present in X ms". In base, that is 11.5 to 12.4 ms of a 12.6 to 13.4 ms present (about 91%).
The guest's threads together ran about half of one core.

### Split runs: the changes that made the split gain

Each change was measured in base and split runs in turn, on the same build and the same route, with no other load.
The numbers are for the presents with about 4,900 KB of records (the same scene in each run).

| Build | Change | Base fps | Split fps | The renderer thread, base and split (ms a present) |
| --- | --- | --- | --- | --- |
| before | | 79 | 69 | 11.5, 13.4 |
| c3 | the share lock's counts on each side's own cache lines; the wrappers call through while no run is split; the worker's copies of the draw state taken by group | 74.3 to 74.9 | 76.0 to 79.9 | 12.2 to 12.5, 11.4 to 11.8 |
| c5 | the batch probe and the draw marks on the renderer thread alone; the worker's statistics counters apart, folded in at the join | 73.8 to 75.2 | 76.9 to 81.0 | 12.2 to 12.5, 11.4 |

(The first row came from an older build and from runs with the game read from another disk, so compare its two
columns only with each other.)

- The draw marks (`g_draw_marks`) were one array that both threads wrote. The worker's marks went into the renderer
  thread's steps: "to render_draw" showed 400 ns a draw that did not exist. With the marks on the renderer thread
  alone, it is 43 ns.
- The steps of a split on the renderer thread are small: the peeks 0.07 ms a present, the copies 0.05 ms, the kicks
  0.01 ms, the joins 0.39 ms.
- What remains: a draw on the renderer thread costs about 30% more in split runs than in base (resolve 467 ns
  against 373, setup 1,105 against 849, binds 381 against 280). The share lock explains about 160 ns of it (28,000
  takes and 0.7 ms of waits a present on each side). The rest is probably the shared caches that both threads read
  and write (the buffer cache, the surfaces, the page tables). The next step is to measure those with no lock.

### Split runs: fewer takes of the share lock

The scene and the presses are those of the table above. Each row is one or two runs of 180 s. The renderer thread's
time is from its busy line, "ran N records a present (K KB) in X ms", in runs at about 4,900 KB a present.

| Build | Mode | fps | Renderer thread, ms a present | Share lock takes a present, renderer thread |
| --- | --- | --- | --- | --- |
| c6: the commit of the split | base | 74.0 to 74.8 | 12.1 to 12.4 | |
| c7: `draw_timing=0` | base | 76.4 to 76.7 | 11.95 | |
| c7 | split | 81.6 to 81.7 | 11.16 | 28,086 |
| c8: the takes grouped | split | 83.5 to 83.7 | 10.9 | 22,211 |
| c9: the vertex and index memo | split | 84.0 to 87.1 | 10.5 to 10.8 | 19,666 to 19,750 |

- c7: the clock reads of the draw phases, the draw marks, the batch probe and the times of the share lock are now
  read only with the `draw_timing` setting (default 0). They cost about 3% in base.
- c8: the vertex streams of a draw and the miss path of `cb_get` (the pending checks and the staging upload) take
  the lock one time, not one time for each call. A call inside a held group does not set the label of the next take
  (`vk_share_lock`). Before this, the counts by function gave takes to the wrong function.
- c9: `vin_get` keeps the vertex and index lookups of each thread by address, with the rules of `cb_kept`. A hit
  takes no lock. 89% of the 16,300 lookups a present hit.
- With c9 the split is about 14% faster than c6 in base. A run of a main build in the same scene is not done yet.
- Prior art (from memory, not checked against the sources): Ryujinx and the yuzu family resolve the cache state on
  one thread. The yuzu family takes its cache locks one time for each draw, not for each lookup.
- What remains: `vk_surf_use` (3,700 takes a present, both sides) is the next largest. After the lock, the renderer
  thread spends about 4.7 ms a present in records that are not draws. The GPU time of this scene is not measured.

### The search for a scene that the renderer thread limits

Of the logs on this machine, only those of game-11ccd5f3 and of the Ounce game have the busy line. An older Ounce log (from a build of
another branch) showed the renderer thread busy 18.8 ms of a 19.3 ms present, at about 1,830 draws and 10 µs a draw.
This build gives 1.6 to 2.2 ms of busy time a present, at 1,260 to 1,730 draws, 1.1 µs a draw, and 59 to 77 fps.
So with this branch, neither game has a scene that the renderer thread limits. The split cannot gain in them.

The Ounce runs found a bug of this work. The ring's batch of barriers was made per thread for the worker's lists.
But with the split off, other threads also record into the ring, under `vk_lock`. A thread's batch then stayed
pending after another thread submitted its command buffer. It went into the ring later, into a command buffer that
was not recording (`VUID-vkCmdPipelineBarrier2-commandBuffer-recording`), and the driver crashed on the recording
thread. The ring has one batch again. Only a thread that records into a list batches apart, and `list_pause` puts
that batch into the list before the list goes into the ring.

### A scene that the renderer thread limits: game-0f645a44 (2026-11-29)

game-0f645a44's open world is such a scene. On main (ec3b86316), on an RX 9070 XT with RADV, uncapped, on the A/B
route of 160 s:

- `vk_gpu_profile=1` gives the GPU queue busy 2.9 ms of a 10.8 ms present (25 to 27% in all 15 windows). Of the
  idle time, 3.75 ms is the CPU still recording, 2.68 ms is the time after a submit before the GPU starts (25.4
  submissions, 23.4 of them `GPU idle`), and 1.47 ms is between frames.
- The renderer thread runs 3,448 records a present in 8.55 ms. Draw setup is 3,075 draws at 2.88 µs each.
- `perf` (cycles:u) puts 29% of the process in the renderer thread. In that thread, `render_draw_main` takes 14.7%
  (self), the pthread mutex calls 11.2%, and `stage_set_` 7.5%. The rest is a long tail. The mutex callers are
  `vk_lock` in `vkr_draw`, `mem_lock` in `mem_mapped_run` and the lock of `own_hash` in `range_owned`, which a draw
  takes again for each lookup.

The split loses here. `draw_batches` at 2 ran at 81.4 fps in two runs, against 91.1 and 92.8 with it off. It made 64
splits a present. The worker waited in `rdep_wait` 31.6 times a present, as its half sampled a target of the renderer
thread's half (the deferred passes sample targets that the frame drew a few passes before). The joins waited 2.72 ms
a present, and the renderer thread's time stayed at 9.07 ms.

A prototype that did not split again at a point (key: the running draw's targets and the run's length) where the
worker waited before brought the waits to 20.6 a present and the joins to 1.92 ms. It ran at 85.9 fps against 93.4
off. The dependencies do not repeat at a point from frame to frame.

A worker's half that ends at the draw that reads a target of the other half gains nothing over `rdep_wait`: the
worker's draws before that one already run beside the other half, and the rest run after it either way. So in a
scene with dependencies this dense, the split gains only with the check of
[Split points with no dependency](#split-points-with-no-dependency) before the kick, which needs the second half's
texture headers resolved first. Form A (lookups in order, the encoding on workers) gives little here: the Vulkan
recorder thread already encodes the commands (6% of the process in `perf`), so the renderer thread's 8.5 ms a
present are the lookups and the setup themselves.

A second prototype predicted the dependency by program: where the worker waited, it kept the sampled target's range
under the fragment program's address (two ranges a program), and a later worker's half ended before a draw whose
program had sampled a target of the other half (a cut). No rollback is needed for that: the worker has recorded
nothing of the draw, the renderer thread applies each record to its own copy anyway, and the join skips only the
records the worker took (`gpu_ds_batch_done`). It cut 70% of the splits and gave back about 1,700 records a present,
but the waits rose to 55 and 63 a present, as the renderer thread split the rest again and the new halves met other
targets. It ran at 80.8 and 75.7 fps against 88.3 and 83.2 off. In this game, most draws of a run sample a target
that the run drew a few draws before (a chain of post passes), so no split point inside a run is free of them.
The lever left for this scene is the cost of each draw's setup on the renderer thread: the locks it takes again at
each lookup (11% of the thread), and the tail in `render_draw_main` and `stage_set_`.

What that setup costs, and what did not cut it (same route, main and the branch of `1f5cd9bf6` and `a5ea9b143`):

- `draw_timing=1`: about 2,700 ns a draw. Resolve 735 to 860, the stage sets 860 to 970 (2 a draw: `cb_get` 270,
  `desc_set_cached` 150 to 180), vertex buffers 200 to 250, indices and the pass 160 to 190, binds and record 340 to
  370.
- `perf` with DWARF stacks, inclusive in the renderer thread: `render_draw_main` 48% (13% its own), `stage_set_` 18%,
  `tex_resolve` 12% (the memo's checks 10%), `buf_get_` 10%, `vk_uma_read` 8%, `cb_get` 7%, `fs_key` 6%,
  `draw_find` 4%. The hottest source line holds 0.33% of the samples: the cost is spread over the whole path.
- `draw_prep` at 1 takes ahead 1.7% of the draws, doubles the resolve on the renderer thread (about 1,560 ns) and adds a
  join of about 490 ns a draw. It ran at 79.4 and 55.2 fps against 84.4 and 72.2 off.
- A skip of `stage_set_` for a draw whose inputs repeat the draw before it covers little: `DS_BIND`'s generation
  equals the last draw's in 7% of the draws, as each draw binds the constant buffers of its own object. With all the
  groups but `DS_INLINE` equal and `PrepStamps` unchanged, 4.3% of the draws. The log's "same pipeline and sets"
  (56% of the draws) counts sets that come out equal from inputs that changed.
- `cb_get` misses a third of its lookups. With 8,192 entries by address in place of 1,024, the misses only move
  from "another address" to "another epoch" (the last frame's entries), and 2.3% of those still have a buffer of
  their own: the rest were bound for a submission. A cut there needs constant buffer bindings that last across
  frames, under the write tracking.
- The worker's waits in `tex_resolve` (draw_batches=2, 37 a present): 90% for a texture of its own over a target's
  memory, which takes the target's pixels (texture.c `tex_take_drawn`), and 10% for the target itself. Deferring
  layouts to the splice, as the journal does, leaves the 90%: what a take copies depends on the target's state after
  the other half drew it. A split that does not wait needs the worker to record the take before that, from the state
  the target will have, or textures that are the target's image (docs/dev/one-image.md).

Two other results of the same route:

- With no `shader_generation` step at the NVN barriers that invalidate shaders, 575,000 failed checks of kept draws a
  window go away, but the frame rate stays the same (92.8 and 93.3 against 94.6 and 90.7). That check costs nothing
  that the frame rate shows.
- `nvn2vk` (MIT) splits its recordings each 512 draws and 2 ms, and keeps uniform updates in the pass. ScarletNX
  already submits 25 times a present and keeps uniform updates in the pass. So neither is the gap here.

### The ceiling of a split with no waits (2026-11-29)

Two designs could take away the worker's waits in `rdep_wait`: a take recorded by the worker before the other half
draws the target, from the state the target will have then, or textures that are the target's image (`one-image.md`).
Their ceiling was measured first. A scratch build made `rdep_meets` answer 0, so the worker never waited. Its picture
can be wrong and its threads race, so it is a ceiling only. The same route, `--stats=1 --draw_timing=1`, in the order
base, split, base, split (load averages 7 to 13):

| Build | fps (median of 80 to 150 s) |
| --- | --- |
| Base (`draw_batches` at 0) | 75.0, 74.8, 77.2, 73.0 |
| Split as built (`draw_batches` at 2) | 65.7 |
| Split, no waits | 75.5, 82.0, 78.2, 78.8 |

With no waits the worker drew about 1,740 of the 3,600 draws a present (6.57 ms of its work), and the joins waited
0.001 ms. But a draw on the renderer thread cost about 3,800 to 3,960 ns (resolve 1,045 to 1,143, setup 2,136 to
2,202, binds 616 to 638), against about 2,600 ns in base, and the worker's draws cost about the same. Each thread's
draws are about 46% dearer than one thread's, so the two halves together take about what one thread takes alone. The
share lock was taken 21,060 times a present on the renderer thread, and 4,637 of them waited.

So neither design can gain more than about 4% in this scene, as each removes only the waits. The split gains here
only when a draw on two threads costs what it costs on one: the share lock's takes, the lines that both cores write,
and the caches that each thread fills for half of the stream. Until then, the cost of each draw's setup on the
renderer thread is the lever. The cuts made after this measurement (`vk_lock` kept from one draw record to the next,
the statistics of new sets and runs left to `draw_timing`, the owners' regions of 64 KiB) are each under the noise of
the rate on this host, which other work loads by 5 to 10%. Together, in the order base, cuts, cuts, base, cuts, base
(`--stats=1`, no `draw_timing`, load averages 5 to 14): 77.0, 94.0, 94.1, 93.2, 92.8, 83.4 fps, and the renderer
thread's time a record in the scene 2.57, 2.14, 2.06, 2.14, 2.11, 2.35 us. The base runs at 77.0 and 83.4 fps had the
highest loads. The two runs at the same load (5) give 2.14 against 2.06 us, about 4% less.

### The second round of cuts to a draw's setup (2026-11-29)

The same route, base and change in the order A, B, B, A, with `--stats=1 --draw_timing=1`:

- **Descriptor sets that last.** With descriptor sets, the cache of sets by their writes was scoped to the frame, as
  the sets came from the frame slot's pools. About 1,900 sets a present were new, and 85% of them had the writes of a
  set that an earlier frame made. The renderer thread now asks a table of sets that last first (`record.c`,
  `vk_rec_lasting_find`). The sets that no cache held fell from 1,111,000 to 152,000 in 600 presents, and
  `desc_set_cached` from about 167 to about 147 ns a draw. A set is written again in place only where the new writes
  cover the same bindings: a descriptor left from older writes named a guest memory import that `uma.c` destroyed
  while a command buffer bound the set. Each found set still asks the generations of its objects once a frame, as
  about 11 deferred buffers go at each frame's recycle (`dead_free`): `vk_rec_lasting_find` is 1.5% of the thread.
- **The last kept draw's key.** About 620 draws a present fail the last kept entry past its owner's check (most on
  the vertex format) and took `draw_memo_key` again. They now copy the entry's key: `draw_memo_key` went from 0.7% to
  0.2% of the thread's samples.
- **Not kept: the holds of kept draws** (`vk_shader_chosen`, `vk_shader_cb_hold`, about 4.2% of the thread). A walk
  that skips the translations that fold fewer words left `vk_shader_chosen` at 2.2%. The cost is the checks of the
  translations that fold more and of the chosen one. A memo of the spans of guest memory for each draw's checks
  (58% of about 18,000 spans a present were asked again in the same draw) moved 0.5% out of `gmem_cpu_bytes` and
  spent it on the memo. A cut needs the checks to be skipped while nothing wrote the banks, not made cheaper.
- **Not started: the texture table kept valid by writes** (item 7b's step 2 of [draw-cost.md](draw-cost.md)). In the
  profile the texture memo is 6.6% of the thread: `vk_tex_recheck` 2.4% (its quiet check 1.4%),
  `tex_memo_unwritten` 1.0% and `tex_memo_unpended` 0.9%. Step 2 still meets the problem that step 1 found: no event
  is no write only once every watched page of the epoch is taken in.

Together (load averages 7 to 16): resolve, setup and binds 2,204 and 2,213 ns a draw in base, 2,252 and 2,153 with
the cuts; the renderer thread's time a record 2.104 and 2.107 us against 2.124 and 2.061; 94.3 and 94.4 fps against
93.9 and 96.0. Both cuts are under the noise of the rate on this host.

## Split runs: who owns the state of a draw (design)

Status: a design. One Switch game's measurements (about 2,100 draws a present) showed what remains after the share
lock's cheap cuts (the write tracking with no lock, the range generations of the constant buffer and vertex entries,
the kept targets' read checks once a present):

- Each thread still takes the share lock about 7 times a draw, and waits for it about 0.45 to 0.6 ms a present.
- A draw that stays on the renderer thread costs about 39% more than with the split off (4,446 against 3,205 ns).
  Pinning the game to one CCD, or to one thread a core, left most of it. `perf c2c` showed only the lock's own word
  as a line that the two cores fight over.

So the remaining takes are the cost, and they are takes of state that both threads change at each draw.

### What a draw shares today

A map of the per-draw calls under the lock (vk_surf_use, target_written, render_draw_main, vk_query_draw,
stage_set_, and the lookups vk_tex_recheck, vk_buf_get_storage, vk_buf_get_window, vk_shader_get, vk_table_words,
vk_tex_view, vk_rec_new_set) found 13 objects that both threads write in one split run:

1. `g_wseq` and `Surf.wseq`; `g_surf_gen` and `Surf.wgen`; `g_take_gen` and `Surf.take_seen` (surface.c's
   vk_surf_wrote, take_changed).
2. The drawn list (`g_drawn`, `g_ndrawn`, `in_drawn`, `drawn_from`, `g_drawn_pages`) and a target's `draw_*` fields
   (vk_rt_drawn).
3. The linear and block-linear lists (linear_note), `fb_snap`, `fb_draw` and `fb_gen` (texture.c).
4. `Surf.stage` through vk_surf_read_covered, which takes no lock, and `g_written`'s counts.
5. The buffer cache's entries, LRU stamps and windows; the texture checks' state; the shader cache ways and the
   argument globals of `g_pipeline`; `g_table`; `g_frame_sets`.
6. Counters with no lock: `g_vk_drawn`, `g_stats`'s slot counts, `g_predraw_stats`, `g_draws`.

Of these, only a surface's layout, stage and access are deferred to the splice and checked there (surf_use_splice).

### Two faults of order

On the GPU, the renderer thread's half of a split run comes before the worker's half. The shared counters do not
follow that order:

- A write sequence number is given at the time of the call. A worker's draw made before a later draw of the renderer
  thread gets the lower number, though the GPU runs it after. The comparisons of `wseq` (the write-back order,
  rt_superseded, rt_take_pixels, the discard check in render.c's load_op) can then pick the older pixels.
- The worker's texture memos (render.c's checks of `wgen` and the take count) see neither the rest of the renderer
  thread's half nor anything that checks them at the join. A texture that the worker samples can keep a copy made
  before the renderer thread's half drew its target.

Neither shows in a default run, as `draw_batches` is 0. Both must be fixed before the split goes on by default.

### The design: journals applied at the join

Each thread owns what its half changes, and the renderer thread applies the worker's changes at the join, in the
order of the GPU:

- **The write records.** The worker does not call vk_surf_wrote, vk_rt_drawn, vk_rt_copy_drawn or linear_note. It
  puts each target write into its journal (the surface, the draw, the kind of write). At the join, the renderer
  thread applies the journal after its own half: it gives the sequence numbers and generations then, so the numbers
  follow the GPU, and it fills the drawn and linear lists. No lock at a draw.
- **The worker's own view.** A read on the worker of a target that its own half wrote (tex_take_drawn,
  vk_rt_drawn_fresh_in) asks its journal first, as `t_sv` does for the layouts today.
- **Counters and stamps.** Each thread adds to its own copy (the `CNT` pattern), folded in at the join: `g_vk_drawn`,
  the slot counts, `g_draws`, `g_frame_sets`, `g_tex_checks`, the buffer cache's LRU stamps.
- **vk_surf_read_covered** on the worker goes to its view and to the splice, as vk_surf_use does.
- **Lookups.** The shader cache's argument globals become arguments. The buffer cache and the table keep a lock for a
  miss. A hit reads entries that only a miss changes, under a seqlock of the table (a miss on the other thread
  makes the hit look again), not the share lock.

### Split points with no dependency

The journal is right only when the worker's half reads nothing that the renderer thread's half writes, as the
worker's half can't see those writes before the join. The split chooses its point so:

- At the split, the renderer thread knows its half's records. Their targets (the DsState target groups) make a small
  set of address ranges.
- The worker's half samples, copies or binds as storage none of them. The texture headers of its draws give its
  reads. A draw of the worker that does read one ends the worker's half before that draw; the renderer thread takes
  the rest.

The batch probe already counts such dependencies ("sample a target an earlier batch of the present wrote"): in the
other game's scene they were a few percent of the draws.

### Build steps

Each step keeps the picture of the base run (screenshots at the same frame) and is measured with `draw_timing=1`:
the share lock's takes a draw, the ns a draw on each thread, and the fps in A/B/B/A runs.

1. Counters on each thread (the list above). Gate: no change of the picture, fewer lines that both cores write.
   Done: the draw count of each thread (vk_drawn) and the feedback statistics of each slot.
2. The write journal and the worker's view of it. Gate: `wseq` follows the GPU order (a check that compares, at each
   join, the numbers of the targets of both halves), and no take of the lock in target_written on either thread.
3. The split point with no dependency. The worker learns what a draw samples only in its setup (stage_set_), from
   the texture headers its shaders index, so a draw that depends on the renderer thread's half is found after its
   setup began. It is undone: the worker's list and journal go back to their length before the draw, and the cut
   (the records the worker drew) goes to the join, which skips that many (gpu_ds_batch_done). The renderer thread's
   copy of the state has every skipped record applied already, so it draws the rest from the cut. The renderer
   thread half's targets come from the worker's apply of the records before its half (gpu_ds_batch_apply), which
   it makes now. This needs step 2: with the target writes in the journal, nothing outside the list and the journal
   changed for the undone draw but caches, which a miss fills again. Count the draws given back.
4. The lookups' hits under seqlocks.
5. A judgement in three games, the split on against off. The split goes on by default only where it gains in each.

### Where the build stands

Built: step 1 (vk_drawn, the feedback statistics), step 2 (the journal), step 3 (built as a wait, not a cut: a
worker draw that reads a target of the renderer thread's half waits for that half's end, which needs no rollback),
and step 4's lock-free calls (the texture table, new sets, a target's read note once a present). In one Switch game
(about 2,100 draws a present) the worker's journal held 687 writes a present with none applied early, and the worker
waited for the other half 1.1 times a present.

The share lock's takes a draw went from about 12 to 6.5 on the renderer thread and 5.7 on the worker, and its waits
from 0.93 to 0.45 ms a present. The split did not gain from it: in A/B runs it stayed about 6 fps under the base
(63.7 against 69.3 fps). A draw on the renderer thread still costs about 44% more than in base (4,617 against 3,205
ns), and in parts that take no lock:

- The binds and record (338 to 592 ns; the push constants 45 to 142). After each join the renderer thread binds
  every dynamic state again (`g_dyn`, the index buffer, the sets), and the worker does at each run's start: about 70
  splits a present each emit the whole state again.
- The resolve and the setup (2,867 to 4,025 ns). Each thread's caches see only its own half of the stream. The caches
  of the last draw (`g_fs_last`, the kept draws) then compare with a draw many records back, and hit less.

Then the join kept the worker's record of the bound state (g_dyn, the index buffer), and a renderer-thread draw cost
what it does in base (resolve, setup and binds 1,058, 1,874 and 352 ns, against 1,058, 1,809 and 338). Most of the 44%
was the state bound again after each join, and its effect on the caches after it. The split still lost, in all three
games measured, A/B/B/A with the same build:

| Game | Base fps | Split fps |
| --- | --- | --- |
| One Switch game's town | 70.6, 68.6, 69.2 | 64.0, 63.7, 63.8 |
| Another's open world | 101.6, 102.7 | 84.4, 83.0 |
| A third's race (its windows) | 290 to 317 | 250 to 300 |

In none of them is the renderer thread what limits the frame: in the first it is busy about 10 of 14.5 ms, and the GPU
waits about 4 ms a frame for submissions. The worker's draws reach the ring only at each join, in bursts, where in
base they go as they are recorded; that is the likely cost, not measured yet. So `draw_batches` stays 0. The split
can gain only in a scene that the renderer thread limits (the 6,860-draw scene above).

These are costs of cutting one stream into two halves, not of the lock. They fall when a split's runs are longer:
the scene where the split gained had about 6,860 draws a present. The next steps, if the split goes on, are runs
cut where the state changes anyway (a pass or a program change), not at the half; and binds the join keeps when
both halves end in the same state.


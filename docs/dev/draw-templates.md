<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Draw templates and draws that the GPU expands (design, built in part)

The settings that this page names to turn its steps on are gone. The mirror sync that binds, the GPU resolve, the
constant banks by address, the draw runs, the kept resolve, the continuation draws and their inputs, the kept texture
parts of mapped programs, and the Maxwell texture table and vertex fetch are now the only path. `draw_state_check=1`
runs the compares that their check modes ran. The kept entry resolves, the texture rebind of continuation draws and
the pool map skip shadow gave no gain, and their code is gone.

## Index

* [The problem](#the-problem)
* [What the earlier designs found](#what-the-earlier-designs-found)
* [The design](#the-design)
  * [Phase 1: a template for each draw state](#phase-1-a-template-for-each-draw-state)
  * [Phase 2: textures from a table on the GPU](#phase-2-textures-from-a-table-on-the-gpu)
  * [Phase 3: the GPU expands the draws](#phase-3-the-gpu-expands-the-draws)
* [The gain](#the-gain)
* [Risks](#risks)
* [Phase 0: the template probe](#phase-0-the-template-probe)
  * [The resolve that exists, by its path](#the-resolve-that-exists-by-its-path)
  * [Phase 1 as built: the kept resolve](#phase-1-as-built-the-kept-resolve)
  * [Phase 2 as built before](#phase-2-as-built-before)
* [Gates](#gates)
* [Tried and dropped](#tried-and-dropped)

Status: Phase 1 is built and always on: the kept resolve, the continuation draws and their inputs ("Phase 1 as
built" below). Phase 2 was built before as `pool_map_skip` at 2, gave no gain, and its code is gone ("Phase 2 as built
before"). Phase 3 has a plan in slices, each with its extension ("Phase 3 in slices"). Its first slices are built and
always on: the constant banks by address and the runs of draws as one indirect draw. The numbers come from one game's
title screen race demo on
Windows (RTX 4090, `draw_batches` at 0, `gpu_mirror_sync` at 3, `cb_address` at 1, fps unlocked), from the timer marks of
`render_draw_main` (`g_ph` in `src/nx/gpu/vk/render.c`) and from the runtime's sampler.

## The problem

In the profile a present takes 16.7 ms, and the renderer thread is the limit. A probe of the chain from the game's
syncpoint wait to the GPU showed that the game waits for the renderer thread's queue: a cut of the GPU's tail after
the last submit (from 2.5 to 1.2 ms) did not change the frame rate. Only the renderer thread's work a present counts.

The groups probe timed 3.91 million draws in 600 presents, 6,519 draws a present. It compared each draw's group
generations (`DsState.gen`) with the draw before:

| Draws | A present | Resolve | Vertex buffers | Storage | Stage sets | The rest | Binds and record | All |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Only `DS_BIND`, `DS_VBUF`, `DS_INDEX` and `DS_INLINE` changed (64.8%) | 4,221 | 477 | 95 | 79 | 682 | 127 | 281 | 1,741 ns |
| Other groups changed too | 2,298 | 1,033 | 274 | 121 | 1,017 | 226 | 403 | 3,074 ns |

So the draw setup takes 7.35 + 7.06 = 14.4 ms of the 16.7 ms present. The stage sets of the first class are constants
310 ns, textures 202 ns, the set 95 ns and storage 36 ns. Those of the second class are 413, 359, 110 and 95 ns.

## What the earlier designs found

- `draw-fast-path.md`: a record of the last draw's kept outputs saves only the checks of the memos that keep them,
  because most of the resolve is memos already. Its key check (texture handles read again, dynamic fields, ranges)
  costs about half of what it saves. It estimated 3% to 8% of the renderer thread, and it was not built.
- `gpu-draw-path.md`, step 7: no memo on the CPU gains for the constant banks and the vertex streams. Each lookup is a
  cache miss of 30 to 40 ns, and a memo's own record is one more miss. Only 0.7% of draws had the same constant banks
  as a draw of the last frame. "What remains is to give the lookups to the GPU."
- `gpu-draw-path.md`, steps 5 and 6: `draw_merge` makes runs of draws one indirect draw, and each vertex program finds
  its block by `DrawIndex`. The calls a present fell to about 970, with no change of the frame rate, because the
  setup before the calls stayed.

So the work that each draw needs (the constants, the textures, the buffers, the set) must leave the renderer thread.
A memo of it on the CPU cannot remove it.

## The design

Three phases. Each one was a setting, off by default, while it was measured, and each one is the base of the next.
The parts that gained are now the only path, with no setting.

### Phase 1: a template for each draw state

A template holds the resolve's outputs for one state: the pipeline, the targets and the pass, the fragment key, the
descriptor layout and the parts of the stage sets that do not read the banks.

- The key is the pipeline and the bindings past the banks (the texture and sampler pools, `tex_bank`, `smp_mode`,
  transform feedback). A draw that finds its template runs only the per-draw steps.
- This is the fast path of `draw-fast-path.md` with a smaller key. It replaces the memo checks with one lookup, but
  only phases 2 and 3 make the key small. Until then, the texture handles are part of what the key must check,
  because the fragment key reads their headers.
- Expected alone: about 1 to 2 ms a present, half of the resolve of the draws that hit (the earlier design's rule).

### Phase 2: textures from a table on the GPU

Each present has one table of texture and sampler descriptors, indexed by the handle. The shader reads the handle
from its constant bank, as Maxwell does, and indexes the table.

- This removes the textures part (202 and 359 ns) and most of the set (95 and 110 ns) from each draw. The set becomes
  one for each template.
- It replaces "textures by address", which `gpu-draw-path.md` leaves out of scope. The texture table setting
  (`maxwell_texture_table`, `ShaderInfo.tex_table`) and the pool map (`SH_TEX_TABLE_MAP`) are the parts that exist.
- The fragment key reads texture headers (integer, signed, depth compare, rectangle). Those bits must go into the
  template key, or become branches on a header word in the shader. Phase 0 measures how often they change for the
  same programs.

### Phase 3: the GPU expands the draws

For each draw, the CPU writes one packet into a buffer: the bank addresses of each stage, the vertex and index
ranges, the counts, and the offset of its inline blocks. A compute pass before the render pass reads the packets and
writes, for each draw:

- the constant block that the vertex program finds by `DrawIndex` (the GPU mirror gives the banks' bytes by device
  address, as `gpu_resolve` does for the bank addresses now);
- the vertex and index addresses of the draw, from the GPU memory map;
- the indirect draw record.

Each run of draws of one template becomes one `vkCmdDrawIndexedIndirectCount`. The CPU no longer touches the
constants, the buffer lookups or most of the binds. A draw then costs about its template lookup and its packet,
estimated 200 to 400 ns.

#### Phase 3 in slices, with the extension of each

The map of the setup after the resolve (`render.c`, from `resolved:` to the merge in `run_draw`) gives the work that
a same-state draw still does on the CPU. With the GPU paths on (tp7), in ns a draw:

| Work | Same state | What does it |
| --- | --- | --- |
| Resolve | 449 (370 with phase 1) | the entry of `render_draw_main`, `draw_find`, the kept check |
| Vertex streams | 113 | `stream_len`, `vin_get` and `vk_mirror_served` (the memo), a new bind when `voff` moves |
| Storage | 78 | `draw_storage_read`, the addresses from the bank words |
| Constants | 386 | `vk_mirror_bank`, a `GtRec` from `vk_gmmu_rec` and the size word for each bank |
| Textures | 289 | the slot loop (`tex_resolve`, `tex_bind_view`, `vk_surf_use`, `tex_bind_sampler`), then `vk_pool_gpu_take` |
| Binds and the rest | 392 | the index (`vin_get`, `index_bind`), the push words, the block words, the merge |

A new bind of a vertex buffer ends the merged run, and in the race most kept draws move their streams. So the runs
stay short, and the binds are the larger part of the last row.

The slices go in this order. Each one stands on the one before it, each has a setting of its own, and each is
checked with `draw_state_check=1` and an A/B before the next one starts.

| Slice | What moves | Extension | State on the test device | Without it |
| --- | --- | --- | --- | --- |
| 3a | the short path and the packet | `bufferDeviceAddress` | in use | no slice: the full path |
| 3b | banks, streams and storage to the GPU pass | `bufferDeviceAddress`, `VK_KHR_draw_indirect_count` | in use, core | no slice |
| 3c | the textures of a kept draw | `VK_EXT_descriptor_heap`, then `VK_EXT_descriptor_buffer`, then sets with update after bind | heaps and buffers on but not used (Automatic `vk_descriptors_mode` gives sets on this GPU), sets in use | the draw's own set: the full path |
| 3d | vertex buffers of programs that do not fetch | `VK_EXT_device_generated_commands` or `VK_KHR_device_address_commands` | not used, not used | those draws take the full path |
| 3e | runs across program changes | `VK_EXT_device_generated_commands` (an indirect execution set) | not used | one indirect call for each run of one program |
| 3f | the copies, compares and clears of each draw's setup (all draws, full and kept) | none for the CPU cuts; for the copied banks, the GPU resolve's composed banks (`gpu_resolve`, `vk/gmmu_resolve.comp`) | in use | the CPU copies as now |
| 3g | the draw records' time outside the timed phases (about 1.3 ms a present, measured) | none | | |
| 3h | the periodic submits on the renderer thread (220 ns a full draw) | timeline semaphores (core), for a submit from a thread of its own | in use | the submit on the renderer thread as now |

**3a: the short path.** Before `render_draw_main`, a draw whose kept resolve holds (`kr_holds`, phase 1) does not
enter it. It writes a packet into the draw block, with no work on its streams, banks or textures:

- for each stage, the bank gvas and sizes, raw from the bank words;
- the stream gvas and lengths, the index gva, its format, first and count;
- the draw numbers (vertex or index count, instances, base vertex) and the offset of its inline copy.

The CPU check that stays is the one of `vk_mirror_served` on each range, from its memo. A range that the mirror
does not serve sends the draw to the full path. In 3a the draw still takes the last draw's texture set, so the slice
takes only the draws whose handles hold (about 80% of the hits). Its extension is `bufferDeviceAddress`, which the
runtime uses now: the packet holds gvas, and the pass of 3b gives them device addresses.

**3b: the GPU pass.** A compute pass before the render pass reads the packets of the frame's runs. It extends
`vk_gmmu_resolve_blocks` (`MODE_BLOCKS`), which writes the bank addresses into the blocks now. For each packet it:

- turns each gva into a mirror address through the GPU memory map table;
- writes the block words of the banks, and the attribute records of a program that fetches its own attributes
  (`k->fetch`, the records that `fetch_records` fills on the CPU now);
- writes the indirect record, with `firstIndex` from the index range's offset in the mirror buffer.

A run of draws of one template then becomes one `vkCmdDrawIndexedIndirectCount` (`VK_KHR_draw_indirect_count`,
core), with the count that the pass writes. A program that fetches binds no vertex buffer (`render.c`, the `nvb`
of a fetch), so a moved stream no longer ends the run. 3a and 3b together remove the constants, streams, storage,
index and most of the binds from a kept draw: about 1,000 of its 1,741 ns.

**3c: textures that change.** A kept draw whose handles differ from the last draw's (20% of the hits) needs its own
textures. The pool map gives each texture's record on the GPU, and the pass of 3b writes the table slot of each of
the draw's texture slots into its block. The program then reads its textures through the texture table
(`table.c`), which each descriptor model has already, so the draw makes and binds no set of its own. The order of
the models is the one of `vk_descriptors_mode`:

1. `VK_EXT_descriptor_heap`: the table is a run of each heap (`vk_descriptor_heaps_table`), and the program indexes
   it by the slot. Nothing binds for each draw. One run with heaps gave 49.4 against 47.3 fps with sets.
2. `VK_EXT_descriptor_buffer`: the table is a descriptor buffer of its own, which lasts the run. It binds once a
   command buffer, at buffer index 1 (`vk_descriptors_table`), and a draw binds no offset of its own.
3. Sets: the table is one set with update after bind and partly bound slots. It binds once a command buffer. This
   needs the update-after-bind limits that `vk_table_init` checks (the table's images and samplers and 1,024 more).

A device that has none of the three, or whose limits are too low, keeps the draw's own set, and its kept draws take
the full path. The shelved pool map skip (`pool_map_skip` at 2) gave the table in sets alone. It gained nothing,
because its draws still entered the draw path. Here they do not.

**3d: programs that do not fetch.** A vertex program that reads its attributes through vertex input needs its
buffers bound. `VK_EXT_device_generated_commands` binds them from a token that the pass writes for each draw.
`VK_KHR_device_address_commands` binds them by address on the CPU, with no `VkBuffer` to find. Without either, these
draws take the full path. The first measurement of phase 3 is the share of kept draws whose vertex program fetches.
If that share is large, 3d comes last.

**3e: runs across program changes.** A change of program is now the most common end of a run.
`VK_EXT_device_generated_commands` with an indirect execution set of shader objects lets the pass change the program
inside a run, with push data for each draw. Without it, each run of one program is one indirect call.

**3f: the copies, compares and clears of the setup.** The host sampler (`profile=1`, 90 s of the race, 35,903 samples
of the renderer thread) puts 7.8% of the thread in the C library's `memcpy`, `memset` and `memcmp` (`ucrtbase.dll`),
and 1.3% in `___chkstk_ms`, the probe of the large stack frames. The timers of `draw_timing=1` spread this time over
every part, so no split showed it. By the calling line, in samples:

| Samples | Caller | What it is | Route |
| --- | --- | --- | --- |
| 385 | `own_stage` (`memory/own.c`) | the copies of guest bytes past the GPU's owned parts, from many callers (the table below) | GPU first: the mirror's page sync from imported pages, then the banks that the resolve composes on the GPU (A3 of 7f in `gpu-draw-path.md`) |
| 211 | `rec_CmdPushConstants` (`record.c`) | the copy of the push words into the record | fewer pushes: a draw that joins a run pushes nothing |
| 194 | `vertex_input_set` | the compare of the vertex input state, also for programs that fetch (`no_vertices`) | skip for a program that fetches, where the pipeline has the layout static |
| 189 | `table_words` | the compare of the texture words with the last ones | the stage's texture words kept with the textures part (`TexPart`): the same part gives the same words |
| 84 | `draw_storage_read` | the clear of the storage's counts and attributes | clear only what the stage reads |
| 80 | `ds_apply` (`gpu/renderer.c`) | the copy of a state group into the draw state | |
| about 1,640 | others, each under 60 | | |

The `own_stage` row is the copy of guest bytes past the parts that the GPU owns, and it has many callers. A probe
counted its calls and bytes by return address (one window of 600 presents in the race, about 47 fps). It copies
about 8.9 MB a present:

| KB a present | Calls a present | Caller | What it copies |
| --- | --- | --- | --- |
| 2,065 | 253 | `sync_stage` (`vk/mirror.c`) | the CPU-written pages into staging, for the GPU mirror's sync (`gpu_mirror_sync` at 3) |
| 1,653 | 24 | `cpu_read` (`vk/owned.c`) | guest ranges into host staging for the buffer cache |
| 1,445 | 499 | `cb_get_` (`vk/render.c`) | the constant banks that the mirror does not serve |
| 1,427 | 358 | `vk_guest_peek` (`vk/owned.c`) | the texture checks' hashes (`texture.c`), in pieces past the owned bytes |
| 848 | 2 | `gmem_read_code_cpu` (`gpu/gpu.c`) | shader code |
| 762 | 191 | `diff_run` (`vk/mirror.c`) | the CPU-written pages, to compare with the mirror's shadow |
| 301 | 5 | `guest_read` (`vk/owned.c`) | guest reads with owners between them |
| 220 | 17 | `sync_first` (`vk/mirror.c`) | the first sync of a page into staging |
| 206 | 677 | `copy_runs` (`gpu/gpu.c`) | the front end's reads |

The mirror's two passes over the CPU-written pages (`sync_stage` and `diff_run`) are 2.8 MB together. The GPU route
for them is to import the pages where they are (`VK_EXT_external_memory_host`, on) and copy them on the GPU, with no
CPU copy into staging. The texture checks' 1.4 MB can come from the write tracking of the pages, or from a hash on the
GPU.

Already tried and not gained: static buffers for the stack frames of `stage_set_` and `desc_set_cached`, and the
vertex input compared by a plan serial (2026-11-23, `renderer-micro-opts-no-gain`). So the order is the GPU route for
the copied banks first, then the compares that a kept part already answers. The gain is at most the 7.8%, about 1.4
ms a present, and each cut alone is about 0.5% of the thread.

**The renderer thread now.** The baseline of these steps (`draw_kept_resolve` at 1, `tex_part_mapped` at 1, the GPU paths
on, one window of 600 presents in the race at about 41 fps, 24.4 ms a present):

| Part | A present |
| --- | --- |
| The records the renderer thread runs | 7,776 records in 17.8 ms (73% of the present), 2.29 us a record |
| The draw records (`gq_run`'s time by kind) | 7,374 in 18.06 ms, 2,450 ns each |
| The draws resolved in full, their timed phases | about 3,070 at 3.16 us (resolve 1,131, setup 1,648, binds 380): about 9.7 ms |
| The kept draws, their timed phases | about 3,440 at 1.41 us (resolve 147, setup 989, binds 277): about 4.9 ms |
| The draw records outside the timed phases (3g) | about 1.3 ms in one window (below) |
| The other records (clears, writes, calls, barriers) | each 0.2 ms or less |
| Submissions | 30.4, 13.1 of them periodic (3h) |
| The front end (the GPU thread) | 6.7 ms, 0.90 us a draw or dispatch |

The time by kind (18.06 ms) is more than the records' total (17.8 ms): the two lines are of different windows, and the
time by kind includes its own timers. So the 3.4 ms outside the phases was an upper bound, and 3g measured it in
one window. Phase 3 so far took about 0.1
to 0.15 ms off this (`tex_part_mapped`).

**3g: the draw records outside the phases.** The marks of `draw_timing=1` in `ds_run` (`gpu/renderer.c`) and
`vkr_draw` time each step of a draw record. In one window of 600 presents in the race (about 47 fps, 21.1 ms a
present), the renderer thread ran its records in 14.2 ms a present, the draw records in 12.5 ms (4,366 at 2,865 ns).
The steps of a draw record, ns each:

| Step | ns a draw | ms a present |
| --- | --- | --- |
| `ds_apply`: the record's groups into the slot's state | 125 | 0.55 |
| the predicate (`gpu_render_state`) | 10 | 0.04 |
| `vk_lock` | 65 | 0.28 |
| to `render_draw`: `render_split`, `vk_mirror_draw_begin`, `bp_draw` | 12 | 0.05 |
| `render_draw_main` | 2,571 | 11.2 |
| after it: `prep_join_now`, the end of `vk_render_draw`, `vk_unlock`, the record's end | 53 | 0.23 |

The phases of the same window give 2,570 ns a draw on average (1,269,432 full draws at 3,694 ns, 1,350,063 kept draws
at 1,514 ns). That is `render_draw_main` to the nanosecond: every draw comes to its binds, and no draw ends before
them. So 1.3 ms of the draw records is outside the phases, not 3.4 ms. The earlier figure came from lines of two
windows.

No part of the 1.3 ms is a cheap cut. `ds_apply` copies only the groups and chunks that changed, about 770 bytes a
record, which the front end wrote on another core. `vk_lock` is the hand-off of the renderer's lock between threads.
The time is in `render_draw_main`, and the phases above split it.

The sampler of 3f puts 4,888 samples (13.6%) in `ntdll.dll` under `gq_run` (and 2,279 of 12,466 in the 40 s of the probe run's
profile). That address is the indirect call of a queued record. The sampler finds the first runtime address on the
stack by a scan, not an unwind. The renderer thread is idle for about 6.9 ms of each present in this window, in the
wait for its next records. So these samples are most likely that wait, under a return address of `gq_run` that an
earlier record left on the stack. The records' timers found no record that waits.

**3h: the periodic submits.** `vk_frame_check` costs 220 ns a full draw (about 0.7 ms a present), for 13 periodic
submits a present. Fewer submits did not help (`vk_submit_every=4096` above). The route is a submit from a thread of
its own: the renderer thread ends the command buffer and gives it to that thread, which submits it with the timeline
semaphore's next value.

Not usable here: `VK_EXT_mesh_shader` (banned on this driver, `extension_bans.txt`). `VK_EXT_multi_draw` (not used)
gives a run's draws in one CPU call, but it needs the CPU numbers of each draw, so it is only a fallback for 3b on a
device with no indirect count. Each extension needs a check that the driver gives its commands, as the ban of
`VK_EXT_depth_clamp_control` shows.

| After | Kept draws | Renderer thread a present |
| --- | --- | --- |
| Phase 1 (built) | about 1,660 ns | about 16.4 ms |
| 3a and 3b | about 600 ns on the 80% whose handles hold | about 12 to 13 ms |
| 3c | about 500 ns on all the hits | about 11 to 12 ms |
| 3d and 3e | the same a draw, longer runs | about 10 to 11 ms, and fewer indirect calls |

These assume that the kept draws are 60% of the draws (phase 1's count) and that their vertex programs fetch. The
other 40% keep the full path. The phase 3 row of "The gain" assumes that templates of earlier draws hit as well, which
needs a kept resolve for each template, not only the last draw's.

#### Measured before the build of 3a

Three runs of the race with the GPU paths on and `draw_kept_resolve` at 1 (probes, not committed):

- **The kept draws.** Of 2.34 million in 600 presents, all have a vertex program that fetches its attributes, all are
  indexed from an index buffer, and none is indirect. Since the draw before, the bank bindings moved in 98%, the
  index in 25%, the vertex streams in 13% and the inline block in 11%. So 3d is not needed in this scene.
- **The present.** A timer around `vkr_present_buffer` gave 0.06 ms of a 23.8 ms present, and the wait for the frame
  slot (`vk_cmd`) took no time in the steady part. The sampler put 28% of the renderer thread's samples in a wait
  under `gq_run`, but the records' time by kind (`draw_timing=1`) finds no record that waits. The sampler's stack walk
  gave the wrong frame.
- **The records by kind** (`draw_timing=1`, one window): the draws 10.0 ms a present at 2,816 ns each. The other
  kinds are each below 0.3 ms. The renderer thread ran its records 17.1 to 19.3 ms of each 22 ms present in the
  steady windows (78% to 88%).
- **The draw phases** (`draw_timing=1`, 600 presents):

  | Draws | Count | Resolve | Setup to the binds | Binds and record |
  | --- | --- | --- | --- | --- |
  | Resolved in full | 1,051,051 | 1,510 ns | 1,777 ns | 399 ns |
  | Kept or made ahead | 1,085,046 | 148 ns | 1,052 ns | 278 ns |

So the kept draws cost 1.5 us each, and the draws resolved in full cost 3.7 us each. The full ones take about 6.5 ms
a present, and the kept ones about 2.7 ms. 3a and 3b cut only the kept draws: the entry and the resolve (about
100 ns), and the constants, streams and storage of the setup (about 400 ns), about 0.9 ms a present in all.

The draws resolved in full are mostly draws of a template that is not the last draw's: 856,000 "another entry" and
611,000 "none kept" in phase 1's counts. A kept resolve for each template (a `DrawPrep` in each `DrawKept` entry, not
only the last draw's) would take their resolve from 1,510 ns to about 150 to 370 ns. That is about 2 ms a present
from the resolve alone, before any change to the setup. So the order of phase 3 is now: a kept resolve for each
template first, then 3a and 3b for all the kept draws.

#### A kept resolve for each template, as built

On the branch `shelve/kept-resolve-templates`, `draw_kept_resolve` at 1 keeps a resolve in each entry of the table (`g_kr`, by the entry's index), not only the
last draw's. A group whose generation moved is compared by its bytes: `draw_find`'s key holds the groups that it
hashes, and the vertex format, targets, dynamic state and viewports are kept with the resolve. Each entry keeps the
fragment key's handles and the targets that its textures are kept over. When the handles moved, the draw resolves
its fragment textures again (`fs_key`) and takes the kept resolve where the fragment key is the kept one.

- `draw_state_check=1`, 120 s: 1,293,917 draws compared with their own resolve (phase 1 had 255,050), none
  differed. The fragment key never changed when the textures were resolved again.
- Not taken (that run): 326,190 none kept, 297,087 other groups by their bytes, 161,452 stamps moved, 85,923 entry
  made again or forgotten, 174,755 resolves not kept for textures before the fragment program.
- A/B, the same build, 2 runs of 60 s a side (`draw_timing=1`, `async_pipelines=0`). In the window of the race at
  about 3.9 million draws in 600 presents:

  | Side | fps | Records a present | Draws, ns a draw: resolve, setup, binds |
  | --- | --- | --- | --- |
  | Off | 43.1, 43.2 | 17.56, 17.66 ms | all: 672, 1,270, 318 |
  | On | 44.0 | 17.39 ms | kept (63%): 203, 1,094, 284. The others: 1,260, 1,683, 392 |

The resolve went down 0.46 ms a present, and the setup went up 0.33 ms. The net is about 0.1 ms, inside the noise.
The kept draws are mostly those that the memos made cheap already (672 ns for all draws with the setting off, not
the 1,510 ns of the full draws with it on). The misses pay the checks, the copies of the groups and a second
resolve of the textures, and the setup loses the memos that the full resolve warmed for it.

So the resolve is not the cost to cut. With the setting off, the setup to the binds is 1,270 ns of a draw's 2,260
ns, and the resolve is 672. A cut must remove the setup of a draw, as 3a and 3b do, not make its lookups cheaper.

#### The setup of a kept draw, by part

One run (probe, not committed) put the timers of `draw_timing=1` on the kept draws alone, with
`draw_kept_resolve` at 1 (phase 1). 1.32 million kept draws in 600 presents, a cold driver cache:

| Part | ns a draw | What it is |
| --- | --- | --- |
| Vertex streams | 179 | the stream lookups and the mirror's check of each range |
| Storage | 79 | the global buffers' addresses from the bank words |
| Constants, 2 stage sets | 272 | 6.5 banks a draw: the mirror's lookup 127 ns, the GPU MMU records 35 ns, and 1.8 banks a draw that the mirror does not serve, which `cb_get` copies |
| Storage words, 2 stage sets | 42 | the records' global buffer words |
| Textures, 2 stage sets | 292 | the slot loop under the pool map |
| Images and the sets | 88 | |
| Indices and the pass | 109 | |
| Binds and record | 275 | pipeline and sets 78, vertex input and dynamic state 82, push 34, the draw 19, the commits 62 |

What a GPU expansion (3b) can take from this: the records and the words of the banks, the storage and the fetch
records, about 150 to 250 ns. The mirror's checks of the banks, streams and indices (about 250 ns) stay on the CPU
until the GPU can tell which pages it serves (7f C in `gpu-draw-path.md`). The textures (292 ns) are the largest
part, and a kept draw has the handles of the draw before it (`kr_handles_hold`): its texture words are that draw's.

The kept textures part under the pool map (`tex_part_mapped` at 1, as built) keeps 58% of the parts. The textures part of
a stage set went from 186 to 170 ns, and the setup of a kept draw from 1,057 to 984 ns. That is about 0.14 ms a
present, inside the noise of the frame rate.

#### What a kept draw shares with the draw before it

One run (probe, not committed, `tex_part_mapped` at 1) compared each kept draw that follows a kept draw of the same entry
with that draw. 1.03 million of the 1.28 million kept draws in 600 presents did. The block words came from 1 pair in 64
(15,621 blocks). The staging of the blocks is write-combined, and a probe that read each block fell to 3 fps.

| The same as the draw before | Share |
| --- | --- |
| The vertex and fragment sets, the index buffer, the pool map's words | 100% |
| The banks' sizes | 99.8% |
| The storage, the vertex streams | 96% |
| The push words, and all of the block except the bank addresses | 96% |
| The place of the indices | 87% |
| The bank addresses | 26% |

All of them joined the run of the draw before. So in 96% of these draws, only the bank addresses and in 13% the
first index are new. This gives 3a as a short path on the CPU, before the GPU pass:

- The draw takes its block, and copies into it the block of the draw before from a CPU copy of it (never from the
  staging). It writes the bank addresses as `cb_address` does now (`vk_mirror_bank`, and the record of `vk_gmmu_rec`).
- It binds no set, keeps the vertex input and the dynamic state, and joins the run with its own first index.
- It checks only what can make the copy wrong: the storage's addresses from the bank words, the streams' ranges and
  their mirror memos, and the texture handles (`kr_handles_hold`, as phase 1 does). A check that fails takes the full
  path.

Estimate: the setup of these draws from about 1,000 ns to 400 to 500 ns (the bank lookups, the storage read, the
stream memos and the index stay), on about 1,700 draws a present: about 0.9 ms. Some of the binds (vertex input,
dynamic state, the commits, about 150 ns) can go too, about 0.25 ms more. 3b then moves the bank addresses to the GPU
pass (`vk_gmmu_resolve_blocks`), but the mirror's check of each bank stays on the CPU until 7f C. The extension is
`bufferDeviceAddress`, in use. No other extension is needed for 3a.

A reading of the code lowers this estimate to 0.5 to 0.7 ms. The banks' work, the storage read (it is the check),
the surface uses of the textures, the pass and the commits stay in a short path. Most of the other work is already a
memo's hit.

#### Change 4: continuation draws

A kept draw is almost always a draw whose record changed only the free groups of the kept resolve (`DS_BIND`,
`DS_VBUF`, `DS_INDEX`, `DS_INLINE`, `KR_FREE`). The front end knows this when it writes the record: `gpu_ds_record`
already finds the groups, chunks and inline ranges that changed. A probe (2026-11-29, not committed) marked each draw
record that is next to a draw record of the same slot, is not fresh, and changed only free groups, and asked whether
the renderer kept its resolve. One window of 600 presents in the race, 2.53 million draws:

| Draws | Kept by the renderer | Count | ns in `g_renderer->draw` |
| --- | --- | --- | --- |
| Continuations | yes | 1,294,997 | 1,481 |
| Continuations | no | 235,149 | 3,426 |
| Others | yes | 1,081 | 2,658 |
| Others | no | 998,469 | 3,770 |

So 99.9% of the kept draws are continuations, and 85% of the continuations are kept. The continuations come in long
runs: of 2.53 million draws, 1.82 million are in runs of 2 or more, and 744,000 in runs of 16 or more. About 2,160
kept continuations a present cost about 1.75 us each with the record's own part (3g), about 3.8 ms of the renderer
thread.

A continuation keeps the draw before's entry (its other groups have the same generations), its pipeline and its
sets. What changes are the bank addresses (98% of kept draws), the index (25%), the streams (13%) and the inline
block (11%). The change gives these draws a path of their own:

1. **The mark.** `DsRecord` gets a bit: a continuation of the draw record before it, as above. The front end sets it
   at no cost.
2. **The resolve.** A continuation whose draw before kept its resolve skips `render_draw_main`'s entry and
   `draw_find`, and takes the kept resolve after the checks that a continuation can fail: the draw's fields and the
   bindings past the banks (`kr_call`), the stamps (`prep_stamps`), the fragment handles (`kr_handles_hold`) and the
   empty attributes. `vk_frame_check` runs at the run's start, and at each 64th draw inside a run.
3. **The setup.** The short path of 3a: the draw's block is the draw before's (from a CPU copy, never from the
   write-combined staging) with its own bank addresses (`cb_address`) and the mirror's check of each bank, stream
   and index range that moved. It binds no set, keeps the vertex input and the dynamic state, and joins the merged
   run with its own first index. A check that fails takes the full path for that draw.
4. **The records.** After a draw, the renderer thread looks at the next record (`gq_peek_call`). A continuation runs
   at once, under the same hold of `vk_lock`, and its state groups are applied with the next one's lines
   prefetched. This takes the lock's bookkeeping and the record's dispatch off each draw (about 0.3 us, 3g).
5. **The GPU pass (3b).** The block takes the bank gvas raw, and `vk_gmmu_resolve_blocks` (`MODE_BLOCKS`) gives
   their mirror addresses on the GPU. The mirror's check of each range stays on the CPU until the GPU can tell which
   pages the mirror serves (7f C in `gpu-draw-path.md`).
6. **Later: generated commands.** With `VK_EXT_device_generated_commands`, a run can change its program inside one
   indirect execution (3e). That needs the driver's support of the extension on the test device.

The continuations that are not kept (235,149) fail a check that a free group cannot change: most likely the stamps,
the fragment handles, or a resolve not kept for textures before the fragment program. The probe did not split them
by cause. A continuation whose
handles moved can resolve its fragment textures alone (`fs_key`) and keep the rest, as the shelved per-template kept
resolve did. That is a later step.

| Step | Removes, a continuation | Estimate, a present |
| --- | --- | --- |
| 2 | the entry of `render_draw_main`, `draw_find`, `vk_frame_check` (about 150 to 250 ns) | 0.3 to 0.5 ms |
| 3 | the constants' records, streams, storage and set work (about 500 to 600 ns of 988) | 1.1 to 1.3 ms |
| 4 | the lock, the dispatch, and the misses of `ds_apply` (about 250 ns) | 0.5 ms |
| 5 | the GPU MMU records of the banks (about 35 to 100 ns) | 0.1 to 0.2 ms |

Together, about 2 to 2.5 ms of the 20 ms that the renderer thread runs a present in the race, about 10% to 13% of
the frame rate, while the renderer thread stays the limit. Each step has a setting of its own, `draw_state_check=1`
compares the step's result with the full path, and an A/B of 2 runs gates it.

The extensions: `bufferDeviceAddress` (in use) for steps 3 and 5, `VK_KHR_draw_indirect_count` (core, in use) for
the runs of step 5, and `VK_EXT_device_generated_commands` (not used) for step 6. `VK_EXT_multi_draw` (not used) is
no help, because each draw of a run has its own block.

##### Steps 2 and 3, built: `draw_cont` at 1 (2026-11-29)

The setting `draw_cont` (with `draw_kept_resolve` at 1 and `cb_address` at 1) builds steps 2 and 3 as one short path,
`cont_draw` in `render.c`, which `render_draw` takes in place of `render_draw_main`. The mark of step 1 is on the
renderer's side: `ds_run` sets `gpu_ds_adjacent()` when the running record is the next one after a draw record of the
same slot (`gq_seq`) and is not fresh.

The full path keeps a continuation (`cont_keep`) at its indexed draw of a run (`run_draw` with `run_can`), where the
draw has a kept resolve, the plain index path (whose choice does not depend on the count), streams that bind whole
(`vb_fixed`), vertex and fragment programs only, every bank by address, no global buffer that it writes, no root
tables, images, feedback, capture, save draw or predicate. Its block is written into a CPU copy first, and copied
whole to the write-combined staging.

A draw takes the short path where its record is next, only its bank and inline groups moved, its draw fields but the
numbers are the same (`kr_call`), and the draw before's draw is still the last of the open run in the same pass and
command buffer. Nothing was recorded after it. Then the kept resolve's checks run as on the full path (`draw_find`,
`kr_holds`), and the pool map's words and the global buffers' places (`cont_storage_same`) must be the draw
before's. The short path does the kept resolve's notes, takes a block in the same window, gets each bank's address
(`cb_address`) and the indices (`vin_get`), writes the block from the copy with its own first instance and bank
words, and records the draw into the run, then `draw_commit`. A check that fails takes the full path.

The runs (one race demo, the test copy, the flags of the other steps):

| | Full setup | Short path |
| --- | --- | --- |
| A continuation draw | 1,481 ns | 482 to 543 ns |
| Draws a window of 600 presents | | about 1.9 million |
| Renderer thread a present, the same window of about 5,000 records | 12.79 ms | 11.50 ms |

With `draw_state_check=1` each draw that would take the short path took the full setup, which was compared with the
short path's block, push, index type, targets and run. Over about 537,000 compares, none differed. About 1 in 500
showed another pass at a scene's load: the check resolves each kept draw in full, and those uploads end the pass,
which the kept resolve does not do. The stage sets of the full-resolve draws cost the same on both sides in the same
window (constants 189 against 188 ns, storage 48, textures 251 against 254).

Not measured yet: the frame rate in the race, because each run of these was stopped by hand at 35 to 55 s with one or
two race windows a side. The draws that keep no continuation are mostly those without a kept resolve (about 400,000
a window), stages with banks that are not by address or other parts (about 360,000), and streams that the draw's
vertices size (about 300,000). Next: a block shared by the draws of a run whose bank addresses are also the draw
before's (no count yet), and step 4.

#### The draws resolved in full, by part

The draws that phase 1 does not keep are the larger part of the renderer thread: about 3,070 a present at about 3.1
us each (9.6 ms), against about 3,430 kept draws at 1.5 us (5.1 ms). Two runs (probe, not committed) put timers on
them alone, with `draw_kept_resolve` at 1 and `tex_part_mapped` at 1. About 85% of them still find their entry in the table
(`draw_find`), and 15% make their programs and pipeline key. In ns a draw:

| Part | Entry found | Made | What it is |
| --- | --- | --- | --- |
| `vk_frame_check` | 220 | 134 | the periodic submits (12 a present) and the checks of the frame's rings |
| `draw_find` | 112 | 134 | the hashes of the groups and the table's lookup |
| The shaders | 9 | 234 | `draw_shaders` |
| `read_targets` and the targets | 80 | 95 | |
| The fragment key | 379 | 583 | `fs_key`: the fragment program's textures resolved (`tex_resolve`) |
| The pipeline key and the plan | 62 | 197 | |
| The rest of the resolve | 89 | 51 | |
| Vertex streams | 234 | | |
| Storage | 109 | | |
| Stage sets, 2 a draw | 1,095 | | each: constants 176, storage 49, textures 248, images and the set 51 |
| Indices and the pass | 189 | | |
| Binds and record | 390 | | pipeline, blend and sets 104, vertex input and dynamic state 101, push 42, the draw 76, the commits 67 |

The textures are the largest part: the fragment key and the stage sets' textures parts are about 870 ns a full draw,
about 2.7 ms a present. The constants of the two sets are 352 ns.

The share of the periodic submits was tested by a setting alone. With `vk_submit_every=4096` (Eden's), the periodic
submits went from 13.1 to 0.5 a present, but the setup of a full draw went from 1,648 to 1,759 ns, and the frame rate
did not go up (one run a side, 40.5 and 35.4 against 41.0 and 41.5 fps at the same time of the race). So the submits
are not what makes these draws full, and 512 stays.

So a cut of the full draws starts at their textures. The GPU route is 3c: the pool map gives each handle's record on
the GPU, and the program reads it through the texture table, so a draw resolves no texture on the CPU. What stays on
the CPU is the surface use of each texture (its layout and the order of later writes), which the GPU cannot see.

**The skip again, on top of the kept textures part (2026-11-29).** The shelved skip (`pool_map_skip` at 2, commit
`79d3a05e6` on `shelve/pool-map-skip-on`) was put on this branch's head, with `tex_part_mapped` at 1, and run in the race
for 150 s a side with one binary and a warm cache:

| | Skip off | Skip on |
| --- | --- | --- |
| Frames a second (the last window) | 44.2 | 41.8 |
| The renderer thread a present | 7,713 records in 17.30 ms | 7,777 records in 18.04 ms |
| A full draw: resolve, setup, binds (ns) | 1,124, 1,618, 390 | 1,171, 1,584, 389 |
| The textures part of a stage set (ns) | 170 | 155 |

The textures part is already small: the kept part (`tex_part_mapped`) answers 58% of the parts, and the average is 170
ns, not the 248 ns of the splits before it. A skipped slot still claims its record, notes the read or touches the
texture, notes the sample for the batch probe, asks the layout, and touches its table slot. A set with a skipped slot
also loses the kept part. So the skip saves 15 ns a set, and the run on lost 0.7 ms of the renderer thread
elsewhere. The skip stays shelved. Bindless textures through the pool map are already what the draws use, so the
textures of a full draw are at most about 0.7 us of it now, and no change of the texture path alone can take more.

## The gain

From the costs above, on the renderer thread, a present:

| After | Same-state draws | Other draws | Renderer thread |
| --- | --- | --- | --- |
| Now | 1,741 ns | 3,074 ns | 16.7 ms |
| Phase 1 | about 1,500 ns | about 2,600 ns on a hit | about 14.5 to 15.5 ms |
| Phase 2 | about 1,200 ns | about 2,100 ns on a hit | about 12.5 to 13.5 ms |
| Phase 3 | about 300 ns | about 300 ns on a hit, the full cost on a miss | about 5 to 6 ms |

The last row assumes that about 80% of the other draws hit a template (step 7 found 79.5% of draws with a state of
the last frame) and that a miss costs its full 3 us. Phase 0 replaces these assumptions with a measurement. At about
5 to 6 ms a present the renderer thread is no longer the limit. The game's thread or the GPU then sets the rate, so
this table gives no frame rate.

## Risks

1. **The fragment key's texture bits.** See phase 2. A wrong bit draws a wrong variant and gives no error.
2. **The inline blocks.** The front end changes `DS_INLINE` between draws (bank 0 holds the base vertex). Each packet
   must point to its own copy, in the order of the draws.
3. **Pages that the mirror refuses.** A bank that the mirror does not serve (`vk_mirror_served`) has no device address.
   That draw takes the CPU path and ends the run.
4. **Vertex buffers that move.** They need device addresses (`VK_KHR_buffer_device_address`) or one large binding
   with offsets.
5. **Targets and passes.** A template cannot keep a pass: each draw still notes its targets' reads (`vk_rt_note_read`),
   and a note can end the pass.
6. **Correctness.** With `draw_state_check=1` each draw runs the full path, and the template's result is compared with
   it. Each phase must keep that clean in the race demo and in the open world.

## Phase 0: the template probe

The probe (in the worktree, not committed) counts, over each log interval:

- the draws with a pipeline, and those that find their template in the same present, in an earlier present, or not;
- the template-presents (each template counted once in each present that used it);
- the hits whose texture handles differ from the template's last draw;
- the fragment keys that differ from the last of the same programs;
- the same for the draws whose groups changed.

Results in the race demo (`draw_merge` at 0, 3.88 million draws in 600 presents, the last full interval of a 120 s run):

| Count | Value |
| --- | --- |
| Draws that find a template of the same present | 94.8% |
| Draws that find a template of an earlier present only | 5.2% |
| New templates | 0.0% (about 18 a run, all in the first interval) |
| Templates a present | about 340, so about 19 draws for each |
| Draws whose groups changed, that find a template | 100.0% of 1.36 million |
| Hits whose texture handles differ from the template's last draw | 20.2% |
| Draws with no texture handles read (no stage set ran its textures part) | 7.3% |
| Fragment keys that differ from the last key of the same programs | 0.0% |

So the 35% of draws whose groups change do not have a new state. They go back to one of about 340 states of the
present. The estimate's 80% hit rate for them is 100%, and phase 3's row of the gain becomes about 300 ns for all
draws: about 2 ms of draws a present, and the renderer thread at about 4 to 5 ms.

The fragment key did not change once for the same programs. Its texture bits come from the programs in this game, so
phase 2 can key them by the programs, with no header bits in the shader. One draw of five has other texture handles
than the template's last draw, so the handles must be read for each draw (on the GPU, in phase 2), not kept in the
template.

A second run had the GPU paths that exist on: `draw_merge` at 1, `gpu_resolve` at 1 and `pool_map=1`. The template counts
stayed the same (94.8%, 5.2%, 0.0% new, 20.2%, 0.0%). The setup a draw, in ns, with the probe's own cost in both:

| Draws | Paths off | Paths on | Changed parts (off, on) |
| --- | --- | --- | --- |
| Same state | 2,087 | 2,103 | binds and record 498, 296; textures 214, 295; constants 352, 398; resolve 554, 645 |
| Other states | 3,274 | 3,391 | binds and record 550, 413; textures 381, 511; storage 93, 224; constants 418, 462 |

Merge saves about 140 to 200 ns of binds a draw. The pool map and the GPU resolve add more than that in the stage
sets, because the CPU still looks up each texture and bank, and then writes the GPU's words too. So the GPU paths that
exist do not take the lookups off the CPU. That is what phases 2 and 3 must do: the CPU writes the raw handles and
addresses, and does no lookup.

### The resolve that exists, by its path

The resolve has a template table already: `g_draw` and its `DrawKept` entries, which `draw_find` finds by the hashes
of the programs, blend, raster key, transform feedback and target formats (1,024 entries, 256 sets of 4 ways). A probe
timed each draw by the path that `draw_find` took (the GPU paths on, the template probe out, 600 presents):

| Path | Draws a present | Resolve | The whole draw | Resolve a present |
| --- | --- | --- | --- | --- |
| The last draw's entry | 4,883 | 452 ns | 1,913 ns | 2.21 ms |
| An entry of the table | 1,139 | 1,144 ns | 3,654 ns | 1.30 ms |
| A new entry | 431 | 1,349 ns | 3,654 ns | 0.58 ms |

About 490 draws a present make their entry again, and almost each one puts another out: entries of one key with other
vertex formats share a set of 4 ways (2.35 million vertex format checks failed in 600 presents). A larger table saves
only the 200 ns between a new entry and a table entry on those draws, about 0.1 ms.

On a hit, the resolve's 452 ns has no large part. The sampler puts about 550 samples on more than 100 lines of
`render_draw_main` before `resolved:`, with no line above 3%, and the rest in `draw_find`, `draw_holds`, `fs_key`,
the target checks and `rt_bytes`. So phase 1 is the fast path of `draw-fast-path.md`: a hit takes the kept outputs
after one check, and runs none of those lines. Its ceiling is the resolve, 4.1 ms a present. With a check of about
200 ns a hit, it saves about 2 ms.

The stage sets take more: 854 ns on a same-state draw and 1,223 ns on the others, about 6.3 ms a present. Phases 2
and 3 remove them.

### Phase 1 as built: the kept resolve

`draw_kept_resolve` at 1 keeps the last draw's resolve (a `DrawPrep`, as `draw_prep` fills it) when no step of the
resolve is one that a draw made ahead fails. The next draw takes it when `draw_find` gives the same entry, the groups
but `DS_BIND`, `DS_VBUF`, `DS_INDEX` and `DS_INLINE` and the bindings past the banks are the same, its draw fields
but the numbers are the same, the stamps of `prep_stamps` did not move, and the fragment program's handles are the
fragment key memo's. It then notes the reads of its targets and textures, as the memos' hits do, and skips the rest
of the resolve.

- `draw_state_check=1`, 120 s: 255,050 draws compared with their own resolve, none differed.
- Taken: 2.32 million draws in 600 presents, about 3,870 a present (60% of draws). Not taken: 848,000 another entry,
  611,000 none kept (the draw before kept none), 314,000 not kept for textures before the fragment program, 255,000
  other groups, 167,000 other fragment handles, 105,000 stamps moved.
- The resolve of the draws on the last draw's entry went from 452 to 370 ns: about 0.3 ms a present.
- A/B, 2 runs of 60 s a side, the same build: 44.3 fps off, 45.2 fps on, inside the noise of the demo.

The gain is small because a hit still pays the entry of `render_draw_main` (its 28 KB stack frame and probe, the
frame check) and `draw_find`: the sampler puts 375 samples there, 56 in the kept check and 42 in the restore. The
resolve of a draw is mostly that fixed entry, not its lookups. So the cut of the resolve that is left is a draw path
that does not enter `render_draw_main` for a kept draw at all. That is phase 3: the packet of a draw.

**A kept resolve for each entry (probe, 2026-11-29).** The draws that fail for "another entry" and "none kept" are
half of the draws that take the full resolve. A probe kept each entry's last kept resolve, with its fragment key memo,
in a table of 1,024 by entry. Where the draw before's failed for those two reasons, it ran the same checks against the
entry's own one. In one window of 600 presents of the race:

- With the checks as they are, none held. Each failed at the groups: the front end gives a group a new generation at
  each change, so a pattern of A, B, A never comes back to A's generations.
- With the key's groups taken as `draw_find` matched them (by content), and the targets, the dynamic state and the
  viewports compared by bytes: 64,116 held, of 836,078 (7.7%). The others failed for the key (200,560, the entry
  held another key since), the groups (159,429: the bytes of the dynamic state differed for 101,260, of the viewports
  for 51,716, of the targets for 29,688), the stamps (107,841) and the handles (102,049).
- Where the stamps failed, all of them moved together (the frame, the present, the epoch of the write watch), and the
  resolves that held were 15 draws old on average. An entry's resolve holds inside one frame. It does not hold across
  frames, because the stamps of `prep_stamps` move at each present.

So the gain is about 107 draws a present at about 2.2 us each, about 0.2 ms. A kept resolve that holds across frames
needs a check of each read it made, in place of the stamps, and that is the full resolve's memos again. This change is
not built.

#### Built: `draw_kept_entries` at 1 (2026-11-29)

The entry's resolve was built behind `draw_kept_entries` (off by default). It gained nothing (the table below), and
its code is gone. Each entry kept its last resolve in one
of 128 slots, with the bytes of its groups, the targets memo and the fragment key memo. A draw whose draw before's
resolve doesn't hold tries its entry's. It compares by bytes each group whose generation moved, and puts the two memos
back when it takes the resolve. A probe of what differed showed that the bytes the resolve doesn't read made most of
the failures: of 545,000 draws that failed on their groups, 274,000 had another vertex stage depth word alone, 72,000
other scissors, and 124,000 other attributes of the vertex format. Only the setup after the resolve reads the depth
word and the scissors, and the resolve reads the vertex format only through the entry, which `draw_find` checks with
`vertex_format_holds` on each draw. So the compare leaves those out (`g_kr_read`).

With `draw_state_check=1`, 457,000 kept resolves were compared with the full resolve, 157,000 of them an entry's, and
none differed. In the race with `draw_batches` at 0, one run a side (last window of 600 presents):

| | Off | On |
| --- | --- | --- |
| Draws on the kept path | 353,000 | 693,000 (395,000 their entry's) |
| Draws resolved in full | 1,850,000 | 1,470,000 |
| A full draw: resolve, setup, binds (ns) | 1,037, 2,190, 448 | 1,264, 2,511, 457 |
| The resolve, all draws | 1.98 s | 1.99 s |
| The setup, all draws | 4.49 s | 4.47 s |
| The renderer thread | 16.72 ms a present (7,788 records) | 16.62 ms (7,691 records) |

So it gains nothing. The draws it moves had full resolves of about 200 ns, because their memos hit. The full
resolve's average of about 1,040 ns comes from the few draws that miss their memos. The next step is to time each
full resolve, and to split the slow ones by the memo that misses.

### Phase 2 as built before

Step 2 of item 7b in `draw-cost.md` is phase 2 on the CPU side: with `pool_map_skip` at 2, a plain slot whose pool map
record is valid binds through the map with no resolve, view or sampler of its own. It is on the branch
`shelve/pool-map-skip-on`. In the race with `draw_batches` at 0, 2 runs a side: no map 46.95 fps, the skip 45.65 fps,
and the renderer thread the same (2.11 and 2.10 us a record). So phase 2 gains only together with phase 3, where a
kept draw does not enter the draw path at all: then the slots that the map holds need no work on the CPU.

The probe's hashes cost time of their own (about 41 fps in that run, with a cold driver cache), so its run gives
counts, not times.

## Gates

- Phase 0: template hits of at least 80% of draws, and fragment keys that change for the same programs on few
  draws. If the keys change often, phase 2 needs the header bits in the shader first.
- Each phase: `draw_state_check=1` clean, then an A/B of 2 runs a side, 60 s each, the renderer thread's ms a present
  and the fps.

## Tried and dropped

These changes were built or probed for the templates and the continuation draws, and gained nothing. They are listed
here so that nobody builds them again without a new reason. The numbers come from the race demo with
`draw_batches` at 0, from the probe's own timers or counts. The commit gives the full record.

| Try | What it gave | Why it went | Commit |
| --- | --- | --- | --- |
| A cache of 16 texture parts a stage | 65% kept in place of 58% | Its key cost as much as it saved | 0f369a9e3 |
| Texture parts kept by events (the step 2 shadow, 1,024 parts a stage) | 4,027 of 7,283 sets claimed, but the stage's last part keeps 4,220 already, so at most 0.38 ms a present | The generation checks and the write intake cost about 0.65 ms a present | 400bd07da |
| The pool map's skip of a valid record (`pool_map_skip`) | 0 wrong claims and about 20,400 right claims a present. With the kept textures part, the textures part of a stage set went only from 170 to 155 ns, and the renderer thread rose from 17.30 to 18.04 ms a present | A skipped slot still does its notes and touches, and a set with one loses the kept part. The code is gone | ed1f6bd5f, 8b02ea38f, 444670021 |
| A kept resolve for each template | About 0.1 ms a present, and the setup rose 0.33 ms | The draws that it moves are the ones that the memos made cheap already. A cut must remove a draw's setup, not make its lookups cheaper | ba0fbba3a |
| A kept resolve for each entry, by generations, then by bytes | None held by generations (A, B, A never comes back to A's), 7.7% by bytes, about 0.2 ms a present | Too small | 6db7fe76d |
| `draw_kept_entries`: each entry keeps its last resolve in 128 slots | The kept path took 693,000 draws a window against 353,000, but the resolve and setup stayed at 1.99 and 4.47 s against 1.98 and 4.49 s, and the renderer thread at 16.62 against 16.72 ms a present | The draws that it moves had full resolves of about 200 ns. The code is gone | 3438d8114 |
| The texture rebind of continuation draws (`draw_cont_textures`) | About 44,000 draws a run took the short setup with other fragment textures | It saved no time, and the code is gone | 98e4bd487, 2d46e5d6e |
| A read of each draw block from staging, as a probe | The frame rate fell to about 3 fps | The staging of the blocks is write-combined. Never read it on the CPU | 27ac8e971 |

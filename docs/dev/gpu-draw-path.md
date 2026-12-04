<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# A draw path that reads guest memory on the GPU (design, built in part)

The settings that this page names to turn its steps on are gone. The mirror sync that binds, the GPU resolve, the
constant banks by address, the draw runs, the kept resolve, the continuation draws and their inputs, the kept texture
parts of mapped programs, and the Maxwell texture table and vertex fetch are now the only path. `draw_state_check=1`
runs the compares that their check modes ran. The kept entry resolves, the texture rebind of continuation draws and
the pool map skip shadow gave no gain, and their code is gone.

## Index

* [The problem](#the-problem)
* [What exists now](#what-exists-now)
* [The design](#the-design)
* [What a draw does then](#what-a-draw-does-then)
* [Hazards](#hazards)
* [The gain](#the-gain)
* [Steps and gates](#steps-and-gates)
* [Measurements before step 1](#measurements-before-step-1)
* [Measurements of step 1](#measurements-of-step-1)
* [Measurements of step 2](#measurements-of-step-2)
* [Measurements of step 3 (SM86)](#measurements-of-step-3-sm86)
* [Measurements of step 3 (Maxwell)](#measurements-of-step-3-maxwell)
* [Measurements of step 4](#measurements-of-step-4)
* [Measurements of step 5](#measurements-of-step-5)
* [Measurements of step 5 (Maxwell)](#measurements-of-step-5-maxwell)
* [Measurements of step 6](#measurements-of-step-6)
* [Tried and dropped](#tried-and-dropped)
* [Out of scope](#out-of-scope)

## The problem

With `draw_batches` at 0, one game's world on an RTX 4090 runs at about 41 fps. The renderer thread is the limit: it
runs about 8,700 records in 21.4 ms of each 24.4 ms present. The GPU is busy 6.9 ms of the present, and the front end
4.7 ms. A draw costs the renderer thread about 2.6 µs (`draw_timing=1`, ns a draw):

| Phase | ns | What it does |
| --- | --- | --- |
| resolve | about 530 | the kept draw state, the fragment key (`fs_key` 191), the targets |
| vertex buffers | about 350 | two stream lookups (226), the prefetches |
| storage | about 130 | the read-only storage ranges |
| stage sets | about 890 | two stages: constants 186, storage 73, textures 140, images and the set 65 each |
| the rest of the setup | about 200 | indices, the pass |
| binds and record | about 500 | the pipeline, sets, push data, the draw command |

Most of this work turns guest addresses into Vulkan resources one draw at a time, and checks that the guest bytes did
not change. Memos already keep most of the results. A probe of the steps found that a memo hit costs about what the
lookup costs, because both wait on memory: the vertex memo in mode 0 kept 67% of 12,400 lookups a present and cut the
phase from 370 to 351 ns. The earlier rewrite plan (dirty marks for each state group) measured its ceiling at about
3.5 ms a present. A larger gain needs less work for each draw, not cheaper checks of the same work.

## What exists now

- **The mirror** (`mirror.c`). One sparse buffer of the guest address space, with memory bound in 2 MiB granules as
  bindings touch them. A slice's offset is the guest CPU address. It syncs at each binding (`vk_mirror_slice_at`):
  the write tracking names the pages that the CPU wrote, `diff_run` copies only the bytes that differ from a host
  shadow, and GPU landings come in through `gpu_mem_dirty_runs`. Today a lookup binds the mirror in place only where
  the mirror has writes of its own on the range or owns it (`buffer.c` near line 4693). Only the Ounce compute
  programs that log their writes put data into it.
- **Reads by address.** The Ounce programs read their global buffers by device address from the draw's record
  (`SH_RECORD_GBUF`, `gbuf_pointer` in `sm86_translate.c`), and their vertex programs fetch their own attributes the
  same way (`vertex_fetch`, `fetch_records`). This needs SM86, `bufferDeviceAddress`, `shaderInt64` and memory that
  is not UMA. A Maxwell vertex program that fetches takes each attribute's format from its pipeline, a specialization
  constant for each attribute (`SH_SPEC_FETCH`, `PipeKey.vs_fetch`), so the driver compiles the decode of that format
  alone, as a device's vertex input does. The stream's address, length, stride and divisor stay the record's. One
  program drawn with two vertex formats takes a pipeline for each.
- **The per-draw block.** Each graphics stage of an Ounce draw reads its push words from a block in a window
  (`g_draw_block`), and the push is only the block's offset.
- **Textures on the GPU side.** With descriptor heaps and the pool map, a texture-table program finds its view and
  sampler from a word for each slot and a GPU map of the TIC and TSC pools (`pool_map_gpu.c`).
- **Not in the code:** a constant bank read by guest address, a sync of the mirror at each submit, a draw record that
  the GPU reads in place of bindings.

## The design

1. **The mirror syncs once for each submit, on the GPU.** Before a submit (`submit` in `cmd.c`), the CPU names the
   pages that the mirror holds and that changed since the last sync: the pages that the write tracking found written,
   and the pages that the runtime wrote (the write watch). It copies those pages whole into staging, with no compare,
   and one `vkCmdCopyMemoryIndirectKHR` copies them into the mirror. No host shadow is necessary, because no program
   of these draws writes the mirror. A draw recorded in the next submit then reads the mirror at the guest CPU
   address, with no lookup of its own. Imports of guest memory are not the source. The write tracking does not watch
   an import's pages, and a draw that finds an import binds it in place over PCIe (measured below).
2. **Constant banks by address.** The translator reads a bank that the game binds by address as a load from a 64-bit
   base and an offset, as `gbuf_pointer` does for global buffers, with the bank's guest size as the bound
   (`SH_DRAW_CB_SIZES` exists). The base is the mirror's device address plus the bank's CPU address. Banks that the
   command stream writes (the inline banks, constant buffer updates between draws) stay in the windows: their bytes
   change between two draws of one submit, and the mirror holds only one copy.
3. **The draw block holds the addresses.** For each stage, the block gets the bases of the banks that the program
   reads by address, next to the vertex streams' addresses that `fetch_records` writes now. The CPU writes the
   block from the draw state's bank addresses through the GMMU memo, with no lookup and no copy of the bytes.
4. **One index buffer binding.** The mirror is bound as the index buffer once for each command buffer. A draw gives
   its index range as `firstIndex` = the CPU address over the index size, plus the draw's first index. A range not
   aligned to the index size keeps the current path.
5. **Then the merge.** A draw is then a block and a draw command. Draws in a row with the same pipeline and sets
   become rows of one buffer, which `VK_EXT_device_generated_commands` (push data tokens with descriptor heaps) or
   multi-draw can take in one call. The merge probe measured 63% fewer calls for that grouping. A third form is
   `vkCmdDrawIndexedIndirectCount` (`VK_KHR_draw_indirect_count`, core in Vulkan 1.2, so nearly every desktop driver
   has it): the rows are indirect draw records, the count is a word in a buffer, and each draw finds its block by
   `gl_DrawID` (`shaderDrawParameters`). It needs no device-generated commands and no change of push data between
   the rows, as each row's block holds what the push held.

The textures stay on the current path at first. A texture view is an image that the runtime makes, so the CPU must
still resolve a TIC to its surface. The resolve mark of `claude/renderer-cuts` (0f034cff5) and the texture repeat
skip in its notes keep that work for draws that repeat.

## What a draw does then

| Step | Now | Then |
| --- | --- | --- |
| constants of a bank by address | a lookup, a check, a copy into a window, a push of the offset | an address in the block |
| vertex streams | two lookups with their checks | two addresses (the fetch path), or one bind of the mirror |
| indices | a lookup | `firstIndex` from the address |
| read-only storage | a lookup and checks for each slot | an address in the record |
| stage set | made or kept for each draw | the same while the program and textures stay |
| textures | as now | as now |

## Hazards

- **Bytes that the command stream writes.** Constant buffer updates (`R3D_CBIND` data, the inline banks) change a
  bank between two draws. They stay in the windows. A bank that the game both uploads to and reads from memory in one
  submit must take the window for that submit: the front end knows the upload's range, and marks the bank.
- **GPU results not landed yet.** A draw that reads bytes a GPU result covers must read the result. In the design,
  every GPU writer that the mirror holds writes the mirror (the Ounce compute path does this now). A result in a
  separate buffer (`g_out`, owned ranges) lands into the mirror on the GPU before the submit that reads it, or the
  draw keeps the current lookup. The per-draw `pend_hit` becomes a per-submit pass over the results added.
- **CPU writes inside one submit.** A periodic submit comes about 13 times a present. A CPU write that lands between
  two draws of one submit goes to the next submit's sync. Today the draw's lookup reads the bytes at its setup, which
  is also after the game submitted. Measure the writes that hit a range read in the same submit (below) before step 2.
- **The shaders' cost.** A load by address goes through the GPU's L1, not its constant cache. A scratch test on the
  RTX 4090 found it as fast for small banks and faster for large ones (below). Other GPUs can differ, so step 3
  measures the GPU's busy time again.
- **Memory.** The mirror binds only granules that bindings touch. The sync copies whole written pages, more bytes
  than a diff, and the mirror needs no host shadow for these granules.
- **Devices.** The path needs sparse buffers, `bufferDeviceAddress`, `shaderInt64` and
  `VK_KHR_copy_memory_indirect`. UMA keeps its reads in place.
  The current path stays for other devices and for the programs that are not SM86.

## The gain

If the constants by address remove the constant part of both stage sets (2 x 186), the stream and index lookups
(about 300 of 350) and most of the storage (about 100 of 130), a draw saves about 770 ns, about 5.6 ms of the 21.4 ms
a present. The renderer thread then needs about 15.8 ms, about 55 fps if nothing else limits. The merge and the
resolve mark come on top. Each number here is an estimate from the phase timers, and the steps measure each one.

## Steps and gates

Each step keeps `draw_state_check=1` as clean as the base, keeps the picture of the scene, and shows its gain in the
phase line of `draw_timing=1` and in the renderer thread's ms a present.

1. **The sync at each submit, on the GPU** (`gpu_mirror_sync` at 1), with the current lookups still on. A draw's
   binding marks its pages as held, and the first copy of a page comes from staging too. The queued writes of the
   front end (`gq_run`'s `GQ_WRITE` and `GQ_WRITE_CB`) reach the write watch, so their pages go with the next sync. A
   check mode (`gpu_mirror_sync` at 2) compares the mirror with the guest bytes, for an eighth of the bindings, in a
   compute pass at the binding's place in the stream, and counts the words that differ. Gate: no difference in the
   world scene. Step 2 must put a queued write into the mirror before a draw of the same submit that reads its pages,
   or keep the lookup for that draw.
2. **Bindings from the mirror** for the vertex, index and read-only storage ranges (`gpu_mirror_sync` at 3). A draw
   binds the mirror at the guest CPU address where each page of the range was copied by an earlier submit's sync,
   the runtime has not written it since, the tracking tells of no CPU write since that sync, and no GPU result over
   it waits to land. Other ranges keep their lookup, a queued write of the same submit among them (the write watch
   marks its pages). The check mode compares the mirror with the bytes that the lookup bound. Gate: no difference
   in the world, and the vertex buffer and storage phases drop.
3. **Constant banks by address** in the translator and the draw block (`cb_address` at 1). An SM86 vertex or fragment
   program reads each bank below `uniform_cbufs` from a 64-bit base in the per-draw block (`SH_DRAW_CB_BASE`), and
   the bank's size there bounds the reads. A bank that the mirror serves takes the mirror's address of its bytes.
   Every other bank (inline, written in the submit, under a GPU result) takes the address of today's copy, so the
   program has one form of load. The Maxwell translator does the same, and its block holds only the sizes and the
   bases. Gate: `snx-shaderc --validate` on the corpus, the same picture, the constants phase drops, and the GPU's
   busy time stays within 10%.
4. **Remove the per-draw checks** that the sync makes redundant for those draws. Done for the pending results: the
   mirror keeps a bit for each page that a result of `g_pend_blk` covers. The watch of the pending pages sets it at
   each add and each landing, and each sync sets it again from the results that are left. A read of the mirror
   refuses those pages, with no lookup in the draw. Only the writes in place (UMA) keep their check.
5. **The merge** (`draw_merge` at 1). Done for SM86. The push of an SM86 draw is only where its block starts, so its
   vertex program finds its block at the push plus `DrawIndex` blocks, and gives that place to the fragment program in
   a flat varying (generic 24, `SH_DRAW_INDEX_LOCATION`). A program whose SPH uses that generic keeps the push. A draw
   that records nothing after the draw before it, of the same kind, whose block is the next one, joins the run of
   that draw. Each draw keeps its own counts and first instance in its indirect record. The run is one `vkCmdDraw*Indirect` from staging, and a run of one draw is a plain draw. The
   run waits in `render.c`, and the next command of any thread records it first (`rec_run_end`). A Maxwell program
   reads each word of its push from the block's copy of the draw's words (`shader_push_read`), and only the block's
   place (`SH_PUSH_BLOCK_AT`) from the push. So a Maxwell draw that can join pushes only that uvec4. A pre-draw
   capture reads its stamp the same way, so its draws join runs too. The place a Maxwell fragment program takes from
   the varying is each invocation's own, and every word read through it was a load for each invocation. So its code
   is a function of the place: the entry point calls it with the place of the subgroup's first invocation where
   every invocation has that one, and the compiler then loads each word once for the subgroup; else with each
   invocation's own (`by_place` in `spirv_translate.c`). This needs subgroup operations in fragment programs, and a
   program of the pixel interlock keeps its code in the entry point. A bank's word by address is read through a
   block whose word is `NonWritable` (`spv_emit_load_address_readonly`): without it a driver loads the word for
   each invocation even where the address is the same in all of them.
6. **Fewer draws after the merge.** Count the Vulkan draw calls a present that remain after step 5, and why each run
   ends: a change of pipeline, of a set, of a render pass, or a barrier. If many remain, find the cause that ends the
   most runs, and cut it. Examples are draws that differ only in a dynamic state that the block can hold, sets that
   differ only in textures that the texture table can hold, and render passes that split for a clear or a copy that
   the GPU can do in the pass. Gate: the count of draw calls a present and the renderer thread's ms a present drop,
   with the same picture. Also probe a reorder: in each span where the order does not change the pixels (depth less
   with writes, no blend, no stencil writes, the same targets), count the calls if the draws were grouped by their
   state. A reorder needs the block's place in each indirect record, not the adjacent blocks of a run.

   Done: a draw with another count of instances or another first instance joins a run (each indirect record holds
   its own, where the device has `drawIndirectFirstInstance`). An SM86 fragment program that reads nothing of the
   block takes the mark that it can be in a run. Each recording slot takes its draw blocks from a part of the stage
   ring of its own, 256 blocks at a time, so that another stage between two draws leaves no gap between their blocks.
   A Maxwell pre-draw capture reads its stamp through `shader_push_read`, so its draws join runs too. The
   pipeline binds that end the most runs now all change a program, so dynamic state cannot remove them, and the
   renderer thread spends most of its time before the binds (the measurements below).
7. **Cut the setup of each draw, then give its lookups to the GPU.** The setup costs 2,434 ns a draw on the renderer
   thread in the Switch 2 world (the measurements of step 6). A batch worker of step 9 that sets up half the draws
   at that cost still leaves the renderer thread most of a present, so this step comes first.

   Cut so far: where the GPU mirror serves a draw's constant banks, vertices and indices (`gpu_mirror_sync` at 3), the
   draw no longer prefetches the buffer cache's entries for them, which no lookup then read (the buffer cache served
   4,200 of 3.4 million constant banks in 600 presents). The setup to the binds went from 1,335 to about 1,250 ns a
   draw, and the world from about 46.0 to 47.6 frames a second. Tried and dropped: a memo of the mirror's answer for
   each range, under the stamps of the storage memo (`StorageRecent`). It kept 43% of the lookups, but the time of a
   lookup stayed the same (about 150 ns a draw for the constant banks, 110 for the vertex streams): a kept answer
   misses the cache as the lookup did. The rest of the setup is spread over lookups of about 30 to 40 ns each, each
   a cache miss, so the next cut must touch less memory a draw, not skip work.

   A probe matched each draw of that world (about 7,280 a frame) with the draws of the last frame. 79.5% had the
   state of a draw of the last frame (the pipeline entry, the programs, the targets and the textures), and 55.0% the
   same vertex and index ranges too. Only 10.8% had it at the same place in the frame, and 1.6% in the same order.
   0.7% also had the same constant banks. So a memo of each draw's results by its state can work, and a record of
   them in draw order cannot. The constant banks need a lookup each draw.

   A second probe timed the mirror's lookups of the constant banks, vertices and indices: about 8.9 a draw, 30 ns
   each, 94% served. Reading the stamps of the storage memo takes 8.5 ns, so the stamps were not the cost of the
   memo above. A lookup costs about one cache miss, and so does the memo's own entry. Only 10.7% of the lookups fell
   in the pages of the last range served of their kind, and 44.6% within 64 KiB of them, so a memo of the last span
   does not cover the constant banks either. A memo of each draw by its state would save the vertex lookups of the
   55% of draws that repeat their ranges, about 4 of 30 ns each, less the miss of its own record: about 40 to 150 ns
   a draw with the textures part, under 1 ms a present. Reading the storage memo's stamps once for each stage, not
   once for each slot, left the storage part of a stage set at 100 to 107 ns: there the stamps are read about once a
   set already.

   A memo of each draw's vertex streams as the mirror served them (one record for each set of streams, kept from
   frame to frame without the submission stamp, as a served range stays served past a sync) kept 61% of the draws'
   streams (1.94 of 3.18 million in 600 presents). The vertex part still went from about 306 to 356 ns a draw: the
   12 stamps, the record's own miss and the check of the owned ranges cost more than about 4 lookups of 30 ns. So
   no memo on the CPU gains here. What remains is to give the lookups to the GPU.

   A lookup of the mirror does three things for a range: it finds the range's guest CPU address (the GPU MMU's run),
   it marks its pages held (the sync copies only those), and it checks that the mirror has the range's bytes. The
   check refuses pages that the sync has not copied yet (the sync runs at the end of the submission's command
   buffer, after the draws: 302 of 377 read-only storage ranges a present were refused for this), pages under a
   result that has not landed, pages the CPU wrote since the sync, and ranges the GPU owns. The GPU can do the first,
   and the other two can move to the submission:

   - **7a. The sync before the draws.** Record the sync's copies in the frame's upload command buffer (`f->up` in
     `submit`, `cmd.c`), which runs before the frame's command buffer, and not after the draws. Then the pages that a
     submission binds first are copied before its draws read them, and the mirror refuses them no more. The bytes are
     the CPU's at the submit, after each draw's setup: the hazard "CPU writes inside one submit" above, measured
     before the change. Gate: the refusals "first copied at the submission's end" go to 0, with the same picture.

     Tried and not kept: a page held for the first time copied into staging as its binding held it, and into the
     mirror in the upload command buffer, before the draws (a hazard of the plan above: a queued write between two
     draws of one submission would reach the draws before it, so the copy takes the bytes of the binding's setup). It
     copied 55 of 56 pages held anew before the draws, with no loss of the device, and the frame rate stayed at about
     47.6. But in the world 0 pages were held anew in 600 presents, and the mirror still refused about 954 bindings a
     present as "first copied at the submission's end" (342 constant banks, 303 vertices or indices, 309 read-only
     storage). So those are not new pages. The likely cause: pages that each sync leaves out because the GPU owns bytes
     of them (`sync_drop` clears their synced bit, about 10 pages a present), read again and again. A draw must read
     the GPU's result there in any case, so the move of the sync gains nothing, and 7c must give those results to the
     mirror on the GPU (the hazard "GPU results not landed yet"). Prove the cause with a count of those refusals over
     pages a sync left out, before that work.

     The count proved it: each of those refusals was over a page that the last sync left out as owned (cb 344, vertex
     308, storage 286 a present), and the GPU owned the read range then for only 39 of them. The results had landed.
     Kept: `sync_first` also copies, before the draws, the pages with no copy in the mirror, and the pages with owned
     bytes go too. The owned parts keep the staging's bytes: the mirror refuses a range over an owner
     (`vk_mirror_read`), and a landing now marks its held pages dirty (`vk_mirror_landed`), as a runtime write does.
     In the world, the refusals "first copied at the submission's end" went from about 728 to 1 a present. The
     constant banks and vertices that they held are served now. The read-only storage (about 271) is now refused as
     "under a GPU result", which 7c must serve. The setup went from 1,282 to 1,210 ns a draw, and the frame rate from
     46.5 to 47.3, one run each, near the noise.
   - **7b. Held mirror blocks.** Hold each block (`MIR_G`) that a binding touches whole, not each page. The CPU then
     checks a short list of blocks that stays in its cache, not the page bits of each range. The sync copies the
     pages the CPU wrote in the held blocks (`vk_written_runs`), more bytes than now: measure them.

     Measured and not built: a probe timed the parts of each lookup with the TSC (about 6 million lookups in the
     world). The GPU MMU's run took 10.8 ns, the page bits of the granules 10.8 ns (1.00 granule a lookup), and the
     owner check 6.9 ns. The owner check is a load or two on its fast path, so about 6.9 ns of each part is the probe's
     own pair of reads of the TSC. The page bits then cost about 4 ns a lookup, and at most 11. With about 9 lookups a
     draw, 7b saves about 40 ns a draw, and at most 100, and it copies more bytes at each sync. The lookups themselves
     are not the cost of the setup: the constants part of a stage set is about 120 to 180 ns for 2 to 3 lookups. The
     time is in the work around each lookup (the binding's record, its descriptor), which 7c removes with the lookup.
   - **7c. Banks and streams by guest address.** Give the GPU a copy of the GPU MMU's runs (guest GPU address to
     the mirror's offset), updated at each change of a mapping (`vk_buf_map_gen`). The draw block holds the bank's
     and the stream's guest address, and the program reads the offset in the copy first: one load more. Ranges under
     a result or owned by the GPU stay on the lookup, which the CPU finds by their page bits (`g_pend_blk`, the
     owned region bits) with no lookup of the range. Gate: the constants and vertex buffers parts drop by most of
     their 240 and 120 ns a draw, and the GPU's busy time a present stays within noise.

     A probe of the banks read by address (24 million in 600 presents, 5.5 a draw) found less to cut than this
     estimate. Less the probe's own 7.1 ns a pair of reads of the clock: the mirror's answer took about 13 ns a bank,
     `cb_range` under 1, and `cb_get` 48 ns for each bank that the mirror did not serve. Of the banks, 86.4% were
     served, 11.2% were inline (the game's constant buffer writes), and 2.4% were refused in guest memory. So the banks
     cost about 70 ns a draw in the mirror and 38 in `cb_get`, about 110 of the 220 ns a draw of the constants parts.
     The other half is the loop and the set's own work. A table of the GPU MMU's runs on the GPU removes only the run's
     part of the 13 ns, as the CPU must still find the pages that the mirror can't serve. Expected: 20 to 30 ns a draw.
     The inline banks go to the GPU with step 8's copies of the constant buffer writes: about 30 ns a draw more.

     A probe of the vertex buffers part (305 ns a draw in the world, 1.97 streams a draw) split it into the time
     before the stream loop (163 ns), the streams' plan with the scans of the last vertex (15 ns), and the stream
     lookups (127 ns, about 50 ns a stream less the probe's clock). A stream lookup costs about four times a bank's,
     probably because a stream spans more pages of bits (not measured). The code before the loop does almost nothing:
     a second probe found no copy of a resolve made ahead (0% of the draws), 13 ns of prefetches and traces, and 8 ns
     of the async check. The draw phases read the TSC with no fence, so the cache misses of the resolve that are still
     open when the setup starts go to the first part of the setup. So about 140 ns a draw of the vertex part is
     vertex work, which 7f removes. The rest is the resolve's misses.

     The draw phases with a fenced clock (LFENCE before and after each read of the TSC) did not place those misses:
     the fences stopped the overlap of the misses, and each phase grew (render_draw_main 2,074 to 2,952 ns a draw). The
     host's sampler (`profile=1`, 12,587 samples of the renderer thread in 40 s of the world) found no load that
     stands out in `render_draw_main`. No line has more than 0.3% of the thread's samples, besides the reads of the
     TSC of `draw_timing` itself (`ph_now`, about 3.5% in all its callers). So there is no one miss to cut. The time
     is spread over the setup's loads. What the sampler did find:
     - About 22% of the renderer thread's samples are in `ZwWaitForAlertByThreadId` under a queued call of `gq_run`,
       and 1.4% under lock waits: the thread waits, it does not work.
     - The log has one finish a present at `vk_mirror_mem_need` (`mirror.c`, a CPU read of mirror bytes still
       pending): 600 finishes in 600 presents, 585 ms, about 1 ms a present.
     - `ZwGetWriteWatch` of the write scan (`plat_ww_scan`) takes about 2% of the thread.
     - `fetch_records` clears all 32 records of the block for each draw, also for a draw with 2 attributes (0.5%).

     The finish a present comes from a draw's writable storage binding (`copy_writable`, `buffer.c`) over a range
     that a program of the mirror wrote earlier in the same submission. The binding takes the range's original bytes
     on the CPU (`gmem_need`), so the program's writes must land first, and they are in the commands still being
     recorded: a finish. `vk_mirror_write_in_place`, which writes such a range in the mirror, runs only with
     `draw_batches` at 2. With that gate lifted (a run of 150 s), the finishes stayed at 600 a present: of 1,024 bindings
     the check of a CPU read back (`vk_own_cpu_read`, 1,200 presents) refused 1,017, and 6 went in place. The game's
     CPU reads these buffers back each frame, the case where in-place writes drew squares of wrong lighting
     (0cacb9a51a). So the gate is not the cause. To remove the finish, the binding must take its original bytes with
     no landing: on the GPU from the mirror, as an earlier result's bytes are copied over guest memory's
     (`pending == 2`, `out_rebase`), with the landing of the draw's bytes after the harvest of the program's.

     Done (bc830098e): the binding takes guest memory's bytes as its original with no landing, and the buffer that
     the draw writes takes the mirror's bytes by a GPU copy (`vk_mirror_slice_at`). The first try flickered. The
     publish of the mirror submits, and that submit lands the frames that are done. A draw's result over pages that
     the publish had taken, and not published yet, landed inside it. Then the publish gave the pages to the mirror
     with only its programs' bytes, and the CPU's next touch landed those over the draw's. Such a result now waits
     until the publish ends (`vk_buf_land_deferred`), and then its landing lands the mirror's page first and the
     draw's bytes over it. That occurs 250 to 380 times every 600 presents. In two runs with no flicker, the
     finishes at `vk_mirror_mem_need` went from 600 (556 ms) to about 1,100 (about 190 ms) every 600 presents, and
     the frame rate from 46.0 to 47.1 and 47.4 fps. The finishes that remain are the CPU's reads back of the same
     buffers, which need the programs' writes. They are the next cost at this place.

     Folded into 7f, not built alone. The CPU must still check the page bits of each bank and stream before the
     mirror serves it, and those bits are kept by CPU address (`vk_mirror_read`). So the CPU still walks the GPU
     MMU's run, and a table on the GPU saves the CPU nothing, but adds a load for each read of a bank on the GPU. In
     7f the CPU no longer checks each draw's ranges, and the table is the first part of 7f.
   - **7d. Read-only storage the same way**, through the address record (`gbuf_address`): about 100 of its 200 ns a
     draw.

     Measured, and folded into 7f with 7c. SM86 programs already read their read-only storage by address, and a
     range that the mirror serves already takes the mirror's address (`stage_set_`). The guest address in the record
     needs the GPU table of 7c, and the CPU still checks the page bits. A probe split the draw's storage part (115 ns
     a draw with the probe, 94 without it) as: the vertex fetch records 35%, the prepare 21 to 26%, the read of the
     programs' global addresses 18 to 20%, the alias check 10%, the prefetches 7%. Each part includes about 8 ns of
     the probe's own clock.

     Tried and dropped:
     - A cache of the mirror's device address in place of `vkGetBufferDeviceAddress` for each stream gave nothing
       (116 ns).
     - `fetch_records` with only the program's attributes (`fetch_attrs`) in place of all 32 saved about 5 ns a draw
       with no probe (89 against 94 ns). But 2 of its 3 runs had a flicker that the user saw in no other run, unlike
       the flicker of the GPU copy. A check counted 0 records in 4.2 million draws that the program read and the fetch
       did not write. The mechanism is not known.
   - **7e. The SM86 texture table**, as the Maxwell plain textures have (`2c189f52b`): the program reads the
     texture's handle and indexes the table on the GPU, and the draw writes no texture descriptors. About 150 of the
     280 ns a draw of the textures parts.

     Measured. SM86 programs already read their plain textures through the table, one word a slot. The GPU's resolve
     of the handles (`pool_map`) is in and off, as it was slower (`draw-cost.md`). What costs is the CPU's resolve of
     each slot into its word. A probe of the textures part of a stage set (150 ns a set, about 4.45 clock ticks a ns)
     in the world found:
     - Half of the sets have textures. Of those, the part of the stage's last set (`TexPart`) was kept for 58%, at
       about 4 ns, and made again for 42%, at about 328 ns each: about 46% of the textures part.
     - The key and the check that a kept part still holds: about 65 ns a set with textures, 21%.
     - The table words (`table_words`), in each set: about 29 ns, 19%.

     A second probe found why the key missed: another program than the stage's last (25% of the misses), other
     handles (40%), other targets (about 28%), and all the stamps together under 7%. Tried and dropped: 16 parts a
     stage, chosen by the key. It kept 65% in place of 58%, but the key's own time rose from about 24 to 40 ns, and
     the textures part stayed at 152 ns. A part lives only within its submission and frame (the key holds both), and
     the sets that come back in one submission are few. A part valid past them needs the texture table that the
     writes keep valid (`draw-cost.md`, its step 2), about 0.4 ms a present.

     A third probe timed each slot of a part made again (about 1.6 slots a draw), about 100 ns a slot less the
     probe's clock: the resolve with the memo's checks (`tex_resolve`) about 15 ns, the view (`tex_bind_view`) about
     18, the sampler (`tex_bind_sampler`) about 20, the layout use (`vk_surf_use`) about 8, and the checks between
     them about 40. The table words (`vk_table_words_near`) add about 13 ns a set. So the memo's checks, which the
     events of `draw-cost.md` replace, are about 15% of a slot. What a slot could skip is the path from a resolved
     handle to its word: an entry for each handle and use that holds the word, the texture and its layout lets a slot
     whose resolve the memo kept take its word with no view, sampler or table lookup (about 60 to 80 ns a slot, 100 to
     130 ns a draw).

     Done as one entry in the memo (`TexMemo.slot`) for the frame, with the view, the sampler, the layout and the
     word. Two timed runs a side, in the first world window: the textures part went from 144 and 148 ns a set to 143
     and 141, about 8 ns a draw. The view and sampler lookups fell from about 36 to 13 ns a draw, but that time held
     two clock reads of the probe at each call. What a slot made again still pays is the memo and the texture it
     touches.

     Tried in shadow and dropped: the parts kept by the write events alone (`draw-cost.md`, its step 2), keyed by the
     program, the pools, the targets and the handles with no stamps, and valid while the generations of the textures
     and of their headers hold. Over all the stages, 1,024 parts a stage, in the world a present: 7,283 sets with
     textures, 4,027 claimed kept with none wrong, but `TexPart` already keeps about 4,220 at about 4 ns, and makes
     again only 1,153 of the claimed. At about 328 ns each that is at most 0.38 ms a present, against the check of
     the generations on the 3,000 sets that `TexPart` misses (about 0.25 ms) and the write intake that the events need
     (about 0.4 ms). The estimate of 1.3 ms took the claims as mostly new.

   - **7f. GPU-driven draws.** After 7c to 7e, an SM86 draw that the mirror can serve is a record of guest state
     and a draw command. The CPU then writes only the record into a ring: the guest GPU addresses and sizes of the
     banks, the streams, the indices and the read-only storage, the texture handles, and the draw's arguments. It
     makes no lookup, no check of the pages and no set. Before the run's render pass, a compute pass reads each
     record, resolves each address through the copy of the GPU MMU's runs (7c), and writes the draw block and a
     `VkDrawIndexedIndirectCommand`. A run of draws with one pipeline is one `vkCmdDrawIndexedIndirectCount`, and
     each draw finds its block by `gl_DrawID`.

     The CPU's check of each range must go first, as the CPU cannot know a draw's refusals without it. Each kind of
     refusal must stop, or the GPU must serve it:
     - Under a GPU result (about 1,525 vertex streams and 271 read-only storage ranges a present): the result writes
       into the mirror, or lands there on the GPU before the run (the hazard "GPU results not landed yet").
     - Written by the runtime or the CPU since the sync (about 913 constant banks a present): the pages that the CPU
       wrote are copied into the mirror before the run (as 7a does). A write between two draws of one submission
       then reaches the draws before it too. So first count the writes over a range that an earlier draw of the same
       submission read. If any are found, those banks take versions on the GPU, as step 8 does for the constant
       buffer writes.
     - Inline banks (11% of the banks): step 8's copies on the GPU, read by address.
     - Owned by the GPU: the owner's landing (`vk_mirror_landed`) marks the pages before the run.

     A draw that can still be refused (a range the mirror has no granule for, an unaligned index range) keeps the
     current path and ends the run. Order: (1) the count of the writes inside one submission and of the draws that
     each kind of refusal would keep from the path. (2) The ring, the compute pass and the indirect draws, for the
     banks and the streams, with textures and storage on the current path. (3) The rest, after 7d and 7e. Gate: the
     renderer thread's ms a present drop by most of the setup that the path removes, the GPU's busy time a present
     stays within noise, and the picture is the same. Expected: of the about 1,530 ns a draw of the setup and the
     binds, 600 to 900 removed, about 60 frames a second or more, if the renderer thread stays the limit. The CPU
     still resolves each draw's pipeline and writes its record.

     Part (1), measured on 2026-11-29 in the Switch 2 world (`draw_batches` at 0, `gpu_mirror_sync` at 3, `cb_address` at 1,
     `draw_merge` at 1), a present of about 7,270 draws:
     - Draws that the mirror refuses nothing: about 2,550. Inline banks are on about 4,200 draws, but they are no
       refusal for the path: `cb_get` copies them into the upload ring and the draw block takes that copy's address.
       The other refusals are on at most about 1,410 draws (a bank the CPU wrote 410, one the runtime wrote 300, a
       vertex range under a result 270, storage under a result 260, no run 145). So 80% of the draws or more can take
       the path.
     - Reads of a range written in its submission after a draw of it read it served: 71 to 98 (15 to 27 draws).
     - The current path already reads the banks, the streams and the storage by address, from the draw block and the
       stage record, and joins a run into one indirect draw. With the checks kept, the ring removes almost nothing:
       each check gives the address the compute pass would compute. The gain is the checks themselves.
     - The checks' time (TSC around each, less an empty pair): a served bank 29 ns (34,500 a present), a served
       vertex or index range 43 ns (20,900), 1.9 ms a present in all. The refused ones and their copies 0.35 ms, of
       which the inline banks' copies are 0.25. So the sync of the CPU's writes alone saves about 0.1 ms, and the
       ceiling of the whole step is about 1.9 ms a present.
     - Dropped: a memo of the served answers for each range, kept while the submission, the write tracking's epoch,
       the runtime's writes, the pending pages' changes and the GPU mappings held. It served 24,800 checks a present
       (45%), but a hit cost 26 ns (7 of them the check of writes in place), and the misses grew. The checks cost 2.4
       ms a present with it. A check is mostly the reads of the granule's state, as a memo lookup is, so only the
       ring with the sync removes it. 32 submissions a present also end each memo 32 times.
     - Dropped: early copies of the written pages. A range on pages that the CPU or the runtime wrote since the sync
       was copied into the mirror before the draws of its submission (as `sync_first` copies new pages), where no draw
       of the submission had been served those pages. Of the 1,338 tries a present, 1,329 failed at that rule and 8
       were served: the banks share pages, and a write to one bank is on a page that an earlier draw of the submission
       read another bank from. A mirror with one version of a page can't serve these 1,330 banks a present (777 that
       the runtime wrote, 552 that the CPU wrote). They need versions on the GPU, as step 8's copies of the constant
       buffer writes give. The picture was correct in its runs.

     **The page table with versions (the design of the rest of 7f).** Measured above: a check costs about what any
     CPU lookup for each bank costs, as both wait on memory, so a version that the CPU must look up for each bank
     saves nothing. The GPU resolves the addresses instead, once a submission, before its draws:
     - **The GPU MMU on the GPU (A1).** A copy of the GPU MMU's table in device memory: a first level of 65,536
       words, each the index of a second-level block of 4,096 guest page numbers, or none. The CPU updates the copy at
       each change of a mapping (`gmmu_change_end`), in the upload command buffer before the draws. A queued map
       (`later_run`) is resolved on the CPU as now.
     - **The bank records and the resolve pass (A2).** For each bank that a draw reads by address, the CPU writes a
       record (the guest GPU address, the size, the draw's sequence number in the submission, the word of the draw
       block to fill) in place of the check. One dispatch in the upload command buffer, before the frame's command
       buffer, reads every record of the submission. It turns each address into the mirror's address where the pages
       are mapped in one run and no write of the submission comes before the draw, and writes it into the block.
     - **The write log and the composed banks (A3).** Each write of the runtime over held pages (the game's uniform
       buffer updates, about 500 a present) goes into a log with its sequence number, its range and its bytes in
       staging. At each new epoch of the write tracking, the held pages that the game's CPU wrote since the last
       sync go into the log as whole pages. A bank over a page in the log with a write before its draw, or over pages
       that are not one run, is composed: the resolve copies its bytes from the mirror into a slot of a scratch
       buffer, applies the log's writes before the draw in order, and writes the slot's address. The mirror itself
       changes only at the sync, as now, so the draws before a write read the old bytes.
     - **The compare (A4).** First the CPU keeps its path, and the resolve writes its addresses beside the CPU's.
       A compare on the GPU counts the banks whose bytes differ, as `gpu_mirror_sync` at 2 counts the mirror's. Gate: no
       difference in the world in 8 runs.

       Done (A1 to A3 with the compare, `gpu_resolve_check` at 1, `vk/gmmu_table.c` and `gmmu_resolve.comp`). The
       compare composes each word of a copied bank from the mirror and the log, and compares it with the CPU's copy. A
       present in the world: 34,000 served banks at the same address, 1,570 copied banks composed the same, 0 that
       differ. The same in the load windows of 3 runs in a row (cut from 8 runs, by choice). What the runs found, in
       the order found:
       - The log needs the parts of a write that a GPU owner holds. `own_stage` leaves them unfilled for the caller.
         Each is an entry of its own after the write's entry, with the device address of the owner's bytes.
       - A copied bank's parts that a GPU owner holds are entries too (the copy takes them from the owner).
       - A bank's range (`cb_range`) can go past its guest size. The record has only the bytes that its program reads.
       - About 145 banks a present reach a GPU page with no guest page, past the end of a mapping. `vk_mirror_read`
         stops at `gmmu_run` for them, so the mirror holds none of their pages, and its bytes there are old: the game's
         CPU writes those pages in the submission. A snapshot at the draw showed the copy right in each differing
         word. B keeps these banks on the copy path (`REC_NO_GUEST`).
       - A bank over a page that the mirror has no copy of yet: its first copy is at the submission's end, after the
         resolve. The copy path keeps it (`REC_NO_COPY`).
       - The scan at an epoch's first record misses the CPU's writes later in the epoch. A copied bank's own pages are
         scanned again at its record (`vk_mirror_scan_range`).
       - About 70 banks a present have more than 64 entries over them: the list has 256, and past that a bank walks
         the whole log. A bank of pages that are not one run resolves page by page.
       - About 30 served banks a present have an entry over them before the draw (the rescan logs whole pages). Their
         composed bytes are the mirror's in each run: the write was elsewhere on the page.
     - **The banks with no check (B).** The draws then take the resolve's addresses, and the CPU makes no check of a
       bank. It still stages the inline banks and writes their addresses. A bank under a GPU result or a range that
       the GPU owns keeps the CPU's path: the CPU knows them from the pending pages and the owners without a lookup
       for each bank only where none is pending, so the gate counts those banks first.

       Measured first, and changed by it. In the race scene of the title-screen demo the game waits for a syncpoint
       once a present (12.9 ms), and the renderer thread's records end that wait (17 ms a present, 95% of it on a
       CPU). So time off the renderer thread is time off the frame. But all of the banks' address step is 1.57 ms a
       present there: 34,300 served banks at 36 ns each, 1,500 copied ones at 137 ns, the inline ones 0.13 ms. A
       flag in the table still needs the translation of each bank on the CPU and its holds, so it saves about 0.75
       ms. The composed written banks save the 0.2 ms of copies, less the log of whole CPU-written pages.

       79% of a present's banks are banks that an earlier draw of the same present read. So the first part of B is a
       memo of served banks (`mirror_memo` at 1, `vk_mirror_bank` in `vk/mirror.c`). A served bank keeps its answer
       while nothing that the check reads changed: the GPU MMU table (`gmmu_changes`), the owners (`own_adds`), the
       writes in place (`vk_uma_writes`), the write tracking's epoch, and its granule's sync clock and its pages'
       synced, dirty and pending bits. In the race scene it serves 25,800 of 35,500 banks a present, and
       `mirror_memo` at 2, which runs the check as well, found 0 answers that differ. It cut the renderer thread by 0.27
       to 0.40 ms a present (1.4% to 1.7% a record), about 1 fps, in one run a side. That is less than the per-bank
       cycle counts gave (0.9 ms): their timers over-stated the check. The flag in the table would now cover only the
       9,800 banks that the memo misses, about 0.1 ms.
     - **The streams and the storage (C)** the same way, after B shows its gain. The vertex streams under a result
       (about 1,400 a present) need the result's buffer, which the resolve can't find: they keep the CPU's path.

     Gain: at most the checks' 1.9 ms a present (the banks 1.0 ms, the streams 0.9), less the records, the epoch
     scans and the resolve. Nothing before B removes CPU time.

   The extensions of the test device (an RTX 4090, driver 621.01, Vulkan 1.4 on the driver, 1.3 in the renderer)
   for each sub-step. "In use" are on in the runtime's log, the others are in `vulkaninfo` and not in `src/`:

   | Step | Extension | What it gives |
   | --- | --- | --- |
   | 7c, 7f | `VK_KHR_device_address_commands` (not used) | binds the index buffer and the indirect buffers by device address, with no `VkBuffer` to find |
   | 7d | `bufferDeviceAddress` (in use) | the storage by address, as the banks and streams are now |
   | 7e, no sets | `VK_EXT_descriptor_heap` (on, but the draws use sets: `vk_descriptors_mode` below 2) | the program indexes the heap by the texture's handle: no set to make or bind (`desc_set_cached` 41 ns and the set part 88 ns a draw) |
   | 7f, before it | `VK_EXT_multi_draw` (not used) | the draws of a run in one CPU call, each with its `gl_DrawID`, before the compute pass exists |
   | 7f | `VK_KHR_draw_indirect_count` (core) | a run's draws from a buffer with a count that the compute pass writes |
   | 7f, step 8 | `VK_EXT_device_generated_commands` (not used) | the GPU's sequences can also change the shader objects (an indirect execution set), the push data and the vertex and index buffers: a run no longer ends at a program change, the most common end of a run now |
   | step 8 | `VK_KHR_copy_memory_indirect` (in use) | the constant buffer writes as copies on the GPU into versions of the bank |
   | step 9 | `VK_EXT_nested_command_buffer` (not used) | each batch worker records its own secondary command buffer inside the pass |

   Not usable here: `VK_EXT_mesh_shader` (banned on this driver, `extension_bans.txt`). Each extension needs a check
   that the driver gives its commands, as the ban of `VK_EXT_depth_clamp_control` shows.

   Each step keeps a path for each descriptor model, as the texture table does now (`vk_table_init`: its own runs in
   the heaps, a buffer of its own with descriptor buffers, a set of its own with sets). The order is heaps, then
   descriptor buffers, then sets (`vk_descriptors_mode`), and a device without the extension of a step keeps the step
   before it:
   - 7c and 7d: the addresses go in the draw block, the same in each model. Without `bufferDeviceAddress`, the
     current lookups stay.
   - 7e and no sets: the table is in each model already. A draw whose stages read everything by address or through
     the table binds no set of its own: with heaps it writes no table, with descriptor buffers it binds no offset,
     and with sets it binds only the table's set, once a command buffer.
   - 7f: device generated commands, then `vkCmdDrawIndexedIndirectCount` (core), then `VK_EXT_multi_draw`, then a
     draw call for each draw, all from the same records. The set or buffer of the table binds once a run in each.

   A run with heaps on (`vk_descriptors_mode=2`, one run of 150 s against one with sets) gave a setup of 1,194 ns a
   draw against 1,211, binds and record 295 against 318, and 49.4 frames a second against 47.3, with no validation
   errors. The textures part stayed at 139 ns a stage set and `desc_set_cached` at 43 ns a draw: the heap path still
   resolves each texture on the CPU and keeps each stage's table. So heaps alone save about 40 ns a draw, and the
   SM86 draws read their textures through the table in each model already. 7e is then the CPU's resolve of each
   texture word to its slot in the table (`tex_resolve`, `tex_bind_view`, `tex_bind_sampler`, about 50 ns a stage
   set), not the table. Measure the heaps again with two runs a side before the default changes: a7dbfa99a8 made
   the default sets on a discrete GPU, as heaps made the present 1.2 to 1.6 ms later in another world.

   Expected in that world: 300 to 600 ns a draw, 2.2 to 4.4 ms of the renderer thread's 19 ms a present, about 53
   to 60 frames a second from 47.6, if the renderer thread stays the limit. The estimates of steps 1 to 4 came in
   high (770 ns a draw expected), so each sub-step measures its own share.
8. **Maxwell as good as SM86.** After step 7, bring the Maxwell draws to the draws a call and the binds and record
   ns a draw of the SM86 draws. After the cuts of step 6, one Switch 2 world drew 7.6 draws a call, and one Switch 1
   world drew 2.5. In the Switch 1 world the runs end at the push of other words (`rec_push`, 388 a present), at set
   binds (328), at vertex buffer binds (321), at vertex input (187) and at pipeline binds (175). Each is state that an
   SM86 draw reads from its block or by address, and a Maxwell draw still binds. Cut them in that order, measured as
   step 6 does: the push words that a program reads from the push and not from its block, the sets that differ only
   in a bank or a texture that the block or the texture table can hold, and the vertex streams that the vertex
   program can fetch by address (`vertex_fetch`). Gate: the Switch 1 world draws as many draws a call as the Switch 2
   world, and the renderer thread's ms a present drop, with the same picture.

   Before those, the front end's waits for queued writes (8.7 ms a present in the Switch 1 world, the measurements
   of step 6). The compute engine's launch reads its launch description after the list of recent writes lost
   writes, and then waits for the renderer thread. The list must keep every write that has not run, or a lost write
   must stop only the reads over its own bytes. Then move the 11,409 constant buffer writes a present to the GPU, a
   copy into a version of the bank that the next draws read by address, as the SM86 draws read theirs.
9. **`draw_batches` at 2.** The batch workers record into lists of their own, and their draws join no run now. Give each
   list its own run, and end the run where the list ends.

## Measurements before step 1

Measured on 2026-11-28 in one world run (`draw_batches` at 0), with a probe that is not committed. Each count is a
present.

| Bindings | Count | The mirror could serve them | Why not |
| --- | --- | --- | --- |
| constant banks in memory | 35,432 | 99.5% | 0.4% not one GMMU run, 0.1% owned, 0% under a result |
| inline banks | 4,423 | no (windows) | the command stream holds their bytes |
| vertex and index | 21,729 | 93.3% | 6.7% under a GPU result that has not landed |
| read-only storage | 3,913 | 93.4% | 6.6% under such a result |

- **Writes in the command stream.** This game makes no constant buffer uploads (it writes its constants with the
  CPU). It makes about 498 other queued writes a present: the NVN uniform updates (`nvn_draw.c`) and the
  inline-to-memory engine. 461 of them land on a page that a draw of the same submit read before. 2.1% of the bank
  bindings (about 740) come after such a write in their submit. So these writes must reach the mirror in their place
  in the stream (a copy into the mirror and a barrier before the next draw that reads the pages), or the banks on
  those pages keep the windows.
- **CPU writes inside one submit.** The write tracking learns of CPU writes at its epochs (about 3 a present), and
  the memos of today's path check again only at an epoch too (`cb_kept` compares it). A sync at each submit sees a
  CPU write as soon as today's path does. No probe was needed.
- **A load by address against a uniform buffer** (a scratch compute test on the RTX 4090, the same index in each
  invocation, 512 loads each, 2 M invocations): for a bank of 256 bytes both take 0.44 ms. For 4 KiB the load by
  address takes 0.44 ms and the uniform buffer 0.85 ms. For 64 KiB they take 0.44 and 1.80 ms. On this GPU the reads by
  address cost nothing more, and are faster for large banks.

These results change two parts of the design. The queued writes need an order on the GPU (step 1 adds it), and the
ranges under results not landed (about 7% of the vertex and storage bindings) keep their lookup until the results
land into the mirror.

## Measurements of step 1

Measured on 2026-11-28 in world runs (`draw_batches` at 0) on the RTX 4090. Each count is a present.

- **A sync from imports.** A run that made imports for the sync ran at about 5 fps, and copied 87 MB a present. The
  draws then found the imports and read them in place over PCIe, and the write tracking does not watch an import's
  pages, so each sync copied every held page.
- **The cost of the sync from staging** (`gpu_mirror_sync` at 1): 36 to 39 fps, against about 41 for the base. The
  draws make about 61,000 bindings a present. The sync runs 21 times in 0.83 ms of the renderer thread, and stages
  3.3 MB in 389 copies (742 pages that the CPU wrote). The mirror holds 137 MB in 262 granules.
- **The check** (`gpu_mirror_sync` at 2, about 30 fps): about 1,160 compares a present, and 0.2 to 0.5 of them differ.
  The check records each compare, and reads the write tracking again after its submit is done. Each binding that
  differed, 4 on the title screen and 1 in the world, was over a page that the CPU wrote before the binding's setup,
  but that the tracking took in only at a later epoch. No difference was over a page that the sync left out. Step 2
  must treat these writes as the CPU writes inside one submit: their draws keep the lookup, or a sync runs before
  them.

## Measurements of step 2

Measured on 2026-11-28 in world runs (`draw_batches` at 0, `draw_timing=1`) on the RTX 4090. The times are ns a draw.

| Phase | Sync only (`=1`) | Bind (`=3`) |
| --- | --- | --- |
| setup to the binds | 1,801 | 1,603 |
| vertex buffers | 475 | 383 |
| indices and the pass | 224 | 163 |
| storage in the stage sets | 109 | 100 |

- **Frame rate:** about 42 fps, against 38 to 39 with the sync only and about 41 with no sync.
- **Served bindings:** the mirror serves about 19,800 of 21,500 vertex and index bindings a present. Of the others,
  1,400 are under a GPU result, and 300 have their first copy at the end of their submit. Most storage bindings take the
  memo of their slot first. The memo keeps a mirror binding while the runtime writes no held page
  (`vk_mirror_sync_wrote`).
- **The first version** asked the write tracking at each binding, and the decision cost about 550 cycles: 250 for the
  page checks and the tracking, 115 to mark the pages held, and 170 for the checks of pending results. The setup did not
  get faster. Now one pass marks and checks each word of pages, a memo for each granule keeps the pages that the
  tracking found clean in this epoch, and the pending checks come last.
- **The check** (`=2`): about 470 compares a present in the world, and none differed. On the title screen, 4 compares
  over one vertex range differed. In each, the CPU wrote the range and the tracking took in the write only at a later
  epoch. The lookup had the new bytes, and the mirror had them one sync later.
- `draw_state_check=1` in the world logged no difference.

## Measurements of step 3 (SM86)

Measured on 2026-11-28 in world runs (`draw_batches` at 0, `gpu_mirror_sync` at 3) on the RTX 4090. The times are ns a draw.

| Phase | Step 2 | `cb_address` at 1 |
| --- | --- | --- |
| setup to the binds | 1,603 | 1,391 |
| constants, a stage set | 206 to 218 | 134 to 138 |
| images and the set, a stage set | 64 | 43 |
| binds and record | 484 | 546 |

- **Frame rate:** about 43.5 fps, against 42 for step 2.
- **Served banks:** the mirror serves about 34,600 of 35,800 bank bindings a present. Of the others, 726 are on pages
  that the runtime wrote since the sync, 342 have their first copy at the submit's end, and 208 are on pages that the
  CPU wrote since the sync.
- **The GPU's busy time** (`vk_gpu_profile=1`): 7.30 ms a present, against 7.24 for step 2.
- **The corpus** of the world (937 programs) translates with `--sm86 --cb-address --pool-map`, 926 of them, and
  `spirv-val` finds no fault. The other 11 are unsupported in both forms.
- **Binds and record** went up about 60 ns, in the push constants and the draw command. A draw writes only the bases of
  the banks that its programs read, which took the push part from 82 to 66 ns.

## Measurements of step 3 (Maxwell)

A Maxwell vertex or fragment program reads its uniform banks by address the same way. Its draw takes a per-draw block
for the sizes and the bases, and the push gives where the block starts (`SH_PUSH_BLOCK_AT`). Measured on 2026-11-28 in
the world of the Switch 1 version of one game (`draw_batches` at 0, `gpu_mirror_sync` at 3, `gpu_split=0` from the copy's
`.ini`), about 5,900 draws a present, on the RTX 4090. The times are ns a draw. One run with `cb_address` at 0, two with 1.

| Phase | `cb_address` at 0 | `cb_address` at 1 |
| --- | --- | --- |
| resolve | 897 | 845 to 868 |
| setup to the binds | 1,647 | 1,446 to 1,491 |
| constants, a stage set | 276 | 197 to 207 |
| images and the set, a stage set | 89 | 71 to 72 |
| binds and record | 371 | 591 to 596 |

- **Frame rate:** about 27.5 fps on both sides. The sum of the phases is 2,915 ns a draw against 2,905. The rise in
  binds and record (about 220 ns) takes all of the gain in the setup. It is larger than on SM86 (about 60 ns), and its
  cause is not found yet. Profile it before step 4.
- **Served banks:** the mirror serves about 44,600 of 51,100 bank bindings a present. Of the others, 5,190 are on
  pages that the runtime wrote since the sync, and 876 are on pages that the CPU wrote since it.
- **The corpus** of that world (1,076 programs) translates with `--cb-address` and with no option, all of them, and
  `spirv-val` finds no fault.
- **Another game's** house scene ran its 60 s with `cb_address` at 1 and the mirror served 834 of its 866 banks a present.

## Measurements of step 4

The per-draw checks of a served range were `vk_buf_pending`, `vk_uma_pending`, `vk_compute_pending` and `pend_hit`
over `g_pend_any`. A probe timed them in the world of the Switch 2 version of one game (`draw_batches` at 0,
`gpu_mirror_sync` at 3, `cb_address` at 1), at about 40 fps. One read of the clock costs 15 ns on this host, and the numbers
below are net of it.

| Part | Calls a present | ns a call |
| --- | --- | --- |
| the mirror's read, constant banks | 35,400 | 24 |
| the mirror's read, vertices and indices | 21,700 | 36 |
| the pending checks | 55,500 | 11 |

The checks were not redundant. They refused about 1,450 vertex and index ranges a present that a result still
covered, so the step moves them to the mirror's bits and does not drop them.

After the change, one run of 90 s for each side in the same world:

| | step 3 | step 4 |
| --- | --- | --- |
| setup to the binds, ns a draw | 1,382 | 1,292 |
| constants, a stage set | 136 | 109 |
| vertex buffers | 357 | 343 |
| the last 20 s, fps | 42.0 to 44.0 | 42.7 to 44.7 |
| vertex or index ranges refused under a result, a present | 1,482 | 1,074 |

- `gpu_mirror_sync` at 2 compares each binding that the mirror serves with its lookup. In this world and in another
  game's house scene, 0 of the last 4,096 compares differed.
- Fewer ranges are refused, and the compares stay clean. The cause is not examined yet. The old check read the
  results' GPU pages, and the bits read the guest pages that the mirror holds.

## Measurements of step 5

Two pairs of runs of 150 s in the world of the Switch 2 version of one game (`draw_batches` at 0, `gpu_mirror_sync` at 3,
`cb_address` at 1) on the RTX 4090. The times are ns a draw, from the second pair. The fps are of the world, after the
load.

| | step 4 | step 5 |
| --- | --- | --- |
| Vulkan draw calls a present | about 6,700 | about 1,970 (3.4 draws a call) |
| binds and record | 542 | 376 |
| the push constants | 60 | 34 |
| the draw command | 242 | 86 |
| setup to the binds | 1,300 | 1,308 |
| fps, first pair | 42.7 to 44.7 | 44.7 to 46.0 |
| fps, second pair | 43.5 to 44.9 | 45.4 to 46.0 |

- The validation layer shows no new VUID with the merge, and the picture is the same.
- The probe before the step expected 840 to 1,050 calls a present. About twice that many remain. Step 6 must find
  what ends the runs.

## Measurements of step 5 (Maxwell)

One pair of runs of 150 s in the world of the Switch 1 version of one game (`draw_batches` at 0, `gpu_mirror_sync` at 3,
`cb_address` at 1, `gpu_split=0` from the copy's `.ini`) on the RTX 4090. The times are ns a draw.

| | merge off | merge on |
| --- | --- | --- |
| draws a present | about 6,060 | about 6,520 |
| Vulkan draw calls a present | about 6,060 | about 3,070 (2.1 draws a call) |
| binds and record | 604 | 467 |
| the push constants | 81 | 42 |
| the draw command | 238 | 146 |
| setup to the binds | 1,455 | 1,345 |
| fps in the world | 29.1 to 29.9 | 30.1 to 33.5 |

- `snx-shaderc --validate` translates the 310 programs of the world's corpus in each form (with and without
  `--draw-index` and `--cb-address`). 136 of 136 vertex programs and 152 of 156 fragment programs find their block by
  DrawIndex. The other 4 are pre-draw captures, which step 6 lets find theirs.
- The first build missed one read of the push, the instance's base in `sm53_io_spirv.h`. A joined draw then took the
  run's first draw's base, and the loading screen's text was not drawn. A scan of the SPIR-V for push reads other
  than the block's place found it.
- `vk_validation=1` shows no new VUID.

## Measurements of step 6

Runs of 150 s with the step's cuts added one at a time, on the RTX 4090. The Switch 2 world is the one of step 5's
SM86 measurements, and the Switch 1 world the one of its Maxwell measurements. A probe named the command that ended
each run, the first reason that a draw did not join the run before it, and the reason that a draw was not held.

| Switch 2 world, a present | step 5 | no instance match, fragment mark | blocks in a part |
| --- | --- | --- | --- |
| draws a call | 3.2 | 6.2 | 7.6 |
| Vulkan draw calls | about 1,535 | about 1,183 | about 970 |
| draws that did not join the run before | 821 (676 of another first instance, 140 a gap between blocks) | 249 (each a gap) | 6 |
| draws held by no run | 590 (581 fragment programs that keep the push) | 14 | 14 |
| the draw command, ns a draw | 95 | 58 | 47 |
| fps | uneven (streaming) | 46.2 to 46.4 | 44.9 to 46.8 |

| Switch 1 world, a present | step 5 | no instance match | blocks in a part | pre-draw captures |
| --- | --- | --- | --- | --- |
| draws a call | 2.1 | 2.4 | 2.5 | 2.5 |
| draws that did not join the run before | 416 (278 of another first instance, 131 a gap) | 141 (each a gap) | 3 | 1.2 |
| draws held by no run | 821 (818 pre-draw captures) | 838 | 838 | 1.6 |
| fps | 28.8 to 31.4 | 30.9 to 35.1 | 30.6 to 34.3 | 31.1 to 33.7 |

- The first build of the part packed the blocks at their 648 bytes. A block's place counts in 16-byte units, so the
  programs read every second block 8 bytes early, and the device was lost in each run. Each block now starts at its
  stride.
- `snx-shaderc --validate` translates the 937 SM86 programs (926 translated, 11 unsupported, 0 failed) and the 310
  Maxwell programs in each form. `vk_validation=1` shows no new VUID.
- In the Switch 2 world the runs now end at pipeline binds (553 a present), query ends (209) and index buffer binds
  (112). Of the pipeline binds, 494 change both programs, 33 the fragment program and 25 the vertex program. None
  changes only state that could be dynamic. In the Switch 1 world the runs end at the push of other words (388), set
  binds (328), vertex buffer binds (321), vertex input (187) and pipeline binds (175): step 8.
- The calls fell, but the Switch 2 world's frame rate did not. Its renderer thread is busy 19.0 ms of a 21.6 ms
  present, and the draws take 17.7 ms of it, 2,434 ns each: resolve 564, setup to the binds 1,317 (two stage sets
  692, vertex buffers 347, storage 132, the rest 137), binds and record 325. The sampler finds no function that
  leads: the draw itself 17%, the C library's copies 11% (`own_stage`, the push records, `vertex_input_set`,
  `table_words`), `stage_set_` 9%, and the clock reads of `draw_timing` 4.6%. Step 9 sets up the draws on more than
  one thread.
- In the Switch 1 world the front end waited 0.39 times a present for a queued write before a read, 22 ms each at
  the median (8.7 ms a present). Each wait is the compute engine's launch (`launch` in `compute.c`), which reads its
  launch description while the renderer thread is behind. The list of recent writes (`GQ_RECENT`, 16,384) had lost
  writes each time: with 11,409 constant buffer writes a present and the renderer thread more than a present behind,
  `gq_read` cannot find the write over the bytes, and waits for every write over their pages. Step 8.

## Tried and dropped

These changes were built or probed on the way, and either gained nothing or broke the picture. They are listed here so
that nobody builds them again without a new reason. The numbers are from the probe's own timers or counts, in the
scene that the step names. The commit gives the full record.

| Try | What it gave | Why it went | Commit |
| --- | --- | --- | --- |
| The mirror sync copies from the imports of guest memory | 87 MB copied a present. The draws then read the imports in place over PCIe | The write tracking does not watch an import's pages, so each sync copied every held page. The sync stages now | f0a1518c6 |
| The first step 2 decision, a check for each page | About 550 cycles a binding, no time off the setup | One pass now marks and checks a word of pages at a time | afdef4359 |
| Maxwell banks by address alone (step 3) | Setup 1,647 to about 1,470 ns a draw, but binds and record 371 to 591 ns | The sum stayed the same. The merge of step 5 removes the cost of the binds | 63d551753 |
| A memo of the mirror's answer for each range | 43% kept, no time saved | A kept answer missed the cache as the lookup did | 2b81adb07 |
| The draws that repeat the last frame's | 80% same state, 11% same place, under 1% same banks | A memo across frames has nothing to keep | 2b81adb07 |
| The storage stamps read once a stage, not once a slot | Storage part 100 to 107 ns against 100 | No gain | 14eaaee7f |
| A memo of each draw's vertex streams as the mirror served them | 61% kept, but the vertex part rose from about 306 to 356 ns | Its stamps, its miss and the owned check cost more than the lookups it skipped | 670ef7999 |
| Step 7a, first form: copy a page held for the first time before the draws | 0 pages held anew in 600 presents, and about 954 refusals a present stayed | The refusals were pages that each sync left out for GPU owners. 8097dd67b copies those | fc5fa9c25 |
| Held mirror blocks in place of page bits | About 4 ns a lookup, at most 11, so about 40 ns a draw, and more bytes at each sync | Too small | 9dd6a18bb |
| A GPU table of the GPU MMU's runs for the banks, as a CPU cut | 20 to 30 ns a draw of the 110 ns that the banks cost | Too small while the CPU still checks each bank. The table came back in 7f for the GPU's own resolve | 99b88e2c2 |
| A cache of the mirror's device address | Nothing | No gain | 99232cb26 |
| A fetch of only the program's attributes | About 5 ns a draw | It flickered in 2 of 3 runs, for a cause not found | 99232cb26 |
| The GPU copy of a binding's original bytes, first form | The finishes moved to the CPU's read back, shorter but twice as many | It flickered: the mirror's harvest could land after the draw's result and over it. 1b61d756d and fbc1b1f21 fixed the order | 7e57f5dbb |
| A memo of the served checks (7f) | 45% hit, but a hit cost 26 ns against 29 to 43 ns for a check, and the checks took 2.4 ms a present against 1.9 | Slower | 8fbe7cf46 |
| Early copies of the pages that the CPU wrote since the sync | 1,329 of 1,338 tries a present failed, 8 banks served | The banks share pages. They need versions on the GPU (7f) | f93c762cc |
| `vk_submit_every=4096` | Periodic submits 13.1 to 0.5 a present, but the setup of a full draw went up | No gain, the default stays | 18fc1f926 |
| The first copies of 8097dd67b over runs with GPU owners | One game's vertices went wild with no frame limit, and the device was lost | `own_stage` leaves the owned bytes in staging as they were, and the copy marked them synced, so the mirror served stale bytes until the owner landed. A run with owned bytes now waits for the regular sync. Two probes did not fix it: no first copies at all (correct, but loses the step) and a new staging of the bytes at the submit (the GPU faulted at the harvest compare) | 7f565660f |

## Out of scope

- Textures by address. The views are images that the runtime makes.
- Programs that are not SM86, and UMA devices.

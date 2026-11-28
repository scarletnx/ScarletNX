<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# A draw path that reads guest memory on the GPU (design, not built)

## Index

* [The problem](#the-problem)
* [What exists now](#what-exists-now)
* [The design](#the-design)
* [What a draw does then](#what-a-draw-does-then)
* [Hazards](#hazards)
* [The gain](#the-gain)
* [Steps and gates](#steps-and-gates)
* [Measurements before step 1](#measurements-before-step-1)
* [Out of scope](#out-of-scope)

## The problem

With `draw_batches=0`, one game's world on an RTX 4090 runs at about 41 fps. The renderer thread is the limit: it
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
  is not UMA.
- **The per-draw block.** Each graphics stage of an Ounce draw reads its push words from a block in a window
  (`g_draw_block`), and the push is only the block's offset.
- **Textures on the GPU side.** With descriptor heaps and the pool map, a texture-table program finds its view and
  sampler from a word for each slot and a GPU map of the TIC and TSC pools (`pool_map_gpu.c`).
- **Not in the code:** a constant bank read by guest address, a sync of the mirror at each submit, a draw record that
  the GPU reads in place of bindings.

## The design

1. **The mirror syncs once for each submit, not for each binding.** Before a submit (`submit` in `cmd.c`), the
   runtime takes the pages that the CPU wrote since the last submit in the granules the mirror holds, and copies the
   bytes that changed, as `diff_run` does now. GPU results that land, and ranges that other owners hold, go in as
   they do now (`up_owned`). A draw recorded in that submit then reads the mirror at the guest CPU address, with no
   lookup of its own. The renderer runs behind the game, so the bytes at the submit are as new as the bytes that a
   draw's lookup reads today.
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
   multi-draw can take in one call. The merge probe measured 63% fewer calls for that grouping.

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
- **Memory.** The mirror binds only granules that bindings touch. A sync at each submit copies only the changed bytes,
  but needs a host shadow of each granule it holds, as now.
- **Devices.** The path needs sparse buffers, `bufferDeviceAddress` and `shaderInt64`. UMA keeps its reads in place.
  The current path stays for other devices and for the programs that are not SM86.

## The gain

If the constants by address remove the constant part of both stage sets (2 x 186), the stream and index lookups
(about 300 of 350) and most of the storage (about 100 of 130), a draw saves about 770 ns, about 5.6 ms of the 21.4 ms
a present. The renderer thread then needs about 15.8 ms, about 55 fps if nothing else limits. The merge and the
resolve mark come on top. Each number here is an estimate from the phase timers, and the steps measure each one.

## Steps and gates

Each step keeps `draw_state_check=1` as clean as the base, keeps the picture of the scene, and shows its gain in the
phase line of `draw_timing=1` and in the renderer thread's ms a present.

1. **The sync at each submit**, with the current lookups still on. Each queued write of the front end (`gq_run`'s
   `GQ_WRITE` and `GQ_WRITE_CB`) also goes into the mirror in its place in the stream. A check mode compares the
   mirror's bytes with guest memory at each draw's binding and counts the differences. Gate: no difference in the
   world scene.
2. **Bindings from the mirror** for the vertex, index and storage ranges of SM86 draws, through the fetch path and
   the record. Gate: the vertex buffer and storage phases drop.
3. **Constant banks by address** in the translator and the draw block, for the banks that no upload in the submit
   touches. Gate: `snx-shaderc --validate` on the corpus, the same picture, the constants phase drops, and the GPU's
   busy time stays within 10%.
4. **Remove the per-draw checks** that the sync makes redundant for those draws.
5. **The merge** with device-generated commands.

## Measurements before step 1

Measured on 2026-11-28 in one world run (`draw_batches=0`), with a probe that is not committed. Each count is a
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

## Out of scope

- Textures by address. The views are images that the runtime makes.
- Programs that are not SM86, and UMA devices.
- `draw_batches=2`.

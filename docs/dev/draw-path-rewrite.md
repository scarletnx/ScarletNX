<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# A rewrite of the draw path (design, not built)

## Index

* [The problem](#the-problem)
* [The draw path today](#the-draw-path-today)
  * [Where NVN becomes Maxwell state, and back](#where-nvn-becomes-maxwell-state-and-back)
* [Measurements (2026-11-30)](#measurements-2026-11-30)
  * [1. Command memory submitted again](#1-command-memory-submitted-again)
  * [2. Host objects that repeat](#2-host-objects-that-repeat)
  * [3. Guest state that repeats](#3-guest-state-that-repeats)
  * [What the numbers decide](#what-the-numbers-decide)
* [Option A: bindings kept valid by events](#option-a-bindings-kept-valid-by-events)
  * [Architecture](#architecture)
  * [Prior art](#prior-art)
  * [The expected cost](#the-expected-cost)
  * [Steps, each with its test](#steps-each-with-its-test)
  * [Risk](#risk)
* [Option B: an NVN front end that binds host objects at the call](#option-b-an-nvn-front-end-that-binds-host-objects-at-the-call)
  * [Architecture](#architecture-1)
  * [Prior art](#prior-art-1)
  * [The expected cost](#the-expected-cost-1)
  * [Steps, each with its test](#steps-each-with-its-test-1)
  * [Risk](#risk-1)
  * [Where option B stands](#where-option-b-stands)
  * [Option B's texture step: host objects by pool index](#option-bs-texture-step-host-objects-by-pool-index)
* [Option C: a cache of translated recordings](#option-c-a-cache-of-translated-recordings)
  * [Architecture](#architecture-2)
  * [Prior art](#prior-art-2)
  * [The expected cost](#the-expected-cost-2)
  * [Steps and risk](#steps-and-risk)
* [Ranking](#ranking)
* [Open questions](#open-questions)

Status: a design for review. Nothing here is built. The numbers come from game-0f645a44's open world on the A/B
route of 160 s (RX 9070 XT, RADV, uncapped), with the probe builds that [Measurements](#measurements-2026-11-30)
describe.

## The problem

In game-0f645a44 the renderer thread costs about 2,400 ns a draw, at about 3,000 to 3,700 draws a present. The GPU is
busy about 27% of a present, against about 70% in Eden on the same scene. Seven spot designs each cut their own
counter, and together they did not change the ns a draw ([draw-cost.md](draw-cost.md),
[parallel-draw-batches.md](parallel-draw-batches.md)). The cost is spread over the whole path: the resolve about 720
ns, the setup about 1,350 ns, the binds about 350 ns, and the hottest source line holds 0.33% of the samples.

DXVK, Zink and Eden pay mostly bit tests a draw. Events outside the draw (a bind, a write to memory, a new object)
tell them what changed. ScarletNX asks each draw again what changed: a memo for each lookup, each with its own checks
of generations, epochs and pages. A spot cut makes one of those checks cheaper and leaves the others. This document
asks what a design with the events outside the draw looks like, and which form of it the measurements support.

## The draw path today

Four threads, in stream order:

1. **The game's threads** record NVN commands as records in the game's command memory (`nvn_cmd.c`, nxnative's
   record format). Nothing is resolved there.
2. **The GPU thread** replays the submitted records (`nvn_replay.c` `replay_records`). `nvn_draw.c` turns them into a
   `DsState` (`draw_state.h`), the neutral state that the Maxwell front end (`maxwell/draw_state.c`) also makes: each
   group with a generation that moves when its bytes change. `gpu_draw` sends the groups that changed, in a record
   (`renderer.c` `ds_queue`).
3. **The renderer thread** applies the record to its copy of the state and runs `render_draw_main` (`render.c`): the
   resolve (`draw_find`, the targets, `fs_key`, `tex_resolve` for each texture handle, the pipeline key), the setup
   (`buf_get_` for vertex and index buffers, storage, `stage_set_` with `cb_get` and `desc_set_cached` for each stage),
   and the binds (only what differs from `g_dyn`, the last state recorded). It writes `rec_Cmd*` packets.
4. **The recording thread** makes the Vulkan calls from the packets (`record.c`).

The renderer thread is the limit (8.5 ms a present, parallel-draw-batches.md). The GPU thread's and the recording
thread's time a present were not measured for this document.

### Where NVN becomes Maxwell state, and back

NVN gives each bind as an object or an address. The front end writes it into the place where the console's driver
puts it for the Maxwell shaders, and the renderer reads it back from there at each draw:

| NVN call | What the front end makes | What the renderer does at each draw |
| --- | --- | --- |
| `nvnTexturePoolRegisterTexture`, `RegisterSampler` | TIC and TSC words in the pool's guest memory (`nvn_object.c` `register_texture`, `nvn_tic.c`) | reads the handle, reads the TIC and TSC words, decodes them, finds the surface, checks the memo (`tex_resolve`, `vk_tex_recheck`) |
| `BindTexture`, `BindSampler`, `BindImage` | the handle in the stage's inline bank 2 (`bind_handles`), read from guest memory at replay when deferred | reads bank 2 (the shader may also read handles from the game's own uniform buffers) |
| `BindUniformBuffer` | `DsBindings.cb_addr` and `cb_size` (`bind_buffer`) | `cb_get`: finds the range in the buffer cache, copies its bytes into the frame's staging ring, binds them with a dynamic offset and window offsets in the push constants |
| `BindStorageBuffer` | address and size in inline bank 0 | reads bank 0 back, finds the range (`vk_buf_get_storage`) |
| `BindProgram` | `DsPrograms` (the code's address) | finds the translated shader and checks its holds (`vk_shader_chosen`, `vk_shader_cb_hold`) |
| `BindVertexBuffers`, draw with indices | guest addresses in `DsVertexBuffers`, `DsIndex` | `buf_get_` for each one, `vk_uma_read` stamps |

The NVN registration calls and binds are events that the path has, and drops: the renderer gets only addresses and
handles, and must find again at each draw what the game said at the call.

## Measurements (2026-11-30)

Three probe builds on `perf/draw-setup-3` (6954af420), not committed. Each counts at a 600-present window. The
windows below are the open world (80 to 160 s of the route). The probes slow the frame, so the counts are rates, not
times.

### 1. Command memory submitted again

At `nvn_replay_submit`, each submitted recording is walked once more and hashed three ways: its exact bytes, its
bytes with the uniform buffer binds and data left out, and its sequence of ops and sizes alone. A table keeps the
hash of each handle and of each content seen.

| | Open world | Menus and the load screens |
| --- | --- | --- |
| Submissions a present | 1.0 | 1.0 |
| Records a present, draws a present | 34,000 to 36,000, 3,500 to 3,800 | 300 to 1,800, 3 to 130 |
| Draws in recordings submitted before with the same bytes | 0.0% | 0 to 40% |
| The same, with uniform binds and data left out | 0.0% | 0 to 40% |
| The same sequence of ops and sizes | 0.0 to 3.4% | 98 to 100% |
| Deferred binds (handles or buffers read from memory at replay) | about 350 a present | 0 |

The game records the whole frame into one recording of about 35,000 records, and submits it once. No recording is
submitted again, and not even the order of ops repeats from frame to frame.

### 2. Host objects that repeat

Just before the draw command in `render_draw_main`, the probe hashes what the draw has bound on the host: the
pipeline, the descriptor sets and their layout, the dynamic offsets, the vertex buffers, the index buffer, the push
constants, the dynamic state (`g_dyn`), the targets, and the draw's arguments.

| | Share of draws |
| --- | --- |
| All host objects equal to the draw before | 3.1 to 3.7% |
| Equal to a draw earlier in the same frame | 3.1 to 3.7% |
| Equal to any earlier draw, also of earlier frames | 4 to 20% |

Each part, equal to the same part of the draw before:

| Pipeline | Sets | Dynamic offsets | Vertex buffers | Index buffer | Push constants | Dynamic state | Targets | Arguments |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 87% | 52 to 54% | 23 to 25% | 61 to 63% | 64 to 66% | 76 to 79% | 73 to 75% | 96% | 50% |

Of the draws whose host objects are new, the part that no earlier draw had: the sets 9 to 12%, the dynamic offsets 4
to 5%, the push constants 16 to 20%, all other parts 0%. So a new draw is almost always a new combination of parts
that existed before.

### 3. Guest state that repeats

The same probe hashes the draw's `DsState` (every group but the generations) and each group alone, and keeps the last
host objects for each whole-state key.

| | Share of draws |
| --- | --- |
| The whole `DsState` and arguments met in an earlier frame | 4 to 5% |
| Of those, the same host objects as then | 0.2 to 5.4% |
| Of those, the part that differed | the push constants 78 to 98%, the sets 62%, the dynamic offsets 50 to 54% |

Each group, met before in the same frame or in an earlier one:

| Group | This frame | An earlier frame | New |
| --- | --- | --- | --- |
| Programs | 90 to 91% | 9 to 10% | 0% |
| Vertex format, blend, raster key, targets, dynamic, viewports | 94 to 100% | 0 to 6% | 0% |
| Vertex buffers | 61 to 66% | 23 to 38% | 0 to 16% |
| Index buffer | 64 to 67% | 33 to 36% | 0% |
| Uniform buffer addresses and sizes (`cb_addr`, `cb_size`) | 9 to 10% | 24 to 64% | 26 to 66% |
| Inline bank 0 (storage buffers, base vertex) | 79 to 84% | 15 to 20% | 1% |
| Inline bank 2 (texture handles) | 74 to 77% | 3.5 to 5% | 18 to 22% |

### What the numbers decide

- **No stream to cache.** A cache of translated recordings (as the recompiler caches code) has nothing to hit in this
  game: 0% of the open world's draws come from command memory submitted before. Option C is out for this scene.
- **No draw to cache.** A memo of a whole draw, by its guest state or by its host objects, hits in under 5% of the
  draws in other frames. The memos the path has now (`draw_memo_key`, the kept draws, `desc_set_cached`) fail for
  that reason, as each keys a whole draw or a whole stage.
- **The state is stable parts and moving parts.** Programs, formats, blend, targets and most texture handles were
  all met before. The moving part is the uniform buffer addresses: the game binds each object's constants at a new
  place in its own memory in each frame. On the host, that one moving part also moves the dynamic offsets, the push
  constants (the window offsets of `cb_window_place`) and the sets. This is why the host objects repeat less than the
  guest state: the copy of each constant buffer into the frame's staging ring makes host state change where the
  guest state did not.
- **So the key is the slot, not the draw.** Each binding slot must keep its own resolved host object, made again only
  when its own input changes, and a constant buffer must bind at its guest address with no copy, so that a new
  address changes one dynamic offset and nothing else. This is what Eden, DXVK and Zink do.

## Option A: bindings kept valid by events

### Architecture

The four threads stay. The renderer thread's state changes from "the last draw's memo, checked at each draw" to "an
entry for each binding slot, kept valid by events".

- **Slot entries.** For each stage, a slot table: each uniform buffer slot, storage slot, texture and sampler slot,
  vertex stream and the index buffer has an entry with its guest input (address and size, or handle), the host object
  it resolved to (a buffer and offset, a view and sampler slot), and a valid bit. The renderer thread owns the tables.
  A record from the front end that changes a slot's input clears that slot's bit. A draw tests a mask of clear bits.
  A clear bit takes the full path for that slot alone, as today, and sets the bit.
- **Constant buffers in place.** A uniform buffer binds as the buffer that holds its guest memory (the GPU mirror's
  or the import's, `mirror.c`, `uma.c`) at a dynamic offset. A new address in the same memory is a new offset, with no
  copy, no set and no push constant. The set of a stage then depends on the texture, storage and image slots alone,
  which are 74 to 99% met before. `cb_get`, `cb_window_place` and the staging ring for constants leave the draw path.
  The bytes the GPU reads are the bytes in memory when it runs the draw, as on the console. The CPU's writes after a
  submission reach the mirror at the next submission's intake (draw-cost.md item 1), as they reach other buffers now.
- **Events.** Each check that a memo makes now at a draw becomes the event that clears the bits (the table of
  draw-cost.md item 7b):
  - a CPU write to a watched page, at the write tracking's intake for the epoch: the entries over that page;
  - a GPU-side write (`gpu_mem_written_by`, a draw to a target, a storage write, a DMA copy): the entries over its range;
  - a surface made, freed or moved, an image swapped (texconv, ASTC to BC7): the texture entries at its address;
  - a write to a pool's headers: the texture and sampler entries of the changed indices;
  - a buffer of the cache destroyed or moved: the entries that name it.
  An index from guest address to entries (buckets of 64 KiB, a bitmap of pages first) finds them. The events and the
  draws are on the renderer thread in stream order, so an event that comes before a draw in the stream clears its
  bits before that draw.
- **Objects from generations.** The pipeline key, the fragment key and the vertex input are made again only when
  `DS_PROGRAMS`, `DS_VFORMAT`, `DS_BLEND`, `DS_RASTER_KEY` or `DS_TARGET_FORMATS` moved (87% of the draws keep the
  pipeline of the draw before). A stage's set is found by the ids of its slot entries (a few words), not by its
  descriptor writes. The binds stay as now (only what differs from `g_dyn`).

### Prior art

- Eden: `RasterizerVulkan::PrepareDraw` (`video_core/renderer_vulkan/vk_rasterizer.cpp`) runs on the dirty flags of
  `video_core/dirty_flags.h`. `ShaderCache::RefreshStages` (`video_core/shader_cache.cpp`) returns at once when
  `Dirty::Shaders` is clear. `BufferCache::UpdateGraphicsBuffers` and `BindHostGraphicsUniformBuffers`
  (`video_core/buffer_cache/buffer_cache.h`) bind uniform buffers in place, with `WriteMemory` marking the pages that
  the CPU wrote. `TextureCache::SynchronizeDescriptors` (`video_core/texture_cache/texture_cache.h`) uses a
  `DescriptorTable` (`descriptor_table.h`) that `Invalidate` clears.
- DXVK: `DxvkContext::commitGraphicsState` (`src/dxvk/dxvk_context.cpp`) tests `m_flags` (`GpDirtyPipelineState`,
  `GpDirtyVertexBuffers`, `GpDirtyIndexBuffer`) and the dirty masks of the descriptor state. Constant buffers are
  buffer slices bound with dynamic offsets.
- Zink: `zink_draw` (`src/gallium/drivers/zink/zink_draw.cpp`) calls `zink_descriptors_update` only for the stages that
  `zink_set_constant_buffer_internal` and the other setters (`zink_context.c`) marked.

### The expected cost

From the phases of a draw in this scene (`draw_timing=1`: resolve 735 to 860 ns; stage sets 860 to 970, of it
`cb_get` 270 and `desc_set_cached` 150 to 180; vertex buffers 200 to 250; indices and the pass 160 to 190; binds 340
to 370) and the repeat rates above:

| Phase | Now | With option A | Why |
| --- | --- | --- | --- |
| Resolve | about 800 | about 250 | the pipeline and fragment keys only when their groups move (13% of the draws); textures by a bit for each slot (the memo's checks are 10% of the thread now) |
| Stage sets | about 900 | about 300 | no `cb_get` or window placement; a set found by its slot ids, and the same as the draw before more often, as constants no longer change it |
| Vertex and index buffers | about 400 | about 120 | a bit for each stream; a clear one is a lookup in the pool's index |
| Binds and record | about 350 | about 300 | the dynamic offsets still change at most draws (24% equal now) |
| Sum | about 2,400 | about 950 to 1,300 | |

At 3,500 draws a present, about 3.5 to 4.5 ms of the renderer thread in place of 8.5 ms. That is an estimate from the
phases, not a measurement. Steps 1 and 2 measure the two largest parts first.

### Steps, each with its test

1. **The probes in the tree** (behind `draw_timing`): the repeat counts of this document, and a count of the slots
   that change a draw. Test: the counts here, again, in two runs.
2. **Constant buffers in place**, behind a setting: graphics uniform buffers bound from the mirror or import at a
   dynamic offset, with no staging copy. Test: a `vulkan_headless` test that writes a uniform buffer with the CPU
   between two submissions and draws from it at each, compared with the CPU reference; the route's screenshots at
   fixed frames; validation with `VALIDATE_SYNC` and GPU-assisted, no new messages against the base. Measure: `cb_get`
   gone from the profile, and the share of draws whose sets equal the draw before.
3. **Slot entries in a shadow**: the tables and the events, with the bits only compared with today's full resolve
   (as `tex_events_shadow` does). Test: `draw_state_check=1` over the route counts 0 set bits that the full resolve
   contradicts, and a unit test for each event (a CPU write to a uniform page, a header write, a target drawn over a
   texture, a surface freed).
4. **The draws use the bits**, slot by slot: vertex and index first, then storage, then textures (draw-cost.md 7b's
   step 2). Test: the shadow's check stays on in a test build; an A/B/B/A of four runs of the route.
5. **Objects from generations**: the pipeline key, the fragment key and the sets by slot ids. Test: `draw_state_check`
   makes them in full and compares; the shader corpus under `spirv-val` is unchanged.
6. **The old memos out** (`draw_memo_key`, the kept draws' holds, the texture memo's checks). Test: the three games
   of the A/B tables in parallel-draw-batches.md, no lower fps in any, and the headless Vulkan tests.

### Risk

- The events must be complete. A missed event is a stale binding, which shows as a wrong picture, not a crash. Step
  3's shadow is the guard, as for the texture events, where step 1 found two missed cases. The known hard case
  remains: no event is not no write until the write tracking took in every watched page of the epoch
  (draw-cost.md 7b). The constants in place reduce it, as the GPU reads the memory itself.
- Constants in place change what a draw reads when the CPU writes a uniform buffer after the submission and before
  the GPU runs it. The console reads the memory at run time too, but its GPU runs sooner after the submission. A game
  that writes a buffer a frame ahead of the GPU can show it. The mirror's intake at each submission is the guard.
- Where the device has no mirror or import of the memory (no `VK_EXT_external_memory_host` and no dma-buf), the
  constants still need a copy. That path keeps today's `cb_get`.

## Option B: an NVN front end that binds host objects at the call

### Architecture

The GPU thread resolves at the NVN record, as a D3D11 driver does at its bind calls, and the renderer thread only
encodes:

- `RegisterTexture` and `RegisterSampler` also make the host view and sampler (or their entry in the texture table,
  `vk/table.c`) for the pool index. The TIC words still go to guest memory, for shaders and for games that read the
  pools.
- `BindUniformBuffer`, `BindStorageBuffer`, `BindVertexBuffers` and the index buffer of a draw become (buffer, offset)
  pairs from a sorted index of the game's memory pools (each `nvnMemoryPoolInitialize` an event).
- `BindProgram` takes the program's key and its pipeline parts, made once at `nvnProgramSetShaders` (draw-cost.md
  item 4).
- The record from the GPU thread to the renderer thread holds host objects and the dirty mask, not `DsState` groups.
  The Maxwell front end (GPFIFO games) keeps `DsState` and option A's path.

The events of option A are still needed (a texture's pixels and a buffer's bytes change under a valid binding), and
they must now reach the GPU thread in stream order: the write tracking's intake, the draws to targets, and the
storage writes would move to the GPU thread, or come back to it from the renderer thread through a queue with a
barrier at each dependency.

### Prior art

- DXVK: `D3D11CommonContext::BindConstantBuffer` and `BindShaderResource` (`src/d3d11/d3d11_context.cpp`) resolve the
  D3D11 objects at the call into DXVK objects, and send them to the CS thread in `DxvkCsChunk`s
  (`src/dxvk/dxvk_cs.h`). The CS thread (`DxvkCsThread`) runs `DxvkContext`, which records Vulkan commands.
- Zink: gallium's state objects are made at create time (`zink_create_sampler_view`) and bound by pointer.
- Eden has no such split: its GPU thread decodes the Maxwell methods and resolves at the draw (`PrepareDraw`).

### The expected cost

Option A's saving, plus: no `ds_queue` diff and apply of `DsState` groups (about 100 ns a draw in the path around a
draw, parallel-draw-batches.md), and the resolve moved to the GPU thread. Whether that thread has the room is not measured yet. The renderer
thread would keep the set lookups and the binds, about 400 to 600 ns a draw. The GPU thread would take about 500 ns a
draw more than now. With both threads under 2.5 ms a present at this scene's draw count, the limit moves to the GPU.

### Steps, each with its test

1. Option A's steps 1 to 3 (constants in place and the slot events); option B needs them.
2. The pool index and the buffer binds at the record, in a shadow that the renderer thread's resolve checks. Test:
   `draw_state_check` counts 0 differences over the route.
3. Textures and samplers at registration. Test: a headless test that registers, writes the pool's memory directly,
   and draws; the shadow check.
4. The events on the GPU thread: write tracking intake and the GPU-side writes in stream order. Test: the
   `vulkan_uma_region_trap` family and a headless test of a draw that samples a target drawn just before it.
5. The record of host objects, with the renderer thread only encoding. Test: A/B/B/A on the route and the three
   games; the headless Vulkan tests.

### Risk

High. It splits the draw path into an NVN path and a Maxwell path, and moves the order of events to another thread:
the faults of order that the split runs met (parallel-draw-batches.md, "Two faults of order") come back as a design
question at each event. It also only helps NVN games. It gains over option A only where the GPU thread has room, and
only after option A is complete.

### Where option B stands

Built on option A (`draw_slots=3`), on branch `rewrite/option-b`, each step behind its own setting:

1. **The pool index and the buffer binds at the bind** (`nvn_binds`). The NVN front end translates each constant
   buffer slot, vertex stream and the index buffer of each draw to its guest address on the GPU thread
   (`nvn_draw.c` `binds_cpu`), from an index of the game's memory pools (`guest_pools.c` `gpu_pool_cpu`: each pool
   whose GPU range is one run of guest memory, made again when a pool is made or gone or the mappings change). The
   translations go in the record (`DsBindings.cpu`), with the generation of the GPU's mappings they hold for
   (`gpu_map_gen`, which `vk_buf_mapping_changed` moves). A renderer slot that reads guest memory in place takes the
   address and walks no page table (`vk_uma_read_cpu_at`); a translation of other mappings is made again there.
   Game-0f645a44's open world, 600 presents: about 7.5 million walks of the GMMU on the renderer thread taken by the
   bind's address, 0.5 million reads with none; on the GPU thread about 11,000 translations a present by the index,
   none by the GMMU, about 150 not one run. The shadow (`nvn_binds=1`, `draw_state_check=1`) found 0 differences in 6.6
   million reads a window. The renderer thread's draw went from about 2,466 to 2,437 ns (the constants of a stage set
   164 to 156, the vertex buffers 186 to 158), one run each: a small part, as the slots already kept most addresses.
2. **The vertex format by its id** (`nvn_binds` too). The front end gives each vertex format an id at its bind
   (`nvn_draw.c` `vformat_id`, `DsVertexFormat.id`): the same bytes get the same id, and an id is never given to
   other bytes. A kept draw keeps the ids of the last format that held for it and of the last one that did not
   (`DrawKept.vf_held`, `vf_failed`), and answers a format of either id with no compare (`vertex_format_holds`). The
   program bind was not taken: `draw_shaders` runs for about 40,000 of 2.2 million draws a window, and the shader
   choice reads state that a bind of a program does not have (the vertex format, the viewports, the folded constant
   buffer words), on a cache that only the renderer thread writes. Game-0f645a44, 600 presents: about 1.75 million
   compares a window before, 0.93 million after (0.88 million answered by the id); the kept draws' vertex format
   failures stay at about 1.25 million, as each is a real difference from the entry's format. About 1.3 ids a
   present are given. The draw's time did not move outside the noise (2,334 ns off, 2,376 on, one run each).
3. **Textures by their pool index** (`tex_ix`). See the next section. `nvn_binds=2` and `tex_ix=1` are the defaults since three pairs against PR 3161.

### Option B's texture step: host objects by pool index

The two steps above moved the buffer binds and gave almost no time back. The textures are where the draw still
works: in game-0f645a44's open world (option A, 600 presents) the fragment key is made in full for about 470,000 of
1.9 million draws, at about 810 ns each, and the key table's entries go stale about 200,000 times. Each make resolves
every slot again through the texture memo. Option A keeps a texture by the slot's number (one handle for each slot),
and only within one present and one write tracking epoch (`tex_slot_holds`): a draw that binds another handle in a
slot, or the first draw after a present, asks the memo again, which reads and decodes the TIC and TSC words. Yet the
draws of a present name only about 1,100 handles, and almost all of them were named in the present before.

The design:

- **An entry for each pool index.** The renderer thread keeps a table by the handle that the NVN bind names (its TIC
  index and its TSC index, with the pools of the draw state): the texture (`Surf`), the TIC and TSC words that gave it,
  and the view and sampler made from them, as a fragment slot keeps them now. The fragment key's slots, the key table
  and the stage sets take a texture from its entry. A slot that binds another handle finds the entry of that handle,
  and decodes nothing. The host objects stay on the renderer thread, as the texture cache and the views do: the bind
  gives the index, and the renderer goes to its entry with no search.
- **Valid until an event moves the entry, also over presents and epochs.** An entry keeps the stamps that it was
  checked at. While no global stamp moved since (the GPU side's writes, results added, storage images added, the
  surface table, a target taken, the write tracking epoch, the present and the GPU's mappings), the entry holds with
  one compare of each. When one moved, only the events over the entry's own memory are asked:
  - pool writes: the CPU's write generations of the two headers' pages (`vk_ww_gen`). Where a page was written, the
    64 bytes are compared with the entry's, as the memo does, so a write to another header of the page keeps it;
  - mapping changes and GPU ownership: `ADDR_GENS_TEX` over the two headers and the texture's range, which moves for a
    result added or landed (pending pages, storage images, compute results), a GPU-side write, a change of the GPU's
    mappings there, a target drawn over it, and a surface made or freed there;
  - the surface: the surface table's epoch at the texture's address (a surface made, freed or moved), asked before any
    read of the `Surf`;
  - the texels: the texture's own check once in each present and epoch (`tex_quiet_now`, else `vk_tex_recheck`), which
    takes the CPU's writes into it in. Only a check that gives the same `Surf` keeps the entry.

  If one fails, the slot resolves in full as now and makes the entry again. A target, a texture over a target, or a
  texture on the host is not kept, as in option A.
- **Proof.** With `draw_state_check=1`, each texture taken from an entry is resolved again in full and compared (the
  texture, the TIC and the TSC). A difference counts as a slot found wrong. Counters every 600 presents: entries taken
  by the stamps, taken by their events, made, and failed by each event.

The setting `tex_ix` turns it on.

Built (`render.c` `tex_ix_resolve`), in two commits. The first count showed that most resolves the entries did not keep
were render targets read whole, so an entry keeps those too, as the memo keeps one: each take checks that the target
is defined and notes the read, and its events are `ADDR_GENS_TEX` over the headers and `ADDR_GENS_GPU` over the
target (its own draws are no event for what the slot binds). The key table also keeps the stamps when each slot's
entry last held for a key, and takes a key whose stamps did not move with no check of each slot.

Game-0f645a44's open world, 600 presents:

- The shadow (`tex_ix=1`, `nvn_binds=2`, `draw_state_check=1`): 0 slots wrong in 44 windows, and only the base's
  "fragment shader" difference. About 8.2 million textures taken by the stamps, 1.2 million by their events, 0.49
  million entries made, 0.35 million resolves not kept (textures over a target), and 1.4 million keys from the table
  by its stamps.
- The global stamps move at almost every draw (the count of results added and writes in place moves the most), so in
  a timed run about half of the takes go through the events over the entry. That check costs about 40 ns a slot, and
  a key table hit costs about 250 ns against about 110 before. The keys made in full fell from about 505,000 to
  305,000.
- One quiet pair of the same build, `tex_ix` 0 then 1: 2,320 and 2,269 ns a draw, 88.0 and 89.7 fps.
- One quiet pair against PR 3161 alone (35321c586) with `nvn_binds=2` and `tex_ix=1`: 2,326 and 2,220 ns a draw, 87.8
  and 91.0 fps (other load on CCD0 under 0.3 cores).

Then the event index (`tex_ix=2`): ADDR_GENS_TEX's bumps go into a log, and an index from address slots to the
entries clears them, so an indexed entry asks one bit in place of its generations. The shadow found 0 events missed
by it and 0 slots wrong. One pair against `tex_ix=1`: 2,354 and 2,312 ns a draw, 86.7 and 88.6 fps; too small to
choose it on one pair, so it stays behind its setting.

Three pairs against PR 3161 at 318bc45bc, in the order 3161 B B 3161 3161 B, B with `nvn_binds=2` and `tex_ix=1`,
each run with under 1 core of other load on CCD0: the medians are 2,325 ns a draw and 88.4 fps for PR 3161, 2,240 ns
and 90.2 fps for option B. Those two settings are the defaults since.

What is left: the events check of each slot. A cheaper test of "no event over this entry" (an index from guest
address to entries that the events clear, as option A's design has it) would make most takes one bit.

## Option C: a cache of translated recordings

### Architecture

Key a submitted recording by its bytes, keep the host packets that the renderer thread made for it (pipeline, sets,
offsets, push constants), and replay them when the same bytes come again, with a guard check for each object they
name (as the recompiler keeps translated code until its pages change).

### Prior art

DXVK: `D3D11CommandList::EmitToCsThread` (`src/d3d11/d3d11_cmdlist.cpp`) submits again the `DxvkCsChunk`s of a
deferred context's command list, which are kept when not flagged `DxvkCsChunkFlag::SingleUse` (`src/dxvk/dxvk_cs.h`).

### The expected cost

In this scene, no change: 0% of the draws come from a recording submitted before, and the order of ops does not
repeat. Where recordings do repeat (the menus, 0 to 40% of up to 130 draws a present), the frame is not limited by
draws. A finer key (a run of records between two draws) meets the same wall as the whole-draw memo: under 5% of the
draws repeat their guest state from an earlier frame.

### Steps and risk

Not planned. If a game that the renderer thread limits shows a high share of recordings submitted again (the probe of
measurement 1 in the tree, step A1, says so in its log), this option comes back with that game's numbers. Its risk
would be the guards: each named object needs the same events as option A, so option A comes first either way.

## Ranking

1. **Option A.** The measurements show where the per-draw cost comes from: a whole-draw memo that cannot hit, because
   one part of the state (the uniform buffer addresses) moves at each draw and each frame, and our staging copy turns
   that one move into new sets, offsets and push constants. Option A keeps each slot by itself and binds constants in
   place, which is what Eden, DXVK and Zink do. Each step lands alone, behind a setting, with a shadow check.
2. **Option B.** It can move the limit off the renderer thread, but it needs all of option A first, and it changes
   the order of events. Decide on it after option A's step 4, with the GPU thread's time a present measured then.
3. **Option C.** No hits in this game. Kept only as a probe.

Rejected before this document, with their measurements: the split of a frame's draws on two threads (each thread's
draws cost about 46% more, parallel-draw-batches.md), and the resolve ahead on a preparation thread (`draw_prep`,
1.7% of the draws taken ahead).

## Open questions

- How many slots change in a draw. The probes counted whole parts (the sets of a stage, all vertex buffers), not
  slots. Step A1 counts them.
- What share of the uniform buffer ranges the CPU writes after a submission and before the GPU runs it, in this game
  and in the others. That decides how much step A2's intake must copy.
- The GPU thread's time a present in this scene, which decides option B.
- Whether the texture events can be complete without a wait for the write tracking's scanner in the frame
  (draw-cost.md 7b, step 1's finding).
- The probes ran in one game. A Maxwell (GPFIFO) game and an Ounce game must be measured the same way before option A
  goes on by default.

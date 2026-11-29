<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Draw templates and draws that the GPU expands (design, not built)

## Index

* [The problem](#the-problem)
* [What the earlier designs found](#what-the-earlier-designs-found)
* [The design](#the-design)
* [The gain](#the-gain)
* [Risks](#risks)
* [Phase 0: the template probe](#phase-0-the-template-probe)
* [Gates](#gates)

Status: a design for review. Phase 1 is built behind `draw_kept_resolve`, off by default ("Phase 1 as built" below).
Phase 2 was built before as `pool_map_skip=2` and shelved ("Phase 2 as built before"). The numbers come from one game's title screen race demo on
Windows (RTX 4090, `draw_batches=0`, `gpu_mirror_sync=3`, `cb_address=1`, fps unlocked), from the timer marks of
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

Three phases. Each one is a setting, off by default, and each one is the base of the next.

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

Results in the race demo (`draw_merge=0`, 3.88 million draws in 600 presents, the last full interval of a 120 s run):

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

A second run had the GPU paths that exist on: `draw_merge=1`, `gpu_resolve=1` and `pool_map=1`. The template counts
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

`draw_kept_resolve=1` keeps the last draw's resolve (a `DrawPrep`, as `draw_prep` fills it) when no step of the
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

### Phase 2 as built before

Step 2 of item 7b in `draw-cost.md` is phase 2 on the CPU side: with `pool_map_skip=2`, a plain slot whose pool map
record is valid binds through the map with no resolve, view or sampler of its own. It is on the branch
`shelve/pool-map-skip-on`. In the race with `draw_batches=0`, 2 runs a side: no map 46.95 fps, the skip 45.65 fps,
and the renderer thread the same (2.11 and 2.10 us a record). So phase 2 gains only together with phase 3, where a
kept draw does not enter the draw path at all: then the slots that the map holds need no work on the CPU.

The probe's hashes cost time of their own (about 41 fps in that run, with a cold driver cache), so its run gives
counts, not times.

## Gates

- Phase 0: template hits of at least 80% of draws, and fragment keys that change for the same programs on few
  draws. If the keys change often, phase 2 needs the header bits in the shader first.
- Each phase: `draw_state_check=1` clean, then an A/B of 2 runs a side, 60 s each, the renderer thread's ms a present
  and the fps.

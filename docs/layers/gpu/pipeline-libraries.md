<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright 2026 the ScarletNX contributors -->
# Graphics pipeline libraries

This is the design for building graphics pipelines from `VK_EXT_graphics_pipeline_library` (GPL) parts. Each
shader stage compiles once, as a library. A draw links the libraries with its state in a few milliseconds. A worker
then builds the optimized pipeline in the background, and the draws switch to it when it is ready. On a device
without GPL the renderer works as it does now.

Status: steps 1 to 7 are implemented (see [Commits](#commits) for what differs from the plan). The warm-up of the
programs that a game ships (step 8) is not.

## Index

* [The problem](#the-problem)
* [What the device gives](#what-the-device-gives)
* [The four parts](#the-four-parts)
  * [Where each PipeKey field goes](#where-each-pipekey-field-goes)
  * [State that becomes dynamic](#state-that-becomes-dynamic)
  * [The multisample state of the fragment shader part](#the-multisample-state-of-the-fragment-shader-part)
* [Layouts](#layouts)
* [Keys and caches](#keys-and-caches)
* [The draw: link, then optimize](#the-draw-link-then-optimize)
* [Across runs](#across-runs)
* [The programs a game ships](#the-programs-a-game-ships)
* [Interactions](#interactions)
* [Shader objects](#shader-objects)
* [Without the extension](#without-the-extension)
* [Measurement](#measurement)
  * [Results](#results)
  * [The bound of optimizing workers, measured](#the-bound-of-optimizing-workers-measured)
  * [The warm-up of the shipped programs, measured](#the-warm-up-of-the-shipped-programs-measured)
* [Commits](#commits)
* [Rejected alternatives](#rejected-alternatives)
* [What comes from vkd3d-proton](#what-comes-from-vkd3d-proton)
* [Open questions](#open-questions)
* [Risks](#risks)

## The problem

`pipe_create` (`src/nx/gpu/vk/pipeline.c`) builds each graphics pipeline whole: all of its shader stages and all of
the draw state in `PipeKey` (`src/nx/gpu/vk/vk.h`) go into one `vkCreateGraphicsPipelines`. Two things follow:

- The driver compiles every stage again for each new state combination of the same shaders. A new blend mode or a
  new render target format on a known shader costs a full compile.
- The Ounce game has SM86 vertex programs of about 9,350 instructions and 1.7 MB of SPIR-V. One pipeline with such
  a program takes 6 to 10 s in the NVIDIA driver.

The workers (`pipeline_threads`, `pipe_worker`) make new pipelines while the GPU thread goes on. The recording
thread waits for each one at its bind (`vk_pipeline_resolve` through `bind_pipeline_run` in `record.c`). A draw never
skips for its pipeline, because the skip broke one game's menus (the comment above `typedef struct Pipe`). So the
time of a full compile is a stall in the frame.

The lock fixes of 92df965c9 moved the waits for the GPU out of `vk_lock`. Before them, a landing held `vk_lock` up to
7.9 s while the recording thread waited for a pipeline. They did not change how long the recording thread waits. This
design makes that wait short. It does not change the lock order or the places that wait.

## What the device gives

The RTX 2080 (NVIDIA 615.78.08) reports these, from `vulkaninfo`:

| Feature or property | Value |
| --- | --- |
| `graphicsPipelineLibrary` | true |
| `graphicsPipelineLibraryFastLinking` | true |
| `graphicsPipelineLibraryIndependentInterpolationDecoration` | true |
| `extendedDynamicState2PatchControlPoints`, `extendedDynamicState2LogicOp` | true |
| `extendedDynamicState3` (all 31 members, among them `PolygonMode`, `DepthClampEnable`, `ProvokingVertexMode`, `ConservativeRasterizationMode`, `ExtraPrimitiveOverestimationSize`, `RasterizationSamples`, `SampleMask`, `AlphaToCoverageEnable`, `AlphaToOneEnable`, `ColorBlendEnable`, `ColorBlendEquation`, `ColorWriteMask`, `LogicOpEnable`, the coverage modulation states) | true |
| `dynamicPrimitiveTopologyUnrestricted` | true |
| `attachmentFeedbackLoopDynamicState` | true |
| `vertexInputDynamicState`, `descriptorBuffer`, `shaderObject`, `pipelineBinaries`, `maintenance5`, `maintenance6` | true |

RADV has GPL with fast link on all of its GPUs, and most of EDS3. ANV has GPL. The design must not assume a member of
EDS3 that a device does not report: each one is a choice at device creation (see the table below).

## The four parts

GPL splits a graphics pipeline into four parts. Each part is a pipeline made with `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR`
and a `VkGraphicsPipelineLibraryCreateInfoEXT` that names it:

- **Vertex input interface (VI)**: `pVertexInputState`, `pInputAssemblyState`. Cheap.
- **Pre-rasterization shaders (PR)**: the vertex, tessellation and geometry stages (later mesh and task),
  `pViewportState`, `pRasterizationState`, `pTessellationState`, the layout, and `viewMask` of
  `VkPipelineRenderingCreateInfo`. This is the expensive part for the Ounce game.
- **Fragment shader (FS)**: the fragment stage, `pDepthStencilState`, a `pMultisampleState` when sample shading is
  on, the layout and `viewMask`.
- **Fragment output interface (FO)**: `pColorBlendState`, `pMultisampleState`, the attachment formats of
  `VkPipelineRenderingCreateInfo` and `VkAttachmentSampleCountInfoNV`. Cheap.

Only PR and FS compile shaders. VI and FO hold fixed-function state, and the driver makes them in microseconds. So
the plan keeps most fixed-function state static in VI and FO, where a new value costs almost nothing. It makes state
dynamic only where it would otherwise go into PR or FS. The optimized pipeline then keeps static blend state, which
is the best case for the GPU.

### Where each PipeKey field goes

| `PipeKey` field | Part | How |
| --- | --- | --- |
| `vs`, `tcs`, `tes`, `gs` | PR | the modules, in the PR key |
| `patch` | PR | dynamic (`VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT`) with `extendedDynamicState2PatchControlPoints`, else in the PR key |
| `topo_class` | VI | in the VI key. The topology is dynamic already (`VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY`) |
| `polygon` | PR | dynamic with `extendedDynamicState3PolygonMode`, else in the PR key |
| `depth_clamp` | PR | dynamic with `extendedDynamicState3DepthClampEnable`, else in the PR key |
| `depth_clip` | PR | 0 without `VK_EXT_depth_clip_enable`. With it, 1 off and 2 on: dynamic with `extendedDynamicState3DepthClipEnable` where the clamp is dynamic too, else in the PR key |
| `vi` | VI | in the VI key. All zero with dynamic vertex input, as now |
| `ncolor`, `color[8]`, `depth`, `stencil` | FO | in the FO key (formats cannot be dynamic) |
| `blend[8]` | FO | in the FO key |
| `feedback` | FS and FO | dynamic with `has_feedback_dynamic` (the case here). Without it, the flag goes on both parts and on the link (see the open questions) |
| `provoking_last` | PR | dynamic with `extendedDynamicState3ProvokingVertexMode`, else in the PR key |
| `logic_op` | FO | in the FO key |
| `arrays` | PR and FS | each part keeps the bits of its own sets (see [Layouts](#layouts)) |
| `samples` | FO | in the FO key. Also in the FS key when `sample_shading` is set |
| `coverage` | FO | in the FO key (rare state, mixed samples) |
| `sample_off`, `alpha_to_coverage`, `alpha_to_one` | FO | in the FO key. Also in the FS key when `sample_shading` is set |
| `sample_shading` | FS and FO | in both keys |
| `conservative` | PR | dynamic with `extendedDynamicState3ConservativeRasterizationMode` and `ExtraPrimitiveOverestimationSize`, else in the PR key |
| `fs` | FS | the module (or `null_fs()`), in the FS key |
| `fs_spec` | FS | the module's specialization constants (the alpha test's function, the window's origin, the point sprite's flip), in the FS key |
| `vs_fetch` | PR | the formats of the attributes a vertex program fetches by address, its module's specialization constants (`SH_SPEC_FETCH`), in the PR key |

Some state goes into every part and into the link, and it is the same for all pipelines of a run. These are the
`VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT` flag with `has_descriptor_buffers`
(VUID-VkGraphicsPipelineCreateInfo-flags-12355 and 12356), the `VkPipelineRobustnessCreateInfoEXT` with
`has_vertex_robustness2`, and `viewMask` 0. They are not in the keys.

### State that becomes dynamic

The draws set these in `render.c` beside the dynamic state that they set now (the `DYN` macro and `g_dyn`, so a value
goes into the command buffer only when it changes). Each one needs a `rec_CmdSet...` wrapper in `record.c`, and the
`DYN` cache must start again for each command buffer, as it does now.

| State | Call | Feature |
| --- | --- | --- |
| polygon mode | `vkCmdSetPolygonModeEXT` | `extendedDynamicState3PolygonMode` |
| depth clamp | `vkCmdSetDepthClampEnableEXT` | `extendedDynamicState3DepthClampEnable` |
| provoking vertex | `vkCmdSetProvokingVertexModeEXT` | `extendedDynamicState3ProvokingVertexMode` |
| conservative mode and its size | `vkCmdSetConservativeRasterizationModeEXT`, `vkCmdSetExtraPrimitiveOverestimationSizeEXT` | the two `extendedDynamicState3` members, with `has_conservative` |
| patch control points | `vkCmdSetPatchControlPointsEXT` | `extendedDynamicState2PatchControlPoints` |
| depth range of the clip volume | `vkCmdSetDepthClipNegativeOneToOneEXT` | `extendedDynamicState3DepthClipNegativeOneToOne`, with `depthClipControl` of `VK_EXT_depth_clip_control` |
| depth clip | `vkCmdSetDepthClipEnableEXT` | `extendedDynamicState3DepthClipEnable`, with `VK_EXT_depth_clip_enable`, only where the depth clamp is dynamic too |
| depth clamp range | `vkCmdSetDepthClampRangeEXT` | `depthClampControl` of `VK_EXT_depth_clamp_control`, on the whole-pipeline path too |

Each state becomes dynamic only on the GPL path, and only when its feature is there. A state without its feature
stays in the PR key, as a static value. This keeps the whole-pipeline path of today unchanged, and a device with
partial EDS3 still works. `g_vk` gets one bit for each state (`g_vk.dyn_pr`, a mask), which the key split and the
draw both read. The device must enable `VK_EXT_extended_dynamic_state3` and the members that it uses, and
`extendedDynamicState2PatchControlPoints`.

A member that a line of `extension_bans.txt` turns off on the driver counts as absent (`vk_gpl_bans`).

The depth range is in no key. Without its state, the last stage before rasterization makes a range of -1 to 1
(`shader_vertex_position_fix`, z = (z + w) / 2), as on the whole-pipeline path. With it, the device makes the
range and the push constant that turns the fix on stays 0. The log line at start says which, and what the device
lacks.

Without `VK_EXT_depth_clip_enable`, depth clip is the opposite of depth clamp, for a static value and for a dynamic
one. With it, the clip is a state of its own (`depth_clip`), as the console's clip control sets the clip and the
clamp apart; a dynamic clamp without a dynamic clip would turn the clip the other way whatever the pipeline says
(`vkCmdSetDepthClampEnableEXT`), so the extension is used with a dynamic clamp only where the clip is dynamic too.
The clamp's range (`VK_EXT_depth_clamp_control`) is the viewport's clip range, or 0 to 1 where the clip control forces
it (bit 0, the console's clamp off), set with the viewport on both paths and in no key. A driver that lists the
extension and its feature but gives no `vkCmdSetDepthClampRangeEXT` (NVIDIA's 621.01) runs without the extension: the
device is made again without it ([Driver bans](../../dev/development.md#driver-bans)).

Each part lists only the dynamic states of its own subset in its `pDynamicState`, as vkd3d-proton does with its
`VKD3D_VERTEX_INPUT_DYNAMIC_STATE_MASK` and `VKD3D_FRAGMENT_OUTPUT_DYNAMIC_STATE_MASK`. The link and the optimized
pipeline get the union from their parts. One function (`pipe_dynamic(part, out)`) builds each list from the list of
`pipe_create` now, so the whole pipeline and the parts cannot disagree.

### The multisample state of the fragment shader part

The FS part can take `pMultisampleState` as NULL, and the FO part must have one. When the FS part has one, the two
must be "identically defined" (VUID-VkGraphicsPipelineCreateInfo-pLibraries-06635). When sample shading is on, the
FS part must have one, and it must also match (06636, 06637). So:

- With `sample_shading` 0 (nearly all draws), the FS part has no multisample state. Its key does not hold `samples`,
  and one FS part links with every sample count.
- With `sample_shading` 1, the FS key holds the whole multisample key (`samples`, `coverage`, `sample_off`,
  `alpha_to_coverage`, `alpha_to_one`). One function builds the `VkPipelineMultisampleStateCreateInfo` for both
  parts from the same fields, so the two are the same by construction.

## Layouts

The layouts now are `vk_playout(arrays)`. They are 32 at most, one for each value of the five bits of `arrays`. Set
N is `g_vk_dslayout[bit N][N]`, by `shader_vk_set`: set 0 vertex (and compute), set 1 fragment, sets 2 to 4
tessellation control, tessellation evaluation and geometry. There is one push constant range of 128 bytes for
`VK_PUSH_STAGES`.

A link with a PR part and an FS part must use layouts that agree. Without `VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT`,
both libraries must use the same layout (VUID-VkGraphicsPipelineCreateInfo-pLibraries-06681 and layout-07827).
That would put bit 1 (the indexed textures of the fragment program) into the PR key, and the vertex bits into the FS
key. A 1.7 MB vertex program would then compile two times, once for each kind of fragment program that it meets. The
startup compile could not know which.

So the GPL path makes every graphics layout with `INDEPENDENT_SETS`:

- The PR part uses the layout of its own sets: sets 0, 2, 3 and 4 from the bits of its stages, set 1
  `VK_NULL_HANDLE`. The graphicsPipelineLibrary feature allows null set layouts
  (VUID-VkPipelineLayoutCreateInfo-graphicsPipelineLibrary-06753).
- The FS part uses a layout with set 1 only (the others null).
- The link and the optimized pipeline use the union, `vk_playout(arrays)`, made with the same flag
  (VUID-VkGraphicsPipelineCreateInfo-flags-06729 and 06730).

All three have the same push constant range, as the push constant VUIDs (06620, 06621) need. The null-set layouts
come from a second table beside `g_pipeline.playouts`, keyed by the part (PR or FS) and the bits of the part. That is 16 PR
layouts and 2 FS layouts at most. A part is a library, so a device without pipeline libraries makes none, and every
draw compiles whole there: `ship_warm` returns before it queues one.

Vulkan calls two layouts compatible for set N only when both or neither have `INDEPENDENT_SETS`. Thus the binds of
graphics descriptor sets must use the same family as the pipeline. They do: `render.c` binds with
`vk_playout(k->arrays)`, and `vk_playout` makes the flagged family when GPL is on. Push constants go through
`g_vk_playout`. Push constant compatibility looks only at the ranges, so `g_vk_playout` stays good for that.

Compute must keep a layout without the flag. Now `g_vk.cs_playout` is `g_vk_playout` when there are no descriptor
buffers (`vk_pipeline_init`). With GPL on, `vk_pipeline_init` makes `g_vk.cs_playout` apart, from
`g_vk.cs_dslayout` without the flag, as it does now for descriptor buffers. The bind in `compute.c:1890` already
uses `g_vk.cs_playout`.

Descriptor buffers: the set layouts keep `VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT`. Every part,
the link and the optimized pipeline get `VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT`. The offsets of the bindings
in a set do not change with `INDEPENDENT_SETS`, because the set layouts are the same objects. The descriptor buffer
code in `descriptors.c` needs no change, but the commit must check it under the validation layer.

## Keys and caches

Each part has a key struct with no padding, zeroed before it is filled, and compared with `memcmp`. This is the
method of `PipeKey` now and of vkd3d-proton's `vkd3d_vertex_input_pipeline_desc` and
`vkd3d_fragment_output_pipeline_desc`. One function splits a `PipeKey` into the four keys:

```c
typedef struct { u32 topo_class; VertexLayout vi; } PipeViKey;
typedef struct {
    VkShaderModule vs, tcs, tes, gs;
    u32 arrays;                       /* bits 0, 2, 3, 4 */
    u32 patch, polygon, depth_clamp;  /* 0 where g_vk.dyn_pr makes them dynamic */
    u32 provoking_last, conservative;
    u32 vs_fetch[16];                 /* the vertex module's fetch constants */
} PipePrKey;
typedef struct {
    VkShaderModule fs;                /* or null_fs() */
    u32 arrays;                       /* bit 1 */
    u32 feedback;                     /* 0 with has_feedback_dynamic */
    u32 sample_shading;
    u32 samples, sample_off, alpha_to_coverage, alpha_to_one;  /* 0 without sample_shading */
    VkCoverage coverage;
    u32 spec;                         /* the module's specialization constants */
} PipeFsKey;
typedef struct {
    u32 ncolor, color[8], depth, stencil;
    struct { u32 en, sc, dc, cop, sa, da, aop, mask; } blend[8];
    u32 logic_op, samples, sample_off, alpha_to_coverage, alpha_to_one, sample_shading, feedback;
    VkCoverage coverage;
    u32 has_fs;                       /* the write masks are 0 without a fragment program, as in pipe_create */
} PipeFoKey;
void vk_pipe_split(const PipeKey* k, PipeViKey* vi, PipePrKey* pr, PipeFsKey* fs, PipeFoKey* fo);
```

`vk_pipe_split` is a pure function of `PipeKey` and of the device bits (`g_vk.dyn_pr`, `has_feedback_dynamic`). A
test in `tests/` checks it, with no device: two keys that differ only in a field of one part give the same keys of
the other parts.

The caches:

- One table of `PipeLib` entries for the four parts, in `g_pipeline.plib` in `pipeline.c`. The parts share the workers, their
  queues and their lock with the whole pipelines, so they stay in the same file. The pure functions (the choice, the
  split, the dynamic state lists) are in `pipeline_parts.c`, which the test compiles alone. An entry holds the part's
  key, its hash, the `VkPipeline` of the library and its state (to make, being made, made, under `g_pipeline.pj_lock`).
- Each part is made from a whole key that holds its own state alone (`vk_pipe_part_src`), not from the key of the
  first pipeline that needed it. So one part has one create info, and a part made without a draw is the one that a
  draw makes.
- The GPU thread and the reading thread of the pipeline file both add entries, under the lock `g_pipeline.plib.lock`. A
  worker or the GPU thread that needs a part makes it, or waits on `g_pipeline.pj_done` while another thread makes it.
- The library pipelines live as long as the run, as the shader modules and the pipelines do now. A count is
  thousands of PR and FS parts at most, and tens of VI and FO parts.
- `Pipe` gets pointers to its four parts, the `fast` pipeline (the link) and an `opt` flag. `Pipe.p` stays as "the
  best one now", for the code that reads it, with atomic loads and stores.

PR and FS parts use `g_pipeline.pcache`, so the driver keeps their compiled code across runs in `vk_pipelines.bin`. VI and FO
parts and the links use no cache: they are cheap, and a link with LTO off gives no data worth a cache entry.

## The draw: link, then optimize

`vk_pipeline_get_deferred` keeps its contract: it gives a pipeline or a stand-in, and the recording thread waits for a
stand-in at its bind. Inside it, a new `Pipe` on the GPL path goes this way:

1. `vk_pipe_split` gives the four keys. Each key finds its entry, or adds one.
2. A part that is new goes to the workers. A PR or FS part goes to the head of the draws' queue. A VI or FO part is
   made on the GPU thread at once, because it costs microseconds. A part that the startup pass queued
   (`prewarm`) moves to the draws' queue, as `pipe_promote` does now.
3. When the PR and FS parts are ready, a worker links the four with `VkPipelineLibraryCreateInfoKHR`, with no
   `LINK_TIME_OPTIMIZATION` flag. This is the fast link. It sets `Pipe.fast` and the ready flag.
4. Once the link was drawn in `PIPE_OPT_PRESENTS` (3) presents, the optimized pipeline goes on a third queue, below
   the draws' queue and the file's queue: `rec_CmdBindPipeline` counts the presents the link's stand-in is bound in
   (`vk_pipeline_bound`), and the worker that makes the link queues it when its draws asked before it was ready. A
   link a scene draws once (a loading screen's, one of the file's that no draw asks for again) takes no worker for
   it. A draw that binds the link's own handle, as `vk_pipeline_get` gives it without the recording thread, asks for
   it at once. It is the same link with `VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT`, into `g_pipeline.pcache`.
   All parts are made with `VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT`
   (VUID-VkGraphicsPipelineCreateInfo-flags-06609). When it is done, it sets `Pipe.opt`.

If all parts are ready at step 1, the GPU thread makes the fast link itself, in about 1 ms, and gives the real
pipeline with no stand-in. The measurement must show if that cost is small enough on the GPU thread. If it is not, the
link goes to a worker as in step 3.

The stand-in resolves to the best pipeline at its bind. `vk_pipeline_resolve`, `vk_pipeline_ready` and
`vk_pipeline_now` read `opt` first, then `fast`, each with acquire order. They wait (only `resolve`) while neither is
there, which is the time of a part compile and a link. The wait never includes the optimized pipeline.

The swap:

- `vk_pipeline_get_deferred` gives the stand-in while `opt` is not ready, and the `opt` handle after. `render.c`
  keeps the handle in its kept draw states (the `pipe` of each entry of `g_draw`) and binds again when it changes
  (`g_dyn.pipe`). Thus a draw after the swap binds `opt`. A draw that kept the stand-in resolves to `opt` at its next
  bind, and `g_dyn` starts again with each command buffer.
- The `draw_state_check` path in `render.c` compares `vk_pipeline_ready` of two handles of the same `Pipe` at one time.
  Both give the same result, so the swap does not make it report a difference.
- The `fast` pipeline goes through `vk_defer_call` on the GPU thread when the GPU thread first sees `opt` ready. The
  frame slot that it goes to recycles after its last submission. All binds of `fast` are in that frame or before it,
  because the recording thread drains in order. `opt` is set before `fast` goes, so no resolve reads a freed handle.
- With `async_pipelines=1`, `vk_pipeline_now` reports pending only while there is no `fast`. Draws skip for the time
  of a part compile, not of a whole pipeline.

The lock fixes of 92df965c9 need nothing more. The workers take no `vk_lock`. The recording thread waits at the bind
as before, with no renderer lock held, and the wait is now short.

When the device has no fast link (`graphicsPipelineLibraryFastLinking` false), a link is a compile. The GPL path then
stays off (see [Without the extension](#without-the-extension)).

## Across runs

The pipeline file (`pipeline_file.c`, `<game>.vkshaders`) keeps shaders (`PF_SHADER`, `PF_SOURCE`) and whole pipeline
keys (`PF_PIPE`). The design adds no record type. A `PF_PIPE` key gives its four part keys through `vk_pipe_split`.
So at startup the reading thread (`pf_load_pipe`) queues on the file's queue, in this order:

1. The PR and FS parts of each `PF_PIPE`, each one time (the part tables find the repeats). This is the slow work.
2. The link of each `PF_PIPE`, when its parts are ready.
3. The optimized pipeline of each `PF_PIPE` that a draw binds in 3 presents, on the lowest queue.

With warm caches, step 1 is a hit in `g_pipeline.pcache` for each part, and step 3 a hit for each pipeline. The file key
(`pf_key`, `PF_GUEST_VERSION`) does not change, because a `PipeKey` keeps its meaning. A field that becomes 0 for
dynamic state is set to 0 only in the part key, never in the record.

`vk_pipelines.bin` keeps what the driver compiled, for parts and for optimized pipelines. The NVIDIA driver also has
its own disk cache. With both warm, a second run compiles nothing.

Fossilize and the Granite post (part 6 of its tour of the Vulkan backend) fill the pipeline tables of a run from the
create infos of earlier runs, replayed on many threads at startup. The pipeline file is that already, for whole
pipelines. This design only adds the parts in front of it.

## The programs a game ships

The startup pass (`pf_ship_pass`, `ship_program`, `ship_make`) translates about 7,400 programs into
`<game>.vkshipped`, with no draw state. It makes no modules and no pipelines now. A draw takes a module from the file
when its key matches (`pf_ship_take`).

After the pass, a worker can compile the parts of these programs:

- A vertex program (`ST_VS`, and a VertexA merged with its VertexB in `ship_dual`) becomes a PR part with only the
  vertex stage. A fragment program becomes an FS part.
- Geometry and tessellation evaluation programs are skipped now (their keys hold draw state). They stay skipped.

What the pass must guess for each part, from no draw:

| What | The guess | A wrong guess costs |
| --- | --- | --- |
| the module's key (`mask`) | the pass's key now: all words 0, the clip word from `ship_clip` | a new translation and a part compile at the draw, as now |
| the last stage before rasterization | the vertex program is the last (`ship_clip`) | the same |
| `arrays` | the program's own `indexed` bit, known after the translation | nothing (the bit comes from the program) |
| polygon, depth clamp, provoking vertex, conservative, patch | none, they are dynamic | a PR compile, only on a device without that dynamic state |
| `feedback` | none with `has_feedback_dynamic` | an FS compile, only without it |
| sample shading | off (FS part with no multisample state) | an FS compile for a draw with sample shading |
| transform feedback | none | the module differs, so a new translation |

A part compile for 7,400 programs is a lot of driver time and driver memory. A 1.7 MB vertex program takes seconds.
So the pass does not keep these parts. A worker makes each part into `g_pipeline.pcache` and destroys it at once. This is
the method that Fossilize uses to warm a driver cache. When a draw asks for the part later, its make is a hit in the
cache. Its cost is the hash and the lookup, not the compile. The parts go on the lowest queue, behind the draws'
work. They stop when the game exits, and `g_pipeline.pcache` is saved by `vk_pipeline_save` as now.

The module that a part needs must exist for the make. A worker makes a module from the SPIR-V of the ship record,
makes the part, then destroys both. The draw's module later is a new `VkShaderModule` with the same SPIR-V. The
driver's cache key is the SPIR-V and the create info, not the module handle, so the hit holds. This must be measured
(see the open questions).

The pass can mark which programs it warmed, by a flag in the `PF_SHIPPED` record set, so that the next run warms only
the programs that are new. The `ship_ready` flag already tells the draws when the pass is done. The warm work starts
after it.

## Interactions

- **Dynamic vertex input** (`g_vk.vertex_input_dynamic`): the VI part lists `VK_DYNAMIC_STATE_VERTEX_INPUT_EXT` and
  holds no layout. Then the VI key is only `topo_class`, and there are four VI parts at most. Without it, the VI key
  holds the layout, and a new layout costs a VI part (microseconds) and a link, never a shader compile. This is the
  first gain on drivers where `vk_vi_choose` turns dynamic vertex input off. `VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE`
  is also VI state.
- **Feedback loops**: with `has_feedback_dynamic`, the draws set `vkCmdSetAttachmentFeedbackLoopEnableEXT` as now,
  and the flag is in no key. Without it, `feedback` goes into the FS and FO keys and the flag goes on those parts and
  on the link. The spec text for which part takes the flag must be checked first (see the open questions).
- **Transform feedback**: the XFB decorations are in the module (`ShXfb` in `vk_shader_get`), so they are in the PR
  key by the module. The rasterization stream is PR state. It is 0 now. It can become dynamic with
  `extendedDynamicState3RasterizationStream` later.
- **Tessellation**: `tcs` can be the passthrough of `vk_tess_passthrough`, made for each patch size. So with a
  passthrough, the patch size is in the PR key through the module, also with dynamic patch control points. A game's
  own control program makes the patch size dynamic.
- **Mesh and task stages** (branch `feat/sm86-gaps`, later): they are PR stages. A mesh pipeline has no VI part
  (vkd3d-proton leaves out `VERTEX_INPUT_INTERFACE` for mesh). Their sets need slots in the layout table, which the
  mesh work adds. The split function then gives a VI key of none.
- **Descriptor heaps**: `heaps` (the `PipeKey` bit) is in all four keys, so a part of heaps never links with a part
  of layouts. Each part and the link take their flags in `VkPipelineCreateFlags2CreateInfo`, which the driver reads in
  place of `flags`: the flags they have with sets, `VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT` in place of the
  descriptor buffers' bit (`pipe_heaps`), and no layout. The PR and FS parts have the stage mappings of their stages,
  as a whole pipeline has them. A device that takes heaps (an integrated GPU, `vk_descriptors_auto`) made each heap pipeline
  whole before. Then the new effects of one game's battles waited 100 to 560 ms a frame for a full compile.
- **Geometry passthrough**: the passthrough mask is in the geometry program's module key, so it is in the PR key.
- **Interpolation**: a separate PR part and FS part need the interpolation decorations on both sides, or
  `graphicsPipelineLibraryIndependentInterpolationDecoration`. vkd3d-proton turns GPL off without it. This design
  does the same. It does not check the translator's output for decorations.
- **`SignedZeroInfNanPreserve`** and the other float controls are in each module. They stay correct, because each part
  compiles its own modules.
- **Robustness**: `VkPipelineRobustnessCreateInfoEXT` with `vertexInputs` goes on every part and on the link. Then the
  vertex fetch is robust in whichever part the driver compiles it.
- **The pipeline cache save**: `vk_pipeline_save` writes `g_pipeline.pcache` after `PCACHE_QUIET_NS` with no new pipeline.
  Part makes and optimized pipelines must also update `g_pipeline.pcache_used` (`pcache_note`), so a save does not hold the
  cache's lock while a draw's part compiles.

## Shader objects

Where the device has `VK_EXT_shader_object` (setting `vk_ext_shader_object`, issue #1454), a draw makes no pipeline
and no parts. `src/nx/gpu/vk/shader_objects.c` gives each key a set of shader objects: one for each stage's program,
made once on the pipeline workers and shared by every key that runs the program with the same set layouts and
fragment specialization. The recording thread binds the set (`vk_pipeline_bind`) and sets, as dynamic state, what a
pipeline held (`vk_so_bind`). `render.c` sets the rest as for a pipeline, `pr_dynamic` too, so the path needs the
dynamic pre-rasterization state of this design and the vertex layout as dynamic state.

- A key's handle is always a stand-in, and its sets are bound with a layout of no independent sets: a shader
  object's set layouts are not compatible with a layout of `INDEPENDENT_SETS`.
- An object is made from the program's SPIR-V, which the module keeps (`vk_so_keep_spirv`). A key whose modules
  have no SPIR-V kept (the runtime's clears), or with state that is no dynamic state here (per-sample shading, mesh
  stages, descriptor heaps, mixed samples, coverage to color, sample locations), is made as a pipeline. So is a key
  whose objects the device refuses.
- The driver's binaries of the objects are kept between runs in `vk_shaders.<driver>.bin`, beside the pipeline
  cache. Their key holds what the set layouts are made of (`g_vk_dslayout_hash`), the specialization and the flags.
- The states that the device's extensions make a draw set are taken when the renderer starts. The tests turn native
  paths off in `g_vk` later, and the device keeps the extensions and their rules.

`vulkan_headless_shader_objects` runs every check with them under the validation layer. The pipeline tests above
pass `--vk-ext-shader-object=off`.

## Without the extension

`g_vk.has_gpl` is set only when all of these hold:

- the device has `VK_EXT_graphics_pipeline_library` and `graphicsPipelineLibrary`
- `graphicsPipelineLibraryFastLinking` and `graphicsPipelineLibraryIndependentInterpolationDecoration`
- the setting `pipeline_libraries` is not `0`

The setting is new, in `src/nx/runtime/settings.txt` and `docs/user/settings.md`: `0` off, `1` on, default `1`.
It is a `startup` setting, because the layouts depend on it. It gives a player a way to turn GPL off on a driver that
draws it wrong.

Without `has_gpl`, nothing changes: the layouts have no `INDEPENDENT_SETS`, `pipe_create` makes whole pipelines, the
dynamic state of the table above stays static, and the pipeline file works as now. The PR, FS, VI and FO code is
not reached. `vk_pipeline_file_key` does not change: a `PF_PIPE` record means the same pipeline in both modes, and
the driver's own cache data in `vk_pipelines.bin` keeps the parts and the whole pipelines apart.

`pipe_slow_say` and the stats line say which path a pipeline took, so a log of a player shows it.

## Measurement

The goal is the stall of a new shader in a frame, and how often it occurs. Measure the same scene and script on the
build before the change and after it, three times each, with empty caches and with warm caches. Run without the
validation layer for times.

- **The slow pipeline log**: `pipe_slow_say` (one second or more) gets a line for each kind of make:
  `a pipeline library took N ms (pre-rasterization, vs ...)`, `a pipeline link took N ms`, and
  `an optimized pipeline took N ms`. The last kind is not a stall, so the line says that it was in the background.
  Count the lines that name a stall: `grep -c 'took .* ms to make' games/<id>/<id>.log` for the build before, and the
  library and link lines for the build after.
- **Tracy zones**: "pipeline make" stays for the whole pipeline. The new zones are "pipeline library make" (with the
  part and the stage hashes), "pipeline link" and "pipeline optimize". "pipeline wait" stays on the recording thread.
  In a capture, the sum and the largest "pipeline wait" are the stall. The `mcp__tracy__compare_captures` tool
  compares two captures.
- **The stats line**: `vk_pipeline_stats` gets the parts made, their cache hits, the links, the link ms, and the
  optimized pipelines made. The wait ms (`g_pipeline.pipe_wait_ns`) is the number to compare.
- **The stalls in each run**: the count of "pipeline wait" zones over 50 ms, and the largest. On the Ounce game with
  empty caches, the build before waits 6 to 10 s for each new pipeline of a large vertex program. The build after
  must wait that long only one time for each vertex program (its PR part), and only a link for each new state of it.
  With the shipped programs warmed, it must wait for no compile of a shipped program.
- **The GPU time**: a draw on the fast link can be slower on the GPU than on the optimized pipeline. Compare the GPU
  frame time (`gpuprof.c`) over a scene after the optimized pipelines are ready. It must be the same as the build
  before.

### Results

The menus of an Ounce game, 760 frames with one press each 20 frames, on the RTX 2080 (NVIDIA 615.78.08). Each
build had a warm-up run first. The runs are few and the game's path through the menus changes from run to run, so
the numbers show the mechanism, not a mean.

- **Parts with cold caches** (the first run of the library build, under the validation layer): 245
  pre-rasterization parts (40.8 s in all) and 339 fragment shader parts (47.9 s) for 469 pipelines. The 469 links
  took 122 ms in all. The 469 optimized pipelines took 85.8 s, on the workers, which no draw waited for.
- **The large vertex programs** (1,716 to 1,736 KB of SPIR-V) took 4.2 to 6.8 s each as a part, one time each. Two
  pipelines of one of them waited for its one part (4.2 and 4.3 s) and then linked. On feat/ounce each such
  pipeline compiled the program again (3.9 s for one with a warm cache of everything else). The optimized pipeline
  of each compiles it again in the background (4.0 to 5.0 s each).
- **Warm caches** (the measured run after the warm-up): 237 of 240 and 339 of 346 parts from the pipeline cache;
  478 links in 20 ms (Tracy "pipeline link": mean 39 us, max 3.9 ms); 552 optimized pipelines (Tracy "pipeline
  optimize": mean 17 ms, max 238 ms). "pipeline wait" was 70 waits, 5.8 s in all, of which 3.5 s were one new
  pre-rasterization part (608 KB) that the warm-up run had not met.
- **feat/ounce with warm caches**: one whole pipeline of a 1,721 KB vertex program took 3,909 ms in one measured
  run, and none in another. Its traced run had 2 "pipeline wait" zones (19 ms), on a shorter path through the menus.
- **Frames over 1 s**: 10 to 12 in a measured run on both builds (the longest 6.4 s with the libraries, 11.7 s
  without). They come mostly from texture uploads and loads, not from pipelines.
- **Validation**: no new kind of message from the dynamic state. The library path adds two messages of
  VUID-RuntimeSpirv-OpEntryPoint-08743 at a link (see the open questions).
- **GPU frame time**: not measured. The Tracy tools here do not read the GPU zones.

### The bound of optimizing workers, measured

The menus with cold pipeline caches (`vk_pipeline_cache=0`, NVIDIA's disk cache off), one run each of 200 s:

| Optimized pipelines | Frames | Frames over 1 s | The draws' new pipelines' waits for a worker |
| --- | --- | --- | --- |
| none | 760 | 12 | 385 pipelines, 32.6 s in all, the longest 933 ms |
| one worker at most | 755 | 12 | 356 pipelines, 40.4 s in all, the longest 911 ms |
| no bound (six workers) | 529 | 27 | the run ended before its stats line |

With one optimizing worker the cold run behaves like a run with no optimized pipelines. With no bound the game made
fewer frames and more than twice as many frames over 1 s. The runs take different paths through the menus, so
these are single runs, not means. The renderer now uses one worker at most (`PIPE_OPT_WORKERS`).

### The warm-up of the shipped programs, measured

- A cache hit of a pre-rasterization part of a 1.7 MB vertex program took 54 to 136 ms (6 hits).
- A part with no cache entry took 164 ms on average before rasterization (313 parts, 51.5 s) and 128 ms for the
  fragment stage (379 parts, 48.4 s). The large vertex programs took 3.4 to 4.2 s each.
- The pipeline cache of a cold run with only parts (no optimized pipelines) held 38.1 MB for 746 parts: about 51 KB
  for each part.
- The shared `vk_pipelines.bin` of this game is already 716 MB, and every start reads all of it.

So the warm-up of all 7,403 shipped programs would cost about 18 minutes of worker time in a first run and add about
380 MB to `vk_pipelines.bin`, for programs that a session mostly does not use (540 of 7,403 in these menus). The
numbers do not allow it. A warm-up of the large programs only (the few of hundreds of KB of SPIR-V, whose parts take
seconds) would cost little, and it is the next step: make their pre-rasterization parts from the shipped modules on
the lowest queue, and keep them in the table of parts, so that a draw links them at once.

## Commits

What landed, in order. Each commit ran the full ctest. The commits that change a pipeline or a layout also ran the
menus of an Ounce game under `--vk-validation=1` against the same run on feat/ounce.

1. **`[gpu] Query graphics pipeline libraries and their dynamic state`**: `vk_gpl_choose` in `pipeline_parts.c`, the
   device query and enable, the setting `pipeline_libraries`, and the tests `vk_pipeline_parts`,
   `vulkan_headless_libraries` and `vulkan_headless_libraries_off` (every headless check under the layer, with the
   setting on and off).
2. **`[gpu] Set pre-rasterization state as dynamic state with pipeline libraries`**: the dynamic state table with the
   part of each state (`vk_pipe_dynamic`), and the draws and the clears that set the states. This was step 3 of the
   plan. The layouts (step 2) went into the link commit, because they change nothing without a link.
3. **`[gpu] Split a pipeline key into the keys of its four library parts`**: `vk_pipe_split` and its test (step 4).
4. **`[gpu] Link new pipelines from libraries and optimize them in the background`**: the layouts with independent
   sets, the part table, the fast link, the optimized pipeline on a third queue and the swap (steps 2, 5 and 6). The
   pipeline file needed no change for step 7: its pipelines take the same path, so their parts are made at startup.
5. **`[gpu] Keep the fast link of a pipeline for the run`**: the first version freed a link once its optimized
   pipeline was there. The driver gave the freed handle to the next pipeline, while `render.c` kept it (`g_draw`), and
   the headless watch of vertex layouts failed one run in three. The watch now fails on any destroyed graphics
   pipeline and on any handle given again.
6. **`[gpu] Let one worker at most make optimized pipelines`**: the bound `PIPE_OPT_WORKERS`, the stats of the draws'
   waits for a worker, and the setting `vk_pipeline_cache` for cold runs.
7. `[vk] Warm the large shipped programs' parts into the pipeline cache`: the pass warms the part of each shipped
   vertex or fragment program whose SPIR-V is 256 KiB or larger (step 8, below). One worker warms at a time
   (`WARM_WORKERS`), as the optimized pipelines, and the parts are made into `g_pipeline.pcache` and dropped, so a draw
   that meets the program later hits the cache by the SPIR-V. A warm-up of every shipped program is still not done: the
   7,403 programs would cost about 18 minutes of worker time in a first run (see
   [The warm-up of the shipped programs](#the-warm-up-of-the-shipped-programs-measured)).

## Rejected alternatives

- **`VK_EXT_shader_object`**. It removes pipelines, and the RTX 2080 has it natively. But it has no optimized
  pipeline in the background, so the GPU always runs the unlinked code. Each draw must set all state dynamically,
  which needs all of EDS3 on every device. RADV has it, and ANV only through a layer. The pipeline file and the
  driver cache would need a second format (shader binaries). GPL keeps one model, pipelines, with a fallback that is
  the code of today.
- **One PR and FS library per pipeline, as vkd3d-proton makes for each D3D12 pipeline state**. vkd3d-proton gets
  the shaders of a D3D12 pipeline state together, with most of its state. It puts them in one library and links a
  VI or FO part for the state that it learns late. Our shaders come one stage at a time, and the same vertex program
  meets many fragment programs. A library of two stages would compile the large vertex program again for each new
  fragment program.
- **Blend, logic op and sample state as EDS3 dynamic state**. They are FO state, and an FO part costs microseconds. To
  make them dynamic would gain nothing at the link, and the optimized pipeline would lose the static blend state. It
  would also need more EDS3 members on every device.
- **No `INDEPENDENT_SETS`, with a key that holds both stages' array bits**. See [Layouts](#layouts): a vertex program
  would compile one time for each kind of fragment program that it meets.
- **`VK_KHR_pipeline_binary` for the parts**. The device has it. But `g_pipeline.pcache` and the driver's disk cache already
  keep the compiled parts. A binary format of our own would be a second cache to keep in step, with no gain shown.
  It can come back if the cache hit of a part costs too much (see the open questions).
- **Skip a draw while its pipeline compiles**. It broke one game's menus and 190 Amberlith cases. A draw still never
  skips. Only `async_pipelines=1` skips, as now.

## What comes from vkd3d-proton

vkd3d-proton (LGPL-2.1-or-later, `libs/vkd3d/state.c` and `libs/vkd3d/device.c`, read at commit `865b12ba0`) gives
the method, not code to copy:

- The VI part and the FO part as small libraries in tables of the device, keyed by a zeroed struct with `memcmp`, and
  made when a lookup misses (`d3d12_device_get_or_create_vertex_input_pipeline`,
  `d3d12_device_get_or_create_fragment_output_pipeline`).
- A list of dynamic states for each part (`VKD3D_VERTEX_INPUT_DYNAMIC_STATE_MASK`,
  `VKD3D_FRAGMENT_OUTPUT_DYNAMIC_STATE_MASK`).
- `RETAIN_LINK_TIME_OPTIMIZATION_INFO` on every part, and `LINK_TIME_OPTIMIZATION` only on the pipeline that it keeps
  (`d3d12_pipeline_state_link_pipeline_variant`). Its late variants take the fast link alone, "to avoid stutter".
- GPL off without `graphicsPipelineLibraryIndependentInterpolationDecoration` (`device.c`).
- No mesh pipeline has a VI part.

Our code differs in each place: separate PR and FS parts, independent sets, a background LTO link for every pipeline,
and our own tables and workers. So the plan is to write the code new, with no line ported. If a commit ports a
function, it keeps the copyright lines of that file (Józef Kucia and Henri Verbeet for CodeWeavers, in the header of
`state.c`), names vkd3d-proton as the source, and adds a row to `docs/CREDITS.md`. LGPL-2.1-or-later is on the list of
licenses that the project can port (CLAUDE.md).

## Open questions

- **The feedback loop flag without its dynamic state**: which parts must have
  `VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT`? The VUIDs in `validusage.json` of the installed layer
  do not say. Check the spec section of the flag, then the layer on a device without
  `attachmentFeedbackLoopDynamicState` (lavapipe, or the setting forced off in a scratch build).
- **The cost of a cache hit for a 1.7 MB part**: the warm method of the shipped programs depends on it. Measure a
  part make with a warm `g_pipeline.pcache` on the Ounce game. If it is more than tens of milliseconds, keep the parts of the
  vertex programs alive instead, and measure the driver memory that they hold.
- **The driver's cache key with a new module handle**: check that a part made from a new `VkShaderModule` with the same
  SPIR-V is a hit (the creation feedback's `APPLICATION_PIPELINE_CACHE_HIT` bit).
- **The fast link on the GPU thread**: is about 1 ms small enough there, or must the link always go to a worker?
  Measure the "pipeline link" zone.
- **The GPU cost of the fast link**: how much slower is a draw on the fast link than on the optimized pipeline on
  NVIDIA and RADV? It sets how much the background queue matters.
- **`INDEPENDENT_SETS` on RADV and ANV**: does it cost GPU time on descriptor binds? Compare the GPU frame time with
  GPL on and off on an AMD GPU, which this machine does not have.
- **Driver memory**: thousands of parts and pipelines live for the whole run. Measure the memory of the process with
  GPL on and off over a long run.
- **Robustness on parts**: check under the layer that `VkPipelineRobustnessCreateInfoEXT` on each part and on the link
  is valid, and that vertex fetch stays robust on the fast link.
- **VUID-RuntimeSpirv-OpEntryPoint-08743 at a link**: one run under the layer reported two times that a fragment
  input at location 4 has no vertex output. Two more runs under the layer, one of them with cold caches, did not
  report it. A debug build of the second logged the modules of each of its 437 links and wrote out their SPIR-V: no
  fragment input of any of them lacks an output of the vertex stage, and no pipeline of these menus has a geometry or
  tessellation stage. The message names no handles, so its link is not known. To find it, run under the layer with a
  break on that VUID and read the two modules of the link on the stack.

## Risks

- A driver can draw a linked pipeline wrong where the whole pipeline is right. The setting `pipeline_libraries=0` is
  the way out, and Amberlith on lavapipe (which has GPL) checks the path in CI.
- The layouts change for all graphics pipelines when GPL is on. A missed bind with a layout of the other family is a
  validation error, not a wrong draw on most drivers, so the layer finds it.
- The swap adds a pipeline bind in each command buffer after an optimized pipeline is ready. That is one bind for
  each changed pipeline, not for each draw.
- The startup warm of the shipped programs competes with the game for CPU. It runs on the lowest queue only, and the
  `pipeline_threads` setting limits it with the other work.

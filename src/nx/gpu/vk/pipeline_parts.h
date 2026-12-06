/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Graphics pipeline libraries (VK_EXT_graphics_pipeline_library, docs/layers/gpu/pipeline-libraries.md): whether the renderer
   makes its pipelines from them, and which pre-rasterization state its draws then set as dynamic state. Pure
   functions of what the device has, with no GPU, so a test checks each case */
#ifndef SNX_VK_PIPELINE_PARTS_H
#define SNX_VK_PIPELINE_PARTS_H
#include <stddef.h>
#include "common/cpu/aarch64/cpu.h"
#include "volk.h"
#include "common/gpu/vk/extension_bans.h"
#include "nx/gpu/vk/vk.h"

/* the pre-rasterization state a pipeline made of libraries takes as dynamic state (g_vk.dyn_pr), so that one
   pre-rasterization part serves every value of it: a bit each */
#define VK_DYN_PR_POLYGON      1u  /* polygon mode: extendedDynamicState3PolygonMode */
#define VK_DYN_PR_DEPTH_CLAMP  2u  /* depth clamp: extendedDynamicState3DepthClampEnable */
#define VK_DYN_PR_PROVOKING    4u  /* provoking vertex: extendedDynamicState3ProvokingVertexMode */
#define VK_DYN_PR_CONSERVATIVE 8u  /* conservative rasterization and its dilation: the two EDS3 members */
#define VK_DYN_PR_PATCH        16u /* patch control points: extendedDynamicState2PatchControlPoints */
/* the clip volume's depth, from -w or from 0 (DsDynamic.depth_mode): extendedDynamicState3DepthClipNegativeOneToOne
   with VK_EXT_depth_clip_control. No key holds it: without the state the last stage makes the range (render.c) */
#define VK_DYN_PR_DEPTH_RANGE  32u
/* depth clipping apart from the clamp: extendedDynamicState3DepthClipEnable, with VK_EXT_depth_clip_enable in use. A
   dynamic clamp without it turns clipping the other way whatever the pipeline's depth clip state says
   (the specification's vkCmdSetDepthClampEnableEXT, before maintenance11), so the renderer uses the extension with
   a dynamic clamp only where this is dynamic too */
#define VK_DYN_PR_DEPTH_CLIP   64u

/* what a device has, as the choice reads it */
typedef struct {
    int setting;   /* pipeline_libraries */
    int has_ext;   /* VK_EXT_graphics_pipeline_library and VK_KHR_pipeline_library */
    int library;   /* graphicsPipelineLibrary */
    int fast_link; /* graphicsPipelineLibraryFastLinking */
    int independent_interpolation; /* graphicsPipelineLibraryIndependentInterpolationDecoration */
    /* the members of VK_EXT_extended_dynamic_state3 and 2 the parts can take (0 without the extension) */
    int polygon, depth_clamp, provoking, conservative_mode, conservative_size, patch;
    int depth_range;          /* extendedDynamicState3DepthClipNegativeOneToOne */
    int depth_clip_control;   /* VK_EXT_depth_clip_control's depthClipControl */
    int depth_clip;           /* extendedDynamicState3DepthClipEnable */
    int has_depth_clip_enable; /* VK_EXT_depth_clip_enable with its depthClipEnable */
    uint32_t depth_range_ban; /* the table's line of the ban that turned depth_range off (vk_gpl_bans), 0 for none */
    /* what the renderer uses at all: a dynamic state of a feature it doesn't use is left out */
    int has_provoking_last, has_conservative;
} VkGplDevice;

/* turns off each dynamic state member of d that an extension ban holds for on the device (vk_bans_device), said
   through say: its state then stays in the part's key, as on a device without the member */
void vk_gpl_bans(VkGplDevice* d, VkBanSay say);
/* whether pipelines are made from libraries on d: 1 or 0, the dynamic pre-rasterization state (VK_DYN_PR_*) in
   *dyn_pr (0 when they aren't), and the log line that says so into line */
int vk_gpl_choose(const VkGplDevice* d, u32* dyn_pr, char* line, size_t n);

/* the log line of who makes a depth range of -1 to 1 on d, the device (dyn_pr has VK_DYN_PR_DEPTH_RANGE) or the last
   stage before rasterization, and then what the device lacks for it, into line */
void vk_depth_range_line(const VkGplDevice* d, u32 dyn_pr, char* line, size_t n);
/* the pixels conservative rasterization overestimates a draw by: the dilation its key asks for (conservative: 1 plus
   quarter pixels, 0 to 3), cut to most, the device's maxExtraPrimitiveOverestimationSize. A dilation that is cut is
   said in line, with the value asked for and the one drawn; line is "" when it is drawn whole */
float vk_conservative_dilation(u32 conservative, float most, char* line, size_t n);

/* the parts of a pipeline made of libraries, a bit each (docs/layers/gpu/pipeline-libraries.md, "The four parts") */
#define VK_PART_VI  1u  /* vertex input interface */
#define VK_PART_PR  2u  /* pre-rasterization shaders */
#define VK_PART_FS  4u  /* fragment shader */
#define VK_PART_FO  8u  /* fragment output interface */
#define VK_PART_ALL 15u /* a whole pipeline */
#define VK_PIPE_DYN_MAX 37  /* the most dynamic states a draw pipeline has */
/* what decides a draw pipeline's dynamic states: dyn_pr (VK_DYN_PR_*), the feedback loop's dynamic state, a binding
   stride (a vertex layout with bindings and has_dynamic_stride), dynamic vertex input and tessellation. A mesh
   pipeline has no input assembly or vertex input: its topology, primitive restart, strides and layout aren't states */
typedef struct {
    u32 dyn_pr;
    int feedback_dynamic, stride, vertex_input, tess, mesh;
    int blend;       /* the color blend enables, equations and write masks (vk_pipe_blend_dynamic) */
    int clamp_range; /* the depth clamp's range as dynamic state (has_depth_clamp_range) */
    int rate_palette; /* the viewports' shading rate palettes (g_vk.vrs VK_VRS_NV, shading_rate.c) */
} PipeDynIn;
/* k's color targets a draw writes nothing to (write mask 0) made VK_FORMAT_UNDEFINED with no blend state, as targets
   the pass has not: with VK_EXT_dynamic_rendering_unused_attachments a pipeline's format there may be UNDEFINED
   whatever view the pass has, so one pipeline serves every format the draws' passes hold at those targets. Target 0
   stays under alpha to coverage, which reads its output, and so does the target coverage to color writes */
void vk_pipe_unwritten_targets(PipeKey* k);
/* the key of k's pipeline with its blending as dynamic state (g_vk.dyn_blend) into out: every target's blend state
   zero and its write mask PIPE_BLEND_DYNAMIC, so one pipeline serves every blend. 0 for a key whose blending is no
   dynamic state (an advanced equation, no color target), out untouched */
int vk_pipe_blend_key(const PipeKey* k, PipeKey* out);
/* whether k's blending is dynamic state (made by vk_pipe_blend_key) */
int vk_pipe_blend_dynamic(const PipeKey* k);
/* the dynamic states of the parts in parts (VK_PART_*) into out, in the order a whole pipeline lists them: how many */
u32 vk_pipe_dynamic(u32 parts, const PipeDynIn* in, VkDynamicState* out);
/* ---- the four parts of a pipeline (docs/layers/gpu/pipeline-libraries.md, "The four parts") */
/* the bits of PipeKey.arrays (a bit per set, shader_vk_set) of the fragment stage and of the stages before it */
#define VK_ARRAYS_FS 2u
#define VK_ARRAYS_PR 29u
/* each part's key, made by vk_pipe_split from a whole pipeline's: zeroed first and compared with memcmp, so no padding
   (u32 and handle members only) */
typedef struct {
    u32 topo_class;
    VertexLayout vi;
    u32 fetch; /* PipeKey.fetch: no vertex input state, none of it dynamic */
    u32 heaps; /* PipeKey.heaps: a library of heaps links only with others of heaps (in each part's key) */
} PipeViKey;
typedef struct {
    VkShaderModule vs, tcs, tes, gs;
    u32 arrays; /* PipeKey.arrays' bits of the vertex, tessellation and geometry sets */
    /* 0 where dyn_pr makes them dynamic */
    u32 patch, polygon, depth_clamp, depth_clip, provoking_last, conservative;
    /* PipeKey.cb_addr of the vertex, tessellation and geometry sets, the fragment set's 0: the part maps those
       constant buffers by address, as the draws write them. The sixth is 0, so that heaps ends the key with no padding */
    u32 cb_addr[6];
    u32 vs_fetch[16]; /* PipeKey.vs_fetch: the vertex module's fetch constants */
    u32 heaps;
} PipePrKey;
typedef struct {
    VkShaderModule fs; /* the fragment program, or the empty one */
    u32 arrays;        /* PipeKey.arrays' bit of the fragment set */
    u32 feedback;      /* 0 with the feedback loop's dynamic state */
    /* with sample shading, the multisample state the fragment output part has too (they must be the same) */
    u32 sample_shading, samples, sample_off, alpha_to_coverage, alpha_to_one;
    VkCoverage coverage;
    u32 spec; /* PipeKey.fs_spec: the module's specialization constants */
    u32 cb_addr[6]; /* PipeKey.cb_addr of the fragment set, the others 0 (six: no padding before heaps) */
    u32 heaps;
} PipeFsKey;
typedef struct {
    u32 ncolor, color[8], depth, stencil;
    struct {
        u32 en, sc, dc, cop, sa, da, aop, mask;
    } blend[8]; /* the write masks 0 without a fragment program, as its outputs are undefined */
    u32 logic_op, samples, sample_off, alpha_to_coverage, alpha_to_one, sample_shading, feedback;
    VkCoverage coverage;
    VkAdvancedBlend advanced; /* a native advanced equation is in the output part's blend state */
    u32 heaps;
} PipeFoKey;
/* no padding in a key, whose bytes memcmp compares */
_Static_assert(sizeof(PipeViKey) == offsetof(PipeViKey, heaps) + sizeof(u32), "PipeViKey has padding");
_Static_assert(sizeof(PipePrKey) == offsetof(PipePrKey, heaps) + sizeof(u32), "PipePrKey has padding");
_Static_assert(sizeof(PipeFsKey) == offsetof(PipeFsKey, heaps) + sizeof(u32), "PipeFsKey has padding");
_Static_assert(sizeof(PipeFoKey) == offsetof(PipeFoKey, heaps) + sizeof(u32), "PipeFoKey has padding");
/* the device state the split reads, g_vk.dyn_pr and has_feedback_dynamic, as arguments so a test gives its own */
typedef struct {
    u32 dyn_pr;
    int feedback_dynamic;
} PipeSplitDevice;
/* k's parts: fs is the fragment program the pipeline gets (k->fs, or the empty one for none) */
void vk_pipe_split(const PipeKey* k, VkShaderModule fs, const PipeSplitDevice* d, PipeViKey* vi, PipePrKey* pr,
                   PipeFsKey* f, PipeFoKey* fo);
/* PipeKey.fs_spec of a draw: its state for the specialization constants the fragment module declares (declared,
   ShaderInfo.spec), and 0 for the others, so that a program which reads none of this state is drawn by one pipeline
   whatever the state is. The alpha test off is its function always. PointCoord's T is 0 at row 0, a lower-left
   window's bottom: the sprite's T flips when its origin (sprite_origin, 1 the top) is the other side. plain is 1 when
   the vertex program, right before the fragment program, writes the place of the draw's block (SH_SPEC_DRAW_VARYING) */
u32 vk_pipe_fs_spec(u32 declared, int alpha_test, u32 alpha_func, int lower_left, int sprite_origin, int plain);
/* what a pipeline of fs_spec gives each constant, by SpecId: the defaults for 0 */
void vk_pipe_fs_spec_values(u32 fs_spec, u32 values[SH_SPEC_COUNT]);
/* PipeKey.vs_fetch of a draw whose vertex program fetches the attributes of mask (ShaderInfo.fetch_attrs), from
   each one's record word (SH_ATTR_, render.c's fetch_plan): the word's format fields, marked as named, so that the
   draws of one program with two vertex formats take a pipeline each, as they do where the device's vertex input is
   static */
void vk_pipe_vs_fetch(u32 mask, const u32 word[32], u32 vs_fetch[16]);
/* what a pipeline of vs_fetch gives each attribute's constant, by its number (SpecId SH_SPEC_FETCH + it): 0, the
   default, for one it names no format of. Whether it names any */
int vk_pipe_vs_fetch_values(const u32 vs_fetch[16], u32 values[32]);
/* the whole key a part (VK_PART_*) of key is made from: what the part's key holds and nothing else, so that one part
   is made the same whatever pipeline needed it first, and a part made without a draw (the programs a game ships)
   is the one a draw makes. Its split gives key back for that part */
void vk_pipe_part_src(u32 part, const void* key, PipeKey* out);
/* the state of k a driver compiles a pipeline's shaders with, for the crash report's note of a pipeline being made
   (plat_thread_note): the color targets' formats (VkFormat) and which blend, the depth and stencil formats, the samples
   and the topology's class, then what is set of the rest. Into out (n bytes), cut at its end */
void vk_pipe_key_text(const PipeKey* k, char* out, size_t n);
/* pipeline.c: the crash report's note of a shader object the driver makes now (plat_thread_note), of mod at stage, as a
   pipeline's names its stages: a driver that crashes compiling one says only its own offset, which names no shader.
   The caller clears it (plat_thread_note_clear) once the driver returns */
void vk_so_note(VkShaderModule mod, VkShaderStageFlagBits stage);
#endif

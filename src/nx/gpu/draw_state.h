/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* A draw's state as the game asked for it, for any front end (the Maxwell 3D engine's registers today) and read by
   the renderer, which decides what the device does with it: the feature clamps, the resolution scale, empty viewports
   and the render area are its business, not this struct's. Where no guest memory shows the state, the values are
   Vulkan's enumerants as plain integers, so the header needs no Vulkan header (vk/render.c asserts they are equal) */
#ifndef SNX_GPU_DRAW_STATE_H
#define SNX_GPU_DRAW_STATE_H
#include "common/cpu/aarch64/cpu.h"
#include "common/utilities/endian.h"
#include "nx/gpu/shader/shader.h"

#define DS_VIEWPORTS_MAX 16
#define DS_PROGRAM_SLOTS 6 /* VertexA, VertexB, tessellation control and evaluation, geometry, fragment */
#define DS_ATTRS         32
#define DS_STREAMS       32
#define DS_TARGETS_MAX   8
#define DS_GFX_STAGES    7     /* VS, TCS, TES, GS, FS (shader_vk_set's order), then DS_TASK and DS_MESH */
#define DS_TASK          5     /* the bindings of an Ounce's task programs, which NVN binds apart from the others */
#define DS_MESH          6     /* and of its mesh programs */
#define DS_CBUFS         18    /* constant buffer slots of a stage */
/* the bytes of the inline constant buffer blocks (DsInline), as NVN's driver lays out its banks: bank 0 holds the
   storage buffer tables (from 0x110 for the vertex stage, 0x310 compute, 0x510 fragment, 0x670 an Ounce's task stage
   and 0x770 its mesh stage, 16 bytes an entry), the largest point size at 0x610 and the base instance at 0x644; bank 2 the handles of textures from 0x20, images from
   0x120, separate textures from 0x168 and separate samplers from 0x568 + 8 r, up to 0x968 */
#define DS_INLINE_BANK0  0x870
#define DS_INLINE_BANK2  0xA00
#define DS_ROOT_BYTES    SH_ROOT_BYTES /* an Ounce engine's root tables, as its programs read them */

/* VkPolygonMode, VkCullModeFlags, VkCompareOp, VkStencilOp, VkBlendOp, VkBlendFactor */
enum { DS_POLYGON_FILL, DS_POLYGON_LINE, DS_POLYGON_POINT };
enum { DS_CULL_NONE, DS_CULL_FRONT, DS_CULL_BACK, DS_CULL_FRONT_AND_BACK };
enum {
    DS_CMP_NEVER,
    DS_CMP_LESS,
    DS_CMP_EQUAL,
    DS_CMP_LESS_OR_EQUAL,
    DS_CMP_GREATER,
    DS_CMP_NOT_EQUAL,
    DS_CMP_GREATER_OR_EQUAL,
    DS_CMP_ALWAYS
};
enum {
    DS_STENCIL_KEEP,
    DS_STENCIL_ZERO,
    DS_STENCIL_REPLACE,
    DS_STENCIL_INCREMENT_AND_CLAMP,
    DS_STENCIL_DECREMENT_AND_CLAMP,
    DS_STENCIL_INVERT,
    DS_STENCIL_INCREMENT_AND_WRAP,
    DS_STENCIL_DECREMENT_AND_WRAP
};
enum { DS_BLEND_ADD, DS_BLEND_SUBTRACT, DS_BLEND_REVERSE_SUBTRACT, DS_BLEND_MIN, DS_BLEND_MAX };
enum {
    DS_FACTOR_ZERO,
    DS_FACTOR_ONE,
    DS_FACTOR_SRC_COLOR,
    DS_FACTOR_ONE_MINUS_SRC_COLOR,
    DS_FACTOR_DST_COLOR,
    DS_FACTOR_ONE_MINUS_DST_COLOR,
    DS_FACTOR_SRC_ALPHA,
    DS_FACTOR_ONE_MINUS_SRC_ALPHA,
    DS_FACTOR_DST_ALPHA,
    DS_FACTOR_ONE_MINUS_DST_ALPHA,
    DS_FACTOR_CONSTANT_COLOR,
    DS_FACTOR_ONE_MINUS_CONSTANT_COLOR,
    DS_FACTOR_CONSTANT_ALPHA,
    DS_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
    DS_FACTOR_SRC_ALPHA_SATURATE,
    DS_FACTOR_SRC1_COLOR,
    DS_FACTOR_ONE_MINUS_SRC1_COLOR,
    DS_FACTOR_SRC1_ALPHA,
    DS_FACTOR_ONE_MINUS_SRC1_ALPHA
};
/* VkColorComponentFlagBits */
#define DS_COMPONENT_R       1
#define DS_COMPONENT_G       2
#define DS_COMPONENT_B       4
#define DS_COMPONENT_A       8
/* window_origin's bits */
#define DS_ORIGIN_LOWER_LEFT 0x01 /* y counts up from the bottom of a surface clip_height high */
#define DS_ORIGIN_FLIP_Y     0x10 /* the guest's facing is reversed */

/* The state Vulkan 1.3 sets dynamically, except the viewports */
typedef struct {
    u8 cull;                               /* DS_CULL_ */
    u8 front_cw;                           /* clockwise is front, before the window origin's flip */
    u8 discard;                            /* rasterization is off (it only matters while primitives are captured) */
    u8 bias_on;                            /* depth bias per polygon mode: bit 0 points, 1 lines, 2 filled */
    u8 depth_test, depth_write, depth_cmp; /* with a depth target */
    u8 stencil_test;                       /* with a stencil target */
    u8 alpha_test, alpha_func;             /* DS_CMP_ */
    u8 window_origin;                      /* DS_ORIGIN_ */
    u8 sprite_origin;                      /* a point sprite's T is 0 at its top */
    u8 depth_mode;                         /* 1: depth from 0 to 1, 0: from -1 to 1 */
    u8 point_nudge;                        /* points on a pixel border go to the pixel after it (OpenGL's point
                                              center and half-integer pixel centers, where that rule is known) */
    u8 pad[2];
    struct {
        u8 fail, zfail, pass, cmp; /* DS_STENCIL_, DS_CMP_ */
        u32 ref, cmask, wmask;
    } face[2];        /* front and back: the back is the front when the guest's stencil is one-sided */
    float line_width; /* of the line kind drawn (smooth or aliased) */
    float bias_units, bias_slope, bias_clamp;
    float blend_const[4];
    float alpha_ref;
    u32 clip_height; /* the surface clip's height, which a lower-left origin measures from */
    /* the rest of the surface clip: the viewport while the viewport transform is off (DsViewports.transform_on) */
    u32 clip_x, clip_y, clip_width;
    u32 depth_word; /* the vertex stage's viewport and depth word, pushed as it is */
} DsDynamic;

/* A draw's depth bias as vkCmdSetDepthBias takes it (constant, clamp, slope) for targets scale times the console's
   size. The slope factor multiplies the depth's slope per pixel, which such a target has scale times less of: scaled
   by it, the bias moves the depth as far as on the console. The constant (the 3D engine's units register, which is
   Vulkan's units as they are) and the clamp are in depth units, which no scale changes */
static inline void ds_depth_bias(const DsDynamic* d, float scale, float out[3]) {
    out[0] = d->bias_units;
    out[1] = d->bias_clamp;
    out[2] = d->bias_slope * scale;
}

/* DsViewports.swizzle: each of x, y, z and w takes the component its code names, PositiveX 0, NegativeX 1,
   PositiveY 2 and so on to NegativeW 7 (the 3D engine's ViewportSwizzle) */
#define DS_SWIZZLE_MASK       0x7777u
#define DS_SWIZZLE_IDENTITY   0x6420u
#define DS_SWIZZLE_NEGATIVE_Y 0x6430u /* y negated, the rest as they are */

/* The viewports, struct of arrays (a program that writes the viewport index selects among them) */
typedef struct {
    u32 transform_on; /* the guest's viewport transform enable: off, positions are pixels of the surface clip */
    u32 scissor_on;   /* bit j: viewport j's scissor */
    float scale[DS_VIEWPORTS_MAX][3], translate[DS_VIEWPORTS_MAX][3];
    u32 swizzle[DS_VIEWPORTS_MAX]; /* a 3-bit code per component at bits 0, 4, 8, 12 (x, y, z, w): DS_SWIZZLE_ */
    u32 clip_x[DS_VIEWPORTS_MAX], clip_y[DS_VIEWPORTS_MAX]; /* start in bits 0-15, extent in 16-31 */
    float z_near[DS_VIEWPORTS_MAX], z_far[DS_VIEWPORTS_MAX];
    u32 scissor_x[DS_VIEWPORTS_MAX], scissor_y[DS_VIEWPORTS_MAX]; /* min in bits 0-15, max in 16-31 */
} DsViewports;

/* The fields of an Ounce's task and mesh programs that their NVN control sections give (gpu/nvn/nvn_section.h), and
   that key their translation (ShaderInfo.mesh): the task program's, and the mesh program's with the offset of its
   per-primitive SPH from its code, after its own SPH (0 for none). All zero where a program has no such stage */
typedef struct {
    u16 task_threads, task_payload;
    u16 mesh_threads, mesh_payload, max_vertices, max_primitives;
    u8 has_task, primitive_vertices;
    u16 pad;
    u32 prim_sph;
} DsMeshKey;

/* DsPrograms.code[] of a program the front end gave the renderer as SPIR-V (Renderer.host_program) instead of at a
   guest address: its id in the low 32 bits. A draw of host programs has a vertex program in slot 1 and a fragment
   program in slot 5 (when its bit is on), and no other stage */
#define DS_HOST_PROGRAM (1ull << 63)

/* The programs and what keys their translation */
typedef struct {
    u64 code[DS_PROGRAM_SLOTS]; /* each slot's program address */
    u32 on;                     /* the slots enabled (bit per slot): VertexB runs whatever its bit says */
    u32 clip_enable;            /* the clip distances that clip (bit per distance) */
    u32 tess_params;            /* the tessellator's domain (bits 0-1), spacing (4-5) and output primitive (8-9) */
    u32 gs_skip[8];             /* the geometry passthrough's skip mask */
    u8 early_z;                 /* fragment tests run before the fragment program */
    u8 xfb_on;                  /* transform feedback asked for (its layout: the front end's) */
    u8 pad[2];
    /* an Ounce's mesh pipeline, which its mesh draws (DrawCall.mesh) take in place of the slots above but the
       fragment program's: its task and mesh programs' addresses (0 for none) and their translation's key */
    u64 task, mesh;
    DsMeshKey mesh_key;
    u32 pad_mesh;
} DsPrograms;

/* The vertex attributes and streams, struct of arrays. Formats are the 3D engine's codes (vk/'s attr_format) */
typedef struct {
    u32 constant;            /* attributes without data: (0, 0, 0, 1) */
    u32 is_int, is_sint;     /* integer attributes, and the signed ones among them */
    u32 bgra;                /* attributes with their first and third components swapped */
    u8 stream[DS_ATTRS];     /* the stream an attribute reads */
    u8 size[DS_ATTRS];       /* the component sizes code */
    u8 type[DS_ATTRS];       /* 1 snorm, 2 unorm, 3 sint, 4 uint, 5 uscaled, 6 sscaled, 7 float */
    u16 offset[DS_ATTRS];    /* bytes into the stream's vertex */
    u32 stream_on;           /* the streams enabled */
    u32 instanced;           /* the streams stepped per instance */
    u16 stride[DS_STREAMS];  /* bytes */
    u32 divisor[DS_STREAMS]; /* instances per element of an instanced stream, 0 as asked (taken as 1) */
    /* the format's id, as a front end that gives them makes it at the bind (NVN's, with nvn_binds): the same bytes
       above have the same id, and an id is never given to other bytes. 0 for none */
    u32 id;
} DsVertexFormat;

/* Blending and the color write, struct of arrays over the targets */
typedef struct {
    u8 en[DS_TARGETS_MAX]; /* blending asked for (the renderer leaves it off on integer targets) */
    u8 cop[DS_TARGETS_MAX], sc[DS_TARGETS_MAX], dc[DS_TARGETS_MAX]; /* DS_BLEND_, DS_FACTOR_: color */
    u8 aop[DS_TARGETS_MAX], sa[DS_TARGETS_MAX], da[DS_TARGETS_MAX]; /* and alpha */
    u8 mask[DS_TARGETS_MAX];                                        /* the components written: VkColorComponentFlags */
    u8 logic_op; /* 0, or the logic operation in VkLogicOp's order plus 1 */
    u8 pad[3];
} DsBlend;

/* Rasterization state a Vulkan 1.3 pipeline is made with */
typedef struct {
    u8 polygon;           /* DS_POLYGON_ */
    u8 provoking_last;    /* the last vertex provokes (Vulkan's default is the first) */
    u8 depth_clamp;       /* depth is clamped rather than clipped, where one Vulkan switch does both */
    u8 alpha_to_coverage; /* multisampling: the first color output's alpha masks the samples written */
    u8 alpha_to_one;      /* and is then taken as 1 */
    u8 conservative;      /* conservative rasterization: 0 off, else 1 plus its dilation in quarter pixels (0 to 3) */
    u8 sample_shading;    /* the fragment program runs for every sample of a multisampled target */
    /* the two the console keeps apart, which VK_EXT_depth_clip_enable takes: nothing clips depth (neither the geometry
       nor the rasterizer at either end), and a fragment's depth is clamped to the viewport's range (either end) */
    u8 depth_no_clip;
    u8 depth_pixel_clamp;
    u8 depth_zero_one; /* that clamp is to 0 to 1, not to the viewport's clip range */
    u8 pad[2];
    u32 patch_vertices; /* control points of a patch, 0 as asked (the renderer takes it as 1) */
    u32 sample_mask;    /* the samples a multisampled draw may write, bit i sample i: ~0 for all */
} DsRasterKey;

/* A render target as the guest lays it out, in the 3D engine's vocabulary (its surfaces are guest memory): what
   vk_rt_array and vk_zt_array take, before the renderer checks and clamps it. A multisampled target's width and
   height are its samples' (DsTargets.msaa): pixels times the sample layout's block */
typedef struct {
    u64 gva;   /* 0: none */
    u32 width; /* in texels, or the row pitch in bytes for a pitch-linear color target */
    u32 height;
    u32 format; /* the render target or zeta format code */
    u32 mem;    /* the memory layout word: block dimensions, pitch-linear bit 12, volume bit 16 */
    u32 layers; /* the array layers asked for, or a volume's depth (0 taken as 1) */
    u32 pad;
    u64 layer_stride; /* bytes between layers */
} DsSurf;

/* The 3D engine's sample layouts (its MSAA mode, the texture header's word 7 bits 8-11): the samples a pixel has,
   laid out in guest memory as a block of DS_MSAA_X by DS_MSAA_Y texels, sample i at (i % X, i / X) in it (the D3D
   and virtual coverage variants share their base mode's block) */
enum {
    DS_MSAA_1X1,
    DS_MSAA_2X1,
    DS_MSAA_2X2,
    DS_MSAA_4X2,
    DS_MSAA_4X2_D3D,
    DS_MSAA_2X1_D3D,
    DS_MSAA_4X4,
    DS_MSAA_2X2_VC4 = 8,
    DS_MSAA_2X2_VC12,
    DS_MSAA_4X2_VC8,
    DS_MSAA_4X2_VC24
};
/* log2 of a sample layout's block width and height (unknown codes: one sample) */
static inline u32 ds_msaa_log2_x(u32 mode) { return (0xA52694u >> ((mode & 15) * 2)) & 3; }
static inline u32 ds_msaa_log2_y(u32 mode) { return (0x552150u >> ((mode & 15) * 2)) & 3; }
static inline u32 ds_msaa_samples(u32 mode) { return 1u << (ds_msaa_log2_x(mode) + ds_msaa_log2_y(mode)); }
/* the base mode of a sample layout's block: the variants place the samples elsewhere in the pixel, not in memory */
static inline u32 ds_msaa_canonical(u32 mode) {
    u32 x = ds_msaa_log2_x(mode), y = ds_msaa_log2_y(mode);
    return y == 0 ? x : y == 2 ? (u32)DS_MSAA_4X4 : x == 1 ? (u32)DS_MSAA_2X2 : (u32)DS_MSAA_4X2;
}

/* The targets a draw renders to */
typedef struct {
    u32 count;     /* color slots 0 to count - 1 are bound (some may have no surface) */
    u8 srgb_write; /* sRGB targets are written as sRGB */
    u8 msaa;       /* DS_MSAA_: color sample layout; surface widths and heights count samples */
    u8 depth_msaa; /* 0 inherits msaa; otherwise the depth/stencil DS_MSAA_ layout plus one */
    u8 pad;
    DsSurf color[DS_TARGETS_MAX]; /* by slot, filled up to count */
    DsSurf depth;                 /* gva 0 when no depth target is bound */
} DsTargets;
static inline u32 ds_depth_msaa(const DsTargets* targets) {
    return targets->depth_msaa ? (u32)targets->depth_msaa - 1 : targets->msaa;
}

/* The vertex streams' memory */
typedef struct {
    u64 addr[DS_STREAMS];
    u64 size[DS_STREAMS]; /* from the address to the stream's limit, inclusive: 0 when the limit is below */
} DsVertexBuffers;

/* The index buffer and primitive restart */
typedef struct {
    u64 addr, end;     /* the first byte and the last */
    u32 format;        /* 0 8-bit, 1 16-bit, others 32-bit indices */
    u32 restart;       /* primitive restart is on */
    u32 restart_index; /* the index that restarts */
    u32 pad;
} DsIndex;

/* A draw's own arguments */
enum { DS_DRAW_DEPTH_BOUNDS = 1u << 0, DS_DRAW_POINT_SIZE = 1u << 1, DS_DRAW_TESS_LEVELS = 1u << 2 };
enum {
    DS_MS_A2C_DITHER = 1u << 0,
    DS_MS_COVERAGE_TO_COLOR = 1u << 1,
    DS_MS_SAMPLE_LOCATIONS = 1u << 2,
    DS_MS_SAMPLE_GRID = 1u << 3
};
typedef struct {
    u32 topology;     /* the 3D engine's primitive numbers (14 a patch list) */
    u32 indexed;      /* 0 not, 1 from the index buffer, 3 the channel's inline indices */
    u32 first, count; /* vertices, or indices when indexed */
    u32 base_vertex, base_instance, instances;
    const u32* inline_indices; /* indexed 3: the owner's inline indices (host words), from first on */
    /* An indirect draw (indexed 0 or 1): the GPU reads first, count, instances, base vertex and base instance from the
       GPU address indirect, laid out as VkDrawIndirectCommand or VkDrawIndexedIndirectCommand, draw_count records
       stride bytes apart, and with indirect_count, as many of them as the 32-bit count there says. Their vertices
       and indices are read from anywhere in the streams and up to the index buffer's end (DsIndex.end). 0: a direct
       draw, which ignores the rest */
    u64 indirect, indirect_count;
    u64 xfb_control; /* NVN transform-feedback control buffer; the GPU derives the indirect vertex count */
    u32 draw_count, stride;
    /* an indirect draw's record values that the vertex program reads where NVN's driver writes them in constant buffer
       0 (shader.h SH_CB0_): bit 0 the base vertex, bit 1 the base instance (SH_PUSH_GPU_). 0 for none */
    u32 params;
    /* 1: an Ounce's mesh draw (DrawMeshTasks), count workgroups of DsPrograms' task program (of its mesh program when
       it has none) from workgroup first, instances 1. No vertex or index is read, and topology is 4, the triangles a
       mesh program writes */
    u32 mesh;
    /* Fixed-function state that accompanies a draw, outside the serialized DsState ABI: the NVN path's, and what the
       3D engine's path reads from its registers for it (maxwell/draw_state.h mx_draw_fixed). Zero flags draw points 1
       pixel wide and test no depth bounds. Tessellation levels are outer[4], then inner[2]. */
    u32 state_flags;
    float point_size, depth_bounds[2], tess_levels[6];
    u32 raster_samples, coverage_mode, coverage_table_enable;
    u8 coverage_table[16];              /* normalized modulation coefficients in units of1/16, inclusive0..16 */
    u64 advanced_blend[DS_TARGETS_MAX]; /* active packed NVN advanced blend state, outside the serialized state */
    u32 multisample_flags, coverage_to_color_output; /* DS_MS_ flags and the integer color output to update */
    u32 subpixel_bias_x, subpixel_bias_y; /* extra conservative snap precision, inclusive0..8 */
    u8 sample_locations[16];            /* x in low4/y in high4, each in units of1/16 pixel */
    u32 shading_rate; /* the shading rate image the draw reads (Renderer.shading_rate's id), 0 for none */
} DrawCall;

/* DsState's groups, in its order */
enum {
    DS_PROGRAMS,
    DS_VFORMAT,
    DS_BLEND,
    DS_RASTER_KEY,
    DS_XFB,
    DS_TARGETS,
    DS_DYNAMIC,
    DS_VIEWPORTS,
    DS_VBUF,
    DS_INDEX,
    DS_BIND,
    DS_INLINE,
    DS_TARGET_FORMATS, /* a generation without a struct: DsTargets' count, formats, sRGB write and sample layout, which the pipeline
                          key reads where the rest of the targets change every pass */
    DS_GENS
};

/* Where a constant buffer slot's bytes are (DsBindings.cb_inline) */
enum { DS_CB_MEMORY, DS_CB_BANK0, DS_CB_BANK2 };

/* The resource bindings: what the guest memory a draw reads its constants, textures, images and storage from is.
   Texture handles are the 3D engine's (the header's index in bits 0-19, the sampler's in 20-31), naming entries of
   the TIC and TSC pools in guest memory. A front end without bound constant buffers in guest memory (NVN's driver
   banks) puts their bytes in DsInline and names that block here instead */
typedef struct {
    u64 cb_addr[DS_GFX_STAGES][DS_CBUFS];  /* each slot's GPU VA, 0 unbound */
    u32 cb_size[DS_GFX_STAGES][DS_CBUFS];  /* its bytes, 0 for 64 KiB */
    u8 cb_inline[DS_GFX_STAGES][DS_CBUFS]; /* DS_CB_: guest memory, or the stage's inline block 0 or 2 */
    u8 pad[2];
    u64 tex_pool, smp_pool; /* GPU VAs of the TIC and TSC entries, 32 bytes each */
    u32 tex_max, smp_max;   /* the highest index of each pool */
    u32 smp_mode;           /* the sampler index mode (0: the handle's sampler index) */
    u32 tex_bank;           /* the constant buffer bound textures' and images' handles are read from */
    struct {
        u64 addr; /* where capture starts: the buffer's address plus its start offset */
        u32 size; /* bytes, a signed count as the guest gives it */
        u32 on;   /* enabled, with a layout to capture into */
    } xfb[4];
    /* The binds' guest (CPU) addresses, as a front end that translates them at the bind gives them (NVN's, with
       nvn_binds: option B of docs/dev/draw-path-rewrite.md): each constant buffer slot in guest memory over its
       bytes, each vertex stream over its size, and the index buffer over the draw's indices. 0 where the front end
       gave none, or where the bytes are not one run of guest memory. They hold while gpu_map_gen() is gen (0: none) */
    struct {
        u64 cb[DS_GFX_STAGES][DS_CBUFS];
        u64 vb[DS_STREAMS];
        u64 ix, ix_addr, ix_len; /* the index buffer's translation, of [ix_addr, ix_addr + ix_len) */
        u32 gen, pad;
    } cpu;
} DsBindings;

/* Constant buffer blocks a front end gives inline (DsBindings.cb_inline): each graphics stage's two, and the 3D
   engine's root tables, which every graphics stage reads */
typedef struct {
    u8 bank0[DS_GFX_STAGES][DS_INLINE_BANK0], bank2[DS_GFX_STAGES][DS_INLINE_BANK2];
    u8 root[DS_ROOT_BYTES];
} DsInline;

/* Everything a draw reads but its arguments, written by its owner's front end (a GPU channel's 3D engine registers,
   mx_draw_state_sync) and only read by the renderer */
typedef struct {
    u32 owner; /* who draws: a GPU channel's id, the NVN replay's queues from 0x80000000 */
    u32 pad;
    DsPrograms prog;
    DsVertexFormat vfmt;
    DsBlend blend;
    DsRasterKey rkey;
    ShXfb xfb; /* what transform feedback captures, when prog.xfb_on */
    DsTargets tgt;
    DsDynamic dyn;
    DsViewports vp;
    DsVertexBuffers vbuf;
    DsIndex index;
    DsBindings bind;
    DsInline inl; /* its front end gives gen[DS_INLINE] a new generation when it changes them */
    /* and each block one of its own when it changes (bank 0 and bank 2 of each stage, the root tables): a draw's new
       base vertex, which every stage's bank 0 holds, leaves the bank 2 blocks and the root tables as they were */
    u64 inl_gen[2][DS_GFX_STAGES], root_gen;
    /* each group's generation (DS_), a new one whenever its bytes change: from one counter for every owner, so two
       generations are equal only when they are the same state of the same owner */
    u64 gen[DS_GENS];
} DsState;

/* a generation for DsState.gen, from one sequence for every front end (gpu/draw_state.c) */
u64 ds_generation_next(void);
/* new generations for every group and inline block of ds (DsState.gen, inl_gen, root_gen), which nothing the
   renderer kept matches: a loaded state's came from the saving process's sequence, where this one may hand the
   same numbers out for other bytes */
void ds_generations_renew(DsState* ds);

/* an inline constant buffer block: its bytes, NULL for a buffer in guest memory */
typedef struct {
    const u8* bytes;
    u32 size;
} DsCbBlock;
/* the inline block a slot's DS_CB_ kind names, of the banks bank0 and bank2 */
static inline DsCbBlock ds_cb_block(u32 kind, const u8* bank0, const u8* bank2) {
    if (kind == DS_CB_BANK0) return (DsCbBlock){bank0, DS_INLINE_BANK0};
    if (kind == DS_CB_BANK2) return (DsCbBlock){bank2, DS_INLINE_BANK2};
    return (DsCbBlock){NULL, 0};
}
/* stage's constant buffer bank as an inline block of ds */
static inline DsCbBlock ds_cb_inline(const DsState* ds, int stage, u32 bank) {
    u32 k = bank < DS_CBUFS ? ds->bind.cb_inline[stage][bank] : DS_CB_MEMORY;
    return ds_cb_block(k, ds->inl.bank0[stage], ds->inl.bank2[stage]);
}
/* the generation of the inline block stage's constant buffer bank names (DsState.inl_gen), 0 for guest memory */
static inline u64 ds_cb_inline_gen(const DsState* ds, int stage, u32 bank) {
    u32 k = bank < DS_CBUFS ? ds->bind.cb_inline[stage][bank] : DS_CB_MEMORY;
    return k == DS_CB_BANK0 ? ds->inl_gen[0][stage] : k == DS_CB_BANK2 ? ds->inl_gen[1][stage] : 0;
}

/* A compute dispatch, for any front end: everything the renderer reads of it (Renderer.dispatch). Its constant
   buffers are guest memory or the inline blocks bank0 and bank2 (NVN's driver banks: the dispatch size at 0x200 of
   bank 0, the uniform buffer table from 0x210, storage buffers from 0x310, texture handles in bank 2). Texture
   handles name the TIC and TSC entries of the pools in guest memory, as a draw's do */
#define DX_CBUFS 8 /* constant buffer slots of a dispatch */
typedef struct {
    u64 code;               /* the program's GPU VA */
    u32 code_bytes;         /* its code's bytes as its control section gives them (rounded up), 0 when not known */
    u32 grid[3];            /* blocks, x y z */
    u32 block[3];           /* threads of a block, x y z */
    u32 shared;             /* shared memory bytes */
    u32 cb_on;              /* the constant buffer slots bound (bit per slot) */
    u64 cb_addr[DX_CBUFS];  /* each slot's GPU VA */
    u32 cb_size[DX_CBUFS];  /* its bytes, 0 for 64 KiB */
    u8 cb_inline[DX_CBUFS]; /* DS_CB_: guest memory, or the inline block 0 or 2 */
    u64 tex_pool, smp_pool; /* GPU VAs of the TIC and TSC entries, 32 bytes each */
    u32 tex_max, smp_max;   /* the highest index of each pool */
    u32 smp_mode;           /* the sampler index mode (0: the handle's sampler index) */
    u32 tex_bank;           /* the constant buffer bound textures' and images' handles are read from */
    u8 bank0[DS_INLINE_BANK0], bank2[DS_INLINE_BANK2]; /* the inline blocks, as DsInline's for a stage */
    u8 root[DS_ROOT_BYTES];                            /* the compute engine's root tables */
    /* an indirect dispatch: the GPU reads the grid, three 32-bit counts, at this GPU address (grid is ignored), and
       puts them in the inline bank 0 at 0x200 too, where NVN's programs read the dispatch size. 0: grid */
    u64 indirect;
} DispatchState;
/* slot's constant buffer of the dispatch d as an inline block */
static inline DsCbBlock dx_cb_inline(const DispatchState* d, u32 slot) {
    return ds_cb_block(slot < DX_CBUFS ? d->cb_inline[slot] : DS_CB_MEMORY, d->bank0, d->bank2);
}
/* the word at byte off of an inline block: 0 past its end, as an unbound buffer reads */
static inline u32 ds_inline_word(DsCbBlock b, u64 off) {
    return b.size >= 4 && off <= b.size - 4 ? snx_ld_le32(b.bytes + off) : 0;
}

/* What a draw takes of its owner besides its state, which the front end and the renderer share */
typedef struct {
    u32 pred;       /* the render enable's predicate (renderer.h render_predicate), 0 for none: the front end's */
    u8 xfb_reload;  /* the capture buffers whose start offset the front end set: their capture starts over there */
    u8 xfb_started; /* those whose capture began, which resumes from its counter: the renderer's */
    u8 pad[2];
} DrawOwner;

/* A clear of the targets a DsState names */
typedef struct {
    u32 aspects;    /* bit 0 depth, bit 1 stencil */
    u32 color_mask; /* the color components cleared, R in bit 0 to A in bit 3: 0 clears no color */
    u32 slot;       /* the color slot */
    u32 layer;
    u32 color[4];         /* the clear color's words: floats, or an integer target's integers */
    float depth;          /* as given (the renderer clamps it) */
    u32 stencil;          /* its low 8 bits */
    u32 stencil_preserve; /* stencil bits retained by the clear; zero clears every bit */
    u32 scissored;        /* limited to viewport 0's scissor */
} DrawClear;

/* A texture's rectangle drawn onto color target 0 (the 3D engine's DRAW_TEXTURE), in pixels */
typedef struct {
    u32 handle;         /* the texture's handle: its header's index in bits 0-19, its sampler's in 20-31 */
    float x0, y0, w, h; /* the destination, y measured as the window origin says */
    double du, dv;      /* source texels per destination pixel */
    float sx0, sy0;     /* the source's origin */
    DrawCall state;     /* per-fragment state, excluding API-disabled depth/conservative state */
    DrawOwner owner;    /* the conditional-render predicate, with no transform feedback */
} DrawTexture;

#endif

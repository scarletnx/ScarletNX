/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   The driver constant buffers' layout from nxnative (MIT), Copyright (c) 2026 seedds: dm/gfx/nvn/nvn_mtl.m */
/* nvn's draws. A queue's replayed records set NVN's state here, as the game recorded it: state objects,
   viewports, programs, vertex layout and buffers, uniform and storage buffers, texture handles. A draw makes the
   renderer's draw state of it (gpu/draw_state.h), each group whose bytes changed with a new generation, as
   maxwell/draw_state.c makes it of a channel's 3D engine registers, and hands it the draw.

   Where the 3D engine reads what NVN's driver put in its own constant buffers, the queue gives them as inline blocks
   (renderer.h): bank 0 holds each stage's storage buffers (address and size, 16 bytes apart: the vertex stage's at
   0x110, the geometry stage's at 0x410, the fragment stage's at 0x510), the largest point size at 0x610 and the draw's
   base vertex and base instance at 0x640 and 0x644; bank 2 the texture handles at 0x20 + 8 r, the images' at
   0x120 + 8 r, separate textures' at 0x168 + 8 r and separate samplers' at 0x568 + 8 r. Those layouts are nxnative's
   measurements of the games' shaders (dm/gfx/nvn/nvn_mtl.m, MIT, Copyright (c) 2026 seedds). Bank 1 is the program's
   own constants, after its code in the code area; the application's uniform buffer r is bank 3 + r */
#include "nx/gpu/nvn/nvn_draw.h"
#include "common/utilities/bits.h"
#include "nx/gpu/draw_state.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/guest_pools.h"
#include "nx/gpu/nvn/nvn_object.h"
#include "nx/gpu/nvn/nvn_state.h"
#include "nx/gpu/nvn/nvn_tex.h"
#include "nx/gpu/nvn/nvn_tic.h"
#include "nx/gpu/nvn/nvn_blend.h"
#include "nx/runtime/main.h"
#include "nx/runtime/options.h"
#include "nx/gpu/renderer.h"
#include "nx/gpu/shader/shader.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/log.h"
#include "common/platform/time.h"
#include "nx/runtime/platform/tracy.h"
#include "snx_settings.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

/* the inline banks' layout (above) */
enum {
    C0_POINT_SIZE = 0x610,
    C0_BASE_VERTEX = SH_CB0_BASE_VERTEX,
    C0_BASE_INSTANCE = SH_CB0_BASE_INSTANCE,
    C2_TEX = 0x20,
    C2_IMG = 0x120,
    C2_SEPTEX = 0x168,
    C2_SAMP = 0x568
};
#define SEPTEX_SLOT0 128 /* nvn_cmd.c's NVN_SEPTEX_SLOT0: separate textures' slots in OP_BIND_TEX */
/* why a recorded draw, clear or dispatch was not handed to the renderer: the small code in the draw's zone value.
   The ones that were drawn carry 0. Skips are frequent, so a code in the value, not a string in the text; the words
   go into the draw's zone text instead, and only when a client is attached. */
enum {
    DR_OK = 0,         /* drawn */
    DR_EMPTY = 1,      /* no vertices, instances or pixels */
    DR_RENDER_OFF = 2, /* the game turned rendering off */
    DR_BAD_INDEX = 3,  /* unsupported index type or an unmapped index buffer */
    DR_NO_RENDERER = 4,/* no renderer path for this kind of draw */
    DR_NO_TARGET = 5,  /* the texture is no target the runtime lays out */
    DR_NO_PROGRAM = 6  /* no program to dispatch */
};
/* the groups a record changed, made again at the next draw */
enum {
    D_PROGRAMS = 1u << DS_PROGRAMS,
    D_VFORMAT = 1u << DS_VFORMAT,
    D_BLEND = 1u << DS_BLEND,
    D_RASTER = 1u << DS_RASTER_KEY,
    D_DYNAMIC = 1u << DS_DYNAMIC,
    D_VIEWPORTS = 1u << DS_VIEWPORTS,
    D_VBUF = 1u << DS_VBUF,
    D_BIND = 1u << DS_BIND,
    D_INLINE = 1u << DS_INLINE,
    D_CHANNEL_MASK = 1u << 30
};
#if defined(SNX_TRACY)
/* the words of the codes above, for a draw's zone text. The zone value still holds the code itself. */
static const char* skip_reason(u32 why) {
    switch (why) {
        case DR_EMPTY: return "no vertices, instances or pixels";
        case DR_RENDER_OFF: return "the game turned rendering off";
        case DR_BAD_INDEX: return "unsupported index type or an unmapped index buffer";
        case DR_NO_RENDERER: return "no renderer path for this kind of draw";
        case DR_NO_TARGET: return "the texture is no target the runtime lays out";
        case DR_NO_PROGRAM: return "no program to dispatch";
        default: return "drawn";
    }
}
/* the state groups rebuilt at a draw, named shortly in its zone text: the setup the slow draw paid for */
static const char* setup_name(u32 group) {
    switch (group) {
        case D_PROGRAMS: return "prog";
        case D_VFORMAT: return "vfmt";
        case D_BLEND: return "blend";
        case D_RASTER: return "rast";
        case D_DYNAMIC: return "dyn";
        case D_VIEWPORTS: return "vp";
        case D_VBUF: return "vbuf";
        case D_BIND: return "bind";
        case D_INLINE: return "inl";
        case D_CHANNEL_MASK: return "chm";
    }
    return NULL;
}
/* the comma separated names of the groups a draw rebuilt, into out (n bytes) */
static void setup_names(u32 dirty, char* out, size_t n) {
    static const u32 groups[] = {D_PROGRAMS, D_VFORMAT, D_BLEND, D_RASTER, D_DYNAMIC,
                                 D_VIEWPORTS, D_VBUF, D_BIND, D_INLINE, D_CHANNEL_MASK};
    u32 i;
    size_t len = 0;
    out[0] = 0;
    for (i = 0; i < sizeof groups / sizeof *groups; i++) {
        const char* name = dirty & groups[i] ? setup_name(groups[i]) : NULL;
        size_t k;
        if (!name) continue;
        if (len && len + 1 < n) out[len++] = ',';
        for (k = 0; name[k] && len + k + 1 < n; k++) out[len + k] = name[k];
        len += k;
        out[len] = 0;
    }
}
/* a draw's kind, the 3D path it took, its counts, the skip reason and the state groups it rebuilt. The groups are
   named when sync rebuilt them (dirty), which also holds for the no-renderer skip that happens after sync; the early
   skips before sync rebuilt nothing, and the reason stays first in the text. */
static void draw_text(TracyCZoneCtx z, const char* kind, u32 dirty, const DrawCall* dc, u32 why) {
    if (!snx_tracy_attached()) return; /* snprintf is ours to gate: the zone text macro only gates the emission */
    char text[128], st[64];
    st[0] = 0;
    if (dirty) setup_names(dirty, st, sizeof st);
    int n = snprintf(text, sizeof text, "%s 3d n=%u inst=%u topo=%u %s%s%s", kind, dc->count, dc->instances,
                     dc->topology, skip_reason(why), st[0] ? " st=" : "", st);
    if (n > 0) SNX_ZONE_TEXT(z, "%s", text);
}
/* a clear's texture setup (its target format) and region, the 3D path and the skip reason */
static void clear_text(TracyCZoneCtx z, const NvnPClearTex* r, u32 format, u32 why) {
    SNX_ZONE_TEXT(z, "3d clear fmt=%#x %dx%d mask=%u %s", format, r->r.width, r->r.height, (u32)r->mask & 15,
                  skip_reason(why));
}
/* a dispatch's grid and the compute path, or why it was skipped. An indirect grid's words are the GPU's */
static void dispatch_text(TracyCZoneCtx z, const NvnPDispatch* r, const u32 grid[3], u32 why) {
    SNX_ZONE_TEXT(z, "compute grid=%u,%u,%u%s %s", grid[0], grid[1], grid[2], r->ind ? " (gpu reads)" : "",
                  skip_reason(why));
}
#endif

void nvn_draw_device(u32 origin, u32 depth_mode) {
    atomic_store_explicit(&g_nvn.draw.origin, origin, memory_order_relaxed);
    atomic_store_explicit(&g_nvn.draw.depth_mode, depth_mode, memory_order_relaxed);
}

/* DsState.gen: a new generation of group *gen, from the sequence every front end shares */
static void new_gen(u64* gen) { *gen = ds_generation_next(); }
/* the group of n bytes at kept as made: a new generation when it changed */
static void keep(void* kept, const void* made, size_t n, u64* gen) {
    if (!memcmp(kept, made, n)) return;
    memcpy(kept, made, n);
    new_gen(gen);
}
/* Recorded state has no side effects until the next draw. Equal bytes need no conversion, and a later equal
   record must retain the dirty work of an earlier changed one. Compare floats as bytes, including NaNs and -0. */
static int replace_bytes(void* kept, const void* made, size_t n) {
    if (!memcmp(kept, made, n)) return 0;
    memcpy(kept, made, n);
    return 1;
}
static void viewports_dirty(NvnDraw* d, u32 first, u32 count) {
    d->vp_dirty |= ((1u << count) - 1) << first;
    d->dirty |= D_VIEWPORTS;
}

/* Bytes [p, p + n) within one inline bank written: the renderer's copy takes that bank's dirty span at the next
   draw. A base vertex change touches four bytes in each stage's bank 0, not the unchanged bytes between stages. The
   root tables follow the banks and have a span of their own */
static void inl_wrote(NvnDraw* d, const u8* p, u32 n) {
    uintptr_t at = (uintptr_t)p, base = (uintptr_t)&d->inl;
    if (at < base || at - base >= sizeof d->inl) return; /* compute's blocks */
    u32 off = (u32)(at - base);
    if (off >= offsetof(DsInline, root)) {
        u32 first = off - (u32)offsetof(DsInline, root);
        d->dirty |= D_INLINE;
        if (first < d->root_lo) d->root_lo = (u16)first;
        if (first + n > d->root_hi) d->root_hi = (u16)(first + n);
        return;
    }
    u32 bank = off >= offsetof(DsInline, bank2);
    u32 bytes = bank ? DS_INLINE_BANK2 : DS_INLINE_BANK0;
    if (bank) off -= offsetof(DsInline, bank2);
    u32 stage = off / bytes, lo = off % bytes, hi = lo + n;
    d->dirty |= D_INLINE;
    if (lo < d->inl_lo[bank][stage]) d->inl_lo[bank][stage] = (u16)lo;
    if (hi > d->inl_hi[bank][stage]) d->inl_hi[bank][stage] = (u16)hi;
}

void nvn_draw_free(NvnDraw* d) {
    if (d->own.pred && g_renderer->render_predicate_drop) gpu_predicate_drop(d->own.pred);
    if (d->samples && g_renderer->samples_enable) gpu_samples_enable(d->ds.owner, 0);
}

void nvn_draw_init(NvnDraw* d, u32 owner) {
    int i, s;
    d->ds.owner = owner;
    /* the game's driver writes the window origin register once, as it initializes the queue: the flip when the
       device's origin is lower left then. A game that sets an upper left origin after it keeps the flip */
    d->flip = atomic_load_explicit(&g_nvn.draw.origin, memory_order_relaxed) == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT;
    /* NVN's state before anything is bound: the state objects' defaults (nvn_object.c's SetDefaults) */
    for (i = 0; i < DS_TARGETS_MAX; i++) {
        u64 w = 0;
        w = nvn_set_field(w, NVN_BLEND_TARGET, (u64)i);
        w = nvn_set_field(w, NVN_BLEND_SRC_RGB, NVN_BLEND_FUNC_ONE);
        w = nvn_set_field(w, NVN_BLEND_DST_RGB, NVN_BLEND_FUNC_ZERO);
        w = nvn_set_field(w, NVN_BLEND_SRC_A, NVN_BLEND_FUNC_ONE);
        w = nvn_set_field(w, NVN_BLEND_DST_A, NVN_BLEND_FUNC_ZERO);
        w = nvn_set_field(w, NVN_BLEND_EQ_RGB, NVN_BLEND_EQUATION_ADD);
        d->blend[i] = nvn_set_field(w, NVN_BLEND_EQ_A, NVN_BLEND_EQUATION_ADD);
    }
    d->color = (u32)nvn_set_field(nvn_set_field(0, NVN_COLOR_LOGIC_OP, NVN_LOGIC_OP_COPY), NVN_COLOR_ALPHA_FUNC,
                                  NVN_ALPHA_FUNC_ALWAYS);
    d->chmask = 0xffffffffu;
    d->poly = (u32)nvn_set_field(
        nvn_set_field(nvn_set_field(0, NVN_POLY_CULL, NVN_FACE_NONE), NVN_POLY_FRONT, NVN_FRONT_FACE_CCW),
        NVN_POLY_MODE, NVN_POLYGON_MODE_FILL);
    d->dss = nvn_set_field(nvn_set_field(nvn_set_field(0, NVN_DS_WRITE, 1), NVN_DS_FUNC, NVN_DEPTH_FUNC_LESS),
                           NVN_DS_SFUNC_F, NVN_STENCIL_FUNC_ALWAYS);
    d->dss = nvn_set_field(d->dss, NVN_DS_SFUNC_B, NVN_STENCIL_FUNC_ALWAYS);
    d->dss =
        nvn_set_field(nvn_set_field(nvn_set_field(d->dss, NVN_DS_FAIL_F, 1), NVN_DS_ZFAIL_F, 1), NVN_DS_ZPASS_F, 1);
    d->dss =
        nvn_set_field(nvn_set_field(nvn_set_field(d->dss, NVN_DS_FAIL_B, 1), NVN_DS_ZFAIL_B, 1), NVN_DS_ZPASS_B, 1);
    d->svalue[0] = d->svalue[1] = d->smask[0] = d->smask[1] = 0xff;
    d->ms = nvn_multisample_defaults();
    d->provoking_last = 1; /* NVN's default, as GL's */
    d->line_width = 1.0f;
    d->point_size = 1.0f;
    d->depth_bounds[1] = 1.0f;
    for (u32 j = 0; j < 6; j++) d->tess_levels[j] = 1.0f;
    for (u32 j = 0; j < DS_VIEWPORTS_MAX; j++) {
        d->depth[j][1] = 1.0f;
        d->scissor[j][2] = d->scissor[j][3] = 0x10000;
    }
    d->bind.tex_bank = 2;
    for (u32 j = 0; j < 16; j++) d->rate_in.palette[j] = NVN_RATE_PALETTE_FULL;
    d->rate_in.texel = NVN_RATE_TEXEL;
    for (s = 0; s < DS_GFX_STAGES; s++) {
        /* Maxwell's largest point size (11.4 fixed point), which GLSLC clamps a written size to: the game's driver
           writes 2047.9375 (NVN 53.13 and 55.12) */
        const float point = 2047.9375f;
        d->bind.cb_inline[s][0] = DS_CB_BANK0;
        d->bind.cb_inline[s][2] = DS_CB_BANK2;
        memcpy(d->inl.bank0[s] + C0_POINT_SIZE, &point, 4);
        /* bank 2 starts with the words 0 to 7, as the driver's bank of each stage does (NVN 53.13 and 55.12) */
        for (u32 k = 0; k < 8; k++) snx_st_le32(d->inl.bank2[s] + 4 * k, k);
    }
    /* compute: bank 0 and 2 inline (slots 0 and 2), bank 2 starting with the words 0 to 7 as the driver's does */
    d->dx.cb_on = 1u << 0 | 1u << 2;
    d->dx.cb_inline[0] = DS_CB_BANK0;
    d->dx.cb_inline[2] = DS_CB_BANK2;
    d->dx.tex_bank = 2;
    for (s = 0; s < 8; s++) snx_st_le32(d->dx.bank2 + 4 * (u32)s, (u32)s);
    d->dirty = ~0u;
    d->vp_dirty = (1u << DS_VIEWPORTS_MAX) - 1;
    d->viewport_upper_left =
        atomic_load_explicit(&g_nvn.draw.origin, memory_order_relaxed) == NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT;
    for (s = 0; s < DS_GFX_STAGES; s++) {
        d->inl_lo[0][s] = d->inl_lo[1][s] = 0;
        d->inl_hi[0][s] = DS_INLINE_BANK0;
        d->inl_hi[1][s] = DS_INLINE_BANK2;
    }
    d->root_lo = 0;
    d->root_hi = DS_ROOT_BYTES;
}

/* ---- conversions of NVN's enumerants */
/* an NVN shader stage's graphics stage (DS_GFX_STAGES' order: VS, TCS, TES, GS, FS, task, mesh), -1 for compute. The
   game's driver binds the task and mesh stages' buffers and handles apart from the others' (constant buffer groups
   9 and 0xb, and their own handle banks), so they have bindings of their own */
static int gfx_stage(i32 nvn) {
    switch (nvn) {
        case NVN_SHADER_STAGE_VERTEX: return 0;
        case NVN_SHADER_STAGE_TESS_CONTROL: return 1;
        case NVN_SHADER_STAGE_TESS_EVALUATION: return 2;
        case NVN_SHADER_STAGE_GEOMETRY: return 3;
        case NVN_SHADER_STAGE_FRAGMENT: return 4;
        case NVN_SHADER_STAGE_TASK: return DS_TASK;
        case NVN_SHADER_STAGE_MESH: return DS_MESH;
    }
    return -1;
}
/* NVN's blend functions, numbered as D3D's from 1 with the constant ones at 0x61 */
static u8 blend_factor(u32 f) {
    switch (f) {
        case NVN_BLEND_FUNC_ZERO: return DS_FACTOR_ZERO;
        case NVN_BLEND_FUNC_ONE: return DS_FACTOR_ONE;
        case NVN_BLEND_FUNC_SRC_COLOR: return DS_FACTOR_SRC_COLOR;
        case NVN_BLEND_FUNC_ONE_MINUS_SRC_COLOR: return DS_FACTOR_ONE_MINUS_SRC_COLOR;
        case NVN_BLEND_FUNC_SRC_ALPHA: return DS_FACTOR_SRC_ALPHA;
        case NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA: return DS_FACTOR_ONE_MINUS_SRC_ALPHA;
        case NVN_BLEND_FUNC_DST_ALPHA: return DS_FACTOR_DST_ALPHA;
        case NVN_BLEND_FUNC_ONE_MINUS_DST_ALPHA: return DS_FACTOR_ONE_MINUS_DST_ALPHA;
        case NVN_BLEND_FUNC_DST_COLOR: return DS_FACTOR_DST_COLOR;
        case NVN_BLEND_FUNC_ONE_MINUS_DST_COLOR: return DS_FACTOR_ONE_MINUS_DST_COLOR;
        case NVN_BLEND_FUNC_SRC_ALPHA_SATURATE: return DS_FACTOR_SRC_ALPHA_SATURATE;
        case NVN_BLEND_FUNC_SRC1_COLOR: return DS_FACTOR_SRC1_COLOR;
        case NVN_BLEND_FUNC_ONE_MINUS_SRC1_COLOR: return DS_FACTOR_ONE_MINUS_SRC1_COLOR;
        case NVN_BLEND_FUNC_SRC1_ALPHA: return DS_FACTOR_SRC1_ALPHA;
        case NVN_BLEND_FUNC_ONE_MINUS_SRC1_ALPHA: return DS_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case NVN_BLEND_FUNC_CONSTANT_COLOR: return DS_FACTOR_CONSTANT_COLOR;
        case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_COLOR: return DS_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case NVN_BLEND_FUNC_CONSTANT_ALPHA: return DS_FACTOR_CONSTANT_ALPHA;
        case NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_ALPHA: return DS_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return DS_FACTOR_ONE;
}
/* NVN's blend equations, compare functions and stencil operations count from 1 in Vulkan's order */
static u8 from1(u64 v, u8 max, u8 dflt) { return v >= 1 && v <= (u64)max + 1 ? (u8)(v - 1) : dflt; }

/* An NVN vertex attribute format's 3D engine size code and type (1 snorm, 2 unorm, 3 sint, 4 uint, 5 uscaled,
   6 sscaled, 7 float; vk/render.c's attr_format), 0 for a format no attribute takes */
static int attr_format(u32 f, u8* size, u8* type) {
    static const u8 by_comps[3][4] = {
        {0x1D, 0x18, 0x13, 0x0A}, /* 8 bits: 8, 8_8, 8_8_8, 8_8_8_8 */
        {0x1B, 0x0F, 0x05, 0x03}, /* 16 */
        {0x12, 0x04, 0x02, 0x01}, /* 32 */
    };
    /* R, RG, RGB, RGBA and RGBX: 12 formats each, in this order */
    static const u8 kinds[12] = {2, 1, 4, 3, 7, 2, 1, 4, 3, 7, 4, 3};
    static const u8 width[12] = {0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 2, 2};
    u32 comps = 0, bits = 0, kind = 0;
    if (f >= NVN_FORMAT_R8 && f <= NVN_FORMAT_RGBA32I) {
        u32 i = (f - NVN_FORMAT_R8) % 12;
        comps = (f - NVN_FORMAT_R8) / 12 + 1;
        kind = kinds[i];
        bits = width[i];
    } else if (f >= NVN_FORMAT_R8_UI2F && f <= NVN_FORMAT_RGBA32_I2F) { /* the scaled ones: 6 a component count */
        u32 i = (f - NVN_FORMAT_R8_UI2F) % 6;
        comps = (f - NVN_FORMAT_R8_UI2F) / 6 + 1;
        kind = i & 1 ? 6 : 5;
        bits = i / 2;
    } else if (f >= NVN_FORMAT_RGBX8 && f <= NVN_FORMAT_RGBX32I) { /* four components, as RGBA's */
        u32 i = f - NVN_FORMAT_RGBX8;
        comps = 4;
        kind = kinds[i];
        bits = width[i];
    } else {
        switch (f) {
            case NVN_FORMAT_RGB10A2: *size = 0x30, *type = 2; return 1;
            case NVN_FORMAT_RGB10A2SN: *size = 0x30, *type = 1; return 1;
            case NVN_FORMAT_RGB10A2UI: *size = 0x30, *type = 4; return 1;
            case NVN_FORMAT_RGB10A2I: *size = 0x30, *type = 3; return 1;
            case NVN_FORMAT_RGB10A2_UI2F: *size = 0x30, *type = 5; return 1;
            case NVN_FORMAT_RGB10A2_I2F: *size = 0x30, *type = 6; return 1;
            case NVN_FORMAT_R11G11B10F: *size = 0x31, *type = 7; return 1;
            case NVN_FORMAT_RGBA8_SRGB:
            case NVN_FORMAT_BGRA8: *size = 0x0A, *type = 2; return 1;
        }
        return 0;
    }
    *size = by_comps[bits][comps - 1];
    *type = (u8)kind;
    return 1;
}

/* ---- render targets and clears */
/* whether the targets t and u differ in what DS_TARGET_FORMATS covers */
static int target_formats_differ(const DsTargets* t, const DsTargets* u) {
    u32 i;
    if (t->count != u->count || t->srgb_write != u->srgb_write || t->msaa != u->msaa ||
        t->depth_msaa != u->depth_msaa) return 1;
    for (i = 0; i < DS_TARGETS_MAX; i++)
        if (t->color[i].format != u->color[i].format) return 1;
    return 0;
}
/* a render target from a texture snapshot and its view, as the 3D engine's registers describe one: a multisampled
   texture's size in samples, its sample layout in *msaa (the texture header's, nvn_tic.c) */
static int target_of(const NvnTexture* tex, const NvnView* v, int has_view, DsSurf* s, int* depth, u32* msaa,
                     u32* discard_width) {
    memset(s, 0, sizeof *s); /* every byte: the targets are compared as bytes (keep) */
    *msaa = DS_MSAA_1X1;
    if (discard_width) *discard_width = 0;
    NvnTexture t = *tex;
    if (t.magic != NVN_MAGIC('T', 'E', 'X', 0) || !t.gpu) return 0;
    u32 format = has_view && (v->set & NVN_VIEW_FORMAT) ? v->format : t.d.format;
    s->format = nvn_rt_format(format, depth);
    /* A compressed texture as a target: each texel of the target is one of its blocks, which the program writes as
       integers (an encoder on the GPU: one game encodes the levels of its BC7 textures so). 16-byte blocks are
       RGBA32UI texels, 8-byte ones RG32UI, the target as many texels across and down as the level has blocks */
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb((int)format, &bw, &bh);
    if (!s->format && (bw > 1 || bh > 1) && (bpb == 16 || bpb == 8)) {
        s->format = bpb == 16 ? 0xC2 : 0xCD; /* RGBA32UI, RG32UI */
        *depth = 0;
    } else {
        bw = bh = 1;
        /* A view of another format whose texel has the bytes of the compressed texture's block (an encoder that
           writes a BC5 texture through an RGBA32UI view): the target's texels are the blocks too, as a Vulkan
           block-texel view's are */
        if (format != t.d.format) {
            int tw = 1, th = 1;
            if (nvn_fmt_bpb((int)t.d.format, &tw, &th) == bpb && (tw > 1 || th > 1)) bw = tw, bh = th;
        }
    }
    if (!s->format) {
        LOG_LIMIT(8, "nvn: a render target of format %#x, which no target takes\n", format);
        return 0;
    }
    NvnTexLayout l;
    nvn_tex_layout(&t.d, &l);
    u32 level = has_view && (v->set & NVN_VIEW_LEVELS) ? v->base_level : 0, layer = 0, layers = 1;
    if (t.d.target == NVN_TEXTURE_TARGET_1D_ARRAY || t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY ||
        t.d.target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY || t.d.target == NVN_TEXTURE_TARGET_CUBEMAP ||
        t.d.target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) {
        layers = t.d.target == NVN_TEXTURE_TARGET_1D_ARRAY  ? t.d.height
                 : t.d.target == NVN_TEXTURE_TARGET_CUBEMAP ? 6
                                                            : t.d.depth;
        if (has_view && (v->set & NVN_VIEW_LAYERS)) {
            layer = v->min_layer;
            layers = v->layers ? v->layers : layers - layer;
        }
    }
    s->gva = t.gpu + nvn_tex_level_offset(&t.d, level) + (u64)layer * l.layer_size;
    u32 mode = nvn_tex_msaa(t.d.samples);
    *msaa = mode;
    s->width = (((t.d.width >> level ? t.d.width >> level : 1) + (u32)bw - 1) / (u32)bw) << ds_msaa_log2_x(mode);
    s->height = (t.d.target == NVN_TEXTURE_TARGET_1D_ARRAY
                     ? 1
                     : ((t.d.height >> level ? t.d.height >> level : 1) + (u32)bh - 1) / (u32)bh)
                << ds_msaa_log2_y(mode);
    s->layers = layers;
    s->layer_stride = l.layer_size;
    u32 view_width = s->width;
    if (t.d.flags & NVN_TEX_LINEAR) {
        bpb = nvn_fmt_bpb((int)t.d.format, NULL, NULL);
        u32 align = (t.d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) ? 128 : 32;
        s->mem = 1u << 12;
        s->width = t.d.stride ? t.d.stride : ((u32)bpb * s->width + align - 1) & ~(align - 1);
    } else {
        /* the width a whole number of GOBs (64 bytes) across, as the game's driver gives a block-linear target: a
           sparse texture's level as many as its rows of whole tiles have */
        if (bpb > 0)
            s->width =
                (l.tile_w ? nvn_tex_level_gobs(&t.d, level) * 64 : ((u32)bpb * s->width + 63) / 64 * 64) / (u32)bpb;
        unsigned th, td;
        nvn_tex_level_tiles(&t.d, level, &th, &td);
        if (t.d.target == NVN_TEXTURE_TARGET_3D) { /* a volume: its slices, the GOB slices of the 3D surface */
            u32 slices = t.d.depth >> level ? t.d.depth >> level : 1;
            s->layers = slices;
            /* a view of some slices targets those, from the first one's GOBs on, as the game's driver binds each
               slice of a volume to a target of its own */
            if (has_view && (v->set & NVN_VIEW_LAYERS) && v->min_layer < slices) {
                s->gva += nvn_tex_slice_offset(&t.d, level, v->min_layer);
                s->layers = v->layers && v->layers <= slices - v->min_layer ? v->layers : slices - v->min_layer;
            }
            s->mem |= 1u << 16;
        }
        s->mem |= th << 4 | td << 8;
    }
    /* A renderer discard covers row padding and all layers too. Admit only an exact, single-layer, non-volume
       view. Retaining any other view's contents is valid. Keep pixels separately from a linear surface's byte pitch. */
    if (discard_width && s->layers == 1 && t.d.target != NVN_TEXTURE_TARGET_3D && bw == 1 && bh == 1 && bpb > 0) {
        u64 exact_width = (t.d.flags & NVN_TEX_LINEAR) ? (u64)view_width * (u32)bpb : view_width;
        if (s->width == exact_width && format == t.d.format) *discard_width = view_width >> ds_msaa_log2_x(mode);
    }
    return 1;
}
static int target(u64 snapshot, const NvnView* v, int has_view, DsSurf* s, int* depth, u32* msaa, u32* discard_width) {
    NvnTexture t = {0}; /* past the snapshot's bytes */
    if (!snapshot) {
        memset(s, 0, sizeof *s);
        *msaa = DS_MSAA_1X1;
        if (discard_width) *discard_width = 0;
        return 0;
    }
    memcpy(&t, GP(snapshot), NVN_TEX_SNAP);
    return target_of(&t, v, has_view, s, depth, msaa, discard_width);
}
int nvn_draw_surface(u64 snapshot, const NvnView* v, DsSurf* s, int* depth, u32* msaa) {
    return target(snapshot, v, v != NULL, s, depth, msaa, NULL);
}
int nvn_draw_surface_of(const NvnTexture* t, const NvnView* v, DsSurf* s, int* depth, u32* msaa) {
    return target_of(t, v, v != NULL, s, depth, msaa, NULL);
}
static void set_targets(NvnDraw* d, u64 payload) {
    NvnPSetRT r;
    memcpy(&r, GP(payload), sizeof r);
    DsTargets t;
    memset(&t, 0, sizeof t); /* every byte: keep compares the bytes */
    t.count = r.count > 0 && r.count <= DS_TARGETS_MAX ? (u32)r.count : 0;
    t.srgb_write = 1; /* NVN writes sRGB targets as sRGB */
    /* Color targets share one layout. Depth/stencil can store the higher raster sample count independently. */
    int have = 0;
    for (u32 i = 0; i < 9; i++) d->discard_width[i] = 0;
    for (i32 i = 0; i <= (i32)t.count; i++) {
        DsSurf* s = i < (i32)t.count ? &t.color[i] : &t.depth;
        int depth;
        u32 msaa;
        u32 width = 0;
        int ok = i < (i32)t.count ? target(r.color[i], &r.cview[i], r.has_cview[i], s, &depth, &msaa, &width) && !depth
                                  : target(r.depth, &r.dview, r.has_dview, s, &depth, &msaa, &width) && depth;
        if (ok && i < (i32)t.count && have && msaa != t.msaa) {
            LOG_LIMIT(4, "nvn: render targets of sample layouts %u and %u bound together: the second isn't bound\n",
                      (unsigned)t.msaa, (unsigned)msaa);
            ok = 0;
        }
        if (!ok) {
            memset(s, 0, sizeof *s); /* every byte: the targets are compared as bytes (keep) */
            continue;
        }
        if (i == (i32)t.count && have) {
            if (msaa != t.msaa) t.depth_msaa = (u8)(msaa + 1);
        } else {
            t.msaa = (u8)msaa;
            have = 1;
        }
        d->discard_width[i < (i32)t.count ? (u32)i : 8u] = width;
    }
    if (target_formats_differ(&t, &d->ds.tgt)) new_gen(&d->ds.gen[DS_TARGET_FORMATS]);
    keep(&d->ds.tgt, &t, sizeof t, &d->ds.gen[DS_TARGETS]);
    d->dirty |= D_DYNAMIC; /* the surface's height, which a lower-left origin measures from */
}

/* ---- the groups, made of the NVN state at a draw */
static void make_programs(NvnDraw* d) {
    DsPrograms p;
    memset(&p, 0, sizeof p); /* every byte: keep compares the bytes */
    memcpy(p.code, d->code, sizeof p.code);
    p.on = d->prog_on;
    p.tess_params = d->tess_params;
    p.early_z = d->early_z;
    p.clip_enable = 0xff; /* NVN has no clip distance enables: those the program writes clip */
    p.xfb_on = d->tf_on;
    p.task = d->task;
    p.mesh = d->mesh;
    p.mesh_key = d->mesh_key;
    keep(&d->ds.prog, &p, sizeof p, &d->ds.gen[DS_PROGRAMS]);
    keep(&d->ds.xfb, &d->xfb, sizeof d->xfb, &d->ds.gen[DS_XFB]);
}
/* nvn_binds: the id of a vertex format f (its id 0), the same for the same bytes (DsVertexFormat.id). The formats
   met are kept in a table of the thread's, in sets by their hash: a set that is full takes the new format in place of
   its oldest, which gets a new id when it comes again. Ids are never given twice */
#define VF_ID_SETS 256
#define VF_ID_WAYS 4
static _Atomic u32 g_vf_id_next;
static _Thread_local struct {
    DsVertexFormat f[VF_ID_SETS][VF_ID_WAYS];
    u8 oldest[VF_ID_SETS];
} *t_vf_ids;
static u32 vformat_id(const DsVertexFormat* f) {
    if (!t_vf_ids && !(t_vf_ids = calloc(1, sizeof *t_vf_ids))) return 0;
    const u32 set = (u32)(snx_fnv1a(SNX_FNV_BASIS, f, sizeof *f) >> 32) % VF_ID_SETS;
    DsVertexFormat* ways = t_vf_ids->f[set];
    for (u32 w = 0; w < VF_ID_WAYS; w++) {
        if (!ways[w].id) break;
        DsVertexFormat k = ways[w];
        k.id = 0;
        if (!memcmp(&k, f, sizeof k)) return ways[w].id;
    }
    u32 w = 0;
    while (w < VF_ID_WAYS && ways[w].id) w++;
    if (w == VF_ID_WAYS) {
        w = t_vf_ids->oldest[set];
        t_vf_ids->oldest[set] = (u8)((w + 1) % VF_ID_WAYS);
    }
    u32 id = atomic_fetch_add_explicit(&g_vf_id_next, 1, memory_order_relaxed) + 1;
    if (!id) id = atomic_fetch_add_explicit(&g_vf_id_next, 1, memory_order_relaxed) + 1; /* past the wrap: not 0 */
    ways[w] = *f;
    ways[w].id = id;
    atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_VF_IDS], 1, memory_order_relaxed);
    return id;
}
static void make_vertex_format(NvnDraw* d) {
    DsVertexFormat f;
    memset(&f, 0, sizeof f); /* every byte: keep compares the bytes */
    for (u32 i = 0; i < DS_ATTRS; i++) {
        u32 a = i < d->nattr ? d->attr[i] : 0, s = (u32)nvn_field(a, NVN_VA_STREAM);
        u8 size, type;
        if (!nvn_field(a, NVN_VA_FORMAT) || !attr_format((u32)nvn_field(a, NVN_VA_FORMAT), &size, &type)) {
            if (nvn_field(a, NVN_VA_FORMAT))
                LOG_LIMIT(4, "nvn: a vertex attribute of format %#x\n", (unsigned)nvn_field(a, NVN_VA_FORMAT));
            f.constant |= 1u << i;
            continue;
        }
        f.stream[i] = (u8)s;
        f.offset[i] = (u16)nvn_field(a, NVN_VA_OFFSET);
        f.size[i] = size;
        f.type[i] = type;
        if (type == 3 || type == 4) f.is_int |= 1u << i;
        if (type == 3) f.is_sint |= 1u << i;
        if (nvn_field(a, NVN_VA_FORMAT) == NVN_FORMAT_BGRA8) f.bgra |= 1u << i;
        f.stream_on |= 1u << s;
    }
    for (u32 i = 0; i < 16 && i < d->nstream; i++) {
        f.stride[i] = (u16)d->stream[i].stride;
        f.divisor[i] = d->stream[i].divisor;
        if (d->stream[i].divisor) f.instanced |= 1u << i;
    }
    if (g_settings.nvn_binds) f.id = vformat_id(&f);
    keep(&d->ds.vfmt, &f, sizeof f, &d->ds.gen[DS_VFORMAT]);
}
static void make_blend(NvnDraw* d) {
    u32 logic = (u32)nvn_field(d->color, NVN_COLOR_LOGIC_OP);
    DsBlend b;
    memset(&b, 0, sizeof b); /* every byte: keep compares the bytes */
    for (u32 i = 0; i < DS_TARGETS_MAX; i++) {
        u64 w = d->blend[i];
        b.en[i] = (u8)((nvn_field(d->color, NVN_COLOR_BLEND_EN) >> i) & 1);
        b.cop[i] = from1(nvn_field(w, NVN_BLEND_EQ_RGB), DS_BLEND_MAX, DS_BLEND_ADD);
        b.sc[i] = blend_factor((u32)nvn_field(w, NVN_BLEND_SRC_RGB));
        b.dc[i] = blend_factor((u32)nvn_field(w, NVN_BLEND_DST_RGB));
        b.aop[i] = from1(nvn_field(w, NVN_BLEND_EQ_A), DS_BLEND_MAX, DS_BLEND_ADD);
        b.sa[i] = blend_factor((u32)nvn_field(w, NVN_BLEND_SRC_A));
        b.da[i] = blend_factor((u32)nvn_field(w, NVN_BLEND_DST_A));
        b.mask[i] = (u8)((d->chmask >> (4 * i)) & 15); /* r 1, g 2, b 4, a 8, as Vulkan's */
        if (b.en[i] && nvn_field(w, NVN_BLEND_ADV)) nvn_blend_advanced(&b, i, w);
    }
    /* NVN's logic operations are Vulkan's; COPY is NVN's default, writing what the shader made */
    if (logic != NVN_LOGIC_OP_COPY) b.logic_op = (u8)(logic + 1);
    keep(&d->ds.blend, &b, sizeof b, &d->ds.gen[DS_BLEND]);
}
/* A channel-mask bind changes eight bytes, without changing the blend factors, equations or logic operation. */
static void make_channel_mask(NvnDraw* d) {
    u8 mask[DS_TARGETS_MAX];
    for (u32 i = 0; i < DS_TARGETS_MAX; i++) mask[i] = (u8)((d->chmask >> (4 * i)) & 15);
    keep(d->ds.blend.mask, mask, sizeof mask, &d->ds.gen[DS_BLEND]);
}
static void make_raster_key(NvnDraw* d) {
    u32 mode = (u32)nvn_field(d->poly, NVN_POLY_MODE);
    DsRasterKey k;
    memset(&k, 0, sizeof k); /* every byte: keep compares the bytes */
    k.polygon = (u8)(mode == NVN_POLYGON_MODE_POINT  ? DS_POLYGON_POINT
                     : mode == NVN_POLYGON_MODE_LINE ? DS_POLYGON_LINE
                                                     : DS_POLYGON_FILL);
    k.provoking_last = d->provoking_last;
    k.depth_clamp = d->depth_clamp;
    /* the driver's clamp off still clamps a fragment's depth and clips the geometry (deko3d's 0x181D) */
    k.depth_no_clip = d->depth_clamp;
    k.depth_pixel_clamp = 1;
    k.depth_zero_one = !d->depth_clamp; /* to 0 to 1 with the clamp off, to the viewport's range with it on */
    k.conservative = d->conservative ? (u8)(1 + d->dilate) : 0;
    k.sample_shading = d->sample_shading == 1; /* NVN_SAMPLE_SHADING_ENABLE: every sample */
    k.patch_vertices = d->patch_size;
    k.alpha_to_coverage = d->ms.alpha_to_coverage;
    k.sample_mask = ~d->sample_off;
    keep(&d->ds.rkey, &k, sizeof k, &d->ds.gen[DS_RASTER_KEY]);
}
/* the height of the targets' surface, which a lower-left window origin measures from */
static u32 surface_height(const DsTargets* t) {
    u32 i;
    for (i = 0; i < t->count; i++)
        if (t->color[i].gva) return t->color[i].height >> ds_msaa_log2_y(t->msaa);
    return t->depth.gva ? t->depth.height >> ds_msaa_log2_y(ds_depth_msaa(t)) : 0;
}
/* A discard may preserve contents. Forward a whole-surface hint only when every scissor covers the view, including
   under a window-origin flip. Partial scissors, other layers and row padding retain their valid contents. */
static void discard_targets(NvnDraw* d, u32 mask) {
    if (!g_renderer->discard || d->render_off || d->own.pred) return;
    u32 targets = 0, clip_height = surface_height(&d->ds.tgt);
    for (u32 i = 0; i < 9; i++) {
        if (!(mask >> i & 1)) continue;
        const DsSurf* s = i < 8 ? &d->ds.tgt.color[i] : &d->ds.tgt.depth;
        u32 mode = i < 8 ? d->ds.tgt.msaa : ds_depth_msaa(&d->ds.tgt);
        u32 width = d->discard_width[i], height = s->height >> ds_msaa_log2_y(mode);
        if (!s->gva || !width || !height || width > 0xffff || height != clip_height || height > 0xffff) continue;
        u32 j = 0;
        for (; j < DS_VIEWPORTS_MAX; j++) {
            const i32* r = d->scissor[j];
            if (r[0] > 0 || r[1] > 0 || r[2] <= 0 || r[3] <= 0 || (i64)r[0] + r[2] < width ||
                (i64)r[1] + r[3] < height) break;
        }
        if (j == DS_VIEWPORTS_MAX) targets |= 1u << i;
    }
    if (targets) gpu_discard(&d->ds, targets);
}
/* Civ6's water depth pass draws one screen quad (two triangles) per frame. The integer index it builds from screen x
   steps once at the middle of the screen, so the depth it writes has a 1-2px ledge there, and the water shading that
   tests against that depth splits along the screen's centre into two tones. Dropping that quad's depth write costs
   0.6/255 of the frame and the water is then lit as one surface. Per title, because the shape alone is any game's
    fullscreen pass. The depth_rule setting turns it off. */
 static int g_nodw_quad;
 static u64 g_nodw_title;
 static int g_nodw_state = -1;
 void nvn_draw_title(u64 title_id) { g_nodw_title = title_id; g_nodw_state = -1; }
 static int nodw_wanted(void) {
     if (g_nodw_state < 0) g_nodw_state = g_nodw_title == 0x010044500C182000ull && g_settings.depth_rule;
     return g_nodw_state;
 }
static void make_dynamic(NvnDraw* d, u32 base_instance) {
    u64 s = d->dss;
    u32 alpha = (u32)nvn_field(d->color, NVN_COLOR_ALPHA_FUNC);
    DsDynamic y;
    memset(&y, 0, sizeof y);                        /* every byte: keep compares the bytes */
    y.cull = (u8)nvn_field(d->poly, NVN_POLY_CULL); /* NVN's faces are Vulkan's cull modes */
    y.front_cw = nvn_field(d->poly, NVN_POLY_FRONT) == NVN_FRONT_FACE_CW;
    y.discard = d->discard;
    y.bias_on = (u8)nvn_field(d->poly, NVN_POLY_OFFSET_EN); /* point 1, line 2, fill 4: the same bits */
    y.depth_test = (u8)nvn_field(s, NVN_DS_TEST);
    y.depth_write = (u8)nvn_field(s, NVN_DS_WRITE);
    if (y.depth_write && g_nodw_quad) y.depth_write = 0; /* see nodw_wanted */
    y.depth_cmp = from1(nvn_field(s, NVN_DS_FUNC), DS_CMP_ALWAYS, DS_CMP_LESS);
    y.stencil_test = (u8)nvn_field(s, NVN_DS_STENCIL);
    y.alpha_test = alpha != NVN_ALPHA_FUNC_ALWAYS;
    y.alpha_func = from1(alpha, DS_CMP_ALWAYS, DS_CMP_ALWAYS);
    y.alpha_ref = d->alpha_ref;
    /* the window origin register as the game's driver writes it: the flip the queue took when it was initialized
       (nvn_draw_init), and never the lower left bit, so y counts from the top of the targets as on the driver's */
    u32 depth_mode = atomic_load_explicit(&g_nvn.draw.depth_mode, memory_order_relaxed);
    y.window_origin = d->flip ? DS_ORIGIN_FLIP_Y : 0;
    y.depth_mode = depth_mode == NVN_DEPTH_MODE_NEAR_IS_ZERO;
    y.sprite_origin = 1; /* the game's driver's sprite origin bit, set whatever the window origin */
    y.point_nudge = 1;   /* the game's driver leaves the OpenGL point center and half-integer pixel centers on (0x597
                          and 0x649 zero) */
    for (int f = 0; f < 2; f++) {
        /* a field macro is two arguments: chosen by ?: inside nvn_field, the comma operator made them `f ? 4 : 15`
           and the width, the back face's four fields all bits 4 to 7 */
        y.face[f].fail =
            from1(f ? nvn_field(s, NVN_DS_FAIL_B) : nvn_field(s, NVN_DS_FAIL_F), DS_STENCIL_DECREMENT_AND_WRAP, 0);
        y.face[f].zfail =
            from1(f ? nvn_field(s, NVN_DS_ZFAIL_B) : nvn_field(s, NVN_DS_ZFAIL_F), DS_STENCIL_DECREMENT_AND_WRAP, 0);
        y.face[f].pass =
            from1(f ? nvn_field(s, NVN_DS_ZPASS_B) : nvn_field(s, NVN_DS_ZPASS_F), DS_STENCIL_DECREMENT_AND_WRAP, 0);
        y.face[f].cmp =
            from1(f ? nvn_field(s, NVN_DS_SFUNC_B) : nvn_field(s, NVN_DS_SFUNC_F), DS_CMP_ALWAYS, DS_CMP_ALWAYS);
        y.face[f].ref = d->sref[f];
        y.face[f].cmask = d->svalue[f];
        y.face[f].wmask = d->smask[f];
    }
    y.line_width = d->line_width;
    y.bias_slope = d->bias[0];
    /* the 3D engine's units register holds twice NVN's units: the game's driver writes -11.32 for a game's -5.66 */
    y.bias_units = d->bias[1] * 2.0f;
    y.bias_clamp = d->bias[2];
    memcpy(y.blend_const, d->blend_color, sizeof y.blend_const);
    y.clip_height = surface_height(&d->ds.tgt);
    /* NVN's multisample state names its targets' samples, which the targets themselves give here; with
       multisampling off a multisampled target is still drawn at every sample (Vulkan has no single-sample
       rasterization into one) */
    if (d->ds.tgt.msaa != DS_MSAA_1X1 && !d->ms.enable)
        LOG_LIMIT(1, "nvn: a multisampled target drawn with multisampling off is drawn at every sample\n");
    y.depth_word = base_instance; /* the base instance, as the 3D engine's draws push it */
    keep(&d->ds.dyn, &y, sizeof y, &d->ds.gen[DS_DYNAMIC]);
}
/* clamped to the 3D engine's 16-bit window coordinates */
static u32 clamp16(i64 v) { return v < 0 ? 0 : v > 0xffff ? 0xffff : (u32)v; }
/* Intersect the integer envelope with the hardware window before packing its origin and extent. Bound the doubles
   before converting, so extreme or non-finite guest coordinates never produce an undefined integer conversion. */
static u32 viewport_clip(float origin, float extent) {
    double lo = floor((double)origin), hi = ceil((double)(origin + extent));
    if (!isfinite(lo) || !isfinite(hi) || hi <= 0 || lo >= 65535 || hi <= lo) return 0;
    u32 start = lo < 0 ? 0 : (u32)lo, end = hi > 65535 ? 65535 : (u32)hi;
    return start | (end - start) << 16;
}
static u32 scissor_clip(i32 origin, i32 extent) {
    u32 start = clamp16(origin), end = clamp16((i64)origin + extent);
    return end > start ? start | end << 16 : 0;
}
static void make_viewports(NvnDraw* d) {
    int near_zero = atomic_load_explicit(&g_nvn.draw.depth_mode, memory_order_relaxed) == NVN_DEPTH_MODE_NEAR_IS_ZERO;
    /* clip space's y points up in both origins: an upper-left window's rows count down, so its scale is negative */
    int upper_left =
        atomic_load_explicit(&g_nvn.draw.origin, memory_order_relaxed) == NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT;
    DsViewports v;
    memcpy(&v, &d->ds.vp, sizeof v); /* retain unchanged viewports and their padding for keep */
    /* NVN has no call that turns the viewport transform off */
    v.transform_on = 1;
    v.scissor_on = (1u << DS_VIEWPORTS_MAX) - 1; /* NVN enables all scissors; untouched ones cover the window. */
    for (u32 j = 0; j < DS_VIEWPORTS_MAX; j++) {
        if (!(d->vp_dirty & (1u << j))) continue;
        float x = d->vp[j][0], y = d->vp[j][1], w = d->vp[j][2], h = d->vp[j][3];
        float n = d->depth[j][0], f = d->depth[j][1];
        v.scale[j][0] = w * 0.5f;
        v.scale[j][1] = upper_left ? -h * 0.5f : h * 0.5f;
        v.translate[j][0] = x + w * 0.5f;
        v.translate[j][1] = y + h * 0.5f;
        v.scale[j][2] = near_zero ? f - n : (f - n) * 0.5f;
        v.translate[j][2] = near_zero ? n : (n + f) * 0.5f;
        v.swizzle[j] = 0;
        for (u32 k = 0; k < 4; k++) v.swizzle[j] |= (u32)((d->swizzle[j][k] ^ (2 * k)) & 7) << (4 * k);
        v.clip_x[j] = viewport_clip(x, w);
        v.clip_y[j] = viewport_clip(y, h);
        v.z_near[j] = n;
        v.z_far[j] = f;
        v.scissor_x[j] = scissor_clip(d->scissor[j][0], d->scissor[j][2]);
        v.scissor_y[j] = scissor_clip(d->scissor[j][1], d->scissor[j][3]);
    }
    keep(&d->ds.vp, &v, sizeof v, &d->ds.gen[DS_VIEWPORTS]);
    d->vp_dirty = 0;
    d->viewport_upper_left = (u8)upper_left;
}
/* c cut to scissor 0, as NVN's clears are: the scissors as they are now, which the draw state takes only at a draw.
   One game clears a 512x400 target before each of its 80 tiles, under that tile's scissor: a whole clear left the
   last tile alone */
static void clear_scissor(NvnDraw* d, DrawClear* c) {
    u32 upper_left =
        atomic_load_explicit(&g_nvn.draw.origin, memory_order_relaxed) == NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT;
    if (d->viewport_upper_left != upper_left) viewports_dirty(d, 0, DS_VIEWPORTS_MAX);
    if (d->vp_dirty) make_viewports(d);
    c->scissored = 1;
}
static void make_vertex_buffers(NvnDraw* d) {
    DsVertexBuffers b;
    memset(&b, 0, sizeof b); /* every byte: keep compares the bytes */
    for (u32 i = 0; i < 16; i++) {
        b.addr[i] = d->vbuf[i].address;
        b.size[i] = d->vbuf[i].size;
    }
    keep(&d->ds.vbuf, &b, sizeof b, &d->ds.gen[DS_VBUF]);
}

/* ---- the binds' translations (nvn_binds: option B of docs/dev/draw-path-rewrite.md, its first step) */
/* gva over len translated at the bind, counted by how */
static u64 bind_cpu(u64 gva, u64 len) {
    u32 gen;
    int how;
    const u64 cpu = gva && len ? gpu_pool_cpu(gva, len, &gen, &how) : 0;
    if (gva && len)
        atomic_fetch_add_explicit(&g_nvn.draw.count[how == 1 ? NVN_COUNT_XL_POOL : how == 2 ? NVN_COUNT_XL_GMMU
                                                                                            : NVN_COUNT_XL_NONE],
                                  1, memory_order_relaxed);
    return cpu;
}
/* the translation of gva over len: the one sent before (was, of was_gva over was_len) where it is of the same range and
   the mappings, else made again */
static u64 bind_cpu_kept(int same, u64 was, u64 gva, u64 len) {
    if (same) {
        if (gva && len) atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_XL_KEPT], 1, memory_order_relaxed);
        return was;
    }
    return bind_cpu(gva, len);
}
/* the next draw's index buffer, which draw_elements names for sync (the GPU thread's) */
static _Thread_local struct {
    u64 addr, len;
} t_ix;
/* d->bind.cpu for the binds as they are now, and the index buffer [ix, ix + ix_len) of the draw (0 for a draw with
   none, which keeps the last one's). The generation is read first: a change of the mappings during the walk leaves
   translations the renderer sees as of an older generation, which it makes again */
static void binds_cpu(NvnDraw* d, u64 ix, u64 ix_len) {
    const u32 gen = gpu_map_gen();
    const DsBindings* sent = &d->ds.bind; /* what the renderer has: its translations of its addresses */
    const int held = sent->cpu.gen == gen;
    __typeof__(d->bind.cpu) c = d->bind.cpu;
    if (!(d->dirty & (D_BIND | D_VBUF)) && held && (!ix || (ix == c.ix_addr && ix_len == c.ix_len))) return;
    for (int s = 0; s < DS_GFX_STAGES; s++)
        for (int i = 0; i < DS_CBUFS; i++) {
            const u64 a = d->bind.cb_inline[s][i] == DS_CB_MEMORY ? d->bind.cb_addr[s][i] : 0;
            const u64 len = d->bind.cb_size[s][i] ? d->bind.cb_size[s][i] : 0x10000;
            c.cb[s][i] = !a ? 0
                            : bind_cpu_kept(held && sent->cb_addr[s][i] == a && sent->cb_size[s][i] == d->bind.cb_size[s][i] &&
                                                sent->cb_inline[s][i] == DS_CB_MEMORY,
                                            sent->cpu.cb[s][i], a, len);
        }
    for (int i = 0; i < 16; i++)
        c.vb[i] = bind_cpu_kept(held && d->ds.vbuf.addr[i] == d->vbuf[i].address &&
                                    d->ds.vbuf.size[i] == d->vbuf[i].size,
                                sent->cpu.vb[i], d->vbuf[i].address, d->vbuf[i].size);
    if (ix) {
        c.ix = bind_cpu_kept(held && ix == sent->cpu.ix_addr && ix_len == sent->cpu.ix_len, sent->cpu.ix, ix, ix_len);
        c.ix_addr = ix;
        c.ix_len = ix_len;
    } else if (!held)
        c.ix = c.ix_addr && c.ix_len ? bind_cpu(c.ix_addr, c.ix_len) : 0;
    c.gen = gen;
    if (memcmp(&c, &d->bind.cpu, sizeof c)) {
        d->bind.cpu = c;
        d->dirty |= D_BIND;
    }
}

/* ---- the draws */
/* the groups the records since the last draw changed, made again, and the draw's own words in bank 0 */
static void sync(NvnDraw* d, i32 base_vertex, u32 base_instance) {
    int s, base_moved = 0;
    if (g_settings.nvn_binds) {
        binds_cpu(d, t_ix.addr, t_ix.len);
        t_ix.addr = t_ix.len = 0;
    }
    for (s = 0; s < DS_GFX_STAGES; s++) {
        u8* c0 = d->inl.bank0[s];
        if (snx_ld_le32(c0 + C0_BASE_VERTEX) != (u32)base_vertex) {
            snx_st_le32(c0 + C0_BASE_VERTEX, (u32)base_vertex);
            inl_wrote(d, c0 + C0_BASE_VERTEX, 4);
            base_moved = 1;
        }
        if (snx_ld_le32(c0 + C0_BASE_INSTANCE) != base_instance) {
            snx_st_le32(c0 + C0_BASE_INSTANCE, base_instance);
            inl_wrote(d, c0 + C0_BASE_INSTANCE, 4);
            base_moved = 1;
        }
    }
    atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_DRAWS], 1, memory_order_relaxed);
    if (base_moved) atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_BASE_MOVED], 1, memory_order_relaxed);
    if (d->ds.dyn.depth_word != base_instance) d->dirty |= D_DYNAMIC;
    /* Device state can change without changing a packed depth/stencil object. Equal binds no longer rebuild
       dynamic state incidentally, so refresh the depth convention at the draw that observes it. */
    u32 near_zero = atomic_load_explicit(&g_nvn.draw.depth_mode, memory_order_relaxed) == NVN_DEPTH_MODE_NEAR_IS_ZERO;
    if (d->ds.dyn.depth_mode != near_zero) {
        d->dirty |= D_DYNAMIC;
        viewports_dirty(d, 0, DS_VIEWPORTS_MAX);
    }
    u32 upper_left =
        atomic_load_explicit(&g_nvn.draw.origin, memory_order_relaxed) == NVN_WINDOW_ORIGIN_MODE_UPPER_LEFT;
    if (d->viewport_upper_left != upper_left) viewports_dirty(d, 0, DS_VIEWPORTS_MAX);
    if (!d->dirty) return;
    if (d->dirty & D_PROGRAMS) make_programs(d);
    if (d->dirty & D_VFORMAT) make_vertex_format(d);
    if (d->dirty & D_BLEND)
        make_blend(d);
    else if (d->dirty & D_CHANNEL_MASK)
        make_channel_mask(d);
    if (d->dirty & D_RASTER) make_raster_key(d);
    if (d->dirty & D_DYNAMIC) make_dynamic(d, base_instance);
    if (d->dirty & D_VIEWPORTS) make_viewports(d);
    if (d->dirty & D_VBUF) make_vertex_buffers(d);
    if (d->dirty & D_BIND) keep(&d->ds.bind, &d->bind, sizeof d->bind, &d->ds.gen[DS_BIND]);
    if (d->dirty & D_INLINE) {
        /* the blocks that changed, and whether every one of them only in the base vertex and base instance words */
        u32 changed = 0;
        int base_only = 1;
        /* the ranges copied, for the draw records (gpu_ds_inline_changed): bank0 and bank2 of each stage, and the root */
        u32 rlo[2 * DS_GFX_STAGES + 1], rhi[2 * DS_GFX_STAGES + 1], nr = 0;
        for (u32 bank = 0; bank < 2; bank++) {
            u32 bytes = bank ? DS_INLINE_BANK2 : DS_INLINE_BANK0;
            for (s = 0; s < DS_GFX_STAGES; s++) {
                u32 lo = d->inl_lo[bank][s], hi = d->inl_hi[bank][s];
                if (lo < hi) {
                    u8* kept = (bank ? d->ds.inl.bank2[s] : d->ds.inl.bank0[s]) + lo;
                    const u8* made = (bank ? d->inl.bank2[s] : d->inl.bank0[s]) + lo;
                    if (memcmp(kept, made, hi - lo)) {
                        memcpy(kept, made, hi - lo);
                        new_gen(&d->ds.inl_gen[bank][s]);
                        changed++;
                        base_only &= !bank && lo >= C0_BASE_VERTEX && hi <= C0_BASE_INSTANCE + 4;
                        rlo[nr] = (u32)(kept - (u8*)&d->ds.inl);
                        rhi[nr++] = (u32)(kept - (u8*)&d->ds.inl) + (hi - lo);
                    }
                }
                d->inl_lo[bank][s] = (u16)bytes;
                d->inl_hi[bank][s] = 0;
            }
        }
        if (d->root_lo < d->root_hi) {
            u8* kept = d->ds.inl.root + d->root_lo;
            const u8* made = d->inl.root + d->root_lo;
            if (memcmp(kept, made, (u32)(d->root_hi - d->root_lo))) {
                memcpy(kept, made, (u32)(d->root_hi - d->root_lo));
                new_gen(&d->ds.root_gen);
                changed++;
                base_only = 0;
                rlo[nr] = (u32)(kept - (u8*)&d->ds.inl);
                rhi[nr++] = (u32)(kept - (u8*)&d->ds.inl) + (u32)(d->root_hi - d->root_lo);
            }
        }
        d->root_lo = DS_ROOT_BYTES;
        d->root_hi = 0;
        if (changed) {
            /* each range follows the one before it: the first from the old generation, the others from the new one,
               which the first named. The blocks' own generations (inl_gen, root_gen) go with the ranges in the
               record (renderer.c ds_queue) */
            u64 from = d->ds.gen[DS_INLINE];
            new_gen(&d->ds.gen[DS_INLINE]);
            for (u32 i = 0; i < nr; i++) {
                gpu_ds_inline_changed(&d->ds, from, rlo[i], rhi[i] - rlo[i]);
                from = d->ds.gen[DS_INLINE];
            }
            atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_INLINE_MOVED], 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_BLOCKS], changed, memory_order_relaxed);
            if (base_only) atomic_fetch_add_explicit(&g_nvn.draw.count[NVN_COUNT_BASE_ONLY], 1, memory_order_relaxed);
        }
    }
    d->dirty = 0;
}
void nvn_draw_stats_log(u64 presents) {
    double d[NVN_COUNTS];
    for (int i = 0; i < NVN_COUNTS; i++) {
        u64 now = atomic_load_explicit(&g_nvn.draw.count[i], memory_order_relaxed);
        d[i] = (double)(now - g_nvn.draw.logged[i]) / (double)presents;
        g_nvn.draw.logged[i] = now;
    }
    LOG("nvn: draws a present: %.1f, %.1f of them moving a base vertex or base instance word; the inline blocks "
        "changed at %.1f (%.1f blocks), %.1f of them by those words alone\n",
        d[NVN_COUNT_DRAWS], d[NVN_COUNT_BASE_MOVED], d[NVN_COUNT_INLINE_MOVED], d[NVN_COUNT_BLOCKS],
        d[NVN_COUNT_BASE_ONLY]);
    if (g_settings.nvn_binds)
        LOG("nvn: binds translated a present at the bind (nvn_binds): %.1f by the pools' index, %.1f by the GMMU, %.1f "
            "not one run; %.1f translations kept; %.1f vertex format ids given\n",
            d[NVN_COUNT_XL_POOL], d[NVN_COUNT_XL_GMMU], d[NVN_COUNT_XL_NONE], d[NVN_COUNT_XL_KEPT],
            d[NVN_COUNT_VF_IDS]);
}
/* An indirect draw's arguments stay in guest memory, which the GPU reads when it draws (DrawCall.indirect): NVN's
   DrawArraysIndirect and DrawElementsIndirect records have Vulkan's indirect command layouts, {count, instances, first,
   base instance} and {count, instances, first index, base vertex, base instance}, and a multi-draw's count is a 32-bit
   word the GPU reads too. Nothing of them is read on the CPU: a compute program may write them just before.
   The game's driver writes each draw's base vertex and base instance into bank 0 too (C0_BASE_VERTEX and
   C0_BASE_INSTANCE), which only the GPU has here: the vertex program takes them from the record (DrawCall.params),
   the base instance of either record and the base vertex of an indexed one */
static void indirect(DrawCall* dc, u64 ind, u64 count, i32 max, i32 stride, u32 record) {
    dc->indirect = ind;
    dc->params = record == 20 ? SH_PUSH_GPU_BASE_VERTEX | SH_PUSH_GPU_BASE_INSTANCE : SH_PUSH_GPU_BASE_INSTANCE;
    dc->indirect_count = count;
    dc->draw_count = count ? (u32)max : 1;
    dc->stride = count && stride > 0 ? (u32)stride : record;
    dc->count = dc->instances = 1; /* the GPU's: these only say there is a draw */
}
static void draw_fixed_state(const NvnDraw* d, DrawCall* call) {
    call->state_flags = d->fixed_flags;
    call->shading_rate = d->rate;
    for (u32 i = 0; i < DS_TARGETS_MAX; i++)
        call->advanced_blend[i] = ((d->color >> i) & 1) && nvn_field(d->blend[i], NVN_BLEND_ADV) ? d->blend[i] : 0;
    if (d->fixed_flags & DS_DRAW_POINT_SIZE) call->point_size = d->point_size;
    if (d->fixed_flags & DS_DRAW_DEPTH_BOUNDS) memcpy(call->depth_bounds, d->depth_bounds, sizeof call->depth_bounds);
    if (d->fixed_flags & DS_DRAW_TESS_LEVELS) memcpy(call->tess_levels, d->tess_levels, sizeof call->tess_levels);
    if (d->ms.flags & NVN_MS_A2C_DITHER) call->multisample_flags |= DS_MS_A2C_DITHER;
    if (d->ms.flags & NVN_MS_COV_TO_COLOR) {
        call->multisample_flags |= DS_MS_COVERAGE_TO_COLOR;
        call->coverage_to_color_output = d->ms.cov_to_color_out;
    }
    if (d->ms.flags & NVN_MS_LOCATIONS) {
        call->multisample_flags |= DS_MS_SAMPLE_LOCATIONS;
        if (d->ms.flags & NVN_MS_GRID) call->multisample_flags |= DS_MS_SAMPLE_GRID;
        memcpy(call->sample_locations, d->ms.location, sizeof call->sample_locations);
    }
    if (d->conservative) {
        call->subpixel_bias_x = d->subpixel_bias_x;
        call->subpixel_bias_y = d->subpixel_bias_y;
    }
    if (d->ms.raster_samples) {
        call->raster_samples = d->ms.raster_samples;
        call->coverage_mode = d->ms.coverage_mod;
        call->coverage_table_enable = d->coverage_table_enable;
        if (d->coverage_table_enable) memcpy(call->coverage_table, d->coverage_table, sizeof call->coverage_table);
    }
}
static void draw_arrays(NvnDraw* d, u64 payload, u32 size) {
    SNX_ZONE(z, "nvn draw arrays");
    NvnPDraw r = {0}; /* past the record's bytes */
    memcpy(&r, GP(payload), size < sizeof r ? size : sizeof r);
    DrawCall dc = {0};
    u32 why = DR_OK;
    [[maybe_unused]] u32 dirty = 0;
    dc.topology = (u32)r.prim; /* NVN's primitives are the 3D engine's numbers */
    if (r.ind)
        indirect(&dc, r.ind, r.mdi_count, r.mdi_max, r.mdi_stride, 16);
    else {
        if (r.count <= 0 || r.instances <= 0) {
            why = DR_EMPTY;
            goto done;
        }
        dc.first = (u32)r.first;
        dc.count = (u32)r.count;
        dc.base_instance = (u32)r.base_instance;
        dc.instances = (u32)r.instances;
    }
    if (d->render_off) {
        why = DR_RENDER_OFF;
        goto done;
    }
    g_nodw_quad = nodw_wanted() && dc.topology == 4 && dc.count == 6; /* NVN_PRIMITIVE_TRIANGLES, two of them */
    draw_fixed_state(d, &dc);
    dirty = d->dirty; /* the groups this draw rebuilds, before sync clears them */
    sync(d, 0, dc.base_instance);
    why = g_renderer->draw ? DR_OK : DR_NO_RENDERER;
    gpu_draw(&d->ds, &dc, &d->own);
done:
    SNX_ZONE_VALUE(z, why);
#if defined(SNX_TRACY)
    draw_text(z, r.ind ? "arrays indirect" : dc.instances > 1 ? "arrays instanced" : "arrays", dirty, &dc, why);
#endif
}
/* An Ounce's mesh draw (OP_DRAW_MESH): the renderer draws it with the task, mesh and fragment programs. An indirect
   one's records stay where the GPU reads them, as an indirect draw's do */
static void draw_mesh(NvnDraw* d, u64 payload, u32 size) {
    SNX_ZONE(z, "nvn draw mesh");
    NvnPDrawMesh r = {0}; /* past the record's bytes */
    memcpy(&r, GP(payload), size < sizeof r ? size : sizeof r);
    DrawCall dc = {0};
    u32 why = DR_OK;
    [[maybe_unused]] u32 dirty = 0;
    /* the triangles of a mesh program (ShMesh.primitive_vertices), set before a skip so the zone text names it */
    dc.topology = 4;
    if (r.ind)
        indirect(&dc, r.ind, r.mdi_count, r.mdi_max, r.mdi_stride, r.form & NVN_MESH_3D ? 12 : 8);
    else {
        if (r.count <= 0 || r.first < 0) {
            why = DR_EMPTY;
            goto done;
        }
        dc.first = (u32)r.first;
        dc.count = (u32)r.count;
    }
    dc.instances = 1;
    dc.mesh = 1;
    dc.params = 0;
    if (d->render_off) {
        why = DR_RENDER_OFF;
        goto done;
    }
    g_nodw_quad = nodw_wanted() && dc.topology == 4 && dc.count == 6; /* NVN_PRIMITIVE_TRIANGLES, two of them */
    draw_fixed_state(d, &dc);
    dirty = d->dirty; /* the groups this draw rebuilds, before sync clears them */
    sync(d, 0, 0);
    why = g_renderer->draw ? DR_OK : DR_NO_RENDERER;
    gpu_draw(&d->ds, &dc, &d->own);
done:
    SNX_ZONE_VALUE(z, why);
#if defined(SNX_TRACY)
    draw_text(z, r.ind ? "mesh indirect" : "mesh", dirty, &dc, why);
#endif
}
/* how far an indirect draw's indices may reach, which NVN doesn't say (DrawElementsIndirect takes the index buffer's
   address only, and the GPU reads the count): the guest memory mapped contiguously from that address, at most 64 MiB */
#define INDIRECT_INDEX_SPAN (64ull << 20)
static void draw_elements(NvnDraw* d, u64 payload, u32 size) {
    SNX_ZONE(z, "nvn draw elements");
    NvnPDrawIdx r = {0}; /* past the record's bytes */
    memcpy(&r, GP(payload), size < sizeof r ? size : sizeof r);
    DrawCall dc = {0};
    u32 why = DR_OK;
    [[maybe_unused]] u32 dirty = 0;
    /* named before a skip so the zone text always says what the draw asked for */
    dc.topology = (u32)r.prim;
    dc.indexed = 1;
    dc.count = (u32)r.count;
    dc.instances = (u32)r.instances;
    if (!r.ind && (r.count <= 0 || r.instances <= 0)) {
        why = DR_EMPTY;
        goto done;
    }
    if ((u32)r.index_type > NVN_INDEX_TYPE_UNSIGNED_INT) {
        why = DR_BAD_INDEX;
        goto done;
    }
    u32 isz = 1u << r.index_type;
    DsIndex x;
    memset(&x, 0, sizeof x); /* every byte: keep compares the bytes */
    x.addr = r.index_buffer;
    if (r.ind) {
        u64 cpu, run = gmmu_run(r.index_buffer, INDIRECT_INDEX_SPAN, &cpu);
        if (run < isz) {
            why = DR_BAD_INDEX;
            LOG_LIMIT(4, "nvn: an indirect draw's index buffer at %llx isn't mapped\n",
                      (unsigned long long)r.index_buffer);
            goto done;
        }
        x.end = r.index_buffer + run - 1;
    } else
        x.end = r.index_buffer + (u64)r.count * isz - 1;
    x.format = (u32)r.index_type; /* 8, 16 and 32-bit as the 3D engine numbers them */
    x.restart = d->restart;
    x.restart_index = d->restart_index;
    keep(&d->ds.index, &x, sizeof x, &d->ds.gen[DS_INDEX]);
    t_ix.addr = x.addr;
    t_ix.len = x.end - x.addr + 1;
    if (r.ind)
        indirect(&dc, r.ind, r.mdi_count, r.mdi_max, r.mdi_stride, 20);
    else {
        dc.base_vertex = (u32)r.base_vertex;
        dc.base_instance = (u32)r.base_instance;
    }
    if (d->render_off) {
        why = DR_RENDER_OFF;
        goto done;
    }
    g_nodw_quad = nodw_wanted() && dc.topology == 4 && dc.count == 6; /* NVN_PRIMITIVE_TRIANGLES, two of them */
    draw_fixed_state(d, &dc);
    dirty = d->dirty; /* the groups this draw rebuilds, before sync clears them */
    sync(d, (i32)dc.base_vertex, dc.base_instance);
    why = g_renderer->draw ? DR_OK : DR_NO_RENDERER;
    gpu_draw(&d->ds, &dc, &d->own);
done:
    SNX_ZONE_VALUE(z, why);
#if defined(SNX_TRACY)
    draw_text(z, r.ind ? "elements indexed indirect" : dc.instances > 1 ? "elements indexed instanced"
                                                                      : "elements indexed",
              dirty, &dc, why);
#endif
}

/* ---- bindings */
/* 8 bytes at off of an inline block of size bytes, when they fit */
static void put64(NvnDraw* d, u8* block, u32 size, u32 off, u64 v) {
    if (off + 8 > size) {
        LOG_LIMIT(1, "nvn: a handle at %#x of a driver constant buffer, past its %#x bytes\n", off, size);
        return;
    }
    if (snx_ld_le64(block + off) == v) return;
    snx_st_le64(block + off, v);
    inl_wrote(d, block + off, 8);
}
static void bind_buffer(NvnDraw* d, u32 op, const NvnPBindBuf* r) {
    int s = gfx_stage(r->stage);
    if (r->index < 0 || r->index >= 16) return;
    if (r->stage == NVN_SHADER_STAGE_COMPUTE) {
        /* bank 0's tables of {address, size}: uniform buffers from 0x210, which are also constant buffers 3 + r
           while there are slots, storage buffers from 0x310 */
        u32 at = (op == OP_BIND_UBO ? 0x210 : 0x310) + 16 * (u32)r->index;
        snx_st_le64(d->dx.bank0 + at, r->address);
        snx_st_le32(d->dx.bank0 + at + 8, (u32)r->size);
        if (op == OP_BIND_UBO && 3 + r->index < DX_CBUFS) {
            u32 slot = 3 + (u32)r->index;
            d->dx.cb_addr[slot] = r->address;
            /* The VPC descriptor above keeps the requested byte count. Direct QMD constant-buffer bindings round
               it to 256 bytes, just as graphics bindings do; a zero size leaves the direct slot disabled. */
            u64 rounded = r->size >= 0x10000 ? 0x10000 : snx_align_up(r->size, 256);
            d->dx.cb_size[slot] = rounded >= 0x10000 ? 0 : (u32)rounded;
            d->dx.cb_on = r->size ? d->dx.cb_on | 1u << slot : d->dx.cb_on & ~(1u << slot);
        }
        return;
    }
    if (s < 0) return;
    if (op == OP_BIND_UBO) {
        if (3 + r->index >= DS_CBUFS) return;
        /* the game's driver writes the size rounded up to 256 bytes to CB_SIZE, and a size of 0 unbinds the slot
           (CB_BIND with its valid bit clear; BindUniformBuffer of NVN 55.15). A shader reads zeros only past the
           rounded size, as on the console */
        u64 size = r->size >= 0x10000 ? 0x10000 : snx_align_up(r->size, 256);
        u64 address = size ? r->address : 0;
        u32 encoded_size = size >= 0x10000 ? 0 : (u32)size;
        if (d->bind.cb_addr[s][3 + r->index] == address && d->bind.cb_size[s][3 + r->index] == encoded_size) return;
        d->bind.cb_addr[s][3 + r->index] = address;
        d->bind.cb_size[s][3 + r->index] = encoded_size;
        d->dirty |= D_BIND;
    } else {
        /* Each graphics stage has sixteen 16-byte storage descriptors in bank 0. The tessellation stages use the
           two tables between vertex and geometry, even when no game in the original trace used them. An Ounce's
           task and mesh stages have theirs at 0x670 and 0x770, where its driver writes them (BindStorageBuffer's
           table, and the programs' reads) */
        static const u32 table[DS_GFX_STAGES] = {0x110, 0x210, 0x310, 0x410, 0x510, 0x670, 0x770};
        u32 base = table[s];
        u32 at = base + 16 * (u32)r->index;
        put64(d, d->inl.bank0[s], DS_INLINE_BANK0, at, r->address);
        if (snx_ld_le32(d->inl.bank0[s] + at + 8) != (u32)r->size) {
            snx_st_le32(d->inl.bank0[s] + at + 8, (u32)r->size);
            inl_wrote(d, d->inl.bank0[s] + at + 8, 4);
        }
    }
}
static void bind_handles(NvnDraw* d, u32 op, u64 payload) {
    const NvnPBindHandles* r = NVN_OBJ(const NvnPBindHandles, payload);
    int s = gfx_stage(r->stage);
    u8* bank2 = r->stage == NVN_SHADER_STAGE_COMPUTE ? d->dx.bank2 : s >= 0 ? d->inl.bank2[s] : NULL;
    i32 i;
    if (!bank2) return;
    for (i = 0; i < r->count && i < 32; i++) {
        /* a deferred bind reads the handles where they are as the GPU runs it: eight bytes each, which the game's CPU
           writes, read on the replay's thread as the renderer reads the bank they go into on the CPU */
        u64 h = r->defer ? gr64(r->src + 8 * (u64)i) : r->h[i];
        i32 slot = r->first + i;
        u32 off = op == OP_BIND_SAMP     ? C2_SAMP + 8 * (u32)slot
                  : op == OP_BIND_IMG    ? C2_IMG + 8 * (u32)slot
                  : slot >= SEPTEX_SLOT0 ? C2_SEPTEX + 8 * (u32)(slot - SEPTEX_SLOT0)
                                         : C2_TEX + 8 * (u32)slot;
        if (slot >= 0) put64(d, bank2, DS_INLINE_BANK2, off, h);
    }
}
/* the capture buffers, each capturing when the layout gives it words or a stride (as the 3D engine's registers
   do, maxwell/draw_state.c mx_draw_bindings) */
static void tf_buffers(NvnDraw* d) {
    u32 i;
    for (i = 0; i < 4; i++) {
        d->bind.xfb[i].addr = d->tf[i].address;
        d->bind.xfb[i].size = d->tf[i].size > 0x7fffffffu ? 0x7fffffffu : (u32)d->tf[i].size;
        d->bind.xfb[i].on = d->tf[i].address && (d->xfb.count[i] || d->xfb.stride[i]);
    }
    d->dirty |= D_BIND;
}
/* size: the record's payload bytes, which stop after the first six stages for a game other than an Ounce one
   (nvn_cmd.c) */
static void bind_program(NvnDraw* d, u64 payload, u32 size) {
    NvnPBindProgram r = {0};
    static const i32 nvn_stage[DS_PROGRAM_SLOTS] = {NVN_SHADER_STAGE_VERTEX,       NVN_SHADER_STAGE_VERTEX,
                                                    NVN_SHADER_STAGE_TESS_CONTROL, NVN_SHADER_STAGE_TESS_EVALUATION,
                                                    NVN_SHADER_STAGE_GEOMETRY,     NVN_SHADER_STAGE_FRAGMENT};
    u32 j;
    memcpy(&r, GP(payload), size < sizeof r ? size : sizeof r);
    for (j = 0; j < DS_PROGRAM_SLOTS; j++) {
        i32 n = nvn_stage[j];
        const NvnStage* st = &r.st[n];
        int s = gfx_stage(n);
        if (!((u32)r.stages >> n & 1)) continue; /* a later bind replaces only its stages */
        d->code[j] = 0;
        d->prog_on &= ~(1u << j);
        if (st->data && (j || r.off_a)) {
            d->code[j] = st->data + (j ? st->off : r.off_a);
            d->prog_on |= 1u << j;
        }
        if (n == NVN_SHADER_STAGE_FRAGMENT) d->early_z = (u8)(st->data && r.serial && nvn_program_early_z(r.serial));
        if (j == 0) continue;
        /* bank 1: the program's constants, after its code. The game's driver binds 64 KiB from there, constants or
           not (NVN 53.13, 53.314 and 55.12): a read past them gets what follows, as on the console */
        d->bind.cb_addr[s][1] = st->data ? st->data + 256 * (u64)st->cb : 0;
        d->bind.cb_size[s][1] = st->data ? 0x10000 : 0;
    }
    if ((u32)r.stages & (NVN_SHADER_STAGE_TESS_CONTROL_BIT | NVN_SHADER_STAGE_TESS_EVALUATION_BIT)) {
        NvnTessStage stages[2] = {{0}};
        if (r.serial) nvn_program_tess(r.serial, stages);
        const u32 stage_id[2] = {NVN_SHADER_STAGE_TESS_CONTROL, NVN_SHADER_STAGE_TESS_EVALUATION};
        for (u32 i = 0; i < 2; i++)
            if ((u32)r.stages & (1u << stage_id[i]))
                d->tess_stage[i] = r.st[stage_id[i]].data ? stages[i] : (NvnTessStage){0};
        if (((d->tess_stage[0].declared | d->tess_stage[1].declared) & 1) || (d->prog_on & 12) == 12) {
            u32 combined = 0x2001; /* triangle, equal spacing, filled counterclockwise source winding */
            static const u32 mask[4] = {3, 0x30, 0x100, 0x3000};
            for (u32 field = 0; field < 4; field++) {
                const NvnTessStage* selected = (d->tess_stage[1].declared & (1u << field))   ? &d->tess_stage[1]
                                               : (d->tess_stage[0].declared & (1u << field)) ? &d->tess_stage[0]
                                                                                             : NULL;
                if (selected) combined = (combined & ~mask[field]) | (selected->value & mask[field]);
            }
            u32 output = (combined & 0x100) ? 0 : (combined & 3) ? (combined >> 12) & 3 : 1;
            d->tess_params = (combined & 0x33) | output << 8;
        }
    }
    /* an Ounce's task and mesh stages (bits 6 and 7, as the driver's BindProgram reads them): the programs, their
       constants (bank 1, as the other stages') and their fields. A record of another game has neither stage */
    for (i32 n = NVN_SHADER_STAGE_TASK; n <= NVN_SHADER_STAGE_MESH; n++) {
        const NvnStage* st = &r.st[n];
        int s = gfx_stage(n);
        if (!((u32)r.stages >> n & 1)) continue;
        /* the program's, of which each stage takes its own fields */
        DsMeshKey k = st->data ? nvn_program_mesh(r.serial) : (DsMeshKey){0};
        if (n == NVN_SHADER_STAGE_TASK) {
            d->task = st->data ? st->data + st->off : 0;
            d->mesh_key.task_threads = k.task_threads;
            d->mesh_key.task_payload = k.task_payload;
        } else {
            d->mesh = st->data ? st->data + st->off : 0;
            k.task_threads = d->mesh_key.task_threads;
            k.task_payload = d->mesh_key.task_payload;
            d->mesh_key = k;
        }
        d->bind.cb_addr[s][1] = st->data ? st->data + 256 * (u64)st->cb : 0;
        d->bind.cb_size[s][1] = st->data ? 0x10000 : 0;
    }
    if ((u32)r.stages & NVN_SHADER_STAGE_FRAGMENT_BIT) {
        d->sample_shading = (u8)(r.sample_shading >> 8); /* as its SetShaders applied it */
        d->dirty |= D_RASTER;
    }
    if ((u32)r.stages & NVN_SHADER_STAGE_COMPUTE_BIT) {
        const NvnStage* st = &r.st[NVN_SHADER_STAGE_COMPUTE];
        d->dx.code = st->data ? st->data + st->off : 0;
        /* an Ounce program has no NVN header with its size before its code: its constants' offset in the code area,
           the code's bytes rounded up to 256, bounds it (a Switch program's header does, compute.c's cs_read_code) */
        d->dx.code_bytes = g_ounce && st->data ? 256u * st->cb : 0;
        d->dx.block[0] = r.block[0], d->dx.block[1] = r.block[1], d->dx.block[2] = r.block[2];
        d->dx.shared = r.off_a;
        nvn_program_c0(r.serial, d->c0rec);
        /* bank 1: the program's constants, after its code */
        d->dx.cb_addr[1] = st->data && st->cb_size ? st->data + 256 * (u64)st->cb : 0;
        d->dx.cb_size[1] = 256 * (u32)st->cb_size;
        d->dx.cb_on = d->dx.cb_addr[1] ? d->dx.cb_on | 2u : d->dx.cb_on & ~2u;
    }
    /* the capture layout of the program's last stage before rasterization, when it binds one */
    if ((u32)r.stages & (NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_TESS_CONTROL_BIT |
                         NVN_SHADER_STAGE_TESS_EVALUATION_BIT | NVN_SHADER_STAGE_GEOMETRY_BIT)) {
        if (!r.serial || !nvn_program_xfb(r.serial, &d->xfb))
            memset(&d->xfb, 0, sizeof d->xfb); /* every byte: keep compares them, the pipeline key hashes them */
        tf_buffers(d);
    }
    d->dirty |= D_PROGRAMS | D_BIND;
}
/* Binding the same packed bytes leaves every renderer group unchanged. Check before marking dirty: rebuilding
   blend, raster and dynamic groups after each repeated bind costs more than checking these small state objects. */
static void bind_state(NvnDraw* d, u64 payload) {
    const NvnPBindState* r = NVN_OBJ(const NvnPBindState, payload);
    u64 w;
    u32 v;
    memcpy(&w, r->bytes, 8);
    memcpy(&v, r->bytes, 4);
    switch (r->kind) {
        case 0: {
            u32 target = (u32)nvn_field(w, NVN_BLEND_TARGET);
            if (d->blend[target] == w) return;
            d->blend[target] = w;
            d->dirty |= D_BLEND;
            break;
        }
        case 1:
            if (d->color == v) return;
            d->color = v;
            d->dirty |= D_BLEND | D_DYNAMIC;
            break;
        case 2:
            if (d->chmask == v) return;
            d->chmask = v;
            d->dirty |= D_CHANNEL_MASK;
            break;
        case 3:
            if (!memcmp(&d->ms, r->bytes, sizeof d->ms)) return;
            memcpy(&d->ms, r->bytes, sizeof d->ms);
            d->dirty |= D_DYNAMIC | D_RASTER;
            break;
        case 4:
            if (d->poly == v) return;
            d->poly = v;
            d->dirty |= D_DYNAMIC | D_RASTER;
            break;
        case 5:
            if (d->dss == w) return;
            d->dss = w;
            d->dirty |= D_DYNAMIC;
            break;
    }
}

/* SetRenderEnable (modes 2 and 3: on, off) and SetRenderEnableConditional (0: draw when the counts at address and
   address + 16 are equal, 1: when they differ), as the 3D engine's render enable (maxwell/engines.c): NVN's occlusion
   test, a samples-passed count against zero, compared by the GPU when the count isn't known yet */
static void render_enable(NvnDraw* d, const NvnPRenderCond* r) {
    /* the decision is the renderer's side's, in its place among the draws, which it skips there (gpu_render_state):
       asking the renderer here waited for every record queued before it, and one game's occlusion tests asked about
       26,000 times a second */
    if (d->own.pred) {
        gpu_predicate_drop(d->own.pred);
        d->own.pred = 0;
    }
    gpu_render_enable_nvn(d->ds.owner, r->mode, r->address);
    d->render_off = 0;
}
int nvn_draw_samples(NvnDraw* d, u64 address) {
    /* The console's counter always runs, so a report needs no reset first. One game reports at an address and 16 bytes
       on, around a depth pass, then draws its colour only when the two differ: it never resets */
    if (!d->samples && g_renderer->samples_enable && g_renderer->samples_reset) {
        gpu_samples_enable(d->ds.owner, 1);
        gpu_samples_reset(d->ds.owner);
        d->samples = 1;
    }
    /* the renderer's count, in its place among the draws, or the replay's made-up 1000 (nvn_replay.c) */
    gpu_report_samples(d->ds.owner, address, d->samples, 1000);
    return 1;
}

/* ClearTexture: the region of the texture, a color target of its own, cleared within a scissor of the region, a
   layer (or a volume's slice) at a time, as the 3D engine's clears of a target do */
static void clear_texture(NvnDraw* d, u64 payload) {
    SNX_ZONE(z, "nvn clear texture");
    NvnPClearTex r;
    DsState* x = &d->scratch;
    memcpy(&r, GP(payload), sizeof r);
    if (r.r.width <= 0 || r.r.height <= 0 || !(r.mask & 15)) {
        SNX_ZONE_VALUE(z, DR_EMPTY);
#if defined(SNX_TRACY)
        clear_text(z, &r, 0, DR_EMPTY);
#endif
        return;
    }
    if (!g_renderer->clear) {
        SNX_ZONE_VALUE(z, DR_NO_RENDERER);
#if defined(SNX_TRACY)
        clear_text(z, &r, 0, DR_NO_RENDERER);
#endif
        return;
    }
    DsTargets t;
    memset(&t, 0, sizeof t); /* every byte: keep compares the bytes */
    t.count = 1;
    t.srgb_write = 1;
    int is_depth;
    u32 msaa;
    int ok = target(r.texture, &r.view, r.has_view, &t.color[0], &is_depth, &msaa, NULL);
    t.msaa = (u8)msaa; /* a multisampled texture's every sample, in a region of its pixels */
    if (!ok || is_depth) {
        SNX_ZONE_VALUE(z, DR_NO_TARGET);
#if defined(SNX_TRACY)
        clear_text(z, &r, 0, DR_NO_TARGET);
#endif
        if (is_depth) LOG_LIMIT(1, "nvn: a ClearTexture of a depth texture isn't replayed yet\n");
        return;
    }
    if (target_formats_differ(&t, &x->tgt)) new_gen(&x->gen[DS_TARGET_FORMATS]);
    keep(&x->tgt, &t, sizeof t, &x->gen[DS_TARGETS]);
    x->owner = d->ds.owner;
    {
        DsViewports v;
        memcpy(&v, &x->vp, sizeof v); /* every byte, padding too: keep compares them */
        v.scissor_on = 1;
        v.scissor_x[0] = clamp16(r.r.xoffset) | clamp16((i64)r.r.xoffset + r.r.width) << 16;
        v.scissor_y[0] = clamp16(r.r.yoffset) | clamp16((i64)r.r.yoffset + r.r.height) << 16;
        keep(&x->vp, &v, sizeof v, &x->gen[DS_VIEWPORTS]);
    }
    DrawClear c = {0};
    c.color_mask = (u32)r.mask & 15;
    c.scissored = 1;
    memcpy(c.color, r.c, sizeof c.color); /* floats, or the integers of an integer texture */
    i32 depth = r.r.depth > 0 ? r.r.depth : 1;
    for (i32 k = 0; k < depth; k++) {
        c.layer = (u32)(r.r.zoffset + k);
        gpu_clear(x, &c, &d->own);
    }
    SNX_ZONE_VALUE(z, DR_OK);
#if defined(SNX_TRACY)
    clear_text(z, &r, t.color[0].format, DR_OK);
#endif
}

/* a compute dispatch: its grid (or the GPU's words at ind) in bank 0 at 0x200, and the compute stage's state */
/* An Ounce compute program's packed c[0] (nvn_program_c0), as the driver's macro 0xeac writes it into x's bank 0 from
   the tables the binds keep: the buffers in bank 0 from 0x210 and 0x310, the handles in bank 2. A grid the GPU reads
   (indirect) is not in it yet */
static void c0_packed(const NvnDraw* d, DispatchState* x) {
    static const u16 handles[5] = {C2_TEX, C2_SEPTEX, C2_SAMP, C2_IMG, 0}; /* records 11-15; addresses have none */
    const u8* rec = d->c0rec;
    u8 c0[DS_INLINE_BANK0] = {0};
    u32 at = 0x10, size = (u32)rec[18] | (u32)rec[19] << 8;
    snx_st_le32(c0, (size + 15) & ~15u);
    for (u32 k = 0; k < 3; k++) snx_st_le32(c0 + 4 + 4 * k, x->grid[k]);
    for (u32 k = 0; k < NVN_ROOT_TABLES; k++) {
        u32 n = rec[1 + k]; /* a byte: words of the table, within NVN_ROOT_WORDS */
        for (u32 w = 0; w < n && w < NVN_ROOT_WORDS && at + 4 * w + 4 <= sizeof c0; w++)
            memcpy(c0 + at + 4 * w, d->dx.root + 4 * NVN_ROOT_WORDS * k + 4 * w, 4);
        at += (4 * n + 15) & ~15u;
    }
    for (u32 kind = 0; kind < 2; kind++) /* uniform, then storage buffers: {low, high, size, 0} */
        for (u32 i = 0; i < (rec[9 + kind] & 0x3fu) && i < 16 && at + 16 <= sizeof c0; i++, at += 16)
            memcpy(c0 + at, d->dx.bank0 + (kind ? 0x310 : 0x210) + 16 * i, 12);
    for (u32 l = 0; l < 5; l++) {
        u32 n = rec[11 + l];
        if (l == 4 && n) LOG_LIMIT(1, "nvn: a compute program's c[0] has %u addresses, which the runtime gives as 0\n", n);
        for (u32 i = 0; i < n && at + 8 <= sizeof c0; i++, at += 8)
            if (handles[l] && handles[l] + 8 * i + 4 <= DS_INLINE_BANK2)
                memcpy(c0 + at, d->dx.bank2 + handles[l] + 8 * i, 4);
    }
    memcpy(x->bank0, c0, sizeof c0);
}
int nvn_draw_c0_layout(const NvnDraw* d, u32 at[NVN_C0_LISTS], u32 count[NVN_C0_LISTS]) {
    const u8* rec = d->c0rec;
    u32 a = 0x10;
    if (!g_shader_sm86 || rec[0] != 1) return 0;
    for (u32 k = 0; k < NVN_ROOT_TABLES; k++) a += (4 * (u32)rec[1 + k] + 15) & ~15u;
    for (u32 l = 0; l < NVN_C0_LISTS; l++) {
        u32 n = l < 2 ? rec[9 + l] & 0x3fu : rec[9 + l];
        if (l < 2 && n > 16) n = 16;
        at[l] = a;
        count[l] = n;
        a += n * (l < 2 ? 16 : 8);
    }
    return 1;
}
/* the record's grid into the queue's state: DR_OK, or why the record dispatches nothing (its words in g either way) */
static u32 dispatch_grid(NvnDraw* d, u64 payload, u32 g[3]) {
    const NvnPDispatch* r = NVN_OBJ(const NvnPDispatch, payload);
    g[0] = (u32)r->x, g[1] = (u32)r->y, g[2] = (u32)r->z;
    if (!d->dx.code) return DR_NO_PROGRAM;
    if (!g_renderer->dispatch) return DR_NO_RENDERER;
    if (!r->ind && (!g[0] || !g[1] || !g[2])) return DR_EMPTY;
    /* DispatchComputeIndirect's grid stays in guest memory, which the GPU reads (DispatchState.indirect) */
    d->dx.indirect = r->ind;
    if (!r->ind) {
        memcpy(d->dx.grid, g, sizeof d->dx.grid);
        snx_st_le32(d->dx.bank0 + 0x200, g[0]);
        snx_st_le32(d->dx.bank0 + 0x204, g[1]);
        snx_st_le32(d->dx.bank0 + 0x208, g[2]);
    }
    return DR_OK;
}
int nvn_draw_dispatch_state(NvnDraw* d, u64 payload, DispatchState* x) {
    u32 g[3];
    if (dispatch_grid(d, payload, g) != DR_OK) return 0;
    *x = d->dx;
    if (g_shader_sm86 && d->c0rec[0] == 1) c0_packed(d, x);
    return 1;
}
static void dispatch(NvnDraw* d, u64 payload) {
    SNX_ZONE(z, "nvn dispatch");
    u32 g[3];
    const u32 why = dispatch_grid(d, payload, g);
#if defined(SNX_TRACY)
    dispatch_text(z, NVN_OBJ(const NvnPDispatch, payload), g, why);
#endif
    SNX_ZONE_VALUE(z, why);
    if (why) return;
    if (g_shader_sm86 && d->c0rec[0] == 1) {
        DispatchState x = d->dx;
        c0_packed(d, &x);
        gpu_dispatch(&x);
        return;
    }
    gpu_dispatch(&d->dx);
}

/* DrawTexture: the 3D engine's DRAW_TEXTURE as the game's driver writes it, in its fixed point: the destination's
   corner and size in 1/256 pixel steps, the source's corner the same, and the source's texels per destination pixel
   in 32.32. An empty destination draws nothing */
static double draw_texture_fixed(f32 v) { return floor((double)v * 256.0 + 0.5) / 256.0; }
static void draw_texture(NvnDraw* d, u64 payload) {
    SNX_ZONE(z, "nvn draw texture");
    NvnPDrawTexture r;
    memcpy(&r, GP(payload), sizeof r);
    double x0 = draw_texture_fixed(r.dst[0]), y0 = draw_texture_fixed(r.dst[1]);
    double x1 = draw_texture_fixed(r.dst[2]), y1 = draw_texture_fixed(r.dst[3]);
    u32 why = DR_OK;
    if (x0 == x1 || y0 == y1) {
        why = DR_EMPTY;
        goto done;
    }
    if (d->render_off) {
        why = DR_RENDER_OFF;
        goto done;
    }
    if (!g_renderer->draw_texture) {
        why = DR_NO_RENDERER;
        goto done;
    }
    DrawTexture t = {0};
    t.handle = (u32)r.handle; /* the texture's index in bits 0-19, its sampler's in 20-31 */
    t.x0 = (float)x0;
    t.y0 = (float)y0;
    t.w = (float)(x1 - x0);
    t.h = (float)(y1 - y0);
    t.du = floor((double)(r.src[2] - r.src[0]) / (x1 - x0) * 4294967296.0 + 0.5) / 4294967296.0;
    t.dv = floor((double)(r.src[3] - r.src[1]) / (y1 - y0) * 4294967296.0 + 0.5) / 4294967296.0;
    t.sx0 = (float)draw_texture_fixed(r.src[0]);
    t.sy0 = (float)draw_texture_fixed(r.src[1]);
    draw_fixed_state(d, &t.state);
    t.state.state_flags = 0;
    t.state.subpixel_bias_x = t.state.subpixel_bias_y = 0;
    t.owner.pred = d->own.pred;
    sync(d, 0, 0);
    gpu_draw_texture(&d->ds, &t);
done:
    SNX_ZONE_VALUE(z, why);
#if defined(SNX_TRACY)
    SNX_ZONE_TEXT(z, "2d quad=%g x %g h=%llu %s", x1 - x0, y1 - y0, (unsigned long long)r.handle, skip_reason(why));
#endif
}
/* The bound shading rate image given to the renderer again, with the palettes: an id for the draws after it */
static void rate_update(NvnDraw* d, int new_image) {
    d->rate_in.new_image = new_image;
    d->rate = d->rate_in.addr ? gpu_shading_rate(&d->rate_in) : 0;
}
/* OP_RATE_IMAGE: the texture's header (TIC), as a texture pool would hold it, which the renderer looks up as a draw's
   texture: the texels the GPU wrote last, wherever the renderer keeps them. 0 with none bound */
static void rate_image(NvnDraw* d, u64 payload) {
    NvnPRateImage r;
    memcpy(&r, GP(payload), sizeof r);
    d->rate_in.addr = 0;
    NvnTexture t = {0}; /* past the snapshot's bytes */
    if (r.tex) memcpy(&t, GP(r.tex), NVN_TEX_SNAP);
    if (r.tex && nvn_tic_encode(&t, r.has_view ? &r.view : NULL, 0, g_nvn.loader.api, d->rate_in.tic)) {
        d->rate_in.addr = t.gpu;
        LOG_LIMIT(2, "nvn: a shading rate image of %ux%u texels, format %#x, at %llx\n", t.d.width, t.d.height,
                  t.d.format, (unsigned long long)t.gpu);
    } else if (r.tex)
        LOG_LIMIT(1, "nvn: a shading rate image whose texture has no texture header: each pixel is shaded\n");
    rate_update(d, 1);
}
int nvn_draw_record(NvnDraw* d, u32 op, u64 payload, u32 size) {
    switch (op) {
        case OP_RATE_IMAGE: rate_image(d, payload); return 1;
        case OP_RATE_PALETTE: {
            const NvnPRatePalette* r = NVN_OBJ(const NvnPRatePalette, payload);
            if (d->rate_in.palette[r->viewport & 15] == r->rates) return 1;
            d->rate_in.palette[r->viewport & 15] = r->rates;
            if (d->rate_in.addr) rate_update(d, 0);
            return 1;
        }
        case OP_RATE_MODE: return 1;
        case OP_SET_RT: set_targets(d, payload); return 1;
        case OP_DISCARD:
            if (size >= sizeof(NvnPDiscard)) discard_targets(d, NVN_OBJ(const NvnPDiscard, payload)->targets);
            return 1;
        case OP_CLEAR_COLOR: {
            NvnPClearColor r;
            memcpy(&r, GP(payload), sizeof r);
            DrawClear c = {0};
            c.color_mask = (u32)r.mask & 15;
            c.slot = (u32)r.index;
            memcpy(c.color, r.rgba, sizeof c.color);
            clear_scissor(d, &c);
            if (c.color_mask && !d->render_off && g_renderer->clear) gpu_clear(&d->ds, &c, &d->own);
            return 1;
        }
        case OP_CLEAR_DS: {
            NvnPClearDS r;
            memcpy(&r, GP(payload), sizeof r);
            DrawClear c = {0};
            c.aspects = (r.depth_mask ? 1u : 0) | ((r.stencil_mask & 0xff) ? 2u : 0);
            c.stencil_preserve = ~(u32)r.stencil_mask & 0xff;
            c.depth = r.depth;
            c.stencil = (u32)r.stencil;
            clear_scissor(d, &c);
            if (c.aspects && !d->render_off && g_renderer->clear) gpu_clear(&d->ds, &c, &d->own);
            return 1;
        }
        case OP_VIEWPORTS: {
            i32 first = NVN_OBJ(const NvnPViewports, payload)->first, n = NVN_OBJ(const NvnPViewports, payload)->count;
            if (first < 0 || first >= DS_VIEWPORTS_MAX || n <= 0 || n > DS_VIEWPORTS_MAX - first) return 1;
            for (i32 i = 0; i < n; i++)
                if (replace_bytes(d->vp[first + i], GP(payload + offsetof(NvnPViewports, v) + 24 * (u64)i), 16))
                    viewports_dirty(d, (u32)(first + i), 1);
            return 1;
        }
        case OP_SCISSOR:
            if (replace_bytes(d->scissor[0], GP(payload), sizeof d->scissor[0])) viewports_dirty(d, 0, 1);
            return 1;
        case OP_DEPTH_RANGE:
            if (replace_bytes(d->depth[0], GP(payload), sizeof d->depth[0])) viewports_dirty(d, 0, 1);
            return 1;
        case OP_SCISSORS: {
            const NvnPScissors* r = NVN_OBJ(const NvnPScissors, payload);
            if (r->first < 0 || r->first >= DS_VIEWPORTS_MAX || r->count <= 0 || r->count > DS_VIEWPORTS_MAX - r->first)
                return 1;
            if (replace_bytes(d->scissor[r->first], r->rect, (size_t)r->count * sizeof r->rect[0]))
                viewports_dirty(d, (u32)r->first, (u32)r->count);
            return 1;
        }
        case OP_DEPTH_RANGES: {
            const NvnPDepthRanges* r = NVN_OBJ(const NvnPDepthRanges, payload);
            if (r->first < 0 || r->first >= DS_VIEWPORTS_MAX || r->count <= 0 || r->count > DS_VIEWPORTS_MAX - r->first)
                return 1;
            if (replace_bytes(d->depth[r->first], r->range, (size_t)r->count * sizeof r->range[0]))
                viewports_dirty(d, (u32)r->first, (u32)r->count);
            return 1;
        }
        case OP_VP_SWIZZLE: {
            const NvnPVpSwizzle* r = NVN_OBJ(const NvnPVpSwizzle, payload);
            if (r->first < 0 || r->first >= DS_VIEWPORTS_MAX || r->count <= 0 || r->count > DS_VIEWPORTS_MAX - r->first)
                return 1;
            if (replace_bytes(d->swizzle[r->first], r->sw, (size_t)r->count * sizeof r->sw[0]))
                viewports_dirty(d, (u32)r->first, (u32)r->count);
            return 1;
        }
        case OP_STENCIL: {
            const NvnPStencil* r = NVN_OBJ(const NvnPStencil, payload);
            int f;
            for (f = 0; f < 2; f++) {
                if (!((u32)r->face >> f & 1)) continue; /* NVN_FACE_FRONT 1, BACK 2 */
                if (r->which == 0) d->svalue[f] = (u32)r->value_mask & 0xff;
                if (r->which == 1) d->smask[f] = (u32)r->mask & 0xff;
                if (r->which == 2) d->sref[f] = (u32)r->ref & 0xff;
            }
            d->dirty |= D_DYNAMIC;
            return 1;
        }
        case OP_BLEND_COLOR: memcpy(d->blend_color, GP(payload), 16), d->dirty |= D_DYNAMIC; return 1;
        case OP_POLY_OFFSET: memcpy(d->bias, GP(payload), 12), d->dirty |= D_DYNAMIC; return 1;
        case OP_RAST_DISCARD:
            d->discard = NVN_OBJ(const NvnPRastDiscard, payload)->on != 0, d->dirty |= D_DYNAMIC;
            return 1;
        case OP_DEPTH_CLAMP:
            d->depth_clamp = NVN_OBJ(const NvnPDepthClamp, payload)->on != 0, d->dirty |= D_RASTER;
            return 1;
        case OP_SAMPLE_MASK:
            d->sample_off = ~(u32)NVN_OBJ(const NvnPSampleMask, payload)->mask, d->dirty |= D_RASTER;
            return 1;
        case OP_PATCH_SIZE: d->patch_size = gr32(payload), d->dirty |= D_RASTER; return 1;
        case OP_SET_STATE: {
            const NvnPSetState* r = NVN_OBJ(const NvnPSetState, payload);
            if (size < offsetof(NvnPSetState, value)) return 1;
            u32 count = r->kind == NVN_SET_COVERAGE_TABLE                                  ? (r->enable ? 16 : 0)
                        : r->kind == NVN_SET_DEPTH_BOUNDS || r->kind == NVN_SET_TESS_INNER ? 2
                        : r->kind == NVN_SET_TESS_OUTER                                    ? 4
                                                                                           : 1;
            if (size < offsetof(NvnPSetState, value) + count * sizeof r->value[0]) return 1;
            switch (r->kind) {
                case NVN_SET_ALPHA_REF:
                    if (memcmp(&d->alpha_ref, r->value, sizeof d->alpha_ref)) {
                        memcpy(&d->alpha_ref, r->value, sizeof d->alpha_ref);
                        d->dirty |= D_DYNAMIC;
                    }
                    break;
                case NVN_SET_DEPTH_BOUNDS:
                    if (r->enable) {
                        memcpy(d->depth_bounds, r->value, sizeof d->depth_bounds);
                        d->fixed_flags |= DS_DRAW_DEPTH_BOUNDS;
                    } else
                        d->fixed_flags &= ~DS_DRAW_DEPTH_BOUNDS;
                    break;
                case NVN_SET_POINT_SIZE:
                    d->point_size = r->value[0];
                    d->fixed_flags |= DS_DRAW_POINT_SIZE;
                    break;
                case NVN_SET_TESS_INNER:
                    memcpy(d->tess_levels + 4, r->value, 2 * sizeof r->value[0]);
                    d->fixed_flags |= DS_DRAW_TESS_LEVELS;
                    break;
                case NVN_SET_TESS_OUTER:
                    memcpy(d->tess_levels, r->value, 4 * sizeof r->value[0]);
                    d->fixed_flags |= DS_DRAW_TESS_LEVELS;
                    break;
                case NVN_SET_COVERAGE_TABLE:
                    d->coverage_table_enable = r->enable != 0;
                    if (r->enable)
                        for (u32 i = 0; i < 16; i++) {
                            float value = r->value[i];
                            d->coverage_table[i] = !(value > 0) ? 0 : value >= 1 ? 16 : (u8)(value * 16 + 0.5f);
                        }
                    break;
            }
            return 1;
        }
        case OP_PRIM_RESTART:
            d->restart = NVN_OBJ(const NvnPPrimRestart, payload)->on != 0;
            d->restart_index = NVN_OBJ(const NvnPPrimRestart, payload)->index;
            return 1;
        case OP_BIND_PROGRAM: bind_program(d, payload, size); return 1;
        case OP_BIND_STATE: bind_state(d, payload); return 1;
        case OP_BIND_VATTR: {
            const NvnPBindVAttr* r = NVN_OBJ(const NvnPBindVAttr, payload);
            u32 count = r->count > 0 && r->count <= NVN_VATTRS ? (u32)r->count : 0;
            int changed = replace_bytes(d->attr, r->st, sizeof d->attr[0] * count);
            if (d->nattr != count || changed) d->dirty |= D_VFORMAT;
            d->nattr = count;
            return 1;
        }
        case OP_BIND_VSTREAM: {
            const NvnPBindVStream* r = NVN_OBJ(const NvnPBindVStream, payload);
            u32 count = r->count > 0 && r->count <= 16 ? (u32)r->count : 0;
            int changed = replace_bytes(d->stream, r->st, sizeof d->stream[0] * count);
            if (d->nstream != count || changed) d->dirty |= D_VFORMAT;
            d->nstream = count;
            return 1;
        }
        case OP_BIND_VBUF: {
            const NvnPBindVBuf* r = NVN_OBJ(const NvnPBindVBuf, payload);
            if (r->first < 0 || r->first >= 16 || r->count <= 0) return 1;
            u32 count = r->count > 16 - r->first ? (u32)(16 - r->first) : (u32)r->count;
            if (replace_bytes(&d->vbuf[r->first], r->r, sizeof r->r[0] * count)) d->dirty |= D_VBUF;
            return 1;
        }
        case OP_BIND_UBO:
        case OP_BIND_SSBO: bind_buffer(d, op, NVN_OBJ(const NvnPBindBuf, payload)); return 1;
        case OP_BIND_BUFS: { /* deferred: the ranges where they are now, as the GPU reads them when it runs this */
            const NvnPBindBufs* r = NVN_OBJ(const NvnPBindBufs, payload);
            i32 i;
            for (i = 0; i < r->count && i < 16; i++) {
                NvnPBindBuf b;
                b.stage = r->stage;
                b.index = r->first + i;
                b.address = gr64(r->src + 16 * (u64)i);
                b.size = gr64(r->src + 16 * (u64)i + 8);
                bind_buffer(d, (u32)r->op, &b);
            }
            return 1;
        }
        case OP_LINE_WIDTH: memcpy(&d->line_width, GP(payload), 4), d->dirty |= D_DYNAMIC; return 1;
        case OP_PROVOKING:
            d->provoking_last = NVN_OBJ(const NvnPProvoking, payload)->mode == 1, d->dirty |= D_RASTER;
            return 1;
        case OP_CONSERVATIVE: {
            const NvnPConservative* r = NVN_OBJ(const NvnPConservative, payload);
            if (size < sizeof *r) return 1;
            if (r->which == 2) {
                if ((u32)r->on <= 8 && (u32)r->dilate <= 8) {
                    d->subpixel_bias_x = (u8)r->on;
                    d->subpixel_bias_y = (u8)r->dilate;
                }
                return 1;
            }
            if (r->which == 1)
                d->dilate = (u8)r->dilate;
            else if (!r->which)
                d->conservative = r->on != 0;
            else return 1;
            d->dirty |= D_RASTER;
            return 1;
        }
        case OP_DRAW_TEXTURE: draw_texture(d, payload); return 1;
        case OP_BIND_TEX:
        case OP_BIND_SAMP:
        case OP_BIND_IMG: bind_handles(d, op, payload); return 1;
        case OP_BIND_TEX1: {
            const NvnPBindTex1* r = NVN_OBJ(const NvnPBindTex1, payload);
            int s = gfx_stage(r->stage);
            u8* bank2 = r->stage == NVN_SHADER_STAGE_COMPUTE ? d->dx.bank2 : s >= 0 ? d->inl.bank2[s] : NULL;
            if (bank2 && r->slot >= 0) put64(d, bank2, DS_INLINE_BANK2, C2_TEX + 8 * (u32)r->slot, r->h);
            return 1;
        }
        case OP_SET_TEX_POOL:
        case OP_SET_SAMP_POOL: {
            const NvnPSetPool* r = NVN_OBJ(const NvnPSetPool, payload);
            u32 max = r->count > 0 ? (u32)r->count - 1 : 0;
            if (op == OP_SET_TEX_POOL)
                d->bind.tex_pool = d->dx.tex_pool = r->descriptors, d->bind.tex_max = d->dx.tex_max = max;
            else
                d->bind.smp_pool = d->dx.smp_pool = r->descriptors, d->bind.smp_max = d->dx.smp_max = max;
            d->dirty |= D_BIND;
            return 1;
        }
        case OP_SUBROUTINES: {
            const NvnPSubroutines* r = NVN_OBJ(const NvnPSubroutines, payload);
            if (size >= offsetof(NvnPSubroutines, values) && r->count >= 0 &&
                (u32)r->count <= (size - offsetof(NvnPSubroutines, values)) / sizeof *r->values &&
                !nvn_subroutine_apply(r->linkage, r->first, r->count, r->values))
                LOG_LIMIT(4, "nvn: invalid subroutine uniform update\n");
            return 1;
        }
        case OP_UPDATE_UB: { /* the bytes land in the buffer in order with the draws around them: the command's own
                                bytes, written into guest memory as the 3D engine's LOAD_CONSTANT_BUFFER writes them */
            const NvnPUpdateUB* r = NVN_OBJ(const NvnPUpdateUB, payload);
            if (r->size && r->size <= (u64)size - sizeof *r) {
                GpuInlineMark m = gpu_inline_begin();
                gmem_write(r->dst, GP(payload + sizeof *r), r->size);
                gpu_inline_end(GPU_INLINE_UB, r->size, m);
            }
            return 1;
        }
        case OP_PUSH_CONSTANTS: { /* into the root table, cut at its end */
            const NvnPPush* r = NVN_OBJ(const NvnPPush, payload);
            u32 bytes = 4 * (r->words + 1u), at = r->offset & ~3u, room = 4 * NVN_ROOT_WORDS - at;
            if (sizeof *r + (u64)bytes > (u64)size) return 1;
            u8* to = (r->compute ? d->dx.root : d->inl.root) + 4 * NVN_ROOT_WORDS * r->table + at;
            memcpy(to, GP(payload + sizeof *r), bytes < room ? bytes : room);
            if (!r->compute) inl_wrote(d, to, bytes < room ? bytes : room);
            return 1;
        }
        case OP_BARRIER: {
            i32 bits;
            memcpy(&bits, GP(payload), 4);
            if (!g_renderer->method_barrier) return 1;
            if (g_settings.nvn_storage_ordering) {
                if (bits & (NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_ORDER_FRAGMENTS_BIT |
                            NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT | NVN_BARRIER_ORDER_INDIRECT_DATA_BIT))
                    gpu_method_barrier(6);
                else if (bits & NVN_BARRIER_INVALIDATE_SHADER_BIT)
                    gpu_method_barrier(7);
            }
            if (bits & NVN_BARRIER_INVALIDATE_SHADER_BIT) gpu_method_barrier(5);
            if (bits & (NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT))
                gpu_method_barrier(0);
            return 1;
        }
        case OP_CLEAR_TEX: clear_texture(d, payload); return 1;
        case OP_RENDER_COND: render_enable(d, NVN_OBJ(const NvnPRenderCond, payload)); return 1;
        case OP_TF_BIND: {
            const NvnPTfBind* r = NVN_OBJ(const NvnPTfBind, payload);
            if (r->index < 0 || r->index >= 4) return 1;
            d->tf[r->index].address = r->address;
            d->tf[r->index].size = r->size;
            tf_buffers(d);
            return 1;
        }
        case OP_TF_STATE: {
            const NvnPTfState* r = NVN_OBJ(const NvnPTfState, payload);
            i32 what = r->what;
            if (what == 4) {
                if (!r->control || d->render_off) return 1;
                DrawCall dc = {.topology = (u32)r->prim, .count = 1, .instances = 1, .xfb_control = r->control};
                g_nodw_quad = nodw_wanted() && dc.topology == 4 && dc.count == 6; /* NVN_PRIMITIVE_TRIANGLES, two of them */
    draw_fixed_state(d, &dc);
                sync(d, 0, 0);
                gpu_draw(&d->ds, &dc, &d->own);
                return 1;
            }
            if (what < 0 || what > 3) return 1;
            gpu_xfb_control(&d->ds, &d->own, r->control, (u32)what, d->xfb.stride[0]);
            d->tf_on = what == 0 || what == 3;
            if (what == 0) d->own.xfb_reload = 15;
            d->dirty |= D_PROGRAMS;
            return 1;
        }
        case OP_RESET_COUNTER:
            /* samples passed counts the queue's draws from here; the other counters count nothing yet */
            if (gr64(payload) == NVN_COUNTER_TYPE_SAMPLES_PASSED && g_renderer->samples_reset) {
                if (!d->samples && g_renderer->samples_enable) gpu_samples_enable(d->ds.owner, 1);
                gpu_samples_reset(d->ds.owner);
                d->samples = 1;
            }
            return 1;
        case OP_DISPATCH: dispatch(d, payload); return 1;
        case OP_DRAW: draw_arrays(d, payload, size); return 1;
        case OP_DRAW_IDX: draw_elements(d, payload, size); return 1;
        case OP_DRAW_MESH: draw_mesh(d, payload, size); return 1;
    }
    return 0;
}

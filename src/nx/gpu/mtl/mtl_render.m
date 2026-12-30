/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal 3D renderer (Phase 2): coalesced MTLRenderCommandEncoder, TBDR discard -> MTLStoreActionDontCare,
   cached MTLRenderPipelineState / MTLDepthStencilState, clear, draw, and constant/vertex buffer binding. */
#import "nx/gpu/mtl/mtl_internal.h"
#include <stdlib.h>
#include <string.h>
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/gpu/texture/descriptor.h"
#include "nx/gpu/vk/quad_indices.h"
#include "nx/gpu/vk/xfb_stores.h"

#define MTL_PSO_BUCKETS 256u

typedef struct MtlPsoEntry {
    u64 key;
    id<MTLRenderPipelineState> pso;
    int failed;
    struct MtlPsoEntry* next;
} MtlPsoEntry;

/* the raster state that an encoder has, compared as bytes (no padding) */
typedef struct {
    float bias[3]; /* ds_depth_bias's order: constant, clamp, slope */
    u8 cull, cw, clamp, pad;
} MtlRaster;

static MtlPsoEntry* g_pso_buckets[MTL_PSO_BUCKETS];
static MtlPsoEntry* g_pso_fast[1024];
static id<MTLDepthStencilState> g_dss_default;
static id<MTLDepthStencilState> g_dss_cache[32];
typedef struct {
    u64 key;
    id<MTLDepthStencilState> dss;
} MtlStencilDssEntry;
#define MTL_STENCIL_DSS_N 128
static MtlStencilDssEntry g_sdss_cache[MTL_STENCIL_DSS_N];
static u32 g_cur_sref0 = UINT32_MAX, g_cur_sref1 = UINT32_MAX;
static id<MTLBuffer> g_rs_buf;
static id<MTLBuffer> g_smap_buf;
static id<MTLBuffer> g_zero_pc_buf;
static float g_rs_scale = 1.0f;
static id<MTLRenderPipelineState> g_cur_pso;
static id<MTLDepthStencilState> g_cur_dss;
static MTLViewport g_cur_vp;
static MTLScissorRect g_cur_sc;
static int g_cur_vp_valid = 0;
static MtlRaster g_cur_raster;
static int g_cur_raster_valid = 0;
static int g_cur_sc_valid = 0;
static u32 g_cur_vs_rs = UINT32_MAX, g_cur_fs_rs = UINT32_MAX;
static u32 g_cur_vs_pc = UINT32_MAX, g_cur_fs_pc = UINT32_MAX;static __unsafe_unretained id<MTLSamplerState> g_cur_fs_smp[16];
static __unsafe_unretained id<MTLSamplerState> g_cur_vs_smp[16];
static id<MTLTexture> g_cur_fs_tex[64];
static id<MTLTexture> g_cur_vs_tex[64];
static __unsafe_unretained id<MTLBuffer> g_cur_fs_buf[31];
static __unsafe_unretained id<MTLBuffer> g_cur_vs_buf[31];
static size_t g_cur_fs_boff[31];
static size_t g_cur_vs_boff[31];
static MtlTex* g_rp_color_mt[DS_TARGETS_MAX];
typedef struct MtlCbSlotCache {
    u64 addr;
    u32 size;
    u32 frame;
    __unsafe_unretained id<MTLBuffer> buf;
    size_t off;
    const u8* ptr;
} MtlCbSlotCache;
typedef struct MtlVbSlotCache {
    u64 addr;
    u64 size;
    u32 frame;
    __unsafe_unretained id<MTLBuffer> buf;
    size_t off;
} MtlVbSlotCache;
static MtlCbSlotCache g_cb_sc[2][18];
static MTLRenderStages g_rp_writes; /* the stages of the open pass that write guest memory */
static MtlVbSlotCache g_vb_sc[14];
static pthread_mutex_t g_pso_lock = PTHREAD_MUTEX_INITIALIZER;

static MTLCompareFunction mtl_compare_fn(u8 cmp) {
    switch (cmp) {
    case 0: return MTLCompareFunctionNever;
    case 1: return MTLCompareFunctionLess;
    case 2: return MTLCompareFunctionEqual;
    case 3: return MTLCompareFunctionLessEqual;
    case 4: return MTLCompareFunctionGreater;
    case 5: return MTLCompareFunctionNotEqual;
    case 6: return MTLCompareFunctionGreaterEqual;
    case 7: return MTLCompareFunctionAlways;
    default: return MTLCompareFunctionLessEqual;
    }
}

static MTLStencilOperation mtl_stencil_op(u8 op) {
    switch (op) {
    case DS_STENCIL_KEEP: return MTLStencilOperationKeep;
    case DS_STENCIL_ZERO: return MTLStencilOperationZero;
    case DS_STENCIL_REPLACE: return MTLStencilOperationReplace;
    case DS_STENCIL_INCREMENT_AND_CLAMP: return MTLStencilOperationIncrementClamp;
    case DS_STENCIL_DECREMENT_AND_CLAMP: return MTLStencilOperationDecrementClamp;
    case DS_STENCIL_INVERT: return MTLStencilOperationInvert;
    case DS_STENCIL_INCREMENT_AND_WRAP: return MTLStencilOperationIncrementWrap;
    case DS_STENCIL_DECREMENT_AND_WRAP: return MTLStencilOperationDecrementWrap;
    default: return MTLStencilOperationKeep;
    }
}

static MTLStencilDescriptor* make_stencil_desc(const DsDynamic* dyn, int face_idx) {
    MTLStencilDescriptor* sd = [[MTLStencilDescriptor alloc] init];
    sd.stencilFailureOperation = mtl_stencil_op(dyn->face[face_idx].fail);
    sd.depthFailureOperation = mtl_stencil_op(dyn->face[face_idx].zfail);
    sd.depthStencilPassOperation = mtl_stencil_op(dyn->face[face_idx].pass);
    sd.stencilCompareFunction = mtl_compare_fn(dyn->face[face_idx].cmp);
    sd.readMask = dyn->face[face_idx].cmask & 0xFFu;
    sd.writeMask = dyn->face[face_idx].wmask & 0xFFu;
    return sd;
}

static id<MTLDepthStencilState> get_dss(const DsDynamic* dyn) {
    if (!dyn) return g_dss_default;
    if (!dyn->stencil_test) {
        if (!dyn->depth_test) return g_dss_cache[0] ? g_dss_cache[0] : g_dss_default;
        u32 idx = ((u32)(dyn->depth_write ? 1 : 0) << 4) | ((u32)(dyn->depth_cmp & 7u) << 1) | 1u;
        if (idx >= 32) return g_dss_default;
        if (g_dss_cache[idx]) return g_dss_cache[idx];
        MTLDepthStencilDescriptor* dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = mtl_compare_fn(dyn->depth_cmp);
        dsd.depthWriteEnabled = dyn->depth_write ? YES : NO;
        g_dss_cache[idx] = [g_mtl.device newDepthStencilStateWithDescriptor:dsd];
        return g_dss_cache[idx] ? g_dss_cache[idx] : g_dss_default;
    }
    u64 f0 = ((u64)(dyn->face[0].fail & 7u)) | ((u64)(dyn->face[0].zfail & 7u) << 3) |
             ((u64)(dyn->face[0].pass & 7u) << 6) | ((u64)(dyn->face[0].cmp & 7u) << 9) |
             ((u64)(dyn->face[0].cmask & 0xFFu) << 12) | ((u64)(dyn->face[0].wmask & 0xFFu) << 20);
    u64 f1 = ((u64)(dyn->face[1].fail & 7u)) | ((u64)(dyn->face[1].zfail & 7u) << 3) |
             ((u64)(dyn->face[1].pass & 7u) << 6) | ((u64)(dyn->face[1].cmp & 7u) << 9) |
             ((u64)(dyn->face[1].cmask & 0xFFu) << 12) | ((u64)(dyn->face[1].wmask & 0xFFu) << 20);
    u64 key = ((u64)(dyn->depth_test ? 1 : 0)) | ((u64)(dyn->depth_write ? 1 : 0) << 1) |
              ((u64)(dyn->depth_cmp & 7u) << 2) | (1ull << 5) | (f0 << 6) ^ (f1 << 34);
    u32 slot = (u32)((key ^ (key >> 17) ^ (key >> 33)) & (MTL_STENCIL_DSS_N - 1u));
    for (u32 p = 0; p < 8u; p++) {
        u32 idx = (slot + p) & (MTL_STENCIL_DSS_N - 1u);
        if (g_sdss_cache[idx].dss && g_sdss_cache[idx].key == key) return g_sdss_cache[idx].dss;
        if (!g_sdss_cache[idx].dss) {
            slot = idx;
            break;
        }
    }
    MTLDepthStencilDescriptor* dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = dyn->depth_test ? mtl_compare_fn(dyn->depth_cmp) : MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = (dyn->depth_test && dyn->depth_write) ? YES : NO;
    dsd.frontFaceStencil = make_stencil_desc(dyn, 0);
    dsd.backFaceStencil = make_stencil_desc(dyn, 1);
    id<MTLDepthStencilState> dss = [g_mtl.device newDepthStencilStateWithDescriptor:dsd];
    if (dss) {
        g_sdss_cache[slot].key = key;
        g_sdss_cache[slot].dss = dss;
        return dss;
    }
    return g_dss_default;
}

/* The samples-passed counters (renderer.h samples_reset). Metal counts into a slot of a buffer that the pass names, and
   a slot counts once in a pass. So an owner's count is the sum of the slots that its draws used since its reset: one
   for each pass, and a new one after a report. The slots go around: the ring is longer than the passes in flight. */
enum { MTL_VIS_SLOTS = 8192, MTL_VIS_LIST = 512, MTL_VIS_OWNERS = 8 };
typedef struct {
    u32 owner;
    u8 used, on, counting, overflow;
    u32 count;
    u32 slots[MTL_VIS_LIST];
} MtlSamples;
static MtlSamples g_samples[MTL_VIS_OWNERS];
static id<MTLBuffer> g_vis_buf;
static u32 g_vis_next;
static const MtlSamples* g_vis_cur; /* whose slot the encoder counts into, NULL for none */

static MtlSamples* samples_of(u32 owner) {
    for (u32 i = 0; i < MTL_VIS_OWNERS; i++)
        if (g_samples[i].used && g_samples[i].owner == owner) return &g_samples[i];
    for (u32 i = 0; i < MTL_VIS_OWNERS; i++)
        if (!g_samples[i].used) {
            g_samples[i].used = 1;
            g_samples[i].owner = owner;
            return &g_samples[i];
        }
    LOG_LIMIT(1, "mtl: more than %d owners count samples: the others report a made-up count\n", MTL_VIS_OWNERS);
    return NULL;
}
void mtl_samples_reset(u32 owner) {
    pthread_mutex_lock(&g_mtl.lock);
    MtlSamples* s = samples_of(owner);
    if (s) {
        s->counting = 1;
        s->overflow = 0;
        s->count = 0;
        if (g_vis_cur == s) g_vis_cur = NULL;
    }
    pthread_mutex_unlock(&g_mtl.lock);
}
void mtl_samples_enable(u32 owner, int on) {
    pthread_mutex_lock(&g_mtl.lock);
    MtlSamples* s = samples_of(owner);
    if (s) s->on = on != 0;
    pthread_mutex_unlock(&g_mtl.lock);
}
/* A copy of the slots of the owner's count so far, for the caller to free, or NULL when there is no count to give.
   The caller holds g_mtl.lock. */
u32* mtl_samples_take(u32 owner, u32* count) {
    MtlSamples* s = samples_of(owner);
    if (!s || !s->counting || s->overflow || !g_vis_buf) return NULL;
    u32* out = (u32*)malloc((s->count ? s->count : 1u) * sizeof *out);
    if (!out) return NULL;
    memcpy(out, s->slots, s->count * sizeof *out);
    *count = s->count;
    if (g_vis_cur == s) g_vis_cur = NULL; /* later draws are not in this report */
    return out;
}
/* the sum of the slots, whose passes the GPU finished */
u64 mtl_samples_sum(const u32* slots, u32 count) {
    const u8* at = (const u8*)g_vis_buf.contents;
    u64 sum = 0;
    for (u32 i = 0; i < count; i++) {
        u64 v;
        memcpy(&v, at + (size_t)slots[i] * 8u, 8);
        sum += v;
    }
    return sum;
}
static void set_samples(id<MTLRenderCommandEncoder> enc, u32 owner) {
    MtlSamples* s = NULL;
    for (u32 i = 0; i < MTL_VIS_OWNERS; i++)
        if (g_samples[i].used && g_samples[i].owner == owner && g_samples[i].on && g_samples[i].counting)
            s = &g_samples[i];
    if (s && s->overflow) s = NULL;
    if (s && s == g_vis_cur) return;
    if (s && s->count == MTL_VIS_LIST) {
        s->overflow = 1; /* no report came for many passes: the next one is made up, until a reset */
        s = NULL;
    }
    if (!s) {
        [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        g_vis_cur = NULL;
        return;
    }
    const u32 slot = g_vis_next++ % MTL_VIS_SLOTS;
    s->slots[s->count++] = slot;
    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:(NSUInteger)slot * 8u];
    g_vis_cur = s;
}

int mtl_render_init(void) {
    pthread_mutex_lock(&g_pso_lock);
    memset(g_pso_buckets, 0, sizeof g_pso_buckets);
    pthread_mutex_unlock(&g_pso_lock);
    @autoreleasepool {
        MTLDepthStencilDescriptor* dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
        dsd.depthWriteEnabled = YES;
        g_dss_default = [g_mtl.device newDepthStencilStateWithDescriptor:dsd];
        g_vis_buf = [g_mtl.device newBufferWithLength:MTL_VIS_SLOTS * 8u options:MTLResourceStorageModeShared];

        MTLDepthStencilDescriptor* off_dsd = [[MTLDepthStencilDescriptor alloc] init];
        off_dsd.depthCompareFunction = MTLCompareFunctionAlways;
        off_dsd.depthWriteEnabled = NO;
        g_dss_cache[0] = [g_mtl.device newDepthStencilStateWithDescriptor:off_dsd];

        float rs = g_settings.resolution_scale;
        if (rs < 0.25f || rs > 4.0f) rs = 1.0f;
        g_rs_scale = rs;
        const float rs_init[4] = { 1.0f / rs, 1.0f / rs, rs, 0.0f };
        g_rs_buf = [g_mtl.device newBufferWithBytes:rs_init length:sizeof rs_init options:MTLResourceStorageModeShared];
        float zpc[64];
        memset(zpc, 0, sizeof zpc);
        zpc[3] = 1.0f; /* constant vertex attribute default: (0, 0, 0, 1) */
        g_zero_pc_buf = [g_mtl.device newBufferWithBytes:zpc length:sizeof zpc options:MTLResourceStorageModeShared];
        u32 smap[32];
        for (int i = 0; i < 16; i++) smap[i] = 0xFFFFFFFFu;
        for (int i = 16; i < 32; i++) smap[i] = 0u;
        g_smap_buf = [g_mtl.device newBufferWithBytes:smap length:sizeof smap options:MTLResourceStorageModeShared];
    }
    return 1;
}

void mtl_render_shutdown(void) {
    mtl_render_end();
    pthread_mutex_lock(&g_pso_lock);
    for (u32 i = 0; i < MTL_PSO_BUCKETS; i++) {
        MtlPsoEntry* e = g_pso_buckets[i];
        while (e) {
            MtlPsoEntry* n = e->next;
            e->pso = nil;
            free(e);
            e = n;
        }
        g_pso_buckets[i] = NULL;
    }
    pthread_mutex_unlock(&g_pso_lock);
    memset(g_pso_fast, 0, sizeof g_pso_fast);
    g_dss_default = nil;
    g_rs_buf = nil;
    g_smap_buf = nil;
    g_zero_pc_buf = nil;
    for (int i = 0; i < 32; i++) g_dss_cache[i] = nil;
    for (int i = 0; i < MTL_STENCIL_DSS_N; i++) {
        g_sdss_cache[i].key = 0;
        g_sdss_cache[i].dss = nil;
    }
    g_cur_sref0 = UINT32_MAX;
    g_cur_sref1 = UINT32_MAX;
    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < 18; i++) g_cb_sc[s][i] = (MtlCbSlotCache){ 0 };
    }
    for (int i = 0; i < 14; i++) g_vb_sc[i] = (MtlVbSlotCache){ 0 };
}

static MTLBlendOperation mtl_blend_op(u8 op) {
    switch (op) {
    case DS_BLEND_SUBTRACT: return MTLBlendOperationSubtract;
    case DS_BLEND_REVERSE_SUBTRACT: return MTLBlendOperationReverseSubtract;
    case DS_BLEND_MIN: return MTLBlendOperationMin;
    case DS_BLEND_MAX: return MTLBlendOperationMax;
    default: return MTLBlendOperationAdd;
    }
}

static MTLBlendFactor mtl_blend_factor(u8 f) {
    switch (f) {
    case DS_FACTOR_ZERO: return MTLBlendFactorZero;
    case DS_FACTOR_ONE: return MTLBlendFactorOne;
    case DS_FACTOR_SRC_COLOR: return MTLBlendFactorSourceColor;
    case DS_FACTOR_ONE_MINUS_SRC_COLOR: return MTLBlendFactorOneMinusSourceColor;
    case DS_FACTOR_DST_COLOR: return MTLBlendFactorDestinationColor;
    case DS_FACTOR_ONE_MINUS_DST_COLOR: return MTLBlendFactorOneMinusDestinationColor;
    case DS_FACTOR_SRC_ALPHA: return MTLBlendFactorSourceAlpha;
    case DS_FACTOR_ONE_MINUS_SRC_ALPHA: return MTLBlendFactorOneMinusSourceAlpha;
    case DS_FACTOR_DST_ALPHA: return MTLBlendFactorDestinationAlpha;
    case DS_FACTOR_ONE_MINUS_DST_ALPHA: return MTLBlendFactorOneMinusDestinationAlpha;
    case DS_FACTOR_CONSTANT_COLOR: return MTLBlendFactorBlendColor;
    case DS_FACTOR_ONE_MINUS_CONSTANT_COLOR: return MTLBlendFactorOneMinusBlendColor;
    case DS_FACTOR_CONSTANT_ALPHA: return MTLBlendFactorBlendAlpha;
    case DS_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return MTLBlendFactorOneMinusBlendAlpha;
    case DS_FACTOR_SRC_ALPHA_SATURATE: return MTLBlendFactorSourceAlphaSaturated;
    case DS_FACTOR_SRC1_COLOR: return MTLBlendFactorSource1Color;
    case DS_FACTOR_ONE_MINUS_SRC1_COLOR: return MTLBlendFactorOneMinusSource1Color;
    case DS_FACTOR_SRC1_ALPHA: return MTLBlendFactorSource1Alpha;
    case DS_FACTOR_ONE_MINUS_SRC1_ALPHA: return MTLBlendFactorOneMinusSource1Alpha;
    default: return MTLBlendFactorOne;
    }
}

static int g_rp_has_draws = 0;
static u32 g_rp_draws = 0;
/* the game's texture barrier in the open pass. A draw after it that samples a target of the pass sees the draws before
   it only when they are in a pass that ended (their texels are in tile memory until then) */
static int g_rp_barrier = 0;
void mtl_render_texture_barrier(void) { g_rp_barrier = 1; }
static void end_pass_sampled(u64 gva) {
    pthread_mutex_lock(&g_mtl.lock);
    int hit = g_rp_barrier && g_rp_draws && g_mtl.active_rp && gva == g_mtl.rp_depth_gva;
    for (u32 i = 0; i < g_mtl.rp_color_count && g_rp_barrier && g_rp_draws && g_mtl.active_rp; i++)
        hit |= gva == g_mtl.rp_color_gva[i];
    if (hit) mtl_render_end();
    pthread_mutex_unlock(&g_mtl.lock);
}
typedef struct MtlPendingClear {
    int valid;
    DsTargets tgt;
    u32 color_mask;
    float color[DS_TARGETS_MAX][4];
    u32 aspects;
    float depth;
    u32 stencil;
} MtlPendingClear;
static MtlPendingClear g_pclr;

static void reset_pass_caches(void) {
    g_cur_pso = nil;
    g_cur_dss = nil;
    g_cur_sref0 = UINT32_MAX;
    g_cur_sref1 = UINT32_MAX;
    g_cur_vp_valid = 0;
    g_cur_sc_valid = 0;
    g_cur_vs_rs = UINT32_MAX;
    g_cur_fs_rs = UINT32_MAX;
    g_cur_vs_pc = UINT32_MAX;
    g_cur_fs_pc = UINT32_MAX;
    memset(g_cur_fs_smp, 0, sizeof g_cur_fs_smp);
    memset(g_cur_vs_smp, 0, sizeof g_cur_vs_smp);
    for (int i = 0; i < 64; i++) {
        g_cur_fs_tex[i] = nil;
        g_cur_vs_tex[i] = nil;
    }
    memset(g_cur_fs_buf, 0, sizeof g_cur_fs_buf);
    memset(g_cur_vs_buf, 0, sizeof g_cur_vs_buf);
    memset(g_rp_color_mt, 0, sizeof g_rp_color_mt);
    memset(g_mtl.rp_color_gva, 0, sizeof g_mtl.rp_color_gva);
}
static _Atomic u64 g_prof_tex_ns = 0;
static _Atomic u64 g_prof_stage_ns = 0;
static _Atomic u64 g_prof_draw_ns = 0;
static _Atomic u64 g_prof_draws = 0;

static id<MTLRenderCommandEncoder> open_render_pass(const DsTargets* t, const MtlPendingClear* pc, int allow_empty) {
    @autoreleasepool {
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        u32 cnt = t->count > DS_TARGETS_MAX ? DS_TARGETS_MAX : t->count;
        u32 rw = 0, rh = 0, orig_w = 0, orig_h = 0;
        int any_att = 0;

        for (u32 i = 0; i < cnt; i++) {
            if (!t->color[i].gva) continue;
            MtlTex* mt = mtl_tex_get_rt(&t->color[i]);
            if (!mt || !mt->tex) continue;
            rp.colorAttachments[i].texture = mt->tex;
            if (mt->tex.textureType == MTLTextureType3D) rp.renderTargetArrayLength = mt->tex.depth;
            if (pc && ((pc->color_mask >> i) & 1u)) {
                rp.colorAttachments[i].loadAction = MTLLoadActionClear;
                const int ic = mtl_pixel_format_int_class(mt->mtl_fmt);
                if (ic) { /* the clear's words are the integer's bits */
                    double cv[4];
                    for (int k = 0; k < 4; k++) {
                        u32 bits; memcpy(&bits, &pc->color[i][k], 4);
                        cv[k] = ic == 2 ? (double)(int32_t)bits : (double)bits;
                    }
                    rp.colorAttachments[i].clearColor = MTLClearColorMake(cv[0], cv[1], cv[2], cv[3]);
                } else {
                    rp.colorAttachments[i].clearColor = MTLClearColorMake(pc->color[i][0], pc->color[i][1], pc->color[i][2], pc->color[i][3]);
                }
            } else {
                rp.colorAttachments[i].loadAction = mt->discarded ? MTLLoadActionDontCare : MTLLoadActionLoad;
            }
            rp.colorAttachments[i].storeAction = (mt->discarded) ? MTLStoreActionDontCare : MTLStoreActionStore;
            mt->discarded = 0;
            mt->version++;
            g_rp_color_mt[i] = mt;
            if (!rw) { rw = mt->w; rh = mt->h; orig_w = mt->orig_w; orig_h = mt->orig_h; }
            any_att = 1;
        }

        if (t->depth.gva) {
            MtlTex* dt = mtl_tex_get_rt(&t->depth);
            if (dt && dt->tex && dt->is_depth) {
                rp.depthAttachment.texture = dt->tex;
                if (pc && (pc->aspects & 1u)) {
                    float d = pc->depth;
                    if (d < 0.f) d = 0.f;
                    if (d > 1.f) d = 1.f;
                    rp.depthAttachment.loadAction = MTLLoadActionClear;
                    rp.depthAttachment.clearDepth = d;
                } else {
                    rp.depthAttachment.loadAction = dt->discarded ? MTLLoadActionDontCare : MTLLoadActionLoad;
                }
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                if (dt->mtl_fmt == MTLPixelFormatDepth32Float_Stencil8) {
                    rp.stencilAttachment.texture = dt->tex;
                    if (pc && (pc->aspects & 2u)) {
                        rp.stencilAttachment.loadAction = MTLLoadActionClear;
                        rp.stencilAttachment.clearStencil = pc->stencil & 0xFFu;
                    } else {
                        rp.stencilAttachment.loadAction = dt->discarded ? MTLLoadActionDontCare : MTLLoadActionLoad;
                    }
                    rp.stencilAttachment.storeAction = MTLStoreActionStore; /* a later pass can load it */
                }
                dt->discarded = 0;
                dt->version++;
                if (!rw) { rw = dt->w; rh = dt->h; orig_w = dt->orig_w; orig_h = dt->orig_h; }
                any_att = 1;
            }
        }

        if (!any_att) {
            if (!allow_empty) return nil;
            rp.renderTargetWidth = 1;
            rp.renderTargetHeight = 1;
            rw = 1;
            rh = 1;
            orig_w = 1;
            orig_h = 1;
        }
        id<MTLCommandBuffer> cb = mtl_cmd_get();
        rp.visibilityResultBuffer = g_vis_buf;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return nil;
        g_vis_cur = NULL;
        enc.label = @"snx_mtl_rp";
        g_rp_writes = 0;
        g_cur_raster_valid = 0; /* a new encoder has Metal's defaults */

        g_mtl.active_rp = enc;
        g_mtl.rp_color_count = cnt;
        for (u32 i = 0; i < cnt; i++) g_mtl.rp_color_gva[i] = t->color[i].gva;
        g_mtl.rp_depth_gva = t->depth.gva;
        g_mtl.rp_w = rw;
        g_mtl.rp_h = rh;
        g_mtl.rp_orig_w = orig_w ? orig_w : rw;
        g_mtl.rp_orig_h = orig_h ? orig_h : rh;
        g_mtl.rp_discard_mask = 0;
        atomic_fetch_add_explicit(&g_mtl.stat_passes, 1, memory_order_relaxed);
        return enc;
    }
}

static int targets_match_pclr(const DsTargets* t) {
    if (!g_pclr.valid) return 0;
    u32 cnt = t->count > DS_TARGETS_MAX ? DS_TARGETS_MAX : t->count;
    u32 pcnt = g_pclr.tgt.count > DS_TARGETS_MAX ? DS_TARGETS_MAX : g_pclr.tgt.count;
    if (cnt != pcnt) return 0;
    for (u32 i = 0; i < cnt; i++) {
        if (t->color[i].gva != g_pclr.tgt.color[i].gva) return 0;
    }
    if (t->depth.gva != g_pclr.tgt.depth.gva) return 0;
    return 1;
}

static void flush_pending_clear(void) {
    if (!g_pclr.valid) return;
    MtlPendingClear pc = g_pclr;
    g_pclr.valid = 0;
    id<MTLRenderCommandEncoder> enc = open_render_pass(&pc.tgt, &pc, 0);
    if (enc) {
        [enc endEncoding];
        g_mtl.active_rp = nil;
        if (g_mtl.rp_depth_gva) {
            MtlTex* dmt = mtl_tex_find_by_gva(g_mtl.rp_depth_gva, g_mtl.rp_w, g_mtl.rp_h);
            if (!dmt) dmt = mtl_tex_find_by_gva(g_mtl.rp_depth_gva, 0, 0);
            if (dmt) {
                dmt->stencil_dirty = 1;
                if (dmt->stencil_f32_tex) mtl_tex_sync_stencil(dmt);
            }
        }
        g_mtl.rp_color_count = 0;
        g_mtl.rp_depth_gva = 0;
        g_mtl.rp_w = 0;
        g_mtl.rp_h = 0;
        g_mtl.rp_discard_mask = 0;
        g_rp_has_draws = 0;
    }
}

enum { MTL_COMMIT_PASSES = 3 };
void mtl_render_end(void) {
    pthread_mutex_lock(&g_mtl.lock);
    if (g_pclr.valid) flush_pending_clear();
    if (g_mtl.active_rp) {
        g_rp_draws = 0;
        g_rp_barrier = 0;
        [g_mtl.active_rp endEncoding];
        g_mtl.active_rp = nil;
        if (g_mtl.rp_depth_gva) {
            MtlTex* dmt = mtl_tex_find_by_gva(g_mtl.rp_depth_gva, g_mtl.rp_w, g_mtl.rp_h);
            if (!dmt) dmt = mtl_tex_find_by_gva(g_mtl.rp_depth_gva, 0, 0);
            if (dmt) {
                dmt->stencil_dirty = 1;
                if (dmt->stencil_f32_tex) mtl_tex_sync_stencil(dmt);
            }
        }
        g_mtl.rp_color_count = 0;
        g_mtl.rp_depth_gva = 0;
        g_mtl.rp_w = 0;
        g_mtl.rp_h = 0;
        g_mtl.rp_discard_mask = 0;
        g_rp_has_draws = 0;
        reset_pass_caches();
        /* the GPU starts on a frame's first passes while the CPU records the others: a game that waits for the end of
           each frame before it submits the next one waits for both, one after the other, without this */
        static u32 passes;
        if (++passes % MTL_COMMIT_PASSES == 0) mtl_cmd_commit();
    }
    pthread_mutex_unlock(&g_mtl.lock);
}

static int targets_match_active_rp(const DsTargets* t) {
    if (!g_mtl.active_rp) return 0;
    u32 cnt = t->count > DS_TARGETS_MAX ? DS_TARGETS_MAX : t->count;
    if (cnt != g_mtl.rp_color_count) return 0;
    for (u32 i = 0; i < cnt; i++) {
        if (t->color[i].gva != g_mtl.rp_color_gva[i]) return 0;
    }
    if (t->depth.gva != g_mtl.rp_depth_gva) return 0;
    return 1;
}

static id<MTLRenderCommandEncoder> begin_render_pass(const DsTargets* t, const DrawClear* clr, int allow_empty) {
    (void)clr;
    if (g_pclr.valid) {
        if (targets_match_pclr(t)) {
            MtlPendingClear pc = g_pclr;
            g_pclr.valid = 0;
            return open_render_pass(t, &pc, allow_empty);
        }
        flush_pending_clear();
    }
    if (targets_match_active_rp(t)) return g_mtl.active_rp;
    mtl_render_end();
    return open_render_pass(t, NULL, allow_empty);
}

static MTLPrimitiveType mtl_primitive(u32 topo) {
    switch (topo) {
    case 0: return MTLPrimitiveTypePoint;
    case 1: return MTLPrimitiveTypeLine;
    case 3: return MTLPrimitiveTypeLineStrip;
    case 4: return MTLPrimitiveTypeTriangle;
    case 5:
    case 8: return MTLPrimitiveTypeTriangleStrip;
    default: return MTLPrimitiveTypeTriangle;
    }
}

/* The topologies Metal lacks (line loops, fans, quads, quad strips, polygons) and inline indices, as 32-bit indices of
   lines or triangles in out: 0 when the draw needs none. The provoking vertex goes first, where Metal takes it */
static u32 made_indices(const DsState* ds, const DrawCall* dc, u32 topo, u32** out) {
    const int quads = topo == 7 || topo == 8, fan = topo == 6 || topo == 9;
    if (dc->indirect || !dc->count || dc->count > 1u << 24) return 0;
    if (!quads && !fan && topo != 2 && dc->indexed != 3) return 0;
    const u32 n = dc->count, esz = dc->indexed == 3 ? 4 : ds->index.format == 0 ? 1 : ds->index.format == 1 ? 2 : 4;
    const int last = ds->rkey.provoking_last != 0;
    u32* in = malloc((size_t)n * 4);
    u32* o = malloc((size_t)n * 12 + 12);
    u32 m = 0;
    if (!in || !o) goto done;
    if (dc->indexed == 3)
        memcpy(in, dc->inline_indices + dc->first, (size_t)n * 4);
    else if (dc->indexed) {
        u8* raw = (u8*)in + (size_t)n * (4 - esz); /* widened in place, from the front */
        gmem_read(ds->index.addr + (u64)dc->first * esz, raw, (u64)n * esz);
        for (u32 i = 0; i < n; i++) in[i] = esz == 1 ? raw[i] : esz == 2 ? snx_ld_le16(raw + (size_t)i * 2) : in[i];
    } else
        for (u32 i = 0; i < n; i++) in[i] = dc->first + i;
    const int restart = dc->indexed && ds->index.restart;
    if (quads) {
        m = 6 * snx_quad_indices((const u8*)in, 4, n, topo == 8, last, restart, ds->index.restart_index, (u8*)o);
        for (u32 i = 0; last && i + 2 < m; i += 3) {
            const u32 c = o[i + 2];
            o[i + 2] = o[i + 1], o[i + 1] = o[i], o[i] = c;
        }
    } else if (!fan && topo != 2) {
        memcpy(o, in, (size_t)n * 4); /* inline indices of a topology Metal has: its restart index is all ones too */
        m = n;
    } else
        for (u32 a = 0, e; a < n; a = e + 1) {
            for (e = a; e < n && !(restart && in[e] == ds->index.restart_index); e++) {}
            if (fan)
                for (u32 i = a + 1; i + 1 < e; i++) {
                    const u32 t[3] = {in[a], in[i], in[i + 1]};
                    for (u32 k = 0; k < 3; k++) o[m++] = t[(k + (last ? 2 : 1)) % 3];
                }
            else if (e - a > 1)
                for (u32 i = a; i < e; i++) o[m++] = in[i], o[m++] = in[i + 1 < e ? i + 1 : a];
        }
done:
    free(in);
    if (!m) {
        free(o);
        o = NULL;
    }
    *out = o;
    return m;
}

static MTLVertexFormat mtl_vertex_format(u32 size, u32 ty, int bgra) {
#define BY(sn, un, si, ui, fl) \
    (ty == 1 ? sn : ty == 2 ? un : ty == 3 ? si : ty == 4 ? ui : fl)
    switch (size) {
    case 0x01: return BY(MTLVertexFormatInvalid, MTLVertexFormatInvalid, MTLVertexFormatInt4, MTLVertexFormatUInt4, MTLVertexFormatFloat4);
    case 0x02: return BY(MTLVertexFormatInvalid, MTLVertexFormatInvalid, MTLVertexFormatInt3, MTLVertexFormatUInt3, MTLVertexFormatFloat3);
    case 0x04: return BY(MTLVertexFormatInvalid, MTLVertexFormatInvalid, MTLVertexFormatInt2, MTLVertexFormatUInt2, MTLVertexFormatFloat2);
    case 0x12: return BY(MTLVertexFormatInvalid, MTLVertexFormatInvalid, MTLVertexFormatInt, MTLVertexFormatUInt, MTLVertexFormatFloat);
    case 0x03: return BY(MTLVertexFormatShort4Normalized, MTLVertexFormatUShort4Normalized, MTLVertexFormatShort4, MTLVertexFormatUShort4, MTLVertexFormatHalf4);
    case 0x05: return BY(MTLVertexFormatShort3Normalized, MTLVertexFormatUShort3Normalized, MTLVertexFormatShort3, MTLVertexFormatUShort3, MTLVertexFormatHalf3);
    case 0x0F: return BY(MTLVertexFormatShort2Normalized, MTLVertexFormatUShort2Normalized, MTLVertexFormatShort2, MTLVertexFormatUShort2, MTLVertexFormatHalf2);
    case 0x1B: return BY(MTLVertexFormatShortNormalized, MTLVertexFormatUShortNormalized, MTLVertexFormatShort, MTLVertexFormatUShort, MTLVertexFormatHalf);
    case 0x0A:
        if (bgra && (ty == 2 || ty == 7)) return MTLVertexFormatUChar4Normalized_BGRA;
        return BY(MTLVertexFormatChar4Normalized, MTLVertexFormatUChar4Normalized, MTLVertexFormatChar4, MTLVertexFormatUChar4, MTLVertexFormatUChar4Normalized);
    case 0x13: return BY(MTLVertexFormatChar3Normalized, MTLVertexFormatUChar3Normalized, MTLVertexFormatChar3, MTLVertexFormatUChar3, MTLVertexFormatUChar3Normalized);
    case 0x18: return BY(MTLVertexFormatChar2Normalized, MTLVertexFormatUChar2Normalized, MTLVertexFormatChar2, MTLVertexFormatUChar2, MTLVertexFormatUChar2Normalized);
    case 0x1D: return BY(MTLVertexFormatCharNormalized, MTLVertexFormatUCharNormalized, MTLVertexFormatChar, MTLVertexFormatUChar, MTLVertexFormatUCharNormalized);
    case 0x30:
        if (ty == 1) return MTLVertexFormatInt1010102Normalized;
        if (ty == 2 || ty == 7) return MTLVertexFormatUInt1010102Normalized;
        return MTLVertexFormatUInt1010102Normalized;
    case 0x31:
        if (@available(macOS 14.0, iOS 17.0, *)) return MTLVertexFormatFloatRG11B10;
        return MTLVertexFormatFloat4;
    default: return MTLVertexFormatFloat4;
    }
#undef BY
}

#define MTL_VB_BASE 16u

static id<MTLRenderPipelineState> get_pso(MtlShader* vs, MtlShader* fs, const DsTargets* t, const DsBlend* b,
                                          const DsVertexFormat* vf) {
    u64 key = vs->key ^ (fs ? fs->key * 0x517cc1b727220a95ull : 0) ^ ((u64)t->count << 56);
    if (vf) key ^= ((u64)vf->id * 0x9e3779b97f4a7c15ull) ^ ((u64)vf->stream_on << 16);
    for (u32 i = 0; i < t->count && i < DS_TARGETS_MAX; i++) {
        key ^= ((u64)t->color[i].format << (i * 7));
        if (b) {
            u64 bstate = (u64)(b->en[i] ? 1u : 0u) |
                         ((u64)(b->mask[i] & 0xFu) << 1) |
                         ((u64)(b->cop[i] & 0x7u) << 5) |
                         ((u64)(b->aop[i] & 0x7u) << 8) |
                         ((u64)(b->sc[i] & 0x1Fu) << 11) |
                         ((u64)(b->dc[i] & 0x1Fu) << 16) |
                         ((u64)(b->sa[i] & 0x1Fu) << 21) |
                         ((u64)(b->da[i] & 0x1Fu) << 26);
            key ^= bstate * (0x9e3779b97f4a7c15ull + (u64)i * 0x100000001b3ull);
        }
    }
    if (t->depth.gva) key ^= ((u64)t->depth.format << 48);

    u32 bucket = (u32)(key & (MTL_PSO_BUCKETS - 1));
    const u32 fidx = (u32)((key ^ (key >> 17)) & 1023u);
    MtlPsoEntry* fe = g_pso_fast[fidx];
    if (fe && fe->key == key) return fe->failed ? nil : fe->pso;
    pthread_mutex_lock(&g_pso_lock);
    for (MtlPsoEntry* e = g_pso_buckets[bucket]; e; e = e->next) {
        if (e->key == key) {
            g_pso_fast[fidx] = e;
            id<MTLRenderPipelineState> p = e->failed ? nil : e->pso;
            pthread_mutex_unlock(&g_pso_lock);
            return p;
        }
    }
    pthread_mutex_unlock(&g_pso_lock);

    @autoreleasepool {
        MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = vs->fn;
        desc.fragmentFunction = fs ? fs->fn : nil;
        desc.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;

        if (vs->fn.vertexAttributes.count > 0 && vf) {
            MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
            u32 used_streams = 0;
            for (MTLVertexAttribute* attr in vs->fn.vertexAttributes) {
                if (!attr.active) continue;
                u32 loc = (u32)attr.attributeIndex;
                if (loc >= DS_ATTRS) continue;
                u32 sbuf = vf->stream[loc];
                if (sbuf >= 14) continue; /* keep bufferIndex < 30 */
                if (!((vf->constant >> loc) & 1u) && ((vf->stream_on >> sbuf) & 1u)) {
                    MTLVertexFormat mvf = mtl_vertex_format(vf->size[loc], vf->type[loc], (vf->bgra >> loc) & 1);
                    if (mvf == MTLVertexFormatInvalid) mvf = MTLVertexFormatFloat4;
                    vd.attributes[loc].format = mvf;
                    vd.attributes[loc].offset = vf->offset[loc];
                    vd.attributes[loc].bufferIndex = MTL_VB_BASE + sbuf;
                    used_streams |= (1u << sbuf);
                } else {
                    vd.attributes[loc].format = MTLVertexFormatFloat4;
                    vd.attributes[loc].offset = 0;
                    vd.attributes[loc].bufferIndex = 30;
                    vd.layouts[30].stride = 16;
                    vd.layouts[30].stepFunction = MTLVertexStepFunctionConstant;
                    vd.layouts[30].stepRate = 0;
                }
            }
            for (u32 s = 0; s < 14; s++) {
                if (!(used_streams & (1u << s))) continue;
                u32 bidx = MTL_VB_BASE + s;
                if (!vf->stride[s]) {
                    vd.layouts[bidx].stride = 16;
                    vd.layouts[bidx].stepFunction = MTLVertexStepFunctionConstant;
                    vd.layouts[bidx].stepRate = 0;
                } else if ((vf->instanced >> s) & 1u) {
                    vd.layouts[bidx].stride = vf->stride[s];
                    vd.layouts[bidx].stepFunction = MTLVertexStepFunctionPerInstance;
                    vd.layouts[bidx].stepRate = vf->divisor[s] ? vf->divisor[s] : 1;
                } else {
                    vd.layouts[bidx].stride = vf->stride[s];
                    vd.layouts[bidx].stepFunction = MTLVertexStepFunctionPerVertex;
                    vd.layouts[bidx].stepRate = 1;
                }
            }
            desc.vertexDescriptor = vd;
        }

        u32 cnt = t->count > DS_TARGETS_MAX ? DS_TARGETS_MAX : t->count;
        for (u32 i = 0; i < cnt; i++) {
            if (!t->color[i].gva) continue;
            int is_d = 0;
            MTLPixelFormat fmt = mtl_rt_pixel_format(t->color[i].format, &is_d);
            if (!is_d) {
                desc.colorAttachments[i].pixelFormat = fmt;
                if (b) {
                    MTLColorWriteMask wm = MTLColorWriteMaskNone;
                    if (b->mask[i] & 1) wm |= MTLColorWriteMaskRed;
                    if (b->mask[i] & 2) wm |= MTLColorWriteMaskGreen;
                    if (b->mask[i] & 4) wm |= MTLColorWriteMaskBlue;
                    if (b->mask[i] & 8) wm |= MTLColorWriteMaskAlpha;
                    desc.colorAttachments[i].writeMask = wm;
                }
                if (b && b->en[i] && !mtl_pixel_format_int_class(fmt)) {
                    desc.colorAttachments[i].blendingEnabled = YES;
                    desc.colorAttachments[i].rgbBlendOperation = mtl_blend_op(b->cop[i]);
                    desc.colorAttachments[i].sourceRGBBlendFactor = mtl_blend_factor(b->sc[i]);
                    desc.colorAttachments[i].destinationRGBBlendFactor = mtl_blend_factor(b->dc[i]);
                    desc.colorAttachments[i].alphaBlendOperation = mtl_blend_op(b->aop[i]);
                    desc.colorAttachments[i].sourceAlphaBlendFactor = mtl_blend_factor(b->sa[i]);
                    desc.colorAttachments[i].destinationAlphaBlendFactor = mtl_blend_factor(b->da[i]);
                }
            }
        }
        if (!fs && !t->count && !t->depth.gva) {
            desc.rasterizationEnabled = NO;
        }
        if (t->depth.gva) {
            int is_d = 0;
            MTLPixelFormat dfmt = mtl_rt_pixel_format(t->depth.format, &is_d);
            if (is_d) {
                desc.depthAttachmentPixelFormat = dfmt;
                if (dfmt == MTLPixelFormatDepth32Float_Stencil8) desc.stencilAttachmentPixelFormat = dfmt;
            }
        }

        NSError* err = nil;
        const u64 t0 = plat_ns();
        id<MTLRenderPipelineState> pso = [g_mtl.device newRenderPipelineStateWithDescriptor:desc error:&err];
        mtl_slow(MTL_SLOW_PIPELINE, t0);
        if (!pso) {
            WARN_LIMIT(16, "mtl: PSO create failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
            atomic_fetch_add_explicit(&g_mtl.stat_pso_fail, 1, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&g_mtl.stat_pso_ok, 1, memory_order_relaxed);
        }

        MtlPsoEntry* entry = (MtlPsoEntry*)calloc(1, sizeof *entry);
        if (entry) {
            entry->key = key;
            entry->pso = pso;
            entry->failed = (pso == nil);
            pthread_mutex_lock(&g_pso_lock);
            entry->next = g_pso_buckets[bucket];
            g_pso_buckets[bucket] = entry;
            pthread_mutex_unlock(&g_pso_lock);
        }
        return pso;
    }
}

static u32 read_cbuf_word(const DsState* ds, int stage, u32 bank, u32 byte_off) {
    if (bank >= DS_CBUFS) return 0;
    const DsBindings* bind = &ds->bind;
    if (bind->cb_inline[stage][bank] != DS_CB_MEMORY) {
        DsCbBlock ib = ds_cb_inline(ds, stage, bank);
        return ds_inline_word(ib, byte_off);
    }
    if (bind->cb_addr[stage][bank]) {
        u32 word = 0;
        if (gmem_read(bind->cb_addr[stage][bank] + byte_off, &word, 4) == 0) return word;
    }
    return 0;
}

static void bind_stage_cbufs(id<MTLRenderCommandEncoder> enc, const MtlShader* sh, const DsState* ds,
                             int stage, int is_frag, const DrawCall* dc) {
    if (!sh) return;
    const u32 cur_frame = mtl_mem_stage_gen(); /* what a slot cache holds is of */
    const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
    const DsBindings* bind = &ds->bind;
    const u8* cb_ptr[18];
    u32 cb_len[18];
    u32 cb_mask = 0;
    __unsafe_unretained id<MTLBuffer>* cur_buf = is_frag ? g_cur_fs_buf : g_cur_vs_buf;
    size_t* cur_boff = is_frag ? g_cur_fs_boff : g_cur_vs_boff;

    const int sc_idx = is_frag ? 1 : 0;
    const u32 ncb = sh->binds.ncb_active;
    for (u32 ci = 0; ci < ncb; ci++) {
        u32 i = sh->binds.cb_slots[ci];
        u32 mb = sh->binds.cb_bind[i];
        if (bind->cb_inline[stage][i] == DS_CB_MEMORY && !bind->cb_addr[stage][i]) continue;
        u64 addr = bind->cb_addr[stage][i];
        u32 size = bind->cb_size[stage][i] ? bind->cb_size[stage][i] : 16384u;
        if (size > 65536u) size = 65536u;
        size_t off = 0;
        id<MTLBuffer> buf = nil;
        if (bind->cb_inline[stage][i] != DS_CB_MEMORY) {
            DsCbBlock ib = ds_cb_inline(ds, stage, i);
            if (ib.bytes && ib.size) {
                u32 copy_sz = ib.size < size ? ib.size : size;
                buf = mtl_mem_stage(slot, ib.bytes, copy_sz, 256, &off);
                cb_ptr[i] = ib.bytes;
                cb_len[i] = copy_sz;
                cb_mask |= (1u << i);
            }
        } else if (addr) {
            MtlCbSlotCache* cc = &g_cb_sc[sc_idx][i];
            if (cc->frame == cur_frame && cc->addr == addr && cc->size == size && cc->buf) {
                buf = cc->buf;
                off = cc->off;
                cb_ptr[i] = cc->ptr;
                cb_len[i] = size;
                cb_mask |= (1u << i);
            } else {
                const u8* hp = (size <= 4096u) ? gmem_cpu_bytes(addr, size) : NULL;
                if (hp && mb < 31) {
                    if (is_frag) [enc setFragmentBytes:hp length:size atIndex:mb];
                    else [enc setVertexBytes:hp length:size atIndex:mb];
                    cur_buf[mb] = nil;
                    cur_boff[mb] = 0;
                    cb_ptr[i] = hp;
                    cb_len[i] = size;
                    cb_mask |= (1u << i);
                    continue;
                }
                buf = mtl_mem_stage_guest(slot, addr, size, 256, &off);
                if (buf && buf == g_mtl.staging[slot].buf) {
                    const u8* p = (const u8*)g_mtl.staging[slot].ptr + off;
                    cb_ptr[i] = p;
                    cb_len[i] = size;
                    cb_mask |= (1u << i);
                    *cc = (MtlCbSlotCache){ addr, size, cur_frame, buf, off, p };
                } else if (buf) {
                    cb_ptr[i] = (const u8*)buf.contents + off;
                    cb_len[i] = size;
                    cb_mask |= (1u << i);
                }
            }
        }
        if (buf && mb < 31 && (cur_buf[mb] != buf || cur_boff[mb] != off)) {
            if (is_frag) [enc setFragmentBuffer:buf offset:off atIndex:mb];
            else [enc setVertexBuffer:buf offset:off atIndex:mb];
            cur_buf[mb] = buf;
            cur_boff[mb] = off;
        }
    }

    /* Bind resolution-scale uniform buffer (SNX_VKB_RS) and push constants once per slot per pass */
    if (sh->binds.rs_bind != UINT32_MAX && g_rs_buf) {
        if (is_frag) {
            if (g_cur_fs_rs != sh->binds.rs_bind) {
                [enc setFragmentBuffer:g_rs_buf offset:0 atIndex:sh->binds.rs_bind];
                g_cur_fs_rs = sh->binds.rs_bind;
                if (sh->binds.rs_bind < 31) { cur_buf[sh->binds.rs_bind] = g_rs_buf; cur_boff[sh->binds.rs_bind] = 0; }
            }
        } else if (g_cur_vs_rs != sh->binds.rs_bind) {
            [enc setVertexBuffer:g_rs_buf offset:0 atIndex:sh->binds.rs_bind];
            g_cur_vs_rs = sh->binds.rs_bind;
            if (sh->binds.rs_bind < 31) { cur_buf[sh->binds.rs_bind] = g_rs_buf; cur_boff[sh->binds.rs_bind] = 0; }
        }
    }
    if (sh->binds.smap_bind != UINT32_MAX && g_smap_buf) {
        u32 mb = sh->binds.smap_bind;
        if (mb >= 31 || cur_buf[mb] != g_smap_buf || cur_boff[mb] != 0) {
            if (is_frag) [enc setFragmentBuffer:g_smap_buf offset:0 atIndex:mb];
            else [enc setVertexBuffer:g_smap_buf offset:0 atIndex:mb];
            if (mb < 31) { cur_buf[mb] = g_smap_buf; cur_boff[mb] = 0; }
        }
    }
    if (sh->binds.pc_bind != UINT32_MAX) {
        float pc[32];
        memset(pc, 0, sizeof pc);
        /* the instance ID is InstanceIndex less BaseInstance plus this word, and an indirect draw's base vertex and
           base instance are its record's (SH_PUSH_GPU_), as vk/render.c pushes them */
        const u32 id_base = dc->indirect ? 0 : dc->base_instance - ds->dyn.depth_word;
        const u32 params = dc->indirect ? dc->params : 0;
        memcpy(&pc[0], &id_base, sizeof id_base);
        memcpy(&pc[2], &params, sizeof params);
        pc[1] = ds->dyn.depth_mode ? 0.0f : 1.0f;
        pc[12] = (dc->state_flags & DS_DRAW_POINT_SIZE) && dc->point_size > 0 ? dc->point_size : 1.0f;
        for (u32 i = 14; i < 20; i++) pc[i] = 1.0f;
        if (!ds->vp.transform_on) {
            u32 ww = ds->dyn.clip_width ? ds->dyn.clip_width : g_mtl.rp_orig_w;
            u32 wh = ds->dyn.clip_height ? ds->dyn.clip_height : g_mtl.rp_orig_h;
            u32 wwords = (ww & 0xFFFFu) | ((wh & 0xFFFFu) << 16);
            memcpy(&pc[3], &wwords, sizeof(u32));
        }
        memcpy(&pc[6], &ds->dyn.alpha_ref, 4);
        memcpy(&pc[11], &ds->dyn.clip_height, sizeof(u32));
        if (is_frag) [enc setFragmentBytes:pc length:sizeof pc atIndex:sh->binds.pc_bind];
        else [enc setVertexBytes:pc length:sizeof pc atIndex:sh->binds.pc_bind];
        if (sh->binds.pc_bind < 31) { cur_buf[sh->binds.pc_bind] = nil; cur_boff[sh->binds.pc_bind] = 0; }
    }

    /* Bind textures & samplers reflected from SPIRV-Cross using staged cbuf fast-read + per-pass dedup */
    u32 rs_mask = 0;
    const u32 ntex = sh->binds.ntex_active;
    if (ntex > 0) {
        id<MTLTexture> fallback = mtl_tex_fallback();
        __strong id<MTLTexture>* cur_tex = is_frag ? g_cur_fs_tex : g_cur_vs_tex;
        __unsafe_unretained id<MTLSamplerState>* cur_smp = is_frag ? g_cur_fs_smp : g_cur_vs_smp;
        for (u32 ti = 0; ti < ntex; ti++) {
            u32 i = sh->binds.tex_slots[ti];
            u32 mt = sh->binds.tex_bind[i];
            u32 ms = sh->binds.smp_bind[i];
            id<MTLTexture> tex = fallback;
            id<MTLSamplerState> smp = mtl_tex_default_sampler();
            if (mt != UINT32_MAX) {
                if (bind->tex_pool && i < SH_MAXTEX) {
                    const ShTex* st = &sh->si.tex[i];
                    if (st->type == 2 && 0) {
                        tex = mtl_tex_fallback_3d();
                    } else {
                        u32 bank = st->bindless ? st->bl_cbuf : bind->tex_bank;
                        u32 boff = st->cbuf_off * 4u;
                        u32 h = 0;
                        if (bank < 18 && ((cb_mask >> bank) & 1u) && boff + 4u <= cb_len[bank]) {
                            memcpy(&h, cb_ptr[bank] + boff, 4);
                        } else {
                            h = read_cbuf_word(ds, stage, bank, boff);
                        }
                        if (h) {
                            int sc = 0;
                            tex = mtl_tex_texels(bind->tex_pool, bind->tex_max, h, (int)(sh->si.tex_int_mask >> i & 1));
                            if (!tex) tex = mtl_tex_for_handle_ex(bind->tex_pool, bind->tex_max, h, &sc);
                            smp = mtl_sampler_for_tsc(bind->smp_pool, bind->smp_max, (h >> 20) & 0xFFFu, st->shadow != 0);
                            if (sc && i < 32) rs_mask |= (1u << i);
                        }
                    const MTLTextureType tt = tex.textureType;
                    const int is_cube = tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray;
                    if (tex == fallback || (st->type == 3 && !is_cube) || (st->type == 2 && tt != MTLTextureType3D)) {
                        if (st->type == 2) tex = mtl_tex_fallback_3d();
                        else if (st->type == 3) tex = mtl_tex_fallback_cube();
                    }
                    if (st->type == 1 || st->type == 3) {
                        MTLTextureType want = st->type == 3 ? (st->array ? MTLTextureTypeCubeArray : MTLTextureTypeCube)
                                              : st->array   ? MTLTextureType2DArray
                                                            : MTLTextureType2D;
                        if (tex.textureType != want &&
                            (st->type == 3 || tt == MTLTextureType2D || tt == MTLTextureType2DArray)) {
                            typedef struct {
                                __unsafe_unretained id<MTLTexture> src;
                                MTLTextureType want;
                                id<MTLTexture> view;
                            } MtlTvCache;
                            static MtlTvCache g_tvc[32];
                            u32 tvi = (u32)(((uintptr_t)(__bridge void*)tex >> 4) ^ (u32)want) & 31u;
                            if (g_tvc[tvi].src == tex && g_tvc[tvi].want == want && g_tvc[tvi].view) {
                                tex = g_tvc[tvi].view;
                            } else {
                                id<MTLTexture> base = tex.parentTexture ? tex.parentTexture : tex;
                                id<MTLTexture> v = [base newTextureViewWithPixelFormat:tex.pixelFormat
                                                                         textureType:want
                                                                              levels:NSMakeRange(tex.parentTexture ? tex.parentRelativeLevel : 0,
                                                                                                 tex.mipmapLevelCount)
                                                                              slices:NSMakeRange(0, st->type == 3 ? 6 : 1)
                                                                             swizzle:tex.swizzle];
                                if (v) {
                                    g_tvc[tvi].src = tex;
                                    g_tvc[tvi].want = want;
                                    g_tvc[tvi].view = v;
                                    tex = v;
                                }
                            }
                        }
                    }
                }
                }
                if (mt < 64 && cur_tex[mt] != tex) {
                    if (is_frag) [enc setFragmentTexture:tex atIndex:mt];
                    else [enc setVertexTexture:tex atIndex:mt];
                    cur_tex[mt] = tex;
                }
            }
            if (ms < 16 && smp && cur_smp[ms] != smp) {
                if (is_frag) [enc setFragmentSamplerState:smp atIndex:ms];
                else [enc setVertexSamplerState:smp atIndex:ms];
                cur_smp[ms] = smp;
            }
        }
    }
    if (is_frag && g_rs_scale != 1.0f && rs_mask != 0 && sh->binds.pc_bind != UINT32_MAX) {
        typedef struct MtlPcMaskEntry {
            u32 mask;
            id<MTLBuffer> buf;
        } MtlPcMaskEntry;
        static MtlPcMaskEntry g_pc_masks[64];
        const u32 pm_idx = (rs_mask * 0x9e3779b9u) & 63u;
        id<MTLBuffer> pbuf = nil;
        if (g_pc_masks[pm_idx].buf && g_pc_masks[pm_idx].mask == rs_mask) {
            pbuf = g_pc_masks[pm_idx].buf;
        } else {
            u8 pc[256];
            memset(pc, 0, sizeof pc);
            memcpy(pc + 32, &rs_mask, 4);
            memcpy(pc + 96, &rs_mask, 4);
            pbuf = [g_mtl.device newBufferWithBytes:pc length:sizeof pc options:MTLResourceStorageModeShared];
            if (pbuf) {
                g_pc_masks[pm_idx].mask = rs_mask;
                g_pc_masks[pm_idx].buf = pbuf;
            }
        }
        if (pbuf && (sh->binds.pc_bind >= 31 || cur_buf[sh->binds.pc_bind] != pbuf || cur_boff[sh->binds.pc_bind] != 0)) {
            [enc setFragmentBuffer:pbuf offset:0 atIndex:sh->binds.pc_bind];
            g_cur_fs_pc = UINT32_MAX;
            if (sh->binds.pc_bind < 31) { cur_buf[sh->binds.pc_bind] = pbuf; cur_boff[sh->binds.pc_bind] = 0; }
        }
    }

    for (int i = 0; i < sh->si.nimg && i < 8; i++) {
        const u32 mi = sh->binds.img_bind[i];
        if (mi == UINT32_MAX || !bind->tex_pool) continue;
        const u32 bank = sh->si.img[i].bindless ? sh->si.img[i].bl_cbuf : bind->tex_bank;
        id<MTLTexture> tex = mtl_tex_image(bind->tex_pool, bind->tex_max, read_cbuf_word(ds, stage, bank, sh->si.img[i].cbuf_off * 4u));
        if (!tex) continue;
        if (is_frag) [enc setFragmentTexture:tex atIndex:mi];
        else [enc setVertexTexture:tex atIndex:mi];
        if (mi < 64) (is_frag ? g_cur_fs_tex : g_cur_vs_tex)[mi] = tex;
    }

    /* Bind global storage buffers (SSBOs) from constant buffer descriptors */
    const u32 nssbo = sh->binds.nssbo_active;
    for (u32 si = 0; si < nssbo; si++) {
        u32 i = sh->binds.ssbo_slots[si];
        u32 mb = sh->binds.ssbo_bind[i];
        u32 raw = sh->si.gbuf_cbuf_off[i];
        if (raw & 0xC0000000u) {
            LOG_LIMIT(4, "mtl: ssbo-table-skip stage=%d raw=%08x\n", stage, raw);
            continue; /* skip indirect/table for now */
        }
        u32 bank = (raw >> 16) & 0x1Fu;
        u32 coff = raw & 0xFFFFu;
        u32 lo = 0, hi = 0, sz = 0;
        if (bank < 18 && ((cb_mask >> bank) & 1u) && coff + 12u <= cb_len[bank]) {
            memcpy(&lo, cb_ptr[bank] + coff, 4);
            memcpy(&hi, cb_ptr[bank] + coff + 4u, 4);
            memcpy(&sz, cb_ptr[bank] + coff + 8u, 4);
        } else {
            lo = read_cbuf_word(ds, stage, bank, coff);
            hi = read_cbuf_word(ds, stage, bank, coff + 4u);
            sz = read_cbuf_word(ds, stage, bank, coff + 8u);
        }
        u64 addr = ((u64)hi << 32) | lo;
        if (!addr) continue;
        if (!sz) sz = 65536u;
        else if (sz > 16777216u) sz = 16777216u;
        size_t boff = 0;
        const int writes = (sh->si.gbuf_wmask >> i) & 1u;
        id<MTLBuffer> sbuf = mtl_mem_gpu_buf(addr, sz, writes, &boff);
        if (sbuf && writes) g_rp_writes |= is_frag ? MTLRenderStageFragment : MTLRenderStageVertex;
        if (!sbuf) sbuf = mtl_mem_stage_guest(slot, addr, sz, 16, &boff);
        if (sbuf && mb < 31 && (cur_buf[mb] != sbuf || cur_boff[mb] != boff)) {
            if (is_frag) [enc setFragmentBuffer:sbuf offset:boff atIndex:mb];
            else [enc setVertexBuffer:sbuf offset:boff atIndex:mb];
            cur_buf[mb] = sbuf;
            cur_boff[mb] = boff;
        }
    }
}

/* The viewport of a draw: vk_viewport_from (vk/render.c), then Vulkan's y down in clip space to Metal's y up. The
   scales are those of the target to the console's. */
static MTLViewport mtl_viewport(const DsState* ds, double scale_x, double scale_y) {
    const DsDynamic* d = &ds->dyn;
    const DsViewports* v = &ds->vp;
    double x, y, w, h, zn = 0.0, zf = 1.0;
    if (!v->transform_on) {
        x = d->clip_x;
        y = d->clip_y;
        w = d->clip_width ? d->clip_width : g_mtl.rp_orig_w; /* the push constants' size (bind_stage_cbufs) */
        h = d->clip_height ? d->clip_height : g_mtl.rp_orig_h;
    } else {
        const float *s = v->scale[0], *t = v->translate[0];
        const double ax = s[0] < 0 ? -s[0] : s[0];
        x = t[0] - ax;
        y = t[1] - s[1];
        w = 2.0 * ax;
        h = 2.0 * s[1];
        zn = v->z_near[0];
        zf = v->z_far[0];
        if (s[2] != 0.0f || t[2] != 0.0f) {
            zn = t[2] - (d->depth_mode ? 0.0f : s[2]);
            zf = t[2] + s[2];
        }
        zn = zn < 0.0 ? 0.0 : zn > 1.0 ? 1.0 : zn;
        zf = zf < 0.0 ? 0.0 : zf > 1.0 ? 1.0 : zf;
    }
    if (d->window_origin & DS_ORIGIN_LOWER_LEFT) {
        y += d->clip_height;
        h = -h;
    }
    if (v->transform_on && (v->swizzle[0] & DS_SWIZZLE_MASK) == DS_SWIZZLE_NEGATIVE_Y) {
        y += h;
        h = -h;
    }
    return (MTLViewport){x * scale_x, (y + h) * scale_y, w * scale_x, -h * scale_y, zn, zf};
}

/* The cull mode, the facing, the depth bias and the depth clamp of a draw, where they differ from the last draw's in
   this encoder */
static void set_raster(id<MTLRenderCommandEncoder> enc, const DsState* ds, u32 topology) {
    const DsDynamic* d = &ds->dyn;
    const int cw = (d->front_cw != 0) != ((d->window_origin & DS_ORIGIN_FLIP_Y) != 0);
    MtlRaster r = {.cull = d->cull, .cw = (u8)cw, .clamp = ds->rkey.depth_clamp};
    const u32 bias_bit = topology == 0 ? 0u : topology <= 3 ? 1u : 2u;
    if ((d->bias_on >> bias_bit) & 1u) ds_depth_bias(d, g_rs_scale, r.bias);
    if (g_cur_raster_valid && !memcmp(&r, &g_cur_raster, sizeof r)) return;
    g_cur_raster = r;
    g_cur_raster_valid = 1;
    [enc setCullMode:r.cull == DS_CULL_FRONT  ? MTLCullModeFront
                     : r.cull == DS_CULL_BACK ? MTLCullModeBack
                                              : MTLCullModeNone];
    [enc setFrontFacingWinding:r.cw ? MTLWindingClockwise : MTLWindingCounterClockwise];
    [enc setDepthBias:r.bias[0] slopeScale:r.bias[2] clamp:r.bias[1]];
    [enc setDepthClipMode:r.clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
}

void mtl_render_clear(const DsState* ds, const DrawClear* c, const DrawOwner* o) {
    (void)o;
    if (!ds || !c) return;
    atomic_fetch_add_explicit(&g_mtl.stat_clears, 1, memory_order_relaxed);
    pthread_mutex_lock(&g_mtl.lock);
    if (g_mtl.active_rp) mtl_render_end();
    if (!g_pclr.valid || !targets_match_pclr(&ds->tgt)) {
        if (g_pclr.valid) flush_pending_clear();
        memset(&g_pclr, 0, sizeof g_pclr);
        g_pclr.valid = 1;
        g_pclr.tgt = ds->tgt;
    }
    if (c->color_mask && c->slot < DS_TARGETS_MAX) {
        float r = 0, g = 0, b = 0, a = 0;
        memcpy(&r, &c->color[0], 4);
        memcpy(&g, &c->color[1], 4);
        memcpy(&b, &c->color[2], 4);
        memcpy(&a, &c->color[3], 4);
        g_pclr.color_mask |= (1u << c->slot);
        g_pclr.color[c->slot][0] = r;
        g_pclr.color[c->slot][1] = g;
        g_pclr.color[c->slot][2] = b;
        g_pclr.color[c->slot][3] = a;
    }
    if (c->aspects & 1u) {
        g_pclr.aspects |= 1u;
        g_pclr.depth = c->depth;
    }
    if (c->aspects & 2u) {
        g_pclr.aspects |= 2u;
        g_pclr.stencil = c->stencil;
    }
    pthread_mutex_unlock(&g_mtl.lock);
}

void mtl_render_draw(const DsState* ds, const DrawCall* dc, DrawOwner* o) {
    (void)o;
    if (!ds || !dc || (!dc->count && !dc->indirect && !dc->xfb_control)) return;
    atomic_fetch_add_explicit(&g_mtl.stat_draws, 1, memory_order_relaxed);

    u64 vs_addr = ds->prog.code[1];
    u64 fs_addr = (ds->prog.on & (1u << 5)) ? ds->prog.code[5] : 0;
    if (!vs_addr) return;

    MtlShader* vs = mtl_shader_get_graphics_ds(vs_addr, ST_VS, 0, ds);
    MtlShader* fs = fs_addr ? mtl_shader_get_graphics_ds(fs_addr, ST_FS, 0, ds) : NULL;
    if (fs && !(fs_addr & DS_HOST_PROGRAM)) {
        for (int i = 0; i < fs->si.nimg && i < 8 && ds->bind.tex_pool; i++) {
            const u32 bank = fs->si.img[i].bindless ? fs->si.img[i].bl_cbuf : ds->bind.tex_bank;
            (void)mtl_tex_image(ds->bind.tex_pool, ds->bind.tex_max, read_cbuf_word(ds, ST_FS, bank, fs->si.img[i].cbuf_off * 4u));
        }
        MtlFsVar fv = {0};
        for (u32 ci = 0; ci < ds->tgt.count && ci < 8; ci++) {
            if (!ds->tgt.color[ci].gva) continue;
            int d_ = 0;
            const int ic = mtl_pixel_format_int_class(mtl_rt_pixel_format(ds->tgt.color[ci].format, &d_));
            if (ic) { fv.rt_int |= 1u << ci; if (ic == 2) fv.rt_sint |= 1u << ci; }
        }
        if (fs->si.ntex > 0 && ds->bind.tex_pool) {
            const DsBindings* bd = &ds->bind;
            for (int ti = 0; ti < fs->si.ntex && ti < SH_MAXTEX && ti < 64; ti++) {
                const ShTex* st = &fs->si.tex[ti];
                u32 bank = st->bindless ? st->bl_cbuf : bd->tex_bank;
                u32 h = read_cbuf_word(ds, ST_FS, bank, st->cbuf_off * 4u);
                mtl_tex_crop(bd->tex_pool, bd->tex_max, h);
                u32 idx = h & 0xFFFFFu, tic[8];
                if (!h || idx > bd->tex_max || gmem_read(bd->tex_pool + (u64)idx * 32u, tic, sizeof tic) != 0) continue;
                end_pass_sampled((u64)(tic[2] & 0xFFFFu) << 32 | tic[1]);
                const u32 ct = (tic[0] >> 7) & 7u, f7 = tic[0] & 0x7Fu;
                if ((ct == 3 || ct == 4) && f7 != 0x0E && f7 != 0x29 && f7 != 0x2A && f7 != 0x2B) {
                    fv.tex_int |= 1ull << ti;
                    if (ct == 3) fv.tex_sint |= 1ull << ti;
                }
            }
        }
        fv.in_unfed = fs->binds.in_loc_mask & ~vs->binds.out_loc_mask;
        if (fv.rt_int | fv.rt_sint | fv.tex_int | fv.tex_sint | fv.in_unfed) {
            MtlShader* v = mtl_shader_get_fs_variant(fs_addr, ds, &fv);
            if (v) fs = v;
        }
    }
    if (!vs) return;

    pthread_mutex_lock(&g_mtl.lock);
    id<MTLRenderCommandEncoder> enc = begin_render_pass(&ds->tgt, NULL, ds->prog.xfb_on != 0);
    if (!enc) {
        pthread_mutex_unlock(&g_mtl.lock);
        return;
    }

    id<MTLRenderPipelineState> pso = get_pso(vs, fs, &ds->tgt, &ds->blend, &ds->vfmt);
    if (!pso) {
        pthread_mutex_unlock(&g_mtl.lock);
        return;
    }

    if (g_cur_pso != pso) {
        [enc setRenderPipelineState:pso];
        g_cur_pso = pso;
    }
    g_rp_draws++;
    if (!g_rp_has_draws) {
        g_rp_has_draws = 1;
        if (fs) {
            for (u32 i = 0; i < g_mtl.rp_color_count && i < DS_TARGETS_MAX; i++) {
                MtlTex* mt = g_rp_color_mt[i];
                if (mt && !mt->is_depth) mt->has_draws = 1;
            }
        }
    }
    if (ds->tgt.depth.gva) {
        id<MTLDepthStencilState> dss = get_dss(&ds->dyn);
        if (dss && g_cur_dss != dss) {
            [enc setDepthStencilState:dss];
            g_cur_dss = dss;
        }
        if (ds->dyn.stencil_test) {
            u32 r0 = ds->dyn.face[0].ref & 0xFFu;
            u32 r1 = ds->dyn.face[1].ref & 0xFFu;
            if (g_cur_sref0 != r0 || g_cur_sref1 != r1) {
                [enc setStencilFrontReferenceValue:r0 backReferenceValue:r1];
                g_cur_sref0 = r0;
                g_cur_sref1 = r1;
            }
        }
    }
    [enc setBlendColorRed:ds->dyn.blend_const[0]
                    green:ds->dyn.blend_const[1]
                     blue:ds->dyn.blend_const[2]
                    alpha:ds->dyn.blend_const[3]];

    if (g_mtl.rp_w && g_mtl.rp_h) {
        const double rpx = (g_mtl.rp_orig_w && g_mtl.rp_orig_w != g_mtl.rp_w)
            ? ((double)g_mtl.rp_w / (double)g_mtl.rp_orig_w) : 1.0;
        const double rpy = (g_mtl.rp_orig_h && g_mtl.rp_orig_h != g_mtl.rp_h)
            ? ((double)g_mtl.rp_h / (double)g_mtl.rp_orig_h) : 1.0;
        MTLViewport vp = mtl_viewport(ds, rpx, rpy);
        if (vp.width <= 0.0 || vp.height == 0.0) { /* an empty guest viewport clips everything */
            pthread_mutex_unlock(&g_mtl.lock);
            return;
        }
        const double vw = vp.width, vh = vp.height < 0.0 ? -vp.height : vp.height;
        if (ds->tgt.count > 0 && ds->tgt.color[0].gva == g_mtl.last_present_rt_gva &&
            vw >= 320.0 * rpx && vh >= 180.0 * rpy) {
            g_mtl.last_pres_vp_w = (u32)(vw + 0.5);
            g_mtl.last_pres_vp_h = (u32)(vh + 0.5);
        }
        if (!g_cur_vp_valid || memcmp(&g_cur_vp, &vp, sizeof vp) != 0) {
            [enc setViewport:vp];
            g_cur_vp = vp;
            g_cur_vp_valid = 1;
        }

        NSUInteger sx = 0, sy = 0, sw = g_mtl.rp_w, sh = g_mtl.rp_h;
        if (ds->vp.scissor_on & 1u) {
            u32 scx = ds->vp.scissor_x[0], scy = ds->vp.scissor_y[0];
            u32 x0 = (u32)((double)(scx & 0xFFFFu) * rpx + 0.5);
            u32 x1 = (u32)((double)(scx >> 16) * rpx + 0.5);
            u32 gy0 = scy & 0xFFFFu, gy1 = scy >> 16;
            if (ds->dyn.window_origin & DS_ORIGIN_LOWER_LEFT) {
                const u32 clip_h = ds->dyn.clip_height, top = gy1 < clip_h ? clip_h - gy1 : 0;
                gy1 = gy0 < clip_h ? clip_h - gy0 : 0;
                gy0 = top;
            }
            u32 y0 = (u32)((double)gy0 * rpy + 0.5);
            u32 y1 = (u32)((double)gy1 * rpy + 0.5);
            if (x1 > x0 && y1 > y0 && x0 < g_mtl.rp_w && y0 < g_mtl.rp_h) {
                sx = x0;
                sy = y0;
                sw = (x1 < g_mtl.rp_w ? x1 : g_mtl.rp_w) - x0;
                sh = (y1 < g_mtl.rp_h ? y1 : g_mtl.rp_h) - y0;
            }
        }
        MTLScissorRect sr = { sx, sy, sw, sh };
        if (!g_cur_sc_valid || memcmp(&g_cur_sc, &sr, sizeof sr) != 0) {
            [enc setScissorRect:sr];
            g_cur_sc = sr;
            g_cur_sc_valid = 1;
        }
    }

    set_raster(enc, ds, dc->topology);
    if (g_vis_buf) set_samples(enc, ds->owner);

    /* Bind vertex buffers for active streams directly via staging ring (no malloc/free!) */
    if (vs->fn.vertexAttributes.count > 0) {
        const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
        if (g_zero_pc_buf && g_cur_vs_buf[30] != g_zero_pc_buf) {
            [enc setVertexBuffer:g_zero_pc_buf offset:0 atIndex:30];
            g_cur_vs_buf[30] = g_zero_pc_buf;
            g_cur_vs_boff[30] = 0;
        }

        const u32 cur_frame = mtl_mem_stage_gen();
        for (u32 s = 0; s < 14 && s < DS_STREAMS; s++) {
            u64 vaddr = ds->vbuf.addr[s];
            if (!((ds->vfmt.stream_on >> s) & 1u) || !vaddr) continue;
            u64 sz = ds->vbuf.size[s];
            if (!dc->indexed && ds->vfmt.stride[s]) {
                u64 need = (u64)(dc->first + dc->count) * (u64)ds->vfmt.stride[s];
                if (need && (!sz || need < sz)) sz = need;
            }
            if (!sz) sz = 1048576u;
            else if (sz > 67108864u) sz = 67108864u;
            MtlVbSlotCache* vc = &g_vb_sc[s];
            id<MTLBuffer> vb = nil;
            size_t voff = 0;
            if (vc->frame == cur_frame && vc->addr == vaddr && vc->size >= sz && vc->buf) {
                vb = vc->buf;
                voff = vc->off;
            } else if (!(vaddr & 3) && (vb = mtl_mem_guest_buf(vaddr, (size_t)sz, 0, &voff)) != nil) {
                /* read in place */
            } else if (sz > 4u * 1024u * 1024u) {
                static MtlVbSlotCache g_big_vb[8];
                static u32 g_big_vb_rr = 0;
                for (u32 k = 0; k < 8u; k++) {
                    MtlVbSlotCache* b = &g_big_vb[k];
                    if (b->buf && vaddr >= b->addr && vaddr + sz <= b->addr + b->size) {
                        if (b->frame != cur_frame) {
                            u8 head[16];
                            if (gmem_read(b->addr, head, 16) != 0 ||
                                memcmp(head, (const u8*)b->buf.contents + b->off, 16) != 0) {
                                continue;
                            }
                            b->frame = cur_frame;
                        }
                        vb = b->buf;
                        voff = b->off + (size_t)(vaddr - b->addr);
                        break;
                    }
                }
                if (!vb && g_mtl.device) {
                    vb = mtl_mem_gpu_buf(vaddr, (size_t)sz, 0, &voff);
                    if (!vb) {
                        id<MTLBuffer> tb = [g_mtl.device newBufferWithLength:(size_t)sz options:MTLResourceStorageModeShared];
                        if (tb) {
                            gmem_read(vaddr, tb.contents, (size_t)sz);
                            vb = tb;
                            voff = 0;
                        }
                    }
                    if (vb) {
                        g_big_vb[g_big_vb_rr++ & 7u] = (MtlVbSlotCache){ vaddr, sz, cur_frame, vb, voff };
                    }
                }
            } else {
                vb = mtl_mem_gpu_buf(vaddr, (size_t)sz, 0, &voff);
                if (!vb) vb = mtl_mem_stage_guest(slot, vaddr, (size_t)sz, 16, &voff);
                if (vb && vb == g_mtl.staging[slot].buf) {
                    *vc = (MtlVbSlotCache){ vaddr, sz, cur_frame, vb, voff };
                }
            }
            u32 bidx = MTL_VB_BASE + s;
            if (vb && (g_cur_vs_buf[bidx] != vb || g_cur_vs_boff[bidx] != voff)) {
                [enc setVertexBuffer:vb offset:voff atIndex:bidx];
                g_cur_vs_buf[bidx] = vb;
                g_cur_vs_boff[bidx] = voff;
            }
        }
    }

    bind_stage_cbufs(enc, vs, ds, ST_VS, 0, dc);
    if (fs) bind_stage_cbufs(enc, fs, ds, ST_FS, 1, dc);

    if (ds->prog.xfb_on && vs->binds.ssbo_bind[11] != UINT32_MAX) { @autoreleasepool {
        static u32 g_xfb_end[64][4];
        static id<MTLBuffer> g_xfb_dummy_buf = nil;
        if (!g_xfb_dummy_buf && g_mtl.device) {
            g_xfb_dummy_buf = [g_mtl.device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        }
        const u32 per = dc->topology == 0 ? 1 : dc->topology == 1 ? 2 : dc->topology == 4 ? 3 : 0;
        const u32 n = (per && !dc->indexed && !dc->indirect) ? (dc->count - dc->count % per) : 0;
        const u32 instances = dc->instances ? dc->instances : 1u;
        u64 limit = (u64)n * instances;
        if (limit > UINT32_MAX) limit = 0;
        u32 stride[4], words[4], size[4], from[4];
        const u32 oslot = ds->owner & 63u;
        for (u32 b = 0; b < 4; b++) {
            const int on = ds->bind.xfb[b].on && (i32)ds->bind.xfb[b].size > 0;
            stride[b] = vs->si.xfb.stride[b];
            words[b] = vs->si.xfb.count[b];
            size[b] = on ? ds->bind.xfb[b].size : 0;
            from[b] = (limit && o && (o->xfb_started & ~o->xfb_reload & (1u << b))) ? g_xfb_end[oslot][b] : 0;
        }
        SnxXfbRange xr;
        snx_xfb_range((u32)limit, per, stride, words, size, from, &xr);
        u32 params[5] = { dc->first, dc->base_instance, n, xr.limit, xr.bound };
        const u32 mb_p = vs->binds.ssbo_bind[11];
        if (mb_p < 31) {
            [enc setVertexBytes:params length:sizeof params atIndex:mb_p];
            g_cur_vs_buf[mb_p] = nil;
            g_cur_vs_boff[mb_p] = 0;
        }
        for (u32 b = 0; b < 4; b++) {
            const u32 mb = vs->binds.ssbo_bind[12 + b];
            if (mb == UINT32_MAX || mb >= 31) continue;
            id<MTLBuffer> xb = g_xfb_dummy_buf;
            size_t xoff = 0;
            if (((xr.bound >> b) & 1u) && ds->bind.xfb[b].addr && xr.used[b]) {
                size_t need = (size_t)xr.start[b] + (size_t)xr.used[b];
                if (need > 1048576u) need = 1048576u;
                id<MTLBuffer> gb = mtl_mem_gpu_buf(ds->bind.xfb[b].addr, need, 1, &xoff);
                if (gb) g_rp_writes |= MTLRenderStageVertex;
                if (gb) {
                    xb = gb;
                    xoff += xr.start[b];
                    g_xfb_end[oslot][b] = xr.end[b];
                }
            }
            if (xb) {
                [enc setVertexBuffer:xb offset:xoff atIndex:mb];
                g_cur_vs_buf[mb] = xb;
                g_cur_vs_boff[mb] = xoff;
            }
        }
        memset(g_vb_sc, 0, sizeof g_vb_sc);
    } }

    /* what an earlier draw of this pass wrote from its vertex program (a capture's vertices) is there for this one */
    if (g_rp_writes & MTLRenderStageVertex)
        [enc memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageVertex];
    MTLPrimitiveType prim = mtl_primitive(dc->topology);
    if (ds->dyn.cull == DS_CULL_FRONT_AND_BACK && dc->topology >= 4 && !ds->prog.xfb_on) {
        pthread_mutex_unlock(&g_mtl.lock); /* Metal has no such mode, and no fragment comes of it */
        return;
    }
    u32* made = NULL;
    const u32 made_n = made_indices(ds, dc, dc->topology, &made);
    if (dc->indirect) {
        const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
        const u32 nrec = dc->draw_count ? dc->draw_count : 1u;
        const u32 rec_sz = dc->indexed ? 20u : 16u;
        const u32 stride = dc->stride ? dc->stride : rec_sz;
        u32 actual_nrec = nrec;
        if (dc->indirect_count) {
            u32 cnt_val = 0;
            if (gmem_read(dc->indirect_count, &cnt_val, 4) == 0 && cnt_val < actual_nrec) {
                actual_nrec = cnt_val;
            }
        }
        size_t ind_off = 0;
        id<MTLBuffer> ind_buf = nil;
        int from_gpu_buf = 0;
        if (actual_nrec) {
            ind_buf = mtl_mem_gpu_buf(dc->indirect, (size_t)actual_nrec * stride, 0, &ind_off);
            if (ind_buf) from_gpu_buf = 1;
            else ind_buf = mtl_mem_stage_guest(slot, dc->indirect, (size_t)actual_nrec * stride, 4, &ind_off);
        }
        if (ind_buf) {
            int cpu_ind = (actual_nrec == 1 && !dc->indirect_count && !from_gpu_buf);
            if (cpu_ind) {
                const u32* iw = (const u32*)((const u8*)ind_buf.contents + ind_off);
                if (iw[0] && iw[1]) {
                    if (dc->indexed == 1 && ds->index.addr) {
                        MTLIndexType itype = (ds->index.format == 2) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
                        size_t elem = (itype == MTLIndexTypeUInt16) ? 2 : 4;
                        size_t bytes = (size_t)iw[0] * elem;
                        size_t ib_off = 0;
                        id<MTLBuffer> ib = mtl_mem_stage_guest(slot, ds->index.addr + (u64)iw[2] * elem, bytes, 16, &ib_off);
                        if (ib) {
                            [enc drawIndexedPrimitives:prim
                                            indexCount:iw[0]
                                             indexType:itype
                                           indexBuffer:ib
                                     indexBufferOffset:ib_off
                                         instanceCount:iw[1]
                                            baseVertex:(NSInteger)(int32_t)iw[3]
                                          baseInstance:iw[4]];
                        }
                    } else if (!dc->indexed) {
                        [enc drawPrimitives:prim
                                vertexStart:iw[2]
                                vertexCount:iw[0]
                              instanceCount:iw[1]
                               baseInstance:iw[3]];
                    }
                }
            } else if (dc->indexed == 1 && ds->index.addr) {
                MTLIndexType itype = (ds->index.format == 2) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
                size_t ib_off = 0;
                u64 ib_sz = (ds->index.end >= ds->index.addr) ? (ds->index.end - ds->index.addr + 1ull) : 131072ull;
                if (ib_sz > 67108864ull) ib_sz = 67108864ull;
                static MtlVbSlotCache g_ind_ib_sc[8];
                static u32 g_ind_ib_rr = 0;
                id<MTLBuffer> ib = mtl_mem_guest_buf(ds->index.addr, (size_t)ib_sz, 0, &ib_off);
                const int no_copy = ib != nil;
                for (u32 k = 0; !ib && k < 8u; k++) {
                    MtlVbSlotCache* sc = &g_ind_ib_sc[k];
                    if (sc->buf && ds->index.addr >= sc->addr &&
                        ds->index.addr + ib_sz <= sc->addr + sc->size) {
                        if (sc->frame == g_mtl.frame_idx || sc->buf != g_mtl.staging[slot].buf) {
                            if (sc->frame != g_mtl.frame_idx) {
                                u8 head[16];
                                if (gmem_read(sc->addr, head, 16) != 0 ||
                                    memcmp(head, (const u8*)sc->buf.contents + sc->off, 16) != 0) {
                                    continue;
                                }
                                sc->frame = g_mtl.frame_idx;
                            }
                            ib = sc->buf;
                            ib_off = sc->off + (size_t)(ds->index.addr - sc->addr);
                            break;
                        }
                    }
                }
                if (!ib) {
                    ib = mtl_mem_gpu_buf(ds->index.addr, (size_t)ib_sz, 0, &ib_off);
                    if (!ib) {
                        if (ib_sz > 4u * 1024u * 1024u && g_mtl.device) {
                            id<MTLBuffer> tb = [g_mtl.device newBufferWithLength:(size_t)ib_sz
                                                                        options:MTLResourceStorageModeShared];
                            if (tb) {
                                gmem_read(ds->index.addr, tb.contents, (size_t)ib_sz);
                                ib = tb;
                                ib_off = 0;
                            }
                        } else {
                            ib = mtl_mem_stage_guest(slot, ds->index.addr, (size_t)ib_sz, 16, &ib_off);
                        }
                    }
                    if (ib && !no_copy) {
                        g_ind_ib_sc[g_ind_ib_rr++ & 7u] = (MtlVbSlotCache){ ds->index.addr, ib_sz, g_mtl.frame_idx, ib, ib_off };
                    }
                }
                if (ib) {
                    for (u32 ri = 0; ri < actual_nrec; ri++) {
                        [enc drawIndexedPrimitives:prim
                                         indexType:itype
                                       indexBuffer:ib
                                 indexBufferOffset:ib_off
                                    indirectBuffer:ind_buf
                              indirectBufferOffset:ind_off + (size_t)ri * stride];
                    }
                }
            } else if (!dc->indexed) {
                for (u32 ri = 0; ri < actual_nrec; ri++) {
                    [enc drawPrimitives:prim
                         indirectBuffer:ind_buf
                   indirectBufferOffset:ind_off + (size_t)ri * stride];
                }
            }
        }
    } else if (made_n) {
        size_t off = 0;
        id<MTLBuffer> ib = mtl_mem_stage(g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT, made, (size_t)made_n * 4, 16, &off);
        free(made);
        const int made_line = dc->topology == 2, made_tri = dc->topology >= 6 && dc->topology <= 9;
        if (ib)
            [enc drawIndexedPrimitives:made_line ? MTLPrimitiveTypeLine : made_tri ? MTLPrimitiveTypeTriangle : prim
                            indexCount:made_n
                             indexType:MTLIndexTypeUInt32
                           indexBuffer:ib
                     indexBufferOffset:off
                         instanceCount:dc->instances ? dc->instances : 1
                            baseVertex:dc->indexed ? (NSInteger)(i32)dc->base_vertex : 0
                          baseInstance:dc->base_instance];
    } else if (dc->topology == 2 || (dc->topology >= 6 && dc->topology <= 9)) {
        /* nothing whole to draw */
    } else if (dc->indexed == 1 && ds->index.addr && dc->count) {
        const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
        MTLIndexType itype = (ds->index.format == 2) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        size_t off = 0;
        id<MTLBuffer> ib = nil;
        if (ds->index.format == 0) {
            u32 cnt = dc->count;
            u8 s_u8[2048];
            u16 s_u16[2048];
            u8* tmp8 = (cnt <= 2048) ? s_u8 : (u8*)malloc(cnt);
            u16* tmp16 = (cnt <= 2048) ? s_u16 : (u16*)malloc((size_t)cnt * 2u);
            if (tmp8 && tmp16) {
                const u64 iaddr = ds->index.addr + (u64)dc->first;
                const u8* hp = gmem_cpu_bytes(iaddr, cnt);
                if (!hp) gmem_read(iaddr, tmp8, cnt);
                {
                    const u8* src8 = hp ? hp : tmp8;
                    if (ds->index.restart) {
                        for (u32 k = 0; k < cnt; k++) {
                            u8 v = src8[k];
                            tmp16[k] = (v == 0xffu) ? 0xffffu : (u16)v;
                        }
                    } else {
                        for (u32 k = 0; k < cnt; k++) tmp16[k] = (u16)src8[k];
                    }
                    ib = mtl_mem_stage(slot, tmp16, (size_t)cnt * 2u, 16, &off);
                }
            }
            if (tmp8 != s_u8) free(tmp8);
            if (tmp16 != s_u16) free(tmp16);
        } else {
            size_t elem = (itype == MTLIndexTypeUInt16) ? 2 : 4;
            size_t bytes = (size_t)dc->count * elem;
            const u64 iaddr = ds->index.addr + (u64)dc->first * elem;
            ib = mtl_mem_guest_buf(iaddr, bytes, 0, &off);
            if (!ib) ib = mtl_mem_stage_guest(slot, iaddr, bytes, 16, &off);
        }
        if (ib) {
            [enc drawIndexedPrimitives:prim
                            indexCount:dc->count
                             indexType:itype
                           indexBuffer:ib
                     indexBufferOffset:off
                         instanceCount:dc->instances ? dc->instances : 1
                            baseVertex:(NSInteger)(i32)dc->base_vertex
                          baseInstance:dc->base_instance];
        }
    } else if (!dc->indexed) {
        [enc drawPrimitives:prim
                vertexStart:dc->first
                vertexCount:dc->count
              instanceCount:dc->instances ? dc->instances : 1
               baseInstance:dc->base_instance];
    }
    pthread_mutex_unlock(&g_mtl.lock);
}

void mtl_render_draw_texture(const DsState* ds, const DrawTexture* t) {
    (void)ds;
    if (t) LOG_LIMIT(8, "mtl: draw-tex called!\n");
}

void mtl_render_discard(const DsState* ds, u32 targets) {
    if (!ds) return;
    /* Mark discarded targets so the next load avoids reading stale DRAM (TBDR win) */
    for (u32 i = 0; i < ds->tgt.count && i < DS_TARGETS_MAX; i++) {
        if ((targets & (1u << i)) && ds->tgt.color[i].gva) {
            MtlTex* mt = mtl_tex_find_by_gva(ds->tgt.color[i].gva, 0, 0);
            if (mt) mt->discarded = 1;
        }
    }
    if ((targets & (1u << 8)) && ds->tgt.depth.gva) {
        MtlTex* dt = mtl_tex_find_by_gva(ds->tgt.depth.gva, 0, 0);
        if (dt) dt->discarded = 1;
    }
    g_mtl.rp_discard_mask |= targets;
}

/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Graphics pipeline libraries: the choice and the dynamic pre-rasterization state (pipeline_parts.h) */
#include "nx/gpu/vk/pipeline_parts.h"
#include "nx/runtime/platform/tracy.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void vk_gpl_bans(VkGplDevice* d, VkBanSay say) {
#define EDS3 "VK_EXT_extended_dynamic_state3.extendedDynamicState3"
    const struct {
        const char* key;
        int* member;
    } members[] = {
        {EDS3 "PolygonMode", &d->polygon},
        {EDS3 "DepthClampEnable", &d->depth_clamp},
        {EDS3 "DepthClipEnable", &d->depth_clip},
        {EDS3 "ProvokingVertexMode", &d->provoking},
        {EDS3 "ConservativeRasterizationMode", &d->conservative_mode},
        {EDS3 "ExtraPrimitiveOverestimationSize", &d->conservative_size},
        {"VK_EXT_extended_dynamic_state2.extendedDynamicState2PatchControlPoints", &d->patch},
    };
    for (size_t i = 0; i < sizeof members / sizeof *members; i++)
        if (vk_ban(members[i].key, *members[i].member, say)) *members[i].member = 0;
    d->depth_range_ban = vk_ban(EDS3 "DepthClipNegativeOneToOne", d->depth_range, say);
    if (d->depth_range_ban) d->depth_range = 0;
#undef EDS3
}

float vk_conservative_dilation(u32 conservative, float most, char* line, size_t n) {
    float asked = conservative > 1 ? (float)(conservative - 1) * 0.25f : 0.0f;
    float drawn = asked < most ? asked : most;
    if (n) line[0] = 0;
    if (drawn < asked)
        snprintf(line, n,
                 "vulkan: a conservative raster dilation of %.2f pixels is drawn as %.2f, the most this device "
                 "overestimates by (maxExtraPrimitiveOverestimationSize): the pixels between the two are left out",
                 (double)asked, (double)drawn);
    return drawn;
}
void vk_depth_range_line(const VkGplDevice* d, u32 dyn_pr, char* line, size_t n) {
    if (dyn_pr & VK_DYN_PR_DEPTH_RANGE) {
        snprintf(line, n,
                 "vulkan: a depth range of -1 to 1 is the device's (VK_EXT_depth_clip_control, as dynamic state)");
        return;
    }
    char why[160];
    if (!d->depth_clip_control)
        snprintf(why, sizeof why, "the device has no VK_EXT_depth_clip_control");
    else if (d->depth_range_ban)
        snprintf(why, sizeof why,
                 "extension_bans.txt:%u holds for extendedDynamicState3DepthClipNegativeOneToOne on this driver",
                 (unsigned)d->depth_range_ban);
    else if (!d->depth_range)
        snprintf(why, sizeof why, "the device has no extendedDynamicState3DepthClipNegativeOneToOne");
    else
        snprintf(why, sizeof why, "graphics pipeline libraries are off, and their dynamic state with them");
    snprintf(line, n,
             "vulkan: a depth range of -1 to 1 is made by the last stage before rasterization, z = (z + w) / 2 (%s)",
             why);
}

int vk_gpl_choose(const VkGplDevice* d, u32* dyn_pr, char* line, size_t n) {
    /* a link without fast linking compiles, so it would save nothing; without independent interpolation the
       pre-rasterization and fragment parts must agree on decorations the translator doesn't promise, and
       vkd3d-proton leaves the extension off without it too */
    const char* off = !d->setting                     ? "pipeline_libraries=0"
                      : !d->has_ext                   ? "the device has no VK_EXT_graphics_pipeline_library"
                      : !d->library                   ? "the device has VK_EXT_graphics_pipeline_library without "
                                                        "graphicsPipelineLibrary"
                      : !d->fast_link                 ? "the device links pipeline libraries without fast linking"
                      : !d->independent_interpolation ? "the device has no independent interpolation decorations for "
                                                        "pipeline libraries"
                                                      : NULL;
    *dyn_pr = 0;
    if (off) {
        SNX_ZONE_T(z, "vk pipe libraries choice", "off: %s", off);
        snprintf(line, n, "vulkan: graphics pipeline libraries off (%s): each pipeline compiles its shaders whole", off);
        return 0;
    }
    if (d->polygon) *dyn_pr |= VK_DYN_PR_POLYGON;
    if (d->depth_clamp) *dyn_pr |= VK_DYN_PR_DEPTH_CLAMP;
    if (d->provoking && d->has_provoking_last) *dyn_pr |= VK_DYN_PR_PROVOKING;
    if (d->conservative_mode && d->conservative_size && d->has_conservative) *dyn_pr |= VK_DYN_PR_CONSERVATIVE;
    if (d->patch) *dyn_pr |= VK_DYN_PR_PATCH;
    if (d->depth_range && d->depth_clip_control) *dyn_pr |= VK_DYN_PR_DEPTH_RANGE;
    if (d->depth_clip && d->has_depth_clip_enable && (*dyn_pr & VK_DYN_PR_DEPTH_CLAMP)) *dyn_pr |= VK_DYN_PR_DEPTH_CLIP;
    static const char* const names[7] = {
        "polygon mode",         "depth clamp", "provoking vertex", "conservative rasterization",
        "patch control points", "depth range", "depth clip"};
    char dyn[192];
    size_t at = 0;
    [[maybe_unused]] int nstates = 0;
    dyn[0] = 0;
    for (int i = 0; i < 7; i++)
        if (*dyn_pr >> i & 1) {
            ++nstates;
            if (at < sizeof dyn)
                at += (size_t)snprintf(dyn + at, sizeof dyn - at, "%s%s", at ? ", " : "", names[i]);
        }
    snprintf(line, n,
             "vulkan: graphics pipeline libraries on: a new pipeline links the parts of its shaders, each compiled "
             "once, and is optimized in the background; dynamic pre-rasterization state: %s",
             at ? dyn : "none");
    SNX_ZONE_T(z, "vk pipe libraries choice", "on, with %d dynamic states", nstates);
    return 1;
}

void vk_pipe_part_src(u32 part, const void* key, PipeKey* out) {
    memset(out, 0, sizeof *out); /* PipeKey's bytes are compared and hashed */
    if (part == VK_PART_VI) {
        const PipeViKey* vi = key;
        out->topo_class = vi->topo_class;
        out->vi = vi->vi;
        out->fetch = vi->fetch;
        out->heaps = vi->heaps;
    } else if (part == VK_PART_PR) {
        const PipePrKey* pr = key;
        out->vs = pr->vs;
        out->tcs = pr->tcs;
        out->tes = pr->tes;
        out->gs = pr->gs;
        out->arrays = pr->arrays;
        out->patch = pr->patch;
        out->polygon = pr->polygon;
        out->depth_clamp = pr->depth_clamp;
        out->depth_clip = pr->depth_clip;
        out->provoking_last = pr->provoking_last;
        out->conservative = pr->conservative;
        for (u32 s = 0; s < 5; s++) out->cb_addr[s] = pr->cb_addr[s];
        memcpy(out->vs_fetch, pr->vs_fetch, sizeof out->vs_fetch);
        out->heaps = pr->heaps;
    } else if (part == VK_PART_FS) {
        const PipeFsKey* f = key;
        out->fs = f->fs;
        out->arrays = f->arrays;
        out->fs_spec = f->spec;
        out->feedback = f->feedback;
        out->sample_shading = f->sample_shading;
        out->samples = f->samples;
        out->sample_off = f->sample_off;
        out->alpha_to_coverage = f->alpha_to_coverage;
        out->alpha_to_one = f->alpha_to_one;
        out->coverage = f->coverage;
        for (u32 s = 0; s < 5; s++) out->cb_addr[s] = f->cb_addr[s];
        out->heaps = f->heaps;
    } else {
        const PipeFoKey* fo = key;
        out->ncolor = fo->ncolor;
        for (u32 i = 0; i < 8; i++) {
            out->color[i] = fo->color[i];
            out->blend[i].en = fo->blend[i].en;
            out->blend[i].sc = fo->blend[i].sc;
            out->blend[i].dc = fo->blend[i].dc;
            out->blend[i].cop = fo->blend[i].cop;
            out->blend[i].sa = fo->blend[i].sa;
            out->blend[i].da = fo->blend[i].da;
            out->blend[i].aop = fo->blend[i].aop;
            out->blend[i].mask = fo->blend[i].mask;
        }
        out->depth = fo->depth;
        out->stencil = fo->stencil;
        out->logic_op = fo->logic_op;
        out->samples = fo->samples;
        out->sample_off = fo->sample_off;
        out->alpha_to_coverage = fo->alpha_to_coverage;
        out->alpha_to_one = fo->alpha_to_one;
        out->sample_shading = fo->sample_shading;
        out->feedback = fo->feedback;
        out->coverage = fo->coverage;
        out->advanced = fo->advanced;
        out->heaps = fo->heaps;
        /* the masks hold already whether there is a fragment program: any one passes them through */
        out->fs = (VkShaderModule)(uintptr_t)1;
    }
}

/* every dynamic state a draw pipeline can have, in the order pipe_create always listed them (a pipeline cache entry
   depends on it), with the part that holds it (the specification's "Graphics Pipeline Library" says which state each
   part holds) and when it is there */
enum {
    DYN_ALWAYS,
    DYN_FEEDBACK,
    DYN_STRIDE,
    DYN_VERTEX_INPUT,
    DYN_PR,
    DYN_PR_TESS,
    DYN_CLAMP_RANGE,
    DYN_RATE_PALETTE,
    DYN_BLEND
};
static const struct {
    VkDynamicState state;
    u32 part; /* VK_PART_* */
    u32 when; /* DYN_*: for DYN_PR and DYN_PR_TESS also the VK_DYN_PR_* bit, from bit 8 */
} g_dyn_states[] = {
    {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_CULL_MODE, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_FRONT_FACE, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_PART_VI, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_STENCIL_OP, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_PART_VI, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_LINE_WIDTH, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_BIAS, VK_PART_PR, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_PART_FO, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_DEPTH_BOUNDS, VK_PART_FS, DYN_ALWAYS},
    {VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT, VK_PART_FS | VK_PART_FO, DYN_FEEDBACK},
    {VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_PART_VI, DYN_STRIDE},
    {VK_DYNAMIC_STATE_VERTEX_INPUT_EXT, VK_PART_VI, DYN_VERTEX_INPUT},
    {VK_DYNAMIC_STATE_POLYGON_MODE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_POLYGON << 8},
    {VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_DEPTH_CLAMP << 8},
    {VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_DEPTH_CLIP << 8},
    {VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_PROVOKING << 8},
    {VK_DYNAMIC_STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_CONSERVATIVE << 8},
    {VK_DYNAMIC_STATE_EXTRA_PRIMITIVE_OVERESTIMATION_SIZE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_CONSERVATIVE << 8},
    {VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT, VK_PART_PR, DYN_PR_TESS | VK_DYN_PR_PATCH << 8},
    {VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT, VK_PART_PR, DYN_PR | VK_DYN_PR_DEPTH_RANGE << 8},
    {VK_DYNAMIC_STATE_DEPTH_CLAMP_RANGE_EXT, VK_PART_PR, DYN_CLAMP_RANGE},
    {VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV, VK_PART_PR, DYN_RATE_PALETTE},
    {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_PART_FO, DYN_BLEND},
    {VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_PART_FO, DYN_BLEND},
    {VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT, VK_PART_FO, DYN_BLEND},
};
typedef char dyn_states_fit[sizeof g_dyn_states / sizeof *g_dyn_states <= VK_PIPE_DYN_MAX ? 1 : -1];

void vk_pipe_unwritten_targets(PipeKey* k) {
    for (u32 i = 0; i < k->ncolor && i < 8; i++) {
        if (k->blend[i].mask || (!i && k->alpha_to_coverage) || k->coverage_to_color == i + 1) continue;
        k->color[i] = 0;
        k->blend[i].en = k->blend[i].sc = k->blend[i].dc = k->blend[i].cop = 0;
        k->blend[i].sa = k->blend[i].da = k->blend[i].aop = 0;
    }
}
int vk_pipe_blend_key(const PipeKey* k, PipeKey* out) {
    if (!k->ncolor || k->advanced.operation) return 0;
    *out = *k;
    for (u32 i = 0; i < 8; i++) {
        out->blend[i].en = out->blend[i].sc = out->blend[i].dc = out->blend[i].cop = 0;
        out->blend[i].sa = out->blend[i].da = out->blend[i].aop = 0;
        out->blend[i].mask = i < k->ncolor ? PIPE_BLEND_DYNAMIC : 0;
    }
    return 1;
}
int vk_pipe_blend_dynamic(const PipeKey* k) { return k->ncolor && (k->blend[0].mask & PIPE_BLEND_DYNAMIC); }
u32 vk_pipe_dynamic(u32 parts, const PipeDynIn* in, VkDynamicState* out) {
    u32 n = 0;
    for (u32 i = 0; i < sizeof g_dyn_states / sizeof *g_dyn_states; i++) {
        u32 when = g_dyn_states[i].when & 0xFF, bit = g_dyn_states[i].when >> 8;
        int on = when == DYN_ALWAYS         ? 1
                 : when == DYN_FEEDBACK     ? in->feedback_dynamic
                 : when == DYN_STRIDE       ? in->stride
                 : when == DYN_VERTEX_INPUT ? in->vertex_input
                 : when == DYN_CLAMP_RANGE  ? in->clamp_range
                 : when == DYN_RATE_PALETTE ? in->rate_palette
                 : when == DYN_BLEND        ? in->blend
                 : when == DYN_PR           ? (in->dyn_pr & bit) != 0
                                            : (in->dyn_pr & bit) && in->tess;
        if (in->mesh && g_dyn_states[i].part == VK_PART_VI) on = 0; /* a mesh pipeline has no vertex input state */
        if (on && (g_dyn_states[i].part & parts)) out[n++] = g_dyn_states[i].state;
    }
    return n;
}

u32 vk_pipe_fs_spec(u32 declared, int alpha_test, u32 alpha_func, int lower_left, int sprite_origin, int plain) {
    u32 spec = 0;
    if ((declared >> SH_SPEC_ALPHA & 1) && alpha_test) spec |= SH_SPEC_ALPHA_ALWAYS ^ (alpha_func & PIPE_SPEC_ALPHA);
    if ((declared >> SH_SPEC_LOWER_LEFT & 1) && lower_left) spec |= PIPE_SPEC_LOWER_LEFT;
    if ((declared >> SH_SPEC_SPRITE_FLIP & 1) && !sprite_origin == !lower_left) spec |= PIPE_SPEC_SPRITE_FLIP;
    if ((declared >> SH_SPEC_DRAW_VARYING & 1) && plain) spec |= PIPE_SPEC_DRAW_VARYING;
    return spec;
}
void vk_pipe_fs_spec_values(u32 fs_spec, u32 values[SH_SPEC_COUNT]) {
    values[SH_SPEC_ALPHA] = SH_SPEC_ALPHA_ALWAYS ^ (fs_spec & PIPE_SPEC_ALPHA);
    values[SH_SPEC_LOWER_LEFT] = (fs_spec & PIPE_SPEC_LOWER_LEFT) != 0;
    values[SH_SPEC_SPRITE_FLIP] = (fs_spec & PIPE_SPEC_SPRITE_FLIP) != 0;
    values[SH_SPEC_DRAW_VARYING] = (fs_spec & PIPE_SPEC_DRAW_VARYING) != 0;
}

/* an attribute's 16 bits of PipeKey.vs_fetch: bit 15 that its format is named, and the 12 format fields of its
   record word below */
#define PIPE_FETCH_NAMED 0x8000u
void vk_pipe_vs_fetch(u32 mask, const u32 word[32], u32 vs_fetch[16]) {
    for (u32 i = 0; i < 16; i++) vs_fetch[i] = 0;
    for (u32 m = mask; m; m &= m - 1) {
        const u32 i = (u32)snx_ctz64(m);
        vs_fetch[i / 2] |= (PIPE_FETCH_NAMED | (word[i] & SH_ATTR_FORMAT_MASK) >> SH_ATTR_SIZE_SHIFT) << (i % 2 * 16);
    }
}
int vk_pipe_vs_fetch_values(const u32 vs_fetch[16], u32 values[32]) {
    u32 any = 0;
    for (u32 i = 0; i < 32; i++) {
        const u32 bits = vs_fetch[i / 2] >> (i % 2 * 16) & 0xFFFFu;
        values[i] = bits & PIPE_FETCH_NAMED ? SH_FETCH_KNOWN | (bits & 0xFFFu) << SH_ATTR_SIZE_SHIFT : 0;
        any |= bits;
    }
    return any != 0;
}

void vk_pipe_split(const PipeKey* k, VkShaderModule fs, const PipeSplitDevice* d, PipeViKey* vi, PipePrKey* pr,
                   PipeFsKey* f, PipeFoKey* fo) {
    *vi = (PipeViKey){0};
    vi->topo_class = k->topo_class;
    vi->vi = k->vi;
    vi->fetch = k->fetch;
    vi->heaps = k->heaps;

    *pr = (PipePrKey){0};
    pr->vs = k->vs;
    pr->tcs = k->tcs;
    pr->tes = k->tes;
    pr->gs = k->gs;
    pr->arrays = k->arrays & VK_ARRAYS_PR;
    pr->heaps = k->heaps;
    const u32 fs_set = SHADER_VK_SET_FS; /* the set of pipe_info's fifth module, the fragment program */
    for (u32 s = 0; s < 5; s++) pr->cb_addr[s] = s == fs_set ? 0 : k->cb_addr[s];
    memcpy(pr->vs_fetch, k->vs_fetch, sizeof pr->vs_fetch);
    if (!(d->dyn_pr & VK_DYN_PR_PATCH)) pr->patch = k->patch;
    if (!(d->dyn_pr & VK_DYN_PR_POLYGON)) pr->polygon = k->polygon;
    if (!(d->dyn_pr & VK_DYN_PR_DEPTH_CLAMP)) pr->depth_clamp = k->depth_clamp;
    if (!(d->dyn_pr & VK_DYN_PR_DEPTH_CLIP)) pr->depth_clip = k->depth_clip;
    if (!(d->dyn_pr & VK_DYN_PR_PROVOKING)) pr->provoking_last = k->provoking_last;
    if (!(d->dyn_pr & VK_DYN_PR_CONSERVATIVE)) pr->conservative = k->conservative;

    *f = (PipeFsKey){0};
    f->fs = fs;
    f->arrays = k->arrays & VK_ARRAYS_FS;
    f->spec = k->fs_spec;
    f->heaps = k->heaps;
    f->cb_addr[fs_set] = k->cb_addr[fs_set];
    if (!d->feedback_dynamic) f->feedback = k->feedback;
    if (k->sample_shading) {
        f->sample_shading = k->sample_shading;
        f->samples = k->samples;
        f->sample_off = k->sample_off;
        f->alpha_to_coverage = k->alpha_to_coverage;
        f->alpha_to_one = k->alpha_to_one;
        f->coverage = k->coverage;
    }

    *fo = (PipeFoKey){0};
    fo->ncolor = k->ncolor;
    for (u32 i = 0; i < 8; i++) fo->color[i] = k->color[i];
    fo->depth = k->depth;
    fo->stencil = k->stencil;
    for (u32 i = 0; i < 8; i++) {
        fo->blend[i].en = k->blend[i].en;
        fo->blend[i].sc = k->blend[i].sc;
        fo->blend[i].dc = k->blend[i].dc;
        fo->blend[i].cop = k->blend[i].cop;
        fo->blend[i].sa = k->blend[i].sa;
        fo->blend[i].da = k->blend[i].da;
        fo->blend[i].aop = k->blend[i].aop;
        /* the dynamic blend's mark stays: the draw sets the masks then, 0 without a fragment program */
        fo->blend[i].mask = k->fs ? k->blend[i].mask : k->blend[i].mask & PIPE_BLEND_DYNAMIC;
    }
    fo->logic_op = k->logic_op;
    fo->samples = k->samples;
    fo->sample_off = k->sample_off;
    fo->alpha_to_coverage = k->alpha_to_coverage;
    fo->alpha_to_one = k->alpha_to_one;
    fo->sample_shading = k->sample_shading;
    if (!d->feedback_dynamic) fo->feedback = k->feedback;
    fo->coverage = k->coverage;
    fo->advanced = k->advanced;
    fo->heaps = k->heaps;
}

/* out's text from at, which may be past its end (the text is then cut): where the next one goes */
[[gnu::format(printf, 4, 5)]] static size_t key_say(char* out, size_t n, size_t at, const char* fmt, ...);
static size_t key_say(char* out, size_t n, size_t at, const char* fmt, ...) {
    va_list ap;
    int wrote;
    if (at >= n) return at;
    va_start(ap, fmt);
    wrote = vsnprintf(out + at, n - at, fmt, ap);
    va_end(ap);
    return wrote < 0 ? n : at + (size_t)wrote;
}
void vk_pipe_key_text(const PipeKey* k, char* out, size_t n) {
    size_t at = 0;
    if (!n) return;
    out[0] = 0;
    if (!k->ncolor) at = key_say(out, n, at, "no color targets");
    for (u32 i = 0; i < k->ncolor && i < 8; i++)
        at = key_say(out, n, at, "%s%u%s", i ? " " : "color formats ", k->color[i], k->blend[i].en ? "+blend" : "");
    const u32 samples = k->samples ? k->samples : 1;
    at = key_say(out, n, at, ", depth %u, stencil %u, %u sample%s", k->depth, k->stencil, samples,
                 samples > 1 ? "s" : "");
    if (k->mesh)
        at = key_say(out, n, at, ", mesh");
    else
        at = key_say(out, n, at, ", topology class %u", k->topo_class);
    if (k->tes) at = key_say(out, n, at, ", %u control points", k->patch);
    if (k->polygon) at = key_say(out, n, at, ", polygon mode %u", k->polygon);
    if (k->fs_spec) at = key_say(out, n, at, ", fragment specialization %#x", k->fs_spec);
    u32 named = 0;
    for (u32 i = 0; i < 32; i++) named += k->vs_fetch[i / 2] >> (i % 2 * 16) & PIPE_FETCH_NAMED ? 1 : 0;
    if (named) at = key_say(out, n, at, ", %u fetched attribute formats", named);
    if (k->logic_op) at = key_say(out, n, at, ", logic op %u", k->logic_op - 1);
    if (k->advanced.operation) at = key_say(out, n, at, ", advanced blend %u", k->advanced.operation);
    if (k->alpha_to_coverage) at = key_say(out, n, at, ", alpha to coverage");
    if (k->sample_shading) at = key_say(out, n, at, ", every sample shaded");
    if (k->conservative) at = key_say(out, n, at, ", conservative");
    if (k->depth_clamp) at = key_say(out, n, at, ", depth clamp");
    if (k->depth_clip) at = key_say(out, n, at, ", depth clip %s", k->depth_clip == 2 ? "on" : "off");
    if (k->provoking_last) at = key_say(out, n, at, ", the last vertex provokes");
    if (k->feedback) key_say(out, n, at, ", a feedback loop");
}

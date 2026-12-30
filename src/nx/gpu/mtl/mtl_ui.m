/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The on-screen controls, the stats, the showcase and the game's menu over a presented frame: the quads that they give
   (nx/runtime/platform/ui.h), drawn with the shaders of the Vulkan renderer (gpu/vk/ui.c), which SPIRV-Cross makes Metal
   text of one time. Each frame sends all its quads: over a game they are some hundred, of 20 bytes each */
#import "nx/gpu/mtl/mtl_internal.h"
#include <spirv_cross_c.h>
#include <string.h>
#include "common/utilities/font.h"
#include "common/utilities/overlay.h"
#include "common/utilities/stats.h"
#include "common/utilities/vpad_showcase.h"
#include "gui/icons.h"
#include "nx/gpu/vk/ui_spv.h"
#include "nx/runtime/platform/backend.h"
#include "nx/runtime/platform/hud.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/prepare_screen.h"

enum { UI_QUADS = 4096, UI_GLYPH_BYTES = (256 + 2 * GUI_ICON_COUNT) * 16, UI_OUTLINE_PARTS = 16 };
enum { UI_PLAIN, UI_SPARSE, UI_FADED, UI_PIPES };
enum { UI_VB_QUADS = 0, UI_VB_PUSH = 1, UI_VB_RING = 2, UI_FB_PUSH = 0, UI_FB_GLYPHS = 1 };
/* ui.vert's push constants */
typedef struct {
    float w, h;
    u32 ring, slow, slow_from, ground;
    float fade;
    u32 ring_at;
} UiPush;

static struct {
    int tried;
    id<MTLRenderPipelineState> pipes[UI_PIPES];
    id<MTLSamplerState> samplers[2]; /* blended, and the nearest texel */
    id<MTLBuffer> glyphs;
    id<MTLTexture> atlas, image;
    u32 atlas_version, image_version;
} g_ui;
static SnxUiQuad g_quads[UI_QUADS];

static id<MTLLibrary> ui_library(const u32* spv, u64 bytes, SpvExecutionModel stage) {
    spvc_context ctx = NULL;
    spvc_parsed_ir ir = NULL;
    spvc_compiler comp = NULL;
    spvc_compiler_options opts = NULL;
    const char* text = NULL;
    id<MTLLibrary> lib = nil;
    if (spvc_context_create(&ctx) != SPVC_SUCCESS) return nil;
    if (spvc_context_parse_spirv(ctx, spv, bytes / 4, &ir) == SPVC_SUCCESS &&
        spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &comp) == SPVC_SUCCESS &&
        spvc_compiler_create_compiler_options(comp, &opts) == SPVC_SUCCESS) {
        const int vertex = stage == SpvExecutionModelVertex;
        spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_VERSION, SPVC_MAKE_MSL_VERSION(2, 4, 0));
        spvc_compiler_options_set_bool(opts, SPVC_COMPILER_OPTION_FLIP_VERTEX_Y, vertex);
        spvc_compiler_install_compiler_options(comp, opts);
        const spvc_msl_resource_binding at[] = {
            {.stage = stage, .desc_set = SPVC_MSL_PUSH_CONSTANT_DESC_SET, .binding = SPVC_MSL_PUSH_CONSTANT_BINDING,
             .msl_buffer = vertex ? UI_VB_PUSH : UI_FB_PUSH},
            {.stage = stage, .binding = vertex ? 2 : 1, .msl_buffer = vertex ? UI_VB_RING : UI_FB_GLYPHS},
            {.stage = stage, .binding = 0}};
        for (u32 i = 0; i < 3; i++) spvc_compiler_msl_add_resource_binding(comp, &at[i]);
        if (spvc_compiler_compile(comp, &text) == SPVC_SUCCESS) {
            NSError* err = nil;
            lib = [g_mtl.device newLibraryWithSource:@(text) options:nil error:&err];
            if (!lib) WARN("mtl: the overlay's shader does not compile: %s\n", err.localizedDescription.UTF8String);
        }
    }
    if (!text) WARN("mtl: the overlay's shader does not convert: %s\n", spvc_context_get_last_error_string(ctx));
    spvc_context_destroy(ctx);
    return lib;
}

static int ui_make(MTLPixelFormat target) {
    if (g_ui.tried) return g_ui.pipes[UI_FADED] != nil;
    g_ui.tried = 1;
    id<MTLLibrary> vs = ui_library(snx_ui_vs_spv, snx_ui_vs_spv_size, SpvExecutionModelVertex);
    id<MTLLibrary> fs = ui_library(snx_ui_fs_spv, snx_ui_fs_spv_size, SpvExecutionModelFragment);
    if (!vs || !fs) return 0;
    MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
    static const struct { MTLVertexFormat format; size_t at; } in[4] = {
        {MTLVertexFormatShort2, offsetof(SnxUiQuad, x)}, {MTLVertexFormatUShort2, offsetof(SnxUiQuad, w)},
        {MTLVertexFormatUShort4, offsetof(SnxUiQuad, u)}, {MTLVertexFormatUInt, offsetof(SnxUiQuad, bits)}};
    for (u32 i = 0; i < 4; i++) {
        vd.attributes[i].format = in[i].format;
        vd.attributes[i].offset = in[i].at;
        vd.attributes[i].bufferIndex = UI_VB_QUADS;
    }
    vd.layouts[UI_VB_QUADS].stride = sizeof(SnxUiQuad);
    vd.layouts[UI_VB_QUADS].stepFunction = MTLVertexStepFunctionPerInstance;
    for (u32 i = 0; i < UI_PIPES; i++) {
        /* ui.frag's MODE: 0 plain, 2 what is not drawn is clear and blended away */
        const u32 mode = i == UI_SPARSE ? 2 : 0;
        const bool fade = i == UI_FADED;
        MTLFunctionConstantValues* c = [MTLFunctionConstantValues new];
        [c setConstantValue:&mode type:MTLDataTypeUInt atIndex:0];
        [c setConstantValue:&fade type:MTLDataTypeBool atIndex:4];
        NSError* err = nil;
        MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [vs newFunctionWithName:@"main0"];
        d.fragmentFunction = [fs newFunctionWithName:@"main0" constantValues:c error:&err];
        d.vertexDescriptor = vd;
        MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[0];
        a.pixelFormat = target;
        a.blendingEnabled = i != UI_PLAIN;
        a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorOne;
        a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        if (d.fragmentFunction) g_ui.pipes[i] = [g_mtl.device newRenderPipelineStateWithDescriptor:d error:&err];
        if (!g_ui.pipes[i]) {
            WARN("mtl: no pipeline for the overlay: %s\n", err.localizedDescription.UTF8String);
            return 0;
        }
    }
    for (u32 i = 0; i < 2; i++) {
        MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
        s.normalizedCoordinates = NO;
        s.minFilter = s.magFilter = i ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
        g_ui.samplers[i] = [g_mtl.device newSamplerStateWithDescriptor:s];
    }
    g_ui.glyphs = [g_mtl.device newBufferWithLength:UI_GLYPH_BYTES options:MTLResourceStorageModeShared];
    memcpy(g_ui.glyphs.contents, gui_vga_font, 256 * 16);
    memcpy((u8*)g_ui.glyphs.contents + 256 * 16, gui_icon_font, 2 * GUI_ICON_COUNT * 16);
    return 1;
}

static id<MTLTexture> ui_texture(const void* px, u32 w, u32 h) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [g_mtl.device newTextureWithDescriptor:d];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)w * 4];
    return t;
}
/* the pictures that changed since the last frame. Under ui_lock */
static void ui_textures(void) {
    int w, h;
    u32 version;
    const void* px = ui_atlas(&w, &h, &version);
    if (px && version != g_ui.atlas_version) {
        g_ui.atlas = ui_texture(px, (u32)w, (u32)h);
        g_ui.atlas_version = version;
        ui_atlas_done();
    }
    px = ui_image_get(&version);
    if (version != g_ui.image_version) {
        g_ui.image = px ? ui_texture(px, SNX_UI_IMAGE_W, SNX_UI_IMAGE_H) : nil;
        g_ui.image_version = version;
    }
}

/* the parts' quads, in gpu/vk/ui.c's order. Under ui_lock */
static int ui_list(int sw, int sh, const int safe[4], u32 presents, u64 now) {
    SnxUiList list = {g_quads, 0, UI_QUADS};
    int px, py, scale, first, end;
    float stats[4];
    ui_dirty_begin(g_quads);
    overlay_place(sw, sh, &px, &py, &scale);
    if (prepare_screen_shown())
        prepare_screen_draw(&list, sw, sh, safe, overlay_display_percent());
    else {
        vpad_draw(&list, safe, scale);
        vpad_showcase_draw(&list, safe, vpad_showcase_fps(presents, now), scale);
        stats_draw(&list, safe, scale, now);
    }
    hud_draw(&list, safe, stats_scale(scale), stats_box_drawn(stats) ? stats : NULL, now / 1000000u);
    overlay_draw(&list, sw, sh, now);
    ui_dirty_end(&first, &end);
    return list.n;
}

static int fade_of(const SnxUiFade* fades, int n, int quad) {
    for (int k = 0; k < n; k++)
        if (quad >= fades[k].first && quad < fades[k].end) return k;
    return -1;
}

/* a frame of the game was presented: the stats' GPU numbers. It takes ui_lock */
void mtl_ui_frame(u64 now) {
    const SnxStatsGpu gpu = {.busy_ns = atomic_load_explicit(&g_mtl.gpu_busy_ns, memory_order_relaxed),
                             .timed = 1,
                             .vram = g_mtl.device.currentAllocatedSize,
                             .vram_budget = g_mtl.device.recommendedMaxWorkingSetSize,
                             .compiled = atomic_load_explicit(&g_mtl.stat_pso_ok, memory_order_relaxed)};
    stats_frame(now, &gpu);
}

/* the layer into the pass that enc records, over a picture of sw x sh */
void mtl_ui_draw(id<MTLRenderCommandEncoder> enc, MTLPixelFormat target, int sw, int sh) {
    if (!ui_make(target)) return;
    const int safe[4] = {0, 0, sw, sh};
    SnxUiFade fades[SNX_UI_FADES];
    u8 ring_bytes[SNX_UI_RING_MAX];
    ui_lock();
    ui_textures();
    const int n = ui_list(sw, sh, safe, (u32)atomic_load_explicit(&g_mtl.frames_completed, memory_order_relaxed), plat_ns());
    const int nfades = ui_fades(fades);
    const SnxUiRing* ring = ui_ring();
    memcpy(ring_bytes, ring->height, sizeof ring_bytes);
    UiPush push = {(float)sw, (float)sh, (u32)ring->head | (u32)ring->n << 16, ring->slow, ring->slow_from, ui_ground(), 1.0f, 0};
    id<MTLBuffer> quads = n ? [g_mtl.device newBufferWithBytes:g_quads length:(NSUInteger)n * sizeof *g_quads options:MTLResourceStorageModeShared] : nil;
    ui_unlock();
    if (!quads || !g_ui.atlas) return;
    [enc setViewport:(MTLViewport){0, 0, sw, sh, 0, 1}];
    [enc setVertexBuffer:quads offset:0 atIndex:UI_VB_QUADS];
    [enc setVertexBytes:ring_bytes length:sizeof ring_bytes atIndex:UI_VB_RING];
    [enc setVertexBytes:&push length:sizeof push atIndex:UI_VB_PUSH];
    [enc setFragmentBuffer:g_ui.glyphs offset:0 atIndex:UI_FB_GLYPHS];
    for (int i = 0, run; i < n; i = run) {
        /* a run: quads of one pipeline, one sampler, as many vertices and one fade */
        u32 pipe = 0, sample = 0, vertices = 0;
        int fade = -1;
        for (run = i; run < n; run++) {
            const SnxUiQuad* q = &g_quads[run];
            const u32 ink = ui_q_bits(q, UI_Q_INK, 3), s = ui_q_bits(q, UI_Q_SAMPLE, 2);
            const int full = ink == UI_SOLID || ink == UI_RING || ((ink == UI_GLYPH || ink == UI_ICON) && ui_q_bits(q, UI_Q_BACKED, 1));
            const int f = full ? fade_of(fades, nfades, run) : -1;
            const u32 p = !full ? UI_SPARSE : f >= 0 ? UI_FADED : UI_PLAIN;
            const int outline = ink == UI_SHAPE && !(q->uw & (UI_SHAPE_FILLED | UI_SHAPE_BARE)) && q->u <= UI_SHAPE_CROSS;
            const u32 v = outline ? 6 * UI_OUTLINE_PARTS : 6;
            if (run == i) pipe = p, sample = s, vertices = v, fade = f;
            else if (p != pipe || s != sample || v != vertices || f != fade) break;
        }
        id<MTLTexture> tex = sample == UI_IMAGE ? g_ui.image : g_ui.atlas;
        if (!tex) continue;
        push.fade = fade >= 0 ? (float)fades[fade].alpha / 255.0f : 1.0f;
        [enc setRenderPipelineState:g_ui.pipes[pipe]];
        [enc setFragmentBytes:&push length:sizeof push atIndex:UI_FB_PUSH];
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:g_ui.samplers[sample == UI_SHARP] atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices instanceCount:(NSUInteger)(run - i) baseInstance:(NSUInteger)i];
    }
}

void mtl_ui_shutdown(void) {
    for (u32 i = 0; i < UI_PIPES; i++) g_ui.pipes[i] = nil;
    g_ui.samplers[0] = g_ui.samplers[1] = nil;
    g_ui.glyphs = nil;
    g_ui.atlas = g_ui.image = nil;
    g_ui.tried = 0;
    g_ui.atlas_version = g_ui.image_version = 0;
}

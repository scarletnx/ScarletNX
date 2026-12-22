/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal presentation via CAMetalLayer: owns SDL_MetalView, uploads guest framebuffers (linear or Maxwell
   block-linear) through the shared staging ring, and renders them with a fullscreen triangle (crop + flip flags). */
#import "nx/gpu/mtl/mtl_internal.h"
#import <QuartzCore/QuartzCore.h>
#if !TARGET_OS_IPHONE
#import <AppKit/AppKit.h>
#endif
#include <string.h>
#include "nx/gpu/texture/blocklinear.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/memory/mem.h"
#include "nx/runtime/platform/backend.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"

static NSString* const kPresentMSL = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct PresentUniforms {\n"
    "    float4 uv_rect; /* x0, y0, x1, y1 */\n"
    "    uint transform; /* bit 0: flip H, bit 1: flip V */\n"
    "};\n"
    "struct VsOut {\n"
    "    float4 pos [[position]];\n"
    "    float2 uv;\n"
    "};\n"
    "vertex VsOut present_vs(uint vid [[vertex_id]], constant PresentUniforms& u [[buffer(0)]]) {\n"
    "    float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? 3.0 : -1.0);\n"
    "    float2 uv = float2((vid == 1) ? 2.0 : 0.0, (vid == 2) ? -1.0 : 1.0);\n"
    "    if (u.transform & 1u) uv.x = 1.0 - uv.x;\n"
    "    if (u.transform & 2u) uv.y = 1.0 - uv.y;\n"
    "    VsOut out;\n"
    "    out.pos = float4(p, 0.0, 1.0);\n"
    "    out.uv = mix(u.uv_rect.xy, u.uv_rect.zw, uv);\n"
    "    return out;\n"
    "}\n"
    "fragment float4 present_fs(VsOut in [[stage_in]],\n"
    "                           texture2d<float> tex [[texture(0)]],\n"
    "                           sampler smp [[sampler(0)]]) {\n"
    "    return tex.sample(smp, in.uv);\n"
    "}\n"
    "fragment float4 present_depth_fs(VsOut in [[stage_in]],\n"
    "                                 depth2d<float> tex [[texture(0)]],\n"
    "                                 sampler smp [[sampler(0)]]) {\n"
    "    float d = tex.sample(smp, in.uv);\n"
    "    return float4(d, d, d, 1.0);\n"
    "}\n";

typedef struct PresentUniforms {
    float uv_rect[4];
    u32 transform;
    u32 pad[3];
} PresentUniforms;

static MTLPixelFormat present_pixel_format(u32 fmt, u32* out_bpp) {
    /* Android pixel formats as vi passes them: 1=RGBA8, 2=RGBX8, 5=BGRA8, 0x16=RGBA16F, 0x2B=RGB10A2 */
    switch (fmt) {
    case 5:
        if (out_bpp) *out_bpp = 4;
        return MTLPixelFormatBGRA8Unorm;
    case RENDERER_FORMAT_RGBA_FP16:
        if (out_bpp) *out_bpp = 8;
        return MTLPixelFormatRGBA16Float;
    case RENDERER_FORMAT_RGBA_1010102:
        if (out_bpp) *out_bpp = 4;
        return MTLPixelFormatRGB10A2Unorm;
    default:
        if (out_bpp) *out_bpp = 4;
        return MTLPixelFormatRGBA8Unorm;
    }
}

static void unswizzle_bl_2d(u8* dst, const u8* src, u32 w, u32 h, u32 bpp, u32 bhl) {
    const u32 row_bytes = w * bpp;
    const u64 gobs_x = bl_gobs_x(row_bytes);
    const u64 block_gobs_y = 1ull << bhl;
    const u64 block_bytes = bl_block_size(bhl, 0);
    for (u32 y = 0; y < h; y++) {
        const u32 gob_y = y >> GOB_SIZE_Y_SHIFT;
        const u32 in_gob_y = y & (GOB_SIZE_Y - 1);
        const u64 block_row = gob_y >> bhl;
        const u64 in_block_y = gob_y & (block_gobs_y - 1);
        const u32 gob_y_off = gob_y_offset(in_gob_y);
        u8* drow = dst + (size_t)y * row_bytes;
        for (u32 x = 0; x < row_bytes; x += GOB_RUN) {
            const u32 chunk = (row_bytes - x < GOB_RUN) ? (row_bytes - x) : GOB_RUN;
            const u64 gob_x = x >> GOB_SIZE_X_SHIFT;
            const u32 in_gob_x = x & (GOB_SIZE_X - 1);
            const u64 off = (block_row * gobs_x + gob_x) * block_bytes +
                            (in_block_y << GOB_SIZE_SHIFT) +
                            gob_y_off + gob_x_offset(in_gob_x);
            memcpy(drow + x, src + off, chunk);
        }
    }
}

/* An adaptive display (ProMotion) drops to 48 Hz on its own, and a game that presents 60 frames a second then waits for
   a drawable in each one. A display link that asks for 60 Hz and up keeps the display there */
@interface SnxDisplayRate : NSObject
- (void)tick:(CADisplayLink*)link;
@end
@implementation SnxDisplayRate
- (void)tick:(CADisplayLink*)link {
    (void)link;
}
@end
static void hold_display_rate(void* view) {
    if (@available(macOS 14.0, iOS 15.0, *)) {
        SnxDisplayRate* target = [SnxDisplayRate new];
#if TARGET_OS_IPHONE
        (void)view;
        CADisplayLink* link = [CADisplayLink displayLinkWithTarget:target selector:@selector(tick:)];
#else
        CADisplayLink* link = [(__bridge NSView*)view displayLinkWithTarget:target selector:@selector(tick:)];
#endif
        link.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 120);
        [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes]; /* which keeps the link */
    }
}
int mtl_present_init(void) {
    @autoreleasepool {
        if (g_mtl.headless) return 1;

        void* view = backend_metal_view_create();
        if (!view) {
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "SDL_Metal_CreateView failed");
            return 0;
        }
        CAMetalLayer* layer = (__bridge CAMetalLayer*)backend_metal_view_layer(view);
        if (!layer) {
            backend_metal_view_destroy(view);
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "SDL_Metal_GetLayer returned nil");
            return 0;
        }

        layer.device = g_mtl.device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        layer.maximumDrawableCount = MTL_FRAMES_IN_FLIGHT;
#if !TARGET_OS_IPHONE
        layer.displaySyncEnabled = NO;
#endif
        int dw = 0, dh = 0;
        backend_metal_drawable_size(&dw, &dh);
#if TARGET_OS_IPHONE
        /* Match 720p height at native screen aspect ratio (e.g. 2556x1179 -> 1560x720) to cut
           CAMetalLayer drawable bandwidth by ~2.7x while letting Display/CA upscale cleanly. */
        if (dw > 0 && dh > 720) {
            dw = (int)(((int64_t)dw * 720 + (dh / 2)) / dh);
            dw = (dw + 1) & ~1;
            dh = 720;
        }
#endif
        if (dw > 0 && dh > 0) {
            layer.drawableSize = CGSizeMake(dw, dh);
            g_mtl.last_drawable_w = (u32)dw;
            g_mtl.last_drawable_h = (u32)dh;
        }

        NSError* err = nil;
        MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
        id<MTLLibrary> lib = [g_mtl.device newLibraryWithSource:kPresentMSL options:opts error:&err];
        if (!lib) {
            backend_metal_view_destroy(view);
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "present shader compile failed: %s",
                     err ? err.localizedDescription.UTF8String : "unknown");
            WARN("mtl: %s\n", g_mtl.start_failure);
            return 0;
        }

        MTLRenderPipelineDescriptor* pso = [[MTLRenderPipelineDescriptor alloc] init];
        pso.label = @"snx_mtl_present";
        pso.vertexFunction = [lib newFunctionWithName:@"present_vs"];
        pso.fragmentFunction = [lib newFunctionWithName:@"present_fs"];
        pso.colorAttachments[0].pixelFormat = layer.pixelFormat;

        id<MTLRenderPipelineState> pipe = [g_mtl.device newRenderPipelineStateWithDescriptor:pso error:&err];
        if (!pipe) {
            backend_metal_view_destroy(view);
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "present PSO creation failed: %s",
                     err ? err.localizedDescription.UTF8String : "unknown");
            WARN("mtl: %s\n", g_mtl.start_failure);
            return 0;
        }

        MTLSamplerDescriptor* smp = [[MTLSamplerDescriptor alloc] init];
        smp.minFilter = MTLSamplerMinMagFilterLinear;
        smp.magFilter = MTLSamplerMinMagFilterLinear;
        smp.sAddressMode = MTLSamplerAddressModeClampToEdge;
        smp.tAddressMode = MTLSamplerAddressModeClampToEdge;

        g_mtl.metal_view = view;
        hold_display_rate(view);
        g_mtl.layer = layer;
        g_mtl.present_pso = pipe;
        g_mtl.present_sampler = [g_mtl.device newSamplerStateWithDescriptor:smp];
        atomic_init(&g_mtl.last_present_ns, 0);
        atomic_init(&g_mtl.last_refresh_ns, 0);
        atomic_init(&g_mtl.frames_presented, 0);
        atomic_init(&g_mtl.frames_completed, 0);
        LOG("mtl: CAMetalLayer ready (%dx%d, BGRA8Unorm, %u drawables)\n",
            dw, dh, (unsigned)layer.maximumDrawableCount);
        return 1;
    }
}

static _Atomic u64 g_slow_ns[MTL_SLOW_KINDS], g_slow_n[MTL_SLOW_KINDS];
void mtl_slow(int kind, u64 since_ns) {
    atomic_fetch_add_explicit(&g_slow_ns[kind], plat_ns() - since_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_slow_n[kind], 1, memory_order_relaxed);
}
/* a frame that came 25 ms or more after the one before, and what took the time */
static void slow_frame(u64 now) {
    static u64 last;
    double ms[MTL_SLOW_KINDS];
    unsigned n[MTL_SLOW_KINDS];
    for (int k = 0; k < MTL_SLOW_KINDS; k++) {
        ms[k] = (double)atomic_exchange_explicit(&g_slow_ns[k], 0, memory_order_relaxed) / 1e6;
        n[k] = (unsigned)atomic_exchange_explicit(&g_slow_n[k], 0, memory_order_relaxed);
    }
    if (last && now - last > 25000000ull)
        LOG("mtl: late frame %.1f ms: translate %.1f (%u) cross %.1f text %.1f compile %.1f (%u) pipeline %.1f (%u) texture %.1f (%u) wait %.1f (%u)\n",
            (double)(now - last) / 1e6, ms[MTL_SLOW_TRANSLATE], n[MTL_SLOW_TRANSLATE],
            ms[MTL_SLOW_CROSS], ms[MTL_SLOW_TEXT], ms[MTL_SLOW_COMPILE], n[MTL_SLOW_COMPILE], ms[MTL_SLOW_PIPELINE],
            n[MTL_SLOW_PIPELINE], ms[MTL_SLOW_TEXTURE], n[MTL_SLOW_TEXTURE], ms[MTL_SLOW_WAIT], n[MTL_SLOW_WAIT]);
    last = now;
}

void mtl_present_shutdown(void) {
    mtl_ui_shutdown();
    g_mtl.last_display_tex = nil;
    g_mtl.present_tex = nil;
    g_mtl.present_sampler = nil;
    g_mtl.present_pso = nil;
    g_mtl.layer = nil;
    if (g_mtl.metal_view) {
        backend_metal_view_destroy(g_mtl.metal_view);
        g_mtl.metal_view = NULL;
    }
}

int mtl_present_release_window(void) {
    mtl_present_shutdown();
    return 1;
}

static void encode_present_drawable(id<MTLCommandBuffer> cb, id<CAMetalDrawable> drawable,
                                    id<MTLTexture> tex, u32 src_w, u32 src_h, const i32 crop[4], u32 transform) {
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = drawable.texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) return;
    enc.label = @"snx_mtl_present";

    if (tex && g_mtl.present_pso && g_mtl.present_sampler) {
        PresentUniforms u = { { 0.f, 0.f, 1.f, 1.f }, transform, { 0, 0, 0 } };
        if (tex.width > 0 && tex.height > 0) {
            const float inv_w = 1.0f / (float)tex.width;
            const float inv_h = 1.0f / (float)tex.height;
            if (g_mtl.last_pres_vp_w > 0 && g_mtl.last_pres_vp_h > 0 &&
                (g_mtl.last_pres_vp_w < tex.width || g_mtl.last_pres_vp_h < tex.height)) {
                u.uv_rect[0] = 0.f;
                u.uv_rect[1] = 0.f;
                u.uv_rect[2] = (g_mtl.last_pres_vp_w < tex.width)
                    ? ((float)g_mtl.last_pres_vp_w - 0.5f) * inv_w : 1.0f;
                u.uv_rect[3] = (g_mtl.last_pres_vp_h < tex.height)
                    ? ((float)g_mtl.last_pres_vp_h - 0.5f) * inv_h : 1.0f;
            } else if (crop && (crop[2] > crop[0]) && (crop[3] > crop[1])) {
                u.uv_rect[0] = (crop[0] > 0) ? ((float)crop[0] + 0.5f) * inv_w : 0.f;
                u.uv_rect[1] = (crop[1] > 0) ? ((float)crop[1] + 0.5f) * inv_h : 0.f;
                u.uv_rect[2] = ((u32)crop[2] < tex.width) ? ((float)crop[2] - 0.5f) * inv_w : 1.0f;
                u.uv_rect[3] = ((u32)crop[3] < tex.height) ? ((float)crop[3] - 0.5f) * inv_h : 1.0f;
            } else if (src_w > 0 && src_h > 0 && (src_w < tex.width || src_h < tex.height)) {
                u.uv_rect[2] = (src_w < tex.width) ? ((float)src_w - 0.5f) * inv_w : 1.0f;
                u.uv_rect[3] = (src_h < tex.height) ? ((float)src_h - 0.5f) * inv_h : 1.0f;
            }
        }
        [enc setRenderPipelineState:g_mtl.present_pso];
        [enc setVertexBytes:&u length:sizeof u atIndex:0];
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:g_mtl.present_sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    mtl_ui_draw(enc, drawable.texture.pixelFormat, (int)drawable.texture.width, (int)drawable.texture.height);
    [enc endEncoding];
}


void mtl_present_buffer(u64 cpu_addr, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt,
                        const i32 crop[4], u32 transform, u64 released_ns, u64 period_ns, u32 shown_syncpt) {
    (void)released_ns; (void)period_ns;
    @autoreleasepool {
        if (g_mtl.headless || !g_mtl.layer || !w || !h) {
            u64 fp = atomic_fetch_add_explicit(&g_mtl.frames_presented, 1, memory_order_relaxed) + 1;
            const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
            g_mtl.frame_idx++;
            mtl_mem_begin_frame(slot);
            if (cpu_addr && w && h) {
                pthread_mutex_lock(&g_mtl.lock);
                mtl_render_end();
                MtlTex* rt_tex = mtl_tex_for_cpu(cpu_addr, w, h);
                id<MTLCommandBuffer> cb = mtl_cmd_get();
                static int s_hprobed = 0;
                if (!s_hprobed && atomic_load_explicit(&g_mtl.stat_shaders_ok, memory_order_relaxed) >= 140 && fp >= 420) {
                    s_hprobed = 1;
                    static const u64 probe_gvas[8] = {
                        0x428ff0000ull, 0x422f00000ull, 0x422db0000ull, 0x422a70000ull,
                        0x42ba30000ull, 0x421480000ull, 0x420c10000ull, 0x42cd80000ull
                    };
                    for (int pi = 0; pi < 8; pi++) {
                        MtlTex* pt = mtl_tex_find_by_gva(probe_gvas[pi], 0, 0);
                        if (!pt || !pt->tex || pt->is_depth) {
                            LOG("mtl: probe %llx missing/depth\n", (unsigned long long)probe_gvas[pi]);
                            continue;
                        }
                        id<MTLBuffer> pb = [g_mtl.device newBufferWithLength:256 options:MTLResourceStorageModeShared];
                        if (!pb) continue;
                        id<MTLBlitCommandEncoder> pbe = [cb blitCommandEncoder];
                        if (pbe) {
                            [pbe copyFromTexture:pt->tex sourceSlice:0 sourceLevel:0
                                    sourceOrigin:MTLOriginMake(pt->w / 2, pt->h / 2, 0)
                                      sourceSize:MTLSizeMake(1, 1, 1)
                                        toBuffer:pb destinationOffset:0
                            destinationBytesPerRow:256 destinationBytesPerImage:256];
                            [pbe endEncoding];
                            u64 pgva = probe_gvas[pi];
                            u32 pfmt = (u32)pt->mtl_fmt;
                            [cb addCompletedHandler:^(id<MTLCommandBuffer> done_cb) {
                                (void)done_cb;
                                const u8* b = (const u8*)pb.contents;
                                LOG("mtl: probe %llx mf=%u rgba_bytes=%02x %02x %02x %02x\n",
                                    (unsigned long long)pgva, pfmt, b[0], b[1], b[2], b[3]);
                            }];
                        }
                    }
                }
                pthread_mutex_unlock(&g_mtl.lock);
            }
            mtl_cmd_commit();
            if (shown_syncpt) syncpt_incr(shown_syncpt);
            if (fp == 1 || fp == 10 || (fp % 60) == 0) {
                LOG("mtl: frame=%llu headless draws=%llu clears=%llu dispatches=%llu passes=%llu sh=%llu/%llu pso=%llu/%llu tex=%llu/%llu up=%lluMiB\n",
                    (unsigned long long)fp,
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_draws, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_clears, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_dispatches, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_passes, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_shaders_ok, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_shaders_fail, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_pso_ok, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_pso_fail, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_tex_cache_hits, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_tex_cache_misses, memory_order_relaxed),
                    (unsigned long long)(atomic_load_explicit(&g_tex_upload_bytes, memory_order_relaxed) >> 20));
            }
            return;
        }

        static u64 g_pt_last_ns = 0, g_pt_sem_ns = 0, g_pt_nd_ns = 0, g_pt_n = 0;
static u32 g_pt_skipped;
        u64 _pt0 = plat_ns();
        dispatch_semaphore_wait(g_mtl.inflight_sem, DISPATCH_TIME_FOREVER);
        u64 _pt1 = plat_ns();
        g_pt_sem_ns += (_pt1 - _pt0);
        const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
        g_mtl.frame_idx++;
        mtl_mem_begin_frame(slot);

        int dw = 0, dh = 0;
        backend_metal_drawable_size(&dw, &dh);
#if TARGET_OS_IPHONE
        if (dw > 0 && dh > 720) {
            dw = (int)(((int64_t)dw * 720 + (dh / 2)) / dh);
            dw = (dw + 1) & ~1;
            dh = 720;
        }
#endif
        if (dw > 0 && dh > 0 && ((u32)dw != g_mtl.last_drawable_w || (u32)dh != g_mtl.last_drawable_h)) {
            g_mtl.layer.drawableSize = CGSizeMake(dw, dh);
            g_mtl.last_drawable_w = (u32)dw;
            g_mtl.last_drawable_h = (u32)dh;
        }

        u32 bpp = 4;
        MTLPixelFormat pfmt = present_pixel_format(fmt, &bpp);
        if (!g_mtl.present_tex || g_mtl.present_tex_w != w || g_mtl.present_tex_h != h ||
            g_mtl.present_tex_fmt != pfmt) {
            MTLTextureDescriptor* td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pfmt width:w height:h mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeShared;
            g_mtl.present_tex = [g_mtl.device newTextureWithDescriptor:td];
            g_mtl.present_tex_w = w;
            g_mtl.present_tex_h = h;
            g_mtl.present_tex_fmt = pfmt;
        }

        pthread_mutex_lock(&g_mtl.lock);
        mtl_render_end();
        id<MTLCommandBuffer> cb = mtl_cmd_get();
        id<MTLTexture> display_tex = g_mtl.last_display_tex ? g_mtl.last_display_tex : g_mtl.present_tex;
        MtlTex* rt_tex = mtl_tex_for_cpu(cpu_addr, w, h);
        if (rt_tex && rt_tex->tex && rt_tex->has_draws) {
            display_tex = rt_tex->tex;
            g_mtl.last_display_tex = display_tex;
            g_mtl.last_present_rt_gva = rt_tex->gva;
        } else if (cpu_addr && cpu_addr < AS_SIZE && g_mtl.present_tex) {
            const u32 row_bytes = w * bpp;
            const size_t total = (size_t)row_bytes * h;
            const size_t src_span = (layout == 1)
                ? (size_t)bl_gobs_x(row_bytes) * bl_block_rows(h, bhl) * bl_block_size(bhl, 0)
                : (size_t)(pitch ? pitch : row_bytes) * h;
            if (src_span <= AS_SIZE - cpu_addr) {
                size_t off = 0;
                id<MTLBuffer> stage = mtl_mem_stage(slot, NULL, total, 256, &off);
                if (stage) {
                    u8* dst = (u8*)stage.contents + off;
                    const u8* src = GP(cpu_addr);
                    if (layout == 1) {
                        unswizzle_bl_2d(dst, src, w, h, bpp, bhl);
                    } else {
                        const u32 sp = pitch ? pitch : row_bytes;
                        for (u32 y = 0; y < h; y++) memcpy(dst + (size_t)y * row_bytes, src + (size_t)y * sp, row_bytes);
                    }
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                    [blit copyFromBuffer:stage
                            sourceOffset:off
                       sourceBytesPerRow:row_bytes
                     sourceBytesPerImage:total
                              sourceSize:MTLSizeMake(w, h, 1)
                               toTexture:g_mtl.present_tex
                        destinationSlice:0
                        destinationLevel:0
                       destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [blit endEncoding];
                }
            }
        }

        /* A display that refreshes below the game's rate, or a covered window, gives drawables back late. The game must
           not wait for them: past 4 ms the frame is drawn but not shown. One goes out in each 100 ms whatever happens */
        static dispatch_semaphore_t free_drawables;
        static u64 last_shown_ns;
        if (!free_drawables) free_drawables = dispatch_semaphore_create(MTL_FRAMES_IN_FLIGHT - 1);
        const dispatch_semaphore_t drawables = free_drawables;
        u64 _nd0 = plat_ns();
        const int held = dispatch_semaphore_wait(drawables, dispatch_time(DISPATCH_TIME_NOW, 4000000)) == 0;
        const int skipped = !held && _nd0 - last_shown_ns < 100000000ull;
        id<CAMetalDrawable> drawable = skipped ? nil : [g_mtl.layer nextDrawable];
        if (!skipped) last_shown_ns = _nd0;
        if (!drawable && held) dispatch_semaphore_signal(drawables);
        g_pt_skipped += (u32)skipped;
        u64 _nd1 = plat_ns();
        atomic_store_explicit(&g_mtl.last_present_ns, _nd1, memory_order_relaxed);
        slow_frame(_nd1);
        mtl_ui_frame(_nd1);
        g_pt_nd_ns += (_nd1 - _nd0);
        g_pt_n++;
        if (g_pt_n == 60u) {
            u64 dt = g_pt_last_ns ? (_nd1 - g_pt_last_ns) : 0;
            double fps = dt ? (60.0 * 1e9 / (double)dt) : 0.0;
            LOG("mtl: pace/60 fps=%.1f sem=%.2fms/f nextDrawable=%.2fms/f not shown=%u\n",
                fps, (double)g_pt_sem_ns / 60e6, (double)g_pt_nd_ns / 60e6, g_pt_skipped);
            g_pt_skipped = 0;
            g_pt_last_ns = _nd1;
            g_pt_sem_ns = 0;
            g_pt_nd_ns = 0;
            g_pt_n = 0;
        }
        if (!drawable && !skipped) {
            LOG_LIMIT(8, "mtl: nextDrawable nil at frame=%llu\n",
                      (unsigned long long)atomic_load_explicit(&g_mtl.frames_presented, memory_order_relaxed));
        }
        if (drawable) {
            encode_present_drawable(cb, drawable, display_tex, w, h, crop, transform);
            [cb presentDrawable:drawable];
            u64 fp = atomic_fetch_add_explicit(&g_mtl.frames_presented, 1, memory_order_relaxed) + 1;
            if (fp == 1 || fp == 10 || (fp % 60) == 0) {
                LOG("mtl: frame=%llu rt=%d(%llx %ux%u fmt=%#x draws=%d cpu=%llx) draws=%llu clears=%llu passes=%llu sh=%llu/%llu pso=%llu/%llu tex=%llu/%llu up=%lluMiB\n",
                    (unsigned long long)fp,
                    rt_tex ? 1 : 0,
                    rt_tex ? (unsigned long long)rt_tex->gva : 0ull,
                    rt_tex ? rt_tex->w : 0,
                    rt_tex ? rt_tex->h : 0,
                    rt_tex ? rt_tex->nvn_fmt : 0,
                    rt_tex ? rt_tex->has_draws : 0,
                    (unsigned long long)cpu_addr,
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_draws, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_clears, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_passes, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_shaders_ok, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_shaders_fail, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_pso_ok, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_mtl.stat_pso_fail, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_tex_cache_hits, memory_order_relaxed),
                    (unsigned long long)atomic_load_explicit(&g_tex_cache_misses, memory_order_relaxed),
                    (unsigned long long)(atomic_load_explicit(&g_tex_upload_bytes, memory_order_relaxed) >> 20));
            }
            [drawable addPresentedHandler:^(id<MTLDrawable> d) {
                (void)d;
                if (held) dispatch_semaphore_signal(drawables);
                u64 now = plat_ns();
                u64 prev = atomic_exchange_explicit(&g_mtl.last_present_ns, now, memory_order_relaxed);
                if (prev && now > prev) {
                    u64 delta = now - prev;
                    if (delta > 1000000ull && delta < 100000000ull)
                        atomic_store_explicit(&g_mtl.last_refresh_ns, delta, memory_order_relaxed);
                }
            }];
        }
        if (shown_syncpt) {
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done_cb) {
                (void)done_cb;
                syncpt_incr(shown_syncpt);
            }];
        }

        dispatch_semaphore_t sem = g_mtl.inflight_sem;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done_cb) {
            (void)done_cb;
            atomic_fetch_add_explicit(&g_mtl.frames_completed, 1, memory_order_relaxed);
            dispatch_semaphore_signal(sem);
        }];
        mtl_cmd_commit();
        pthread_mutex_unlock(&g_mtl.lock);
#if TARGET_OS_IPHONE
        u64 pf = atomic_load_explicit(&g_mtl.frames_presented, memory_order_relaxed);
        if (pf && (pf % 60u) == 0u && pf <= 300u) {
            char sp[512];
            const char* home = getenv("HOME");
            if (home) {
                snprintf(sp, sizeof sp, "%s/Documents/mtl-f%03llu", home, (unsigned long long)pf);
                gpu_renderer_now()->screenshot(sp);
            }
        }
#endif
    }
}

int mtl_present_blit_tex(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst,
                         int dx, int dy, int dw, int dh, double sx, double sy, double sdx, double sdy) {
    if (!cb || !src || !dst || dw <= 0 || dh <= 0) return 0;
    @autoreleasepool {
        static id<MTLLibrary> s_lib = nil;
        static NSMutableDictionary<NSNumber*, id<MTLRenderPipelineState>>* s_psos = nil;
        static id<MTLSamplerState> s_linear = nil;
        if (!s_lib) {
            NSError* err = nil;
            s_lib = [g_mtl.device newLibraryWithSource:kPresentMSL options:nil error:&err];
            if (!s_lib) {
                WARN_LIMIT(4, "mtl: blit library failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown");
                return 0;
            }
            s_psos = [NSMutableDictionary dictionary];
        }
        if (!s_linear) {
            MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            s_linear = [g_mtl.device newSamplerStateWithDescriptor:sd];
        }
        int is_depth = (src.pixelFormat == MTLPixelFormatDepth32Float ||
                        src.pixelFormat == MTLPixelFormatDepth16Unorm ||
                        src.pixelFormat == MTLPixelFormatDepth32Float_Stencil8);
        NSNumber* key = @(((NSUInteger)dst.pixelFormat << 1) | (is_depth ? 1u : 0u));
        id<MTLRenderPipelineState> pso = s_psos[key];
        if (!pso) {
            MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
            d.vertexFunction = [s_lib newFunctionWithName:@"present_vs"];
            d.fragmentFunction = [s_lib newFunctionWithName:(is_depth ? @"present_depth_fs" : @"present_fs")];
            d.colorAttachments[0].pixelFormat = dst.pixelFormat;
            NSError* err = nil;
            pso = [g_mtl.device newRenderPipelineStateWithDescriptor:d error:&err];
            if (!pso) {
                WARN_LIMIT(8, "mtl: blit PSO for dst format %lu depth=%d failed: %s\n", (unsigned long)dst.pixelFormat,
                           is_depth, err ? err.localizedDescription.UTF8String : "unknown");
                return 0;
            }
            s_psos[key] = pso;
        }
        static id<MTLSamplerState> s_nearest = nil;
        if (is_depth && !s_nearest) {
            MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
            sd.minFilter = MTLSamplerMinMagFilterNearest;
            sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            s_nearest = [g_mtl.device newSamplerStateWithDescriptor:sd];
        }
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = dst;
        rp.colorAttachments[0].loadAction = (dx == 0 && dy == 0 && (u32)dw >= dst.width && (u32)dh >= dst.height)
            ? MTLLoadActionDontCare : MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 0;
        MTLViewport vp = { (double)dx, (double)dy, (double)dw, (double)dh, 0.0, 1.0 };
        [enc setViewport:vp];
        PresentUniforms u = {0};
        float sw = (float)src.width, sh = (float)src.height;
        u.uv_rect[0] = (float)(sx / sw);
        u.uv_rect[1] = (float)(sy / sh);
        u.uv_rect[2] = (float)((sx + (double)dw * sdx) / sw);
        u.uv_rect[3] = (float)((sy + (double)dh * sdy) / sh);
        u.transform = 2u; /* flip V to match present_vs uv orientation */
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:&u length:sizeof u atIndex:0];
        [enc setFragmentTexture:src atIndex:0];
        [enc setFragmentSamplerState:(is_depth && s_nearest ? s_nearest : (g_mtl.present_sampler ? g_mtl.present_sampler : s_linear)) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        return 1;
    }
}

void mtl_present_refresh(void) {
    if (g_mtl.headless || !g_mtl.layer) return;
    u64 last = atomic_load_explicit(&g_mtl.last_present_ns, memory_order_relaxed);
    if (last && (plat_ns() - last) < 250000000ull) return;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [g_mtl.layer nextDrawable];
        if (!drawable) return;
        id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
        if (!cb) return;
        encode_present_drawable(cb, drawable, g_mtl.last_display_tex ? g_mtl.last_display_tex : g_mtl.present_tex, 0, 0, NULL, 0);
        [cb presentDrawable:drawable];
        [cb commit];
    }
}

int mtl_present_display_wait(u64 deadline_ns, u64* refresh_ns) {
    (void)deadline_ns;
    if (refresh_ns) {
        u64 r = atomic_load_explicit(&g_mtl.last_refresh_ns, memory_order_relaxed);
        *refresh_ns = r ? r : 16666667ull;
    }
    return -1; /* Phase 1: uncapped pacing; CADisplayLink hook comes in Phase 3/5 */
}

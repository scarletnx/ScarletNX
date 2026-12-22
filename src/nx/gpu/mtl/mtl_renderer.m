/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal renderer (Phase 1): MTLDevice, unified memory staging ring, CAMetalLayer presentation, and
   MTLSharedEvent timeline sync satisfying the Renderer interface (gpu/renderer.h). */
#import "nx/gpu/mtl/mtl_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spirv_cross_c.h>
#include "nx/hle/services/nvdrv.h"
#include "common/utilities/common.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"

MtlState g_mtl;

static void mtl_shutdown(void) {
    LOG("mtl: summary draws=%llu clears=%llu dispatches=%llu passes=%llu shaders=%llu/%llu pso=%llu/%llu presented=%llu\n",
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_draws, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_clears, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_dispatches, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_passes, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_shaders_ok, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_shaders_fail, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_pso_ok, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.stat_pso_fail, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&g_mtl.frames_presented, memory_order_relaxed));
    mtl_render_shutdown();
    mtl_compute_shutdown();
    mtl_tex_shutdown();
    mtl_shader_shutdown();
    mtl_cmd_wait_idle();
    mtl_present_shutdown();
    mtl_mem_shutdown();
    g_mtl.event_listener = nil;
    g_mtl.event = nil;
    g_mtl.event_queue = nil;
    g_mtl.queue = nil;
    g_mtl.device = nil;
    g_mtl.inflight_sem = nil;
}

static int mtl_start(void) {
    @autoreleasepool {
        g_mtl.device = nil;
        g_mtl.queue = nil;
        g_mtl.event = nil;
        g_mtl.event_listener = nil;
        g_mtl.event_queue = nil;
        g_mtl.metal_view = NULL;
        g_mtl.layer = nil;
        g_mtl.present_pso = nil;
        g_mtl.present_sampler = nil;
        g_mtl.present_tex = nil;
        g_mtl.active_cb = nil;
        g_mtl.rel_head = NULL;
        g_mtl.rel_tail = NULL;
        g_mtl.device_name[0] = '\0';
        g_mtl.start_failure[0] = '\0';
        g_mtl.headless = g_opt_headless;
        g_mtl.frame_idx = 0;
        pthread_mutexattr_t mattr;
        pthread_mutexattr_init(&mattr);
        pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&g_mtl.lock, &mattr);
        pthread_mutexattr_destroy(&mattr);

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "MTLCreateSystemDefaultDevice returned nil");
            WARN("mtl: %s\n", g_mtl.start_failure);
            return 0;
        }
        g_mtl.device = dev;
        g_mtl.queue = [dev newCommandQueue];
        if (!g_mtl.queue) {
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "newCommandQueue returned nil");
            WARN("mtl: %s\n", g_mtl.start_failure);
            g_mtl.device = nil;
            return 0;
        }
        g_mtl.event = [dev newSharedEvent];
        g_mtl.event_queue = dispatch_queue_create("org.scarletnx.mtl.events", DISPATCH_QUEUE_SERIAL);
        g_mtl.event_listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:g_mtl.event_queue];
        g_mtl.inflight_sem = dispatch_semaphore_create(MTL_FRAMES_IN_FLIGHT);
        atomic_init(&g_mtl.next_event_val, 0);
        atomic_init(&g_mtl.done_event_val, 0);
        for (int i = 0; i < 64; i++) {
            atomic_init(&g_mtl.syncpt_queued[i], 0);
            atomic_init(&g_mtl.syncpt_done[i], 0);
        }

        const char* name = dev.name ? dev.name.UTF8String : "Apple Metal GPU";
        snprintf(g_mtl.device_name, sizeof g_mtl.device_name, "%s", name);

        if (!mtl_mem_init()) {
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "Metal staging memory init failed");
            mtl_shutdown();
            return 0;
        }
        if (!mtl_shader_init() || !mtl_tex_init() || !mtl_render_init() || !mtl_compute_init()) {
            snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "Metal pipeline subsystem init failed");
            mtl_shutdown();
            return 0;
        }
        if (!mtl_present_init()) {
            if (!g_mtl.start_failure[0])
                snprintf(g_mtl.start_failure, sizeof g_mtl.start_failure, "CAMetalLayer init failed");
            mtl_shutdown();
            return 0;
        }

        unsigned int sc_major = 0, sc_minor = 0, sc_patch = 0;
        spvc_get_version(&sc_major, &sc_minor, &sc_patch);

        LOG("mtl: device %s, unified_memory=%d, max_working_set=%llu MiB, argbuf_tier=%d, spirv_cross=%u.%u.%u\n",
            g_mtl.device_name,
            dev.hasUnifiedMemory ? 1 : 0,
            (unsigned long long)(dev.recommendedMaxWorkingSetSize >> 20),
            (int)dev.argumentBuffersSupport,
            sc_major, sc_minor, sc_patch);

        g_renderer_up = 1;
        return 1;
    }
}

id<MTLCommandBuffer> mtl_cmd_get(void) {
    pthread_mutex_lock(&g_mtl.lock);
    if (!g_mtl.active_cb) {
        g_mtl.active_cb = [g_mtl.queue commandBuffer];
        g_mtl.active_cb.label = @"snx_mtl_frame";
    }
    id<MTLCommandBuffer> cb = g_mtl.active_cb;
    pthread_mutex_unlock(&g_mtl.lock);
    return cb;
}

void mtl_release_drain_done(u64 completed_val) {
    pthread_mutex_lock(&g_mtl.lock);
    u64 prev = atomic_load_explicit(&g_mtl.done_event_val, memory_order_relaxed);
    if (completed_val > prev) atomic_store_explicit(&g_mtl.done_event_val, completed_val, memory_order_release);
    while (g_mtl.rel_head && g_mtl.rel_head->event_val <= completed_val) {
        MtlReleaseEntry* e = g_mtl.rel_head;
        g_mtl.rel_head = e->next;
        if (!g_mtl.rel_head) g_mtl.rel_tail = NULL;
        pthread_mutex_unlock(&g_mtl.lock);

        if (e->is_syncpt) {
            if (e->syncpt_id < 64) atomic_fetch_add_explicit(&g_mtl.syncpt_done[e->syncpt_id], 1, memory_order_release);
            syncpt_incr(e->syncpt_id);
        } else if (e->gva && e->len) {
            gmem_write(e->gva, e->data, e->len);
        }
        free(e);

        pthread_mutex_lock(&g_mtl.lock);
    }
    pthread_mutex_unlock(&g_mtl.lock);
}

void mtl_cmd_commit(void) {
    pthread_mutex_lock(&g_mtl.lock);
    mtl_render_end();
    id<MTLCommandBuffer> cb = g_mtl.active_cb;
    g_mtl.active_cb = nil;
    if (!cb) {
        pthread_mutex_unlock(&g_mtl.lock);
        return;
    }
    const u64 sig = atomic_fetch_add_explicit(&g_mtl.next_event_val, 1, memory_order_acq_rel) + 1;
    if (g_mtl.event) [cb encodeSignalEvent:g_mtl.event value:sig];
    pthread_mutex_unlock(&g_mtl.lock);

    [cb addCompletedHandler:^(id<MTLCommandBuffer> done_cb) {
        if (done_cb.error) {
            LOG_LIMIT(16, "mtl: cb-err status=%ld err=%s\n",
                      (long)done_cb.status,
                      done_cb.error.localizedDescription.UTF8String ?: "?");
        }
        double gpu_ms = (done_cb.GPUEndTime - done_cb.GPUStartTime) * 1000.0;
        if (gpu_ms > 0.0 && gpu_ms < 5000.0) {
            static _Atomic u64 g_gpu_sum_us = 0, g_gpu_max_us = 0, g_gpu_cnt = 0;
            u64 us = (u64)(gpu_ms * 1000.0);
            atomic_fetch_add_explicit(&g_gpu_sum_us, us, memory_order_relaxed);
            u64 prev_max = atomic_load_explicit(&g_gpu_max_us, memory_order_relaxed);
            while (us > prev_max && !atomic_compare_exchange_weak(&g_gpu_max_us, &prev_max, us)) {}
            u64 c = atomic_fetch_add_explicit(&g_gpu_cnt, 1, memory_order_relaxed) + 1;
            if ((c % 60u) == 0u) {
                u64 sum = atomic_exchange_explicit(&g_gpu_sum_us, 0, memory_order_relaxed);
                u64 mx = atomic_exchange_explicit(&g_gpu_max_us, 0, memory_order_relaxed);
                LOG("mtl: gpu-cb/60 avg=%.2fms max=%.2fms\n", (double)sum / 60000.0, (double)mx / 1000.0);
            }
        }
        if (gpu_ms > 50.0) {
            LOG_LIMIT(16, "mtl: cb-slow gpu=%.1fms sig=%llu\n", gpu_ms, (unsigned long long)sig);
        }
        mtl_release_drain_done(sig);
    }];
    [cb commit];
}

void mtl_cmd_wait_idle(void) {
    if (!g_mtl.queue) return;
    mtl_cmd_commit();
    const u64 target = atomic_load_explicit(&g_mtl.next_event_val, memory_order_acquire);
    if (!target) return;
    if (g_mtl.event && g_mtl.event.signaledValue < target) {
        [g_mtl.event waitUntilSignaledValue:target timeoutMS:5000];
    }
    mtl_release_drain_done(target);
}

static const char* mtl_start_failure(void) { return g_mtl.start_failure; }
static const char* mtl_device_name(void) { return g_mtl.device_name; }
static void mtl_mem_may_have_changed(void) {}
static int mtl_xfb_control(u32 owner, u64 control, u32 what, u32 stride, DrawOwner* o) {
    (void)owner; (void)control; (void)what; (void)stride; (void)o;
    return 0;
}
static void mtl_method_barrier(int kind) { (void)kind; }
static int mtl_blit(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy,
                    double sdx, double sdy) {
    if (!s || !d || !s->addr || !d->addr || dw <= 0 || dh <= 0) return 0;
    MtlTex* mt_s = mtl_tex_find_by_gva(s->addr, s->width, s->height);
    if (!mt_s) mt_s = mtl_tex_find_by_gva(s->addr, 0, 0);
    if (!mt_s || !mt_s->tex) return 0;
    MtlTex* mt_d = mtl_tex_find_by_gva(d->addr, d->width, d->height);
    if (!mt_d) mt_d = mtl_tex_find_by_gva(d->addr, 0, 0);
    if (!mt_d) {
        DsSurf ds_d = { .gva = d->addr, .width = d->width, .height = d->height, .format = d->format };
        mt_d = mtl_tex_get_rt(&ds_d);
    }
    if (d->addr == 0x422ba0000ull || d->addr == 0x42ba30000ull) {
        LOG_LIMIT(8, "mtl: blit-b1 s=%llx(%ux%u) -> d=%llx(%ux%u) dw=%d dh=%d\n",
                  (unsigned long long)s->addr, s->width, s->height,
                  (unsigned long long)d->addr, d->width, d->height, dw, dh);
    }
    if (mt_d && mt_d->tex) {
        if (mt_s->orig_w && mt_s->orig_w != mt_s->w) {
            sx *= (double)mt_s->w / (double)mt_s->orig_w;
            sy *= (double)mt_s->h / (double)mt_s->orig_h;
        }
        if (mt_d->orig_w && mt_d->orig_w != mt_d->w) {
            double dsx = (double)mt_d->w / (double)mt_d->orig_w;
            double dsy = (double)mt_d->h / (double)mt_d->orig_h;
            dx = (int)((double)dx * dsx + 0.5);
            dy = (int)((double)dy * dsy + 0.5);
            dw = (int)((double)dw * dsx + 0.5);
            dh = (int)((double)dh * dsy + 0.5);
        }
    }
    if (mt_d && mt_d->tex && mt_s->is_depth && mt_d->is_depth && mt_s->mtl_fmt == mt_d->mtl_fmt) {
        int ix = (int)sx, iy = (int)sy;
        if (ix >= 0 && iy >= 0 && dx >= 0 && dy >= 0 &&
            (u32)(ix + dw) <= mt_s->w && (u32)(iy + dh) <= mt_s->h &&
            (u32)(dx + dw) <= mt_d->w && (u32)(dy + dh) <= mt_d->h) {
            pthread_mutex_lock(&g_mtl.lock);
            mtl_render_end();
            id<MTLCommandBuffer> cb = mtl_cmd_get();
            if (cb) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                if (blit) {
                    [blit copyFromTexture:mt_s->tex
                              sourceSlice:0
                              sourceLevel:0
                             sourceOrigin:MTLOriginMake((NSUInteger)ix, (NSUInteger)iy, 0)
                               sourceSize:MTLSizeMake((NSUInteger)dw, (NSUInteger)dh, 1)
                                toTexture:mt_d->tex
                         destinationSlice:0
                         destinationLevel:0
                        destinationOrigin:MTLOriginMake((NSUInteger)dx, (NSUInteger)dy, 0)];
                    [blit endEncoding];
                    mt_d->has_draws = mt_s->has_draws;
                    LOG_LIMIT(8, "mtl: depth-blit OK %llx -> %llx (%dx%d)\n",
                              (unsigned long long)s->addr, (unsigned long long)d->addr, dw, dh);
                    pthread_mutex_unlock(&g_mtl.lock);
                    return 1;
                }
            }
            pthread_mutex_unlock(&g_mtl.lock);
        }
    }
    // depth->color blit: depth source to color destination with matching formats
    if (mt_d && mt_d->tex && mt_s->is_depth && !mt_d->is_depth) {
        pthread_mutex_lock(&g_mtl.lock);
        mtl_render_end();
        id<MTLCommandBuffer> cb = mtl_cmd_get();
        int ok = 0;
        /* a copy of the same format, 1:1; any other (a depth surface to its R32F pyramid level, scaled) is sampled */
        if (cb && mt_s->mtl_fmt == mt_d->mtl_fmt && sdx == 1.0 && sdy == 1.0) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (blit) {
                [blit copyFromTexture:mt_s->tex
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(mt_s->w, mt_s->h, 1)
                            toTexture:mt_d->tex
                      destinationSlice:0
                      destinationLevel:0
                             destinationOrigin:MTLOriginMake(dx, dy, 0)];
                [blit endEncoding];
                ok = 1;
            }
        }
        if (ok) {
            pthread_mutex_unlock(&g_mtl.lock);
            return 1;
        }
        /* present blit failed, try direct blit as fallback */
        ok = mtl_present_blit_tex(cb, mt_s->tex, mt_d->tex, dx, dy, dw, dh, sx, sy, sdx, sdy);
        if (ok) {
            mt_d->has_draws = mt_s->has_draws;
            pthread_mutex_unlock(&g_mtl.lock);
            return 1;
        }
        pthread_mutex_unlock(&g_mtl.lock);
    }
    if (mt_d && mt_d->tex && !mt_s->is_depth && !mt_d->is_depth) {
        if (mt_s->mtl_fmt == mt_d->mtl_fmt && sdx == 1.0 && sdy == 1.0) {
            int ix = (int)sx, iy = (int)sy;
            if (ix >= 0 && iy >= 0 && dx >= 0 && dy >= 0 &&
                (u32)(ix + dw) <= mt_s->w && (u32)(iy + dh) <= mt_s->h &&
                (u32)(dx + dw) <= mt_d->w && (u32)(dy + dh) <= mt_d->h) {
                pthread_mutex_lock(&g_mtl.lock);
                mtl_render_end();
                id<MTLCommandBuffer> cb = mtl_cmd_get();
                if (cb) {
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                    if (blit) {
                        [blit copyFromTexture:mt_s->tex
                                  sourceSlice:0
                                  sourceLevel:0
                                 sourceOrigin:MTLOriginMake((NSUInteger)ix, (NSUInteger)iy, 0)
                                   sourceSize:MTLSizeMake((NSUInteger)dw, (NSUInteger)dh, 1)
                                    toTexture:mt_d->tex
                             destinationSlice:0
                             destinationLevel:0
                            destinationOrigin:MTLOriginMake((NSUInteger)dx, (NSUInteger)dy, 0)];
                        [blit endEncoding];
                        mt_d->has_draws = mt_s->has_draws;
                        pthread_mutex_unlock(&g_mtl.lock);
                        return 1;
                    }
                }
                pthread_mutex_unlock(&g_mtl.lock);
            }
        }
        pthread_mutex_lock(&g_mtl.lock);
        mtl_render_end();
        id<MTLCommandBuffer> cb = mtl_cmd_get();
        int ok = mtl_present_blit_tex(cb, mt_s->tex, mt_d->tex, dx, dy, dw, dh, sx, sy, sdx, sdy);
        if (ok) mt_d->has_draws = mt_s->has_draws;
        pthread_mutex_unlock(&g_mtl.lock);
        if (ok) return 1;
    }
    LOG_LIMIT(8, "mtl: blit-miss s=%llx(%ux%u m=%ux%u fmt=%#x mf=%u d=%d) d=%llx(%ux%u m=%ux%u fmt=%#x mf=%u d=%d) %dx%d sdx=%.2f sdy=%.2f\n",
              (unsigned long long)s->addr, s->width, s->height, mt_s->w, mt_s->h, s->format, (u32)mt_s->mtl_fmt, mt_s->is_depth,
              (unsigned long long)d->addr, d->width, d->height, mt_d ? mt_d->w : 0, mt_d ? mt_d->h : 0, d->format, mt_d ? (u32)mt_d->mtl_fmt : 0, mt_d ? mt_d->is_depth : -1,
              dw, dh, sdx, sdy);
    return 0;
}
static int mtl_blit_filter(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy,
                           double sdx, double sdy, int linear) {
    (void)linear;
    return mtl_blit(s, d, dx, dy, dw, dh, sx, sy, sdx, sdy);
}
static int mtl_vic_compose(const VicJob* j) { (void)j; return 0; }
static int mtl_nvdec_write(const NvdecPic* p) { (void)p; return 0; }
static int mtl_dma_copy(const GpuDmaOp* o) {
    if (!o) return 0;
    /* addr is a GPU virtual address: only gmem_read and gmem_write reach it. Pitch linear to pitch linear, line by
       line. The rest is not done here, and the caller logs that nothing was copied */
    if (o->src.bl || o->dst.bl || o->remap || o->fill || o->shuffle || !o->lines || !o->line_in ||
        o->line_in != o->line_out || !o->src.addr || !o->dst.addr)
        return 0;
    mtl_cmd_wait_idle(); /* GPU results over the source land first */
    u8* line = malloc(o->line_in);
    if (!line) return 0;
    for (u32 k = 0; k < o->lines; k++) {
        gmem_read(o->src.addr + (u64)((i64)k * (i32)o->src.pitch), line, o->line_in);
        gmem_write(o->dst.addr + (u64)((i64)k * (i32)o->dst.pitch), line, o->line_in);
    }
    free(line);
    mtl_tex_invalidate(o->dst.addr);
    return 1;
}
/* a 2D blit from memory, in guest memory through gmem_read and gmem_write (addr is a GPU virtual address). A byte
   copy (fmt 0): a row whose columns are consecutive and whose sides are pitch linear goes as one run, any other pixel
   one at a time, up to a cap. Converting formats is not done here, and the caller logs that nothing was copied */
static int mtl_blit_mem(const GpuBlit* b) {
    if (!b || b->fmt || !b->bpp || b->bpp > 16 || b->x1 <= b->x0 || b->y1 <= b->y0 || !b->src.addr || !b->dst.addr)
        return 0;
    const u32 n = b->x1 - b->x0, bpp = b->bpp;
    LOG_LIMIT(8, "mtl: blit-mem %ux%u bpp=%u src bl=%d dst bl=%d\n", n, b->y1 - b->y0, bpp, b->src.bl, b->dst.bl);
    mtl_cmd_wait_idle(); /* GPU results over the source land first */
    int run = !b->src.bl && !b->dst.bl;
    for (u32 i = 1; run && i < n; i++) run = b->scol[i] == b->scol[i - 1] + 1;
    if (!run && (u64)n * (b->y1 - b->y0) > (1u << 20)) return 0;
    u8* row = malloc((size_t)n * bpp);
    if (!row) return 0;
    for (u32 y = b->y0; y < b->y1; y++) {
        const u32 sy = b->srow[y - b->y0];
        if (run) {
            gmem_read(b->src.addr + (u64)sy * b->src.pitch + (u64)b->scol[0] * bpp, row, (u64)n * bpp);
            gmem_write(b->dst.addr + (u64)y * b->dst.pitch + (u64)b->x0 * bpp, row, (u64)n * bpp);
            continue;
        }
        for (u32 x = b->x0; x < b->x1; x++) {
            const u32 sx = b->scol[x - b->x0];
            const u64 from = b->src.bl ? bl_offset(sx * bpp, sy, b->src.z, b->src.wb, b->src.h, b->src.bh, b->src.bd)
                                       : (u64)sy * b->src.pitch + (u64)sx * bpp;
            const u64 to = b->dst.bl ? bl_offset(x * bpp, y, b->dst.z, b->dst.wb, b->dst.h, b->dst.bh, b->dst.bd)
                                     : (u64)y * b->dst.pitch + (u64)x * bpp;
            u8 px[16];
            gmem_read(b->src.addr + from, px, bpp);
            gmem_write(b->dst.addr + to, px, bpp);
        }
    }
    free(row);
    mtl_tex_invalidate(b->dst.addr);
    return 1;
}
static void mtl_rt_flush(u64 gva) { (void)gva; }
static void mtl_rt_reload(u64 gva) { (void)gva; }
static void mtl_cs_mem_need(u64 a, u64 n) { (void)a; (void)n; }
static int mtl_mem_pending(u64 a, u64 n) { (void)a; (void)n; return 0; }
static void mtl_gfx_mem_need(u64 a, u64 n) { (void)a; (void)n; }
static void mtl_before_syncwait(void) { mtl_cmd_commit(); }

static void mtl_stream_incr(u32 id) {
    if (id < 64) atomic_fetch_add_explicit(&g_mtl.syncpt_queued[id], 1, memory_order_release);
    MtlReleaseEntry* e = (MtlReleaseEntry*)calloc(1, sizeof *e);
    if (!e) return;
    e->is_syncpt = 1;
    e->syncpt_id = id;
    pthread_mutex_lock(&g_mtl.lock);
    e->event_val = atomic_load_explicit(&g_mtl.next_event_val, memory_order_relaxed) + (g_mtl.active_cb ? 1 : 0);
    if (g_mtl.rel_tail) g_mtl.rel_tail->next = e;
    else g_mtl.rel_head = e;
    g_mtl.rel_tail = e;
    const u64 done = atomic_load_explicit(&g_mtl.done_event_val, memory_order_acquire);
    const int immediate = (!g_mtl.active_cb && e->event_val <= done);
    pthread_mutex_unlock(&g_mtl.lock);
    if (immediate) mtl_release_drain_done(done);
}

static void mtl_release_write(u64 gva, const void* data, u32 len) {
    if (!gva || !data || !len) return;
    if (len > sizeof(((MtlReleaseEntry*)0)->data)) {
        mtl_cmd_wait_idle();
        gmem_write(gva, data, len);
        return;
    }
    MtlReleaseEntry* e = (MtlReleaseEntry*)calloc(1, sizeof *e);
    if (!e) return;
    e->gva = gva;
    e->len = len;
    memcpy(e->data, data, len);
    pthread_mutex_lock(&g_mtl.lock);
    e->event_val = atomic_load_explicit(&g_mtl.next_event_val, memory_order_relaxed) + (g_mtl.active_cb ? 1 : 0);
    if (g_mtl.rel_tail) g_mtl.rel_tail->next = e;
    else g_mtl.rel_head = e;
    g_mtl.rel_tail = e;
    const u64 done = atomic_load_explicit(&g_mtl.done_event_val, memory_order_acquire);
    const int immediate = (!g_mtl.active_cb && e->event_val <= done);
    pthread_mutex_unlock(&g_mtl.lock);
    if (immediate) mtl_release_drain_done(done);
}

static void mtl_release_need(u64 a, u64 n) {
    (void)a; (void)n;
    mtl_cmd_wait_idle();
}
static int mtl_release_read(u64 a, void* dst, u64 n) { (void)a; (void)dst; (void)n; return 0; }
static u32 mtl_release_value(u32 id) {
    if (id >= 64) return 0;
    return atomic_load_explicit(&g_mtl.syncpt_done[id], memory_order_acquire);
}
static u32 mtl_release_value_at_least(u32 id) { return mtl_release_value(id); }
static int mtl_render_predicate(u64 a, int equal, u32* pred) { (void)a; (void)equal; (void)pred; return -1; }
static void mtl_render_predicate_drop(u32 pred) { (void)pred; }
static void mtl_samples_reset(u32 owner) { (void)owner; }
static void mtl_samples_enable(u32 owner, int on) { (void)owner; (void)on; }
static int mtl_samples_report(u32 owner, u64 gva, u32 len, u64 ticks) {
    (void)owner; (void)gva; (void)len; (void)ticks; return 0;
}
static void mtl_stream_end(void) { mtl_cmd_commit(); }
static void mtl_release_retire(u32 id) {
    if (id < 64 && atomic_load_explicit(&g_mtl.syncpt_done[id], memory_order_acquire) >=
                     atomic_load_explicit(&g_mtl.syncpt_queued[id], memory_order_acquire))
        return;
    mtl_cmd_wait_idle();
}
static int mtl_release_wait(u32 id, u32 thresh, int block) {
    if (id < 64 && (i32)(atomic_load_explicit(&g_mtl.syncpt_done[id], memory_order_acquire) - thresh) >= 0)
        return 1;
    if (!block) return 0;
    mtl_cmd_wait_idle();
    return 1;
}
static void mtl_report_stall(void) {}
static void mtl_memory_release(const char* why) { (void)why; }
static void mtl_present_image(u64 image, u32 fmt, u32 w, u32 h, const i32 crop[4]) {
    (void)image; (void)fmt; (void)w; (void)h; (void)crop;
}
static u64 mtl_screenshot(const char* path) {
    u64 hash = 1469598103934665603ull;
    pthread_mutex_lock(&g_mtl.lock);
    id<MTLTexture> tex = g_mtl.last_display_tex ? g_mtl.last_display_tex : g_mtl.present_tex;
    pthread_mutex_unlock(&g_mtl.lock);
    if (!tex || !g_mtl.device || !g_mtl.queue) return hash;
    mtl_cmd_wait_idle();
    const u32 w = (u32)tex.width, h = (u32)tex.height;
    const int fp16 = (tex.pixelFormat == MTLPixelFormatRGBA16Float);
    const u32 bpp = fp16 ? 8u : 4u;
    const u32 row_bytes = w * bpp;
    const u32 stride = (row_bytes + 255u) & ~255u;
    id<MTLBuffer> buf = [g_mtl.device newBufferWithLength:(NSUInteger)stride * h options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [g_mtl.queue commandBuffer];
    if (!buf || !cb) return hash;
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (!blit) return hash;
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                toBuffer:buf destinationOffset:0 destinationBytesPerRow:stride destinationBytesPerImage:stride * h];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const u8* src = (const u8*)buf.contents;
    if (!src) return hash;
    u8* rgba = (u8*)malloc((size_t)w * h * 4u);
    if (!rgba) return hash;
    for (u32 y = 0; y < h; y++) {
        const u8* srow = src + (size_t)y * stride;
        u8* drow = rgba + (size_t)y * w * 4u;
        for (u32 x = 0; x < w; x++) {
            if (fp16) {
                const u16* p16 = (const u16*)(srow + (size_t)x * 8u);
                for (int c = 0; c < 4; c++) {
                    u32 hb = p16[c];
                    int exp = (hb >> 10) & 0x1F, mant = hb & 0x3FF;
                    float v = 0.0f;
                    if (exp == 0) v = (float)mant / 1024.0f * (1.0f / 16384.0f);
                    else if (exp == 31) v = 1.0f;
                    else v = (1.0f + (float)mant / 1024.0f) * (float)(1u << (exp - 15));
                    if (v < 0.0f) v = 0.0f;
                    if (v > 1.0f) v = 1.0f;
                    drow[x * 4u + c] = (u8)(v * 255.0f + 0.5f);
                }
            } else {
                const u8* p = srow + (size_t)x * 4u;
                if (tex.pixelFormat == MTLPixelFormatBGRA8Unorm || tex.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) {
                    drow[x * 4u + 0] = p[2]; drow[x * 4u + 1] = p[1];
                    drow[x * 4u + 2] = p[0]; drow[x * 4u + 3] = p[3];
                } else {
                    drow[x * 4u + 0] = p[0]; drow[x * 4u + 1] = p[1];
                    drow[x * 4u + 2] = p[2]; drow[x * 4u + 3] = p[3];
                }
            }
        }
    }
    for (u64 i = 0; i < (u64)w * h; i++) hash = snx_fnv_step(hash, snx_ld_le32(rgba + i * 4u));
    if (path) {
        char fn[1100];
        snprintf(fn, sizeof fn, "%s.ppm", path);
        FILE* f = fopen(fn, "wb");
        if (f) {
            snx_ppm_write(f, w, h, rgba, 4, (ptrdiff_t)w * 4, SNX_PPM_RGBA);
            fclose(f);
            LOG("mtl: screenshot %s %ux%u hash=%llx\n", fn, w, h, (unsigned long long)hash);
        }
    }
    free(rgba);
    return hash;
}
static int mtl_capture(int ask) { (void)ask; return 0; }
static int mtl_thumbnail(u8* rgba, u32 w, u32 h) { (void)rgba; (void)w; (void)h; return -1; }

const Renderer mtl_renderer = {
    .name = "Metal",
    .start = mtl_start,
    .start_failure = mtl_start_failure,
    .device_name = mtl_device_name,
    .mem_may_have_changed = mtl_mem_may_have_changed,
    .clear = mtl_render_clear,
    .draw = mtl_render_draw,
    .draw_texture = mtl_render_draw_texture,
    .host_program = mtl_shader_host_program,
    .discard = mtl_render_discard,
    .xfb_control = mtl_xfb_control,
    .method_barrier = mtl_method_barrier,
    .blit = mtl_blit,
    .blit_filter = mtl_blit_filter,
    .vic_compose = mtl_vic_compose,
    .nvdec_write = mtl_nvdec_write,
    .dma_copy = mtl_dma_copy,
    .blit_mem = mtl_blit_mem,
    .rt_flush = mtl_rt_flush,
    .rt_reload = mtl_rt_reload,
    .dispatch = mtl_compute_dispatch,
    .cs_mem_need = mtl_cs_mem_need,
    .mem_pending = mtl_mem_pending,
    .gfx_mem_need = mtl_gfx_mem_need,
    .before_syncwait = mtl_before_syncwait,
    .stream_incr = mtl_stream_incr,
    .release_write = mtl_release_write,
    .release_need = mtl_release_need,
    .release_read = mtl_release_read,
    .release_value = mtl_release_value,
    .release_value_at_least = mtl_release_value_at_least,
    .render_predicate = mtl_render_predicate,
    .render_predicate_drop = mtl_render_predicate_drop,
    .samples_reset = mtl_samples_reset,
    .samples_enable = mtl_samples_enable,
    .samples_report = mtl_samples_report,
    .stream_end = mtl_stream_end,
    .release_retire = mtl_release_retire,
    .release_wait = mtl_release_wait,
    .report_stall = mtl_report_stall,
    .memory_text = mtl_mem_text,
    .memory_blocks = mtl_mem_blocks,
    .memory_release = mtl_memory_release,
    .idle = mtl_cmd_wait_idle,
    .present_buffer = mtl_present_buffer,
    .present_image = mtl_present_image,
    .display_wait = mtl_present_display_wait,
    .screenshot = mtl_screenshot,
    .capture = mtl_capture,
    .thumbnail = mtl_thumbnail,
    .refresh = mtl_present_refresh,
    .release_window = mtl_present_release_window,
};

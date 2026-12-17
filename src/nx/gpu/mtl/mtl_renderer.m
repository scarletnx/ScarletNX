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
    if (o) {
        LOG_LIMIT(8, "mtl: dma-copy s=%llx d=%llx w=%u lines=%u tex=%llx\n",
                  (unsigned long long)o->src.addr, (unsigned long long)o->dst.addr,
                  o->width, o->lines, (unsigned long long)o->tex);
        if (o->tex) mtl_tex_invalidate(o->tex);
        if (o->dst.addr && o->dst.addr != o->tex) mtl_tex_invalidate(o->dst.addr);
    }
    return 0;
}
static int mtl_blit_mem(const GpuBlit* b) {
    if (b) {
        LOG_LIMIT(8, "mtl: blit-mem s=%llx d=%llx %u..%u x %u..%u fmt=%#x\n",
                  (unsigned long long)b->src.addr, (unsigned long long)b->dst.addr,
                  b->x0, b->x1, b->y0, b->y1, b->fmt);
    }
    return 0;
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
static u64 mtl_screenshot(const char* path) { (void)path; return 0; }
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

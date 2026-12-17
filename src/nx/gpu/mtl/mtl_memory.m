/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal unified memory allocator: per-frame-in-flight linear staging rings (StorageModeShared) and
   page-aligned zero-copy wrappers (newBufferWithBytesNoCopy:) for Apple Silicon / A16 UMA. */
#import "nx/gpu/mtl/mtl_internal.h"
#include <string.h>
#include <unistd.h>
#include "nx/runtime/platform/log.h"

static size_t align_up(size_t v, size_t a) {
    if (a <= 1) return v;
    return (v + a - 1) & ~(a - 1);
}

static size_t align_down(size_t v, size_t a) {
    if (a <= 1) return v;
    return v & ~(a - 1);
}

int mtl_mem_init(void) {
    @autoreleasepool {
        if (!g_mtl.device) return 0;
        for (u32 i = 0; i < MTL_FRAMES_IN_FLIGHT; i++) {
            id<MTLBuffer> buf = [g_mtl.device newBufferWithLength:MTL_STAGING_CHUNK
                                                          options:MTLResourceStorageModeShared |
                                                                  MTLResourceCPUCacheModeDefaultCache];
            if (!buf) {
                WARN("mtl: failed to allocate staging ring %u (%u MiB)\n",
                     i, (unsigned)(MTL_STAGING_CHUNK >> 20));
                mtl_mem_shutdown();
                return 0;
            }
            buf.label = [NSString stringWithFormat:@"snx_mtl_staging_%u", i];
            g_mtl.staging[i].buf = buf;
            g_mtl.staging[i].size = MTL_STAGING_CHUNK;
            g_mtl.staging[i].used = 0;
            g_mtl.staging[i].ptr = (u8*)buf.contents;
        }
        atomic_init(&g_mtl.total_upload_bytes, 0);
        atomic_init(&g_mtl.nocopy_wraps, 0);
        return 1;
    }
}

void mtl_mem_shutdown(void) {
    for (u32 i = 0; i < MTL_FRAMES_IN_FLIGHT; i++) {
        g_mtl.staging[i].buf = nil;
        g_mtl.staging[i].size = 0;
        g_mtl.staging[i].used = 0;
        g_mtl.staging[i].ptr = NULL;
    }
    extern void mtl_mem_gpu_buf_clear(void);
    mtl_mem_gpu_buf_clear();
}

#define MTL_GPU_BUF_MAX 1024u
typedef struct MtlGpuBufEntry {
    u64 gva;
    size_t size;
    u64 last_frame;
    id<MTLBuffer> buf;
} MtlGpuBufEntry;
static MtlGpuBufEntry g_gpu_bufs[MTL_GPU_BUF_MAX];
static u16 g_gpu_active[MTL_GPU_BUF_MAX];
static u32 g_gpu_buf_count = 0;
static u64 g_gpu_min_gva = UINT64_MAX;
static u64 g_gpu_max_gva = 0;

void mtl_mem_gpu_buf_clear(void) {
    @autoreleasepool {
        for (u32 i = 0; i < MTL_GPU_BUF_MAX; i++) {
            g_gpu_bufs[i].buf = nil;
            g_gpu_bufs[i].gva = 0;
            g_gpu_bufs[i].size = 0;
        }
        g_gpu_buf_count = 0;
        g_gpu_min_gva = UINT64_MAX;
        g_gpu_max_gva = 0;
    }
}

id<MTLBuffer> mtl_mem_gpu_buf(u64 gva, size_t len, int create, size_t* out_offset) {
    if (!gva || !len || !g_mtl.device) return nil;
    if (!create && (gva < g_gpu_min_gva || gva >= g_gpu_max_gva)) return nil;
    const u32 h0 = (u32)(((gva >> 4) * 0x9e3779b97f4a7c15ull) >> 54) & (MTL_GPU_BUF_MAX - 1u);
    int target_slot = -1;
    for (u32 probe = 0; probe < 8u; probe++) {
        u32 idx = (h0 + probe) & (MTL_GPU_BUF_MAX - 1u);
        MtlGpuBufEntry* e = &g_gpu_bufs[idx];
        if (!e->buf) {
            if (target_slot < 0) target_slot = (int)idx;
            break;
        }
        if (gva >= e->gva && gva < e->gva + e->size) {
            if (!create) {
                if (e->last_frame + 1u >= g_mtl.frame_idx &&
                    (gva - e->gva + len <= e->size || gva == e->gva)) {
                    if (out_offset) *out_offset = (size_t)(gva - e->gva);
                    return e->buf;
                }
            } else if (gva - e->gva + len <= e->size) {
                e->last_frame = g_mtl.frame_idx;
                if (out_offset) *out_offset = (size_t)(gva - e->gva);
                return e->buf;
            } else if (gva == e->gva) {
                target_slot = (int)idx;
                break;
            }
        }
    }
    if (!create) {
        if (gva >= g_gpu_min_gva && gva < g_gpu_max_gva) {
            for (u32 ai = 0; ai < g_gpu_buf_count; ai++) {
                MtlGpuBufEntry* e = &g_gpu_bufs[g_gpu_active[ai]];
                if (e->buf && gva >= e->gva && gva < e->gva + e->size &&
                    e->last_frame + 1u >= g_mtl.frame_idx &&
                    (gva - e->gva + len <= e->size || gva == e->gva)) {
                    if (out_offset) *out_offset = (size_t)(gva - e->gva);
                    return e->buf;
                }
            }
        }
        return nil;
    }
    if (target_slot < 0) target_slot = (int)h0;

    @autoreleasepool {
        if (len > 16777216u) len = 16777216u;
        size_t alloc_sz = align_up(len, 256);
        id<MTLBuffer> buf = [g_mtl.device newBufferWithLength:alloc_sz
                                                      options:MTLResourceStorageModeShared |
                                                              MTLResourceCPUCacheModeDefaultCache];
        if (!buf) return nil;
        const u8* hp = gmem_cpu_bytes(gva, len);
        if (hp) memcpy(buf.contents, hp, len);
        else if (gmem_read(gva, buf.contents, len) != 0) memset(buf.contents, 0, len);

        MtlGpuBufEntry* e = &g_gpu_bufs[target_slot];
        if (!e->buf && g_gpu_buf_count < MTL_GPU_BUF_MAX) {
            g_gpu_active[g_gpu_buf_count++] = (u16)target_slot;
        }
        e->gva = gva;
        e->size = alloc_sz;
        e->last_frame = g_mtl.frame_idx;
        e->buf = buf;
        if (gva < g_gpu_min_gva) g_gpu_min_gva = gva;
        if (gva + alloc_sz > g_gpu_max_gva) g_gpu_max_gva = gva + alloc_sz;
        if (out_offset) *out_offset = 0;
        return buf;
    }
}

#define MTL_STAGE_CACHE_N 32768u
typedef struct MtlStageCacheEntry {
    u64 gva;
    u32 len;
    u32 off;
    u32 gen;
    u32 pad;
} MtlStageCacheEntry;
static MtlStageCacheEntry g_stage_cache[MTL_FRAMES_IN_FLIGHT][MTL_STAGE_CACHE_N];
static u32 g_stage_gen[MTL_FRAMES_IN_FLIGHT] = { 1, 1, 1 };
static u64 g_stage_hits = 0;
static u64 g_stage_misses = 0;
static u64 g_stage_overflows = 0;

void mtl_mem_begin_frame(u32 slot) {
    if (slot >= MTL_FRAMES_IN_FLIGHT) return;
    static u32 g_cnt = 0;
    if ((++g_cnt % 60u) == 0u) {
        LOG("mtl: stage used=%.1fMiB hit=%llu miss=%llu ovf=%llu\n",
            (double)g_mtl.staging[slot].used / (1024.0 * 1024.0),
            (unsigned long long)g_stage_hits,
            (unsigned long long)g_stage_misses,
            (unsigned long long)g_stage_overflows);
        g_stage_hits = 0;
        g_stage_misses = 0;
        g_stage_overflows = 0;
    }
    g_mtl.staging[slot].used = 0;
    g_stage_gen[slot]++;
    if (!g_stage_gen[slot]) {
        g_stage_gen[slot] = 1;
        memset(g_stage_cache[slot], 0, sizeof g_stage_cache[slot]);
    }
}

id<MTLBuffer> mtl_mem_stage(u32 slot, const void* src, size_t len, size_t align, size_t* out_offset) {
    if (!len || !g_mtl.device) return nil;
    if (slot >= MTL_FRAMES_IN_FLIGHT) slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
    if (align < 16) align = 16;

    MtlStagingSlot* s = &g_mtl.staging[slot];
    size_t off = align_up(s->used, align);
    if (s->buf && off + len <= s->size) {
        if (src) memcpy(s->ptr + off, src, len);
        s->used = off + len;
        if (out_offset) *out_offset = off;
        atomic_fetch_add_explicit(&g_mtl.total_upload_bytes, len, memory_order_relaxed);
        return s->buf;
    }

    /* Overflow: allocate a dedicated shared buffer for this upload */
    id<MTLBuffer> tmp = [g_mtl.device newBufferWithLength:align_up(len, 256)
                                                  options:MTLResourceStorageModeShared |
                                                          MTLResourceCPUCacheModeDefaultCache];
    if (!tmp) return nil;
    if (src) memcpy(tmp.contents, src, len);
    if (out_offset) *out_offset = 0;
    atomic_fetch_add_explicit(&g_mtl.total_upload_bytes, len, memory_order_relaxed);
    return tmp;
}

id<MTLBuffer> mtl_mem_stage_guest(u32 slot, u64 gva, size_t len, size_t align, size_t* out_offset) {
    if (!gva || !len || !g_mtl.device) return nil;
    if (slot >= MTL_FRAMES_IN_FLIGHT) slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
    if (align < 16) align = 16;

    /* Per-frame O(1)-invalidated direct-mapped cache avoids redundant gmem_read() copies across draws */
    const u32 gen = g_stage_gen[slot];
    const u64 sh = gva * 0x9e3779b97f4a7c15ull;
    const u32 cidx = (u32)((sh >> 41) & (MTL_STAGE_CACHE_N - 1u));
    MtlStageCacheEntry* ce = &g_stage_cache[slot][cidx];
    if (ce->gen == gen && ce->gva == gva && ce->len >= len && ((ce->off & (align - 1)) == 0)) {
        if (out_offset) *out_offset = (size_t)ce->off;
        g_stage_hits++;
        return g_mtl.staging[slot].buf;
    }

    MtlStagingSlot* s = &g_mtl.staging[slot];
    size_t off = align_up(s->used, align);
    if (s->buf && off + len <= s->size) {
        const u8* hp = gmem_cpu_bytes(gva, len);
        if (hp) {
            memcpy(s->ptr + off, hp, len);
        } else if (gmem_read(gva, s->ptr + off, len) != 0) {
            return nil;
        }
        s->used = off + len;
        if (out_offset) *out_offset = off;
        ce->gva = gva;
        ce->len = (u32)len;
        ce->off = (u32)off;
        ce->gen = gen;
        g_stage_misses++;
        return s->buf;
    }

    g_stage_overflows++;
    id<MTLBuffer> tmp = [g_mtl.device newBufferWithLength:align_up(len, 256)
                                                  options:MTLResourceStorageModeShared |
                                                          MTLResourceCPUCacheModeDefaultCache];
    if (!tmp) return nil;
    if (gmem_read(gva, tmp.contents, len) != 0) return nil;
    if (out_offset) *out_offset = 0;
    atomic_fetch_add_explicit(&g_mtl.total_upload_bytes, len, memory_order_relaxed);
    return tmp;
}

id<MTLBuffer> mtl_mem_wrap_nocopy(void* host_ptr, size_t len, size_t* out_offset) {
    if (!host_ptr || !len || !g_mtl.device) return nil;
    const size_t page = (size_t)getpagesize();
    uintptr_t addr = (uintptr_t)host_ptr;
    uintptr_t base = align_down(addr, page);
    size_t head = (size_t)(addr - base);
    size_t total = align_up(head + len, page);

    id<MTLBuffer> buf = [g_mtl.device newBufferWithBytesNoCopy:(void*)base
                                                        length:total
                                                       options:MTLResourceStorageModeShared
                                                   deallocator:nil];
    if (!buf) return nil;
    if (out_offset) *out_offset = head;
    atomic_fetch_add_explicit(&g_mtl.nocopy_wraps, 1, memory_order_relaxed);
    return buf;
}

void mtl_mem_text(char* out, size_t size) {
    if (!out || !size) return;
    if (!g_mtl.device) {
        out[0] = '\0';
        return;
    }
    snprintf(out, size, "Metal %llu / %llu MiB (staging %u MiB, nocopy %llu)",
             (unsigned long long)(g_mtl.device.currentAllocatedSize >> 20),
             (unsigned long long)(g_mtl.device.recommendedMaxWorkingSetSize >> 20),
             (unsigned)((MTL_STAGING_CHUNK * MTL_FRAMES_IN_FLIGHT) >> 20),
             (unsigned long long)atomic_load_explicit(&g_mtl.nocopy_wraps, memory_order_relaxed));
}

u64 mtl_mem_blocks(void) {
    return g_mtl.device ? (u64)g_mtl.device.currentAllocatedSize : 0;
}

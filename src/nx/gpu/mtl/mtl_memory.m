/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal unified memory allocator: per-frame-in-flight linear staging rings (StorageModeShared) and
   page-aligned zero-copy wrappers (newBufferWithBytesNoCopy:) for Apple Silicon / A16 UMA. */
#import "nx/gpu/mtl/mtl_internal.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nx/gpu/gpu.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/memory/mem.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"

static size_t align_up(size_t v, size_t a) {
    if (a <= 1) return v;
    return (v + a - 1) & ~(a - 1);
}

static size_t align_down(size_t v, size_t a) {
    if (a <= 1) return v;
    return v & ~(a - 1);
}

/* Buffers over guest memory itself, with no copy: the CPU and the GPU share the memory, as on the console, and the
   game's own fences keep the CPU from the bytes that the GPU still reads (a release waits for the work before it). A
   buffer covers whole windows of the memory block around its first use, so a few serve all of a pool's draws. Metal
   orders the encoders by buffer, so no two hold the same byte */
enum { MTL_WRAPS = 4096, MTL_WRAP_WINDOW = 2 << 20 };
typedef struct {
    u64 lo, hi; /* guest memory */
    id<MTLBuffer> buf;
} MtlWrap;
static MtlWrap g_wraps[MTL_WRAPS];
/* the buffers' pages stay wired while they are in it: without it each submit wires all of them again */
static id<MTLResidencySet> g_resident API_AVAILABLE(macos(15.0), ios(18.0));
static void wrap_drop(MtlWrap* w) {
    if (@available(macOS 15.0, iOS 18.0, *)) {
        if (w->buf) [g_resident removeAllocation:w->buf];
    }
    *w = (MtlWrap){0};
}
static _Atomic u32 g_wraps_stale;

/* host pages under guest memory were replaced or went: a buffer holds the old ones. Called under mem.c's lock */
static void wraps_replaced(u64 a, u64 size) {
    (void)a;
    (void)size;
    atomic_store_explicit(&g_wraps_stale, 1, memory_order_release);
}

/* the last command buffer that uses each page in place, by the value it signals. The caller holds g_mtl.lock */
enum { MTL_USED_SHIFT = 14, MTL_USED_PAGES = 1 << 25, MTL_USED_SEEN = 1024 };
static u32* g_used;
/* a page the runtime wrote while the GPU used it in place: small ranges on it are copied from then on, so the write
   waits once and not in each frame. Never one that the GPU writes, whose bytes only the page has */
enum { MTL_PAGE_COPIED = 1, MTL_PAGE_GPU = 2, MTL_COPIED_MAX = 65536 };
static u8* g_page;
static u32 g_stage_gen[MTL_FRAMES_IN_FLIGHT] = { 1, 2, 3 };
static u32 g_stage_last = 3; /* one count for all slots: no two have the same */
/* what tells that a staged copy of guest memory is still of this frame, and of its bytes now */
u32 mtl_mem_stage_gen(void) { return g_stage_gen[g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT]; }
static void used_mark(u64 cpu, u64 n) {
    static struct { u64 lo, hi; u32 sig; } seen[MTL_USED_SEEN]; /* the ranges a pass binds again and again */
    const u32 sig = (u32)atomic_load_explicit(&g_mtl.next_event_val, memory_order_relaxed) + 1;
    const u64 lo = cpu >> MTL_USED_SHIFT, hi = (cpu + n - 1) >> MTL_USED_SHIFT;
    const u32 at = (u32)((lo * 31 + hi) % MTL_USED_SEEN);
    if (!g_used || hi >= MTL_USED_PAGES || (seen[at].lo == lo && seen[at].hi == hi && seen[at].sig == sig)) return;
    seen[at].lo = lo, seen[at].hi = hi, seen[at].sig = sig;
    for (u64 p = lo; p <= hi; p++) g_used[p] = sig;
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
/* A copy of [gva, gva + size) was bound in the last frames: a constant buffer, which draws read only from copies. The
   range that a pass binds in place over it is then a whole pool, bound to its end as a vertex stream, and no vertex
   lies there. Without this, one constant of 16 bytes made each frame wait for the GPU */
static int copied_over(u64 gva, u64 size) {
    for (u32 f = 0; f < MTL_FRAMES_IN_FLIGHT; f++)
        for (u32 i = 0; i < MTL_STAGE_CACHE_N; i++) {
            const MtlStageCacheEntry* e = &g_stage_cache[f][i];
            if (e->gen && e->gva <= gva && gva + size <= e->gva + e->len) return 1;
        }
    return 0;
}
/* the runtime is about to write guest memory, in the stream's order (g_gpu_before_write): what the GPU was given before
   reads the old bytes, so it finishes first */
_Thread_local int mtl_mem_releasing;
void mtl_mem_before_write(u64 gva, u64 size, int whole) {
    (void)whole;
    if (!size || !g_used || !g_page) return;
    const u64 at = gva, len = size;
    u32 last = 0;
    pthread_mutex_lock(&g_mtl.lock);
    const u32 done = (u32)atomic_load_explicit(&g_mtl.done_event_val, memory_order_acquire);
    while (size) {
        u64 cpu = 0, n = gmmu_run(gva, size, &cpu);
        if (!n) {
            n = 0x1000 - (gva & 0xFFF);
            if (n > size) n = size;
        } else
            for (u64 p = cpu >> MTL_USED_SHIFT; p <= (cpu + n - 1) >> MTL_USED_SHIFT && p < MTL_USED_PAGES; p++)
                if (g_used[p] && (i32)(g_used[p] - done) > 0) {
                    if (!last || (i32)(g_used[p] - last) > 0) last = g_used[p];
                    if (!(g_page[p] & MTL_PAGE_GPU)) g_page[p] = MTL_PAGE_COPIED;
                }
        gva += n;
        size -= n;
    }
    if (last && copied_over(at, len)) last = 0;
    /* the copies made of these bytes in this frame are old now */
    g_stage_gen[g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT] = ++g_stage_last;
    pthread_mutex_unlock(&g_mtl.lock);
    /* a release comes before the work recorded after it. A wait for that work, in the handler of a command buffer's end,
       held back the releases behind it, and the game with them */
    if (last && !mtl_mem_releasing) mtl_cmd_wait_idle();
}

/* the ranges that the GPU writes in place, the last ones: what a copy of guest memory made now would miss */
enum { MTL_GPU_WRITES = 4096, MTL_SNAPSHOT_MAX = 128 * 1024 };
static struct { u64 lo, hi; u32 sig, frame; } g_gpu_writes[MTL_GPU_WRITES];
static u32 g_gpu_write_count;
static void gpu_write_mark(u64 cpu, u64 n) {
    const u32 sig = (u32)atomic_load_explicit(&g_mtl.next_event_val, memory_order_relaxed) + 1;
    for (u32 k = 1; k <= 16 && k <= g_gpu_write_count; k++) { /* a pass binds the same ranges again and again */
        const typeof(g_gpu_writes[0])* o = &g_gpu_writes[(g_gpu_write_count - k) % MTL_GPU_WRITES];
        if (o->lo == cpu && o->hi == cpu + n && o->sig == sig) return;
    }
    g_gpu_writes[g_gpu_write_count++ % MTL_GPU_WRITES] = (typeof(g_gpu_writes[0])){cpu, cpu + n, sig, g_mtl.frame_idx};
}
static int gpu_write_pending(u64 cpu, u64 n) {
    const u32 done = (u32)atomic_load_explicit(&g_mtl.done_event_val, memory_order_acquire);
    for (u32 k = 1; k <= MTL_GPU_WRITES && k <= g_gpu_write_count; k++) {
        const typeof(g_gpu_writes[0])* o = &g_gpu_writes[(g_gpu_write_count - k) % MTL_GPU_WRITES];
        if ((i32)(o->sig - done) <= 0 && o->frame != g_mtl.frame_idx) return 0; /* and those before it */
        if (o->lo < cpu + n && cpu < o->hi) return 1;
    }
    return 0;
}
/* A small range that a dispatch only reads, as it is now, or nil: the caller then binds it in place. One game writes the
   draw table of its culling some 3 ms after it submits the dispatches that read that table, and no fence holds it back:
   the console's GPU has read the table by then. A dispatch that ran later here read the next table with the counts of
   this one. Its lists ran over the indirect draws, and the GPU drew millions of instances for seconds */
id<MTLBuffer> mtl_mem_snapshot(u32 slot, u64 gva, size_t len, size_t align, size_t* out_offset) {
    u64 cpu = 0;
    if (!gva || !len || len > MTL_SNAPSHOT_MAX || gmmu_run(gva, len, &cpu) != len || gpu_write_pending(cpu, len)) return nil;
    return mtl_mem_stage_guest(slot, gva, len, align, out_offset);
}

/* the buffer that holds [gva, gva + len), its part that is mapped, or nil when that is not one run of guest memory: the
   caller copies then. The caller holds g_mtl.lock */
id<MTLBuffer> mtl_mem_guest_buf(u64 gva, size_t len, int write, size_t* out_offset) {
    if (!gva || !len || !g_mtl.device.hasUnifiedMemory) return nil;
    if (atomic_exchange_explicit(&g_wraps_stale, 0, memory_order_acquire))
        for (u32 i = 0; i < MTL_WRAPS; i++)
            if (g_wraps[i].buf) wrap_drop(&g_wraps[i]);
    u64 cpu = 0, n = gmmu_run(gva, len, &cpu);
    if (!n || (n < len && gmmu_translate(gva + n))) return nil;
    if (g_page && (cpu + n - 1) >> MTL_USED_SHIFT < MTL_USED_PAGES && n <= MTL_COPIED_MAX)
        for (u64 p = cpu >> MTL_USED_SHIFT; p <= (cpu + n - 1) >> MTL_USED_SHIFT; p++) {
            if (write)
                g_page[p] = MTL_PAGE_GPU;
            else if (g_page[p] & MTL_PAGE_COPIED)
                return nil;
        }
    const u32 at = (u32)(cpu / MTL_WRAP_WINDOW) % MTL_WRAPS;
    MtlWrap* w = &g_wraps[at];
    if (!w->buf || cpu < w->lo || cpu + n > w->hi) {
        const u64 page = (u64)getpagesize();
        MemBlock b = {0};
        mem_query(cpu, &b);
        u64 lo = align_down(cpu, MTL_WRAP_WINDOW), hi = align_up(cpu + n, MTL_WRAP_WINDOW);
        if (cpu >= b.addr && cpu + n <= b.addr + b.size) {
            if (lo < b.addr) lo = align_up(b.addr, page) <= cpu ? align_up(b.addr, page) : align_down(cpu, page);
            if (hi > b.addr + b.size) hi = align_up(cpu + n, page) > align_down(b.addr + b.size, page) ? align_up(cpu + n, page) : align_down(b.addr + b.size, page);
        } else
            lo = align_down(cpu, page), hi = align_up(cpu + n, page);
        /* one buffer for each byte, as Metal orders the encoders by buffer: the new one takes in those it meets */
        for (int again = 1; again;) {
            again = 0;
            for (u32 i = 0; i < MTL_WRAPS; i++) {
                MtlWrap* o = &g_wraps[i];
                if (!o->buf || o->hi <= lo || o->lo >= hi) continue;
                if (o->lo < lo) lo = o->lo, again = 1;
                if (o->hi > hi) hi = o->hi, again = 1;
                wrap_drop(o);
            }
        }
        /* the GPU loses its writes to a page that write tracking had made read-only when the buffer was made (measured on
           an M4), and keeps them on one made read-only later */
        plat_ww_open(GP(lo), hi - lo);
        id<MTLBuffer> buf = [g_mtl.device newBufferWithBytesNoCopy:GP(lo)
                                                            length:hi - lo
                                                           options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked
                                                       deallocator:nil];
        plat_ww_close(GP(lo), hi - lo);
        if (!buf) return nil;
        atomic_fetch_add_explicit(&g_mtl.nocopy_wraps, 1, memory_order_relaxed);
        if (@available(macOS 15.0, iOS 18.0, *)) {
            [g_resident addAllocation:buf];
            [g_resident commit];
        }
        for (u64 a = align_down(lo, MTL_WRAP_WINDOW); a < hi; a += MTL_WRAP_WINDOW)
            g_wraps[a / MTL_WRAP_WINDOW % MTL_WRAPS] = (MtlWrap){lo, hi, buf};
        w = &g_wraps[at];
    }
    used_mark(cpu, n);
    if (write) gpu_write_mark(cpu, n);
    *out_offset = (size_t)(cpu - w->lo);
    return w->buf;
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
        if (@available(macOS 15.0, iOS 18.0, *)) {
            g_resident = [g_mtl.device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
            if (g_resident) [g_mtl.queue addResidencySet:g_resident];
        }
        mem_set_pages_replaced(wraps_replaced);
        if (!g_used) g_used = calloc(MTL_USED_PAGES, sizeof *g_used), g_page = calloc(MTL_USED_PAGES, 1); /* untouched pages of it take no memory */
        g_gpu_before_write = mtl_mem_before_write;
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
    mem_set_pages_replaced(NULL);
    g_gpu_before_write = NULL;
    for (u32 i = 0; i < MTL_WRAPS; i++) wrap_drop(&g_wraps[i]);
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
    id<MTLBuffer> in_place = mtl_mem_guest_buf(gva, len, create, out_offset);
    if (in_place) return in_place;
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
        else gmem_read(gva, buf.contents, len); /* an unmapped page reads as zero */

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
    g_stage_gen[slot] = ++g_stage_last;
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
        } else {
            /* its result is only a note: an unmapped page reads as zero. A constant buffer bound with 64 KiB often runs
               past the end of its mapping, and the draw still needs the words before it */
            gmem_read(gva, s->ptr + off, len);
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
    gmem_read(gva, tmp.contents, len);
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


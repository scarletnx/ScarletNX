/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   Ported from Eden (src/video_core/engines/maxwell_3d.cpp, src/video_core/engines/draw_manager.cpp):
   SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
   SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
   SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project */
/* The 3D engine's side of the renderer: draws and clears (gated by the render enable), DRAW_TEXTURE, the constant
   buffers' data and bindings, the 2D engine's blit, a clear in memory before the renderer runs, and the record of
   GPU-side writes the renderer's caches check */
#include "nx/gpu/maxwell/engines_int.h"
#include "nx/gpu/maxwell/write_pages.h"
#include "nx/gpu/maxwell/draw_state.h"
#include "nx/gpu/maxwell/maxwell_3d_regs.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/tracy.h"
#include <stdatomic.h>

/* ------------------------------------------------------------ the record of GPU-side writes */
/* Each write stamps a new generation on every 4 KiB page it covers, by GPU address: the pages written and every other
   GPU page showing the same guest memory, found through the GMMU's index of mappings by guest address (gmmu_aliases)
   when the write is recorded. Writes are recorded a few thousand times a frame and asked about tens of thousands of
   times, so the aliasing is resolved on the side asked less, and a question reads one table with no translation. A
   mapping change stamps the pages it changes (nvdrv.c's gmmu_change_end), so a GPU page newly showing guest memory
   reads as written after anything asked before. Exact per page: a texture is dirty only when a write touched one of
   its own pages. Writers take the lock, readers don't (gpu_mem_dirty_since); the generation is published with
   release order for those reads.
   gpu_page_check=1 keeps the guest-address table as well and has gpu_mem_dirty_since answer the old way too,
   translating the range, warning when only that way finds a write */
static PMutex g_wlk = PMUTEX_INIT;
static WritePages g_wgpu, g_wcpu;
_Atomic u64 g_gpu_wgen;
#define g_wgen g_gpu_wgen
static _Atomic u64 g_wgen_other; /* the last generation of a write other than a constant buffer upload */
static _Atomic int g_wcheck = -1; /* gpu_page_check, -1 until read */
static int wcheck_on(void) {
    int c = atomic_load_explicit(&g_wcheck, memory_order_relaxed);
    if (c < 0) { /* threads reading it at once all read the same */
        c = g_settings.gpu_page_check != 0;
        if (atomic_exchange_explicit(&g_wcheck, c, memory_order_relaxed) < 0 && c)
            LOG("gpu: gpu_page_check=1: GPU-side writes are checked through the GMMU too\n");
    }
    return c;
}
/* calls fn on each run of contiguous guest memory behind [gva, gva + size), from gmmu_run */
static void guest_runs(u64 gva, u64 size, int (*fn)(u64 cpu, u64 n, void* ctx), void* ctx) {
    u64 left = gva + size < gva ? ~(u64)0 - gva : size;
    while (left) {
        u64 cpu = 0, n = gmmu_run(gva, left, &cpu);
        if (n) {
            if (fn(cpu, n, ctx)) return;
        } else if ((n = 0x1000 - (gva & 0xFFF)) >= left)
            break;
        gva += n;
        left -= n;
    }
}
/* Watched granules: the 2 MiB granules of GPU addresses that a cache asked about through gpu_mem_watch (the
   renderer's textures). A stamp on a page of one, or past the tables (their overflow), moves that granule's newest
   generation (below). A texture whose baseline is that or newer had no GPU-side write since, with no table read: a
   draw's check of an unchanged texture is one compare (texture.c tex_check). Bits are set under g_wlk and never
   cleared, so a write after a watch either sees the bit or was stamped before the watch's baseline was read. The
   granules' generations are stored after g_wgen (publish): a reader that finds one has every stamp up to it in the
   tables, and gpu_mem_dirty_since past its quick answer for them */
#define WW_SHIFT 21u
#define WW_BITS  (1ull << (40 - WW_SHIFT)) /* GPU addresses have 40 bits */
static _Atomic u64 g_wwbits[WW_BITS / 64]; /* atomic, set under g_wlk */
/* whether [gva, gva + n) has a watched granule (all: whether each of them is one) */
static int watched_in(u64 gva, u64 n, int all) {
    if (!n) return 0;
    u64 last = gva + n - 1 < gva ? ~(u64)0 : gva + n - 1;
    if (last >> WW_SHIFT >= WW_BITS) return !all;
    for (u64 g = gva >> WW_SHIFT, e = last >> WW_SHIFT; g <= e; g++)
        if ((int)(atomic_load_explicit(&g_wwbits[g >> 6], memory_order_acquire) >> (g & 63) & 1) != all) return !all;
    return all;
}
/* Each watched granule's newest write (gpu_mem_granules_generation): a texture asks its own granules, so a write on
   another granule leaves it as it was. Leaves of 4096 granules (8 GiB), made by gpu_mem_watch under g_wlk and never
   freed. A write's granules are noted while it is stamped and their generations stored once it is published; past
   WHITS of them, or at the tables' overflow, every granule reads as written then (g_wgran_all).

   After a leaf's granules, a block's newest write for each WGRAN_BLOCK granules (128 MiB), stored with the granule's:
   generations only grow, so it is the newest of its granules. A read takes a block whole where the range covers it.
   One game's streamed arrays of 1.4 to 5.8 GB read 700 to 2,900 granules at each check of each, 3% of the renderer
   thread */
#define WGRAN_LEAF  4096u
#define WGRAN_BLOCK 64u
static _Atomic u64* _Atomic g_wgran[WW_BITS / WGRAN_LEAF]; /* atomic pointers, made under g_wlk */
static _Atomic u64 g_wgran_all;                            /* atomic, stored under g_wlk */
#define WHITS 16u
static u64 g_whits[WHITS]; /* under g_wlk: the watched granules of the write being stamped */
static u32 g_nhits;
static int g_whits_over;
static void stamp_gpu(u64 gva, u64 n, u64 gen) {
    write_pages_stamp(&g_wgpu, gva, n, gen);
    if (atomic_load_explicit(&g_wgpu.overflow, memory_order_relaxed) == gen) g_whits_over = 1;
    if (!n || g_whits_over) return;
    u64 last = gva + n - 1 < gva ? ~(u64)0 : gva + n - 1;
    if (last >> WW_SHIFT >= WW_BITS) {
        g_whits_over = 1;
        return;
    }
    for (u64 g = gva >> WW_SHIFT, e = last >> WW_SHIFT; g <= e; g++) {
        if (!(atomic_load_explicit(&g_wwbits[g >> 6], memory_order_relaxed) >> (g & 63) & 1)) continue;
        if (g_nhits && g_whits[g_nhits - 1] == g) continue;
        if (g_nhits == WHITS) {
            g_whits_over = 1;
            return;
        }
        g_whits[g_nhits++] = g;
    }
}
/* the kind of write (GPU_WRITE_*) of each of the last WKINDS generations, by the generation's low bits: what wrote a
   texture's pages, for the log's counts of loads of pieces (gpu_mem_newest_kind) */
#define WKINDS 4096u
static _Atomic u8 g_wkind[WKINDS]; /* atomic, stored under g_wlk */
/* the format and address of the surface whose write each generation was (gpu_mem_written_by), for the kinds of a
   surface's write alone: atomic, stored under g_wlk */
static _Atomic u32 g_wformat[WKINDS];
static _Atomic u64 g_wsurface[WKINDS];
/* the write's generation published, under g_wlk: its kind, g_wgen, then the generations of the watched granules it
   touched */
static void publish(u64 gen, int kind) {
    atomic_store_explicit(&g_wkind[gen % WKINDS], (u8)kind, memory_order_relaxed);
    /* before g_wgen: a reader that sees the generation sees it here too (gpu_mem_generation_other) */
    if (kind != GPU_WRITE_CB) atomic_store_explicit(&g_wgen_other, gen, memory_order_release);
    atomic_store_explicit(&g_wgen, gen, memory_order_release);
    if (g_whits_over)
        atomic_store_explicit(&g_wgran_all, gen, memory_order_release);
    else
        for (u32 i = 0; i < g_nhits; i++) {
            _Atomic u64* leaf = atomic_load_explicit(&g_wgran[g_whits[i] / WGRAN_LEAF], memory_order_relaxed);
            if (!leaf) continue;
            atomic_store_explicit(&leaf[g_whits[i] % WGRAN_LEAF], gen, memory_order_release);
            atomic_store_explicit(&leaf[WGRAN_LEAF + g_whits[i] % WGRAN_LEAF / WGRAN_BLOCK], gen, memory_order_release);
        }
    g_nhits = 0;
    g_whits_over = 0;
}
static void stamp_alias(void* ctx, u64 gva, u64 n) { stamp_gpu(gva, n, *(const u64*)ctx); }
/* the renderer's watch on GPU-side writes (gpu_set_write_watch): any thread, under g_wlk */
static void (*_Atomic g_wwatch)(u64 cpu, u64 n);
void gpu_set_write_watch(void (*fn)(u64 cpu, u64 n)) { atomic_store_explicit(&g_wwatch, fn, memory_order_release); }
/* the renderer's watch by GPU address (gpu_set_gva_watch), called after publish under g_wlk */
static void (*_Atomic g_gwatch)(u64 gva, u64 n);
void gpu_set_gva_watch(void (*fn)(u64 gva, u64 n)) { atomic_store_explicit(&g_gwatch, fn, memory_order_release); }
typedef void (*GvaWatch)(u64 gva, u64 n);
static void gwatch_alias(void* ctx, u64 gva, u64 n) { (*(const GvaWatch*)ctx)(gva, n); }
static int gwatch_run(u64 cpu, u64 n, void* ctx) {
    gmmu_aliases(cpu, n, gwatch_alias, ctx);
    return 0;
}
/* [gva, gva + size) of a published write to the watch, with the other GPU addresses of its guest memory (all of them
   but gva itself too: gmmu_aliases names each). cpu_only: a write by guest address alone, [cpu, cpu + size) */
static void gwatch(u64 gva, u64 size, int cpu_only) {
    GvaWatch fn = atomic_load_explicit(&g_gwatch, memory_order_acquire);
    if (!fn) return;
    if (cpu_only) {
        gmmu_aliases(gva, size, gwatch_alias, &fn);
        return;
    }
    fn(gva, size);
    guest_runs(gva, size, gwatch_run, &fn);
}
/* guest memory written: the GPU pages showing it */
static void stamp_cpu(u64 cpu, u64 n, u64 gen) {
    void (*watch)(u64, u64) = atomic_load_explicit(&g_wwatch, memory_order_acquire);
    if (watch) watch(cpu, n);
    gmmu_aliases(cpu, n, stamp_alias, &gen);
    if (wcheck_on()) write_pages_stamp(&g_wcpu, cpu, n, gen);
}
static int stamp_run(u64 cpu, u64 n, void* ctx) {
    stamp_cpu(cpu, n, *(const u64*)ctx);
    return 0;
}
/* Constant buffer uploads (LOAD_CONSTANT_BUFFER) are most of the writes: in one game's town 14,000 a frame of one or
   two words, about 2.5 before each draw. Each moved the generation, so every question after it (each texture, buffer
   and memo of each draw) missed the quick answer above (since >= g_wgen) and read the tables. They stamp their pages
   as any write does, and also set a bit for each 2 MiB of GPU addresses that a page they stamped is in, their
   aliases too (g_wcb). g_wlast is the generation of the newest other write. A question whose baseline is that or
   newer, about a range whose 2 MiB granules have no bit, has its answer without the tables: only uploads came after,
   and none of them touched it. Bits are never cleared, so it can say "maybe" more than it must, never "no" wrongly.
   One box over all the uploads' pages spanned 9.6 GB of GPU addresses in that town, and answered 2% of the questions */
#define WCB_SHIFT 21u
#define WCB_BITS  (1ull << (40 - WCB_SHIFT)) /* GPU addresses have 40 bits */
static _Atomic u64 g_wcb[WCB_BITS / 64];     /* atomic, set under g_wlk */
static _Atomic u64 g_wlast;                  /* atomic, stored under g_wlk */
static void cb_box(u64 gva, u64 n) {
    if (!n) return;
    u64 last = gva + n - 1 < gva ? ~(u64)0 : gva + n - 1;
    for (u64 g = gva >> WCB_SHIFT, e = last >> WCB_SHIFT; g <= e && g < WCB_BITS; g++)
        if (!(atomic_load_explicit(&g_wcb[g >> 6], memory_order_relaxed) >> (g & 63) & 1))
            atomic_fetch_or_explicit(&g_wcb[g >> 6], 1ull << (g & 63), memory_order_relaxed);
}
/* whether no upload touched a granule of [a, a + sz) */
static int cb_clear(u64 a, u64 sz) {
    u64 last = a + sz - 1 < a ? ~(u64)0 : a + sz - 1;
    if (last >> WCB_SHIFT >= WCB_BITS) return 0;
    for (u64 g = a >> WCB_SHIFT, e = last >> WCB_SHIFT; g <= e; g++)
        if (atomic_load_explicit(&g_wcb[g >> 6], memory_order_relaxed) >> (g & 63) & 1) return 0;
    return 1;
}
static void stamp_alias_cb(void* ctx, u64 gva, u64 n) {
    stamp_gpu(gva, n, *(const u64*)ctx);
    cb_box(gva, n);
}
static int stamp_run_cb(u64 cpu, u64 n, void* ctx) {
    u64 gen = *(const u64*)ctx;
    void (*watch)(u64, u64) = atomic_load_explicit(&g_wwatch, memory_order_acquire);
    if (watch) watch(cpu, n);
    gmmu_aliases(cpu, n, stamp_alias_cb, &gen);
    if (wcheck_on()) write_pages_stamp(&g_wcpu, cpu, n, gen);
    return 0;
}
/* The GPU pages of the uploads' stamps (wpages, below): for each GPU page, its guest page and every GPU page that shows
   that guest page, from the first walk of the GMMU and its alias index, kept while gmmu_changes() holds. An upload
   walks both two times (its stamp, then the watch), about 70 ns of each upload's 85, for the same few hundred pages
   each frame. A change of the table between the walk and its use moves the count, so a kept entry is never older
   than the table. Only whole pages with at most WMEMO_AL aliases are kept, the rest take the walk. Under g_wlk.
   draw_state_check=1 walks again on each hit, and names the first entries that the walk contradicts */
#define WMEMO_BITS 10u
#define WMEMO_AL   4u
typedef struct {
    u64 page; /* GPU page + 1, 0: empty */
    u64 cpu;  /* its guest address */
    u64 chg;  /* gmmu_changes() of the walk */
    u32 n;    /* aliases */
    u64 al[WMEMO_AL];
} WMemo;
static WMemo g_wmemo[1u << WMEMO_BITS];
static u32 g_wmemo_bad;
typedef struct {
    u32 n, over;
    u64 al[WMEMO_AL];
} WAlias;
static void wmemo_alias(void* ctx, u64 gva, u64 n) {
    WAlias* a = ctx;
    if (n != 0x1000 || (gva & 0xFFF) || a->n == WMEMO_AL) {
        a->over = 1;
        return;
    }
    a->al[a->n++] = gva;
}
/* the walk of GPU page `page`: 0 when it isn't a whole mapped page with at most WMEMO_AL aliases */
static int wmemo_walk(u64 page, u64* cpu, WAlias* a) {
    *a = (WAlias){0};
    if (gmmu_run(page << 12, 0x1000, cpu) != 0x1000) return 0;
    gmmu_aliases(*cpu, 0x1000, wmemo_alias, a);
    return !a->over;
}
static int wmemo_same(const WMemo* m, u64 cpu, const WAlias* a) {
    if (m->cpu != cpu || m->n != a->n) return 0;
    for (u32 i = 0; i < m->n; i++) {
        u32 j = 0;
        while (j < a->n && a->al[j] != m->al[i]) j++;
        if (j == a->n) return 0;
    }
    return 1;
}
static const WMemo* wmemo_get(u64 page, u64 chg) {
    WMemo* m = &g_wmemo[(page * 0x9E3779B97F4A7C15ull) >> (64 - WMEMO_BITS)];
    u64 cpu = 0;
    WAlias a;
    if (m->page == page + 1 && m->chg == chg) {
        if (g_settings.draw_state_check && wmemo_walk(page, &cpu, &a) && !wmemo_same(m, cpu, &a) &&
            g_wmemo_bad++ < 8)
            LOG("gpu: stamp memo of GPU page %#llx: guest %#llx with %u aliases, the walk %#llx with %u\n",
                (unsigned long long)(page << 12), (unsigned long long)m->cpu, m->n, (unsigned long long)cpu, a.n);
        return m;
    }
    if (!wmemo_walk(page, &cpu, &a) || gmmu_changes() != chg) return NULL;
    *m = (WMemo){.page = page + 1, .cpu = cpu, .chg = chg, .n = a.n};
    for (u32 i = 0; i < a.n; i++) m->al[i] = a.al[i];
    return m;
}
/* the walk of [gva, gva + size) for the stamp (fn NULL) or for the watch fn, page by page through the memo */
static void wpages(u64 gva, u64 size, u64 gen, GvaWatch fn) {
    u64 chg = gmmu_changes();
    void (*watch)(u64, u64) = fn ? NULL : atomic_load_explicit(&g_wwatch, memory_order_acquire);
    int check = !fn && wcheck_on();
    u64 left = gva + size < gva ? ~(u64)0 - gva : size;
    while (left) {
        u64 off = gva & 0xFFF, n = 0x1000 - off < left ? 0x1000 - off : left;
        const WMemo* m = wmemo_get(gva >> 12, chg);
        if (!m) {
            if (fn)
                guest_runs(gva, n, gwatch_run, &fn);
            else
                guest_runs(gva, n, stamp_run_cb, &gen);
        } else if (fn) {
            for (u32 i = 0; i < m->n; i++) fn(m->al[i] + off, n);
        } else {
            if (watch) watch(m->cpu + off, n);
            for (u32 i = 0; i < m->n; i++) {
                stamp_gpu(m->al[i] + off, n, gen);
                cb_box(m->al[i] + off, n);
            }
            if (check) write_pages_stamp(&g_wcpu, m->cpu + off, n, gen);
        }
        gva += n;
        left -= n;
    }
}
void gpu_mem_written_cb(u64 gva, u64 size) {
    if (!size) return;
    pm_lock(&g_wlk);
    u64 gen = atomic_load_explicit(&g_wgen, memory_order_relaxed) + 1;
    stamp_gpu(gva, size, gen);
    cb_box(gva, size);
    wpages(gva, size, gen, NULL);
    publish(gen, GPU_WRITE_CB);
    GvaWatch fn = atomic_load_explicit(&g_gwatch, memory_order_acquire);
    if (fn) {
        fn(gva, size);
        wpages(gva, size, gen, fn);
    }
    pm_unlock(&g_wlk);
}
static void written(u64 gva, u64 size, int kind, u32 format, u64 surface) {
    u64 gen;
    if (!size) return;
    pm_lock(&g_wlk);
    gen = atomic_load_explicit(&g_wgen, memory_order_relaxed) + 1;
    stamp_gpu(gva, size, gen);
    guest_runs(gva, size, stamp_run, &gen);
    atomic_store_explicit(&g_wlast, gen, memory_order_relaxed);
    atomic_store_explicit(&g_wformat[gen % WKINDS], format, memory_order_relaxed);
    atomic_store_explicit(&g_wsurface[gen % WKINDS], surface, memory_order_relaxed);
    publish(gen, kind);
    gwatch(gva, size, 0);
    pm_unlock(&g_wlk);
}
void gpu_mem_written(u64 gva, u64 size) { written(gva, size, GPU_WRITE_ENGINE, 0, 0); }
void gpu_mem_written_by(u64 gva, u64 size, int kind, u32 format, u64 surface) {
    written(gva, size, kind, format, surface);
}
/* A mapping change writes no guest memory: only the GPU pages that show other memory now read as written. Treated as a
   write of the guest memory behind them, each change stamped every other GPU page showing it, through the index of
   mappings by guest address, which each change leaves to be rebuilt and sorted again: a game that maps its sparse
   textures a tile at a time rebuilt it 12,000 times in 70 seconds, 7 seconds of the mapping threads' time */
void gpu_mem_remapped(u64 gva, u64 size) {
    u64 gen;
    if (!size) return;
    pm_lock(&g_wlk);
    gen = atomic_load_explicit(&g_wgen, memory_order_relaxed) + 1;
    stamp_gpu(gva, size, gen);
    atomic_store_explicit(&g_wlast, gen, memory_order_relaxed);
    publish(gen, GPU_WRITE_REMAP);
    GvaWatch fn = atomic_load_explicit(&g_gwatch, memory_order_acquire);
    if (fn) fn(gva, size); /* the pages that show other memory now, alone */
    pm_unlock(&g_wlk);
}
void gpu_mem_written_shader(u64 gva, u64 size) { written(gva, size, GPU_WRITE_SHADER, 0, 0); }
void gpu_mem_written_cpu(u64 cpu, u64 size) {
    u64 gen;
    if (!size) return;
    pm_lock(&g_wlk);
    gen = atomic_load_explicit(&g_wgen, memory_order_relaxed) + 1;
    stamp_cpu(cpu, size, gen);
    atomic_store_explicit(&g_wlast, gen, memory_order_relaxed);
    publish(gen, GPU_WRITE_RESULT);
    gwatch(cpu, size, 1);
    pm_unlock(&g_wlk);
}
u64 gpu_mem_generation(void) { return atomic_load_explicit(&g_wgen, memory_order_acquire); }
u64 gpu_mem_generation_other(void) { return atomic_load_explicit(&g_wgen_other, memory_order_acquire); }
int gpu_mem_watch(u64 gva, u64 size) {
    if (!size || wcheck_on()) return 0; /* gpu_page_check's answers by guest address: no quick answer past them */
    if (gva + size - 1 < gva || (gva + size - 1) >> WW_SHIFT >= WW_BITS) return 0;
    if (watched_in(gva, size, 1)) return 1; /* the usual case: no lock */
    pm_lock(&g_wlk);
    int made = 1;
    for (u64 g = gva >> WW_SHIFT, e = (gva + size - 1) >> WW_SHIFT; g <= e && made; g++) {
        _Atomic u64* _Atomic* slot = &g_wgran[g / WGRAN_LEAF];
        if (!atomic_load_explicit(&(*slot), memory_order_relaxed)) {
            _Atomic u64* leaf = calloc(WGRAN_LEAF + WGRAN_LEAF / WGRAN_BLOCK, sizeof *leaf); /* granules, blocks */
            if (leaf) atomic_store_explicit(slot, leaf, memory_order_release);
            made = leaf != NULL;
        }
        /* the leaf before the bit: a writer that sees the bit finds the leaf */
        if (made) atomic_fetch_or_explicit(&g_wwbits[g >> 6], 1ull << (g & 63), memory_order_release);
    }
    pm_unlock(&g_wlk);
    return made;
}
u64 gpu_mem_granules_generation(u64 gva, u64 size) {
    u64 newest = atomic_load_explicit(&g_wgran_all, memory_order_acquire);
    if (!size || gva + size - 1 < gva || (gva + size - 1) >> WW_SHIFT >= WW_BITS) return ~(u64)0;
    for (u64 g = gva >> WW_SHIFT, e = (gva + size - 1) >> WW_SHIFT; g <= e;) {
        const _Atomic u64* leaf = atomic_load_explicit(&g_wgran[g / WGRAN_LEAF], memory_order_acquire);
        if (!leaf) return ~(u64)0; /* not watched: no answer */
        u64 gen, next;
        if (g % WGRAN_BLOCK == 0 && e - g + 1 >= WGRAN_BLOCK) { /* a whole block */
            gen = atomic_load_explicit(&leaf[WGRAN_LEAF + g % WGRAN_LEAF / WGRAN_BLOCK], memory_order_acquire);
            next = g + WGRAN_BLOCK;
        } else {
            gen = atomic_load_explicit(&leaf[g % WGRAN_LEAF], memory_order_acquire);
            next = g + 1;
        }
        if (gen > newest) newest = gen;
        g = next;
    }
    return newest;
}
int gpu_mem_newest_write(u64 a, u64 sz, u32* format, u64* surface) {
    const u64 gen = write_pages_newest(&g_wgpu, a, sz), now = atomic_load_explicit(&g_wgen, memory_order_acquire);
    *format = 0;
    *surface = 0;
    if (!gen || gen > now || now - gen >= WKINDS) return 0; /* none, or its kind written over since */
    const int kind = atomic_load_explicit(&g_wkind[gen % WKINDS], memory_order_relaxed);
    if (kind == GPU_WRITE_TARGET || kind == GPU_WRITE_IMAGE) { /* the others leave a surface of an older generation */
        *format = atomic_load_explicit(&g_wformat[gen % WKINDS], memory_order_relaxed);
        *surface = atomic_load_explicit(&g_wsurface[gen % WKINDS], memory_order_relaxed);
    }
    return kind;
}
int gpu_mem_newest_kind(u64 a, u64 sz) {
    u32 format;
    u64 surface;
    return gpu_mem_newest_write(a, sz, &format, &surface);
}
/* a save state's load: every page reads as written after anything asked before, through the tables' overflow, which
   covers every page */
void gpu_mem_written_all(void) {
    u64 gen;
    pm_lock(&g_wlk);
    gen = atomic_load_explicit(&g_wgen, memory_order_relaxed) + 1;
    atomic_store_explicit(&g_wgpu.overflow, gen, memory_order_release);
    atomic_store_explicit(&g_wcpu.overflow, gen, memory_order_release);
    atomic_store_explicit(&g_wlast, gen, memory_order_relaxed);
    g_whits_over = 1; /* every page, the watched ones too */
    publish(gen, GPU_WRITE_ALL);
    GvaWatch fn = atomic_load_explicit(&g_gwatch, memory_order_acquire);
    if (fn) fn(0, ~0ull); /* every GPU address */
    pm_unlock(&g_wlk);
}
typedef struct {
    u64 since;
    int dirty;
} DirtyAsk;
static int dirty_run(u64 cpu, u64 n, void* ctx) {
    DirtyAsk* q = (DirtyAsk*)ctx;
    q->dirty = write_pages_since(&g_wcpu, q->since, cpu, n);
    return q->dirty;
}
/* Without g_wlk, which only orders the writers: a stamp is stored after the memory it is for is written, so a reader
   holding the lock could already see new bytes under an old stamp, and reading the tables lock-free (write_pages.c)
   tells no less. Every draw asks this of each buffer, texture and target, and the lock was 2% of the GPU thread in
   one game */
int gpu_mem_dirty_since(u64 since, u64 a, u64 sz) {
    DirtyAsk q;
    if (!sz || since >= atomic_load_explicit(&g_wgen, memory_order_acquire)) return 0;
    /* only constant buffer uploads since, none in the range (g_wcb): read after g_wgen, so as new as it at least */
    if (since >= atomic_load_explicit(&g_wlast, memory_order_relaxed) && !wcheck_on() && cb_clear(a, sz)) return 0;
    if (write_pages_since(&g_wgpu, since, a, sz)) return 1;
    if (!wcheck_on()) return 0;
    q.since = since;
    q.dirty = 0;
    guest_runs(a, sz, dirty_run, &q);
    if (q.dirty)
        WARN_LIMIT(16, "gpu: guest memory behind GPU range %llx+%llx was written, but not stamped at its GPU pages\n",
                   (unsigned long long)a, (unsigned long long)sz);
    return q.dirty;
}

void gpu_mem_dirty_runs(u64 since, u64 a, u64 sz, void (*fn)(void* ctx, u64 at, u64 n), void* ctx) {
    if (sz && since < atomic_load_explicit(&g_wgen, memory_order_acquire))
        write_pages_runs(&g_wgpu, since, a, sz, fn, ctx);
}

/* ------------------------------------------------------------ draws and clears */
/* the separate topology (0x652 bit 0, PrimitiveTopologyControl UseSeparateState) and its override enum (0x65C) as
   the draw's topology: points and lines are numbered one past the draw's enum, the legacy values by name */
static u32 topology_of(const u32* r, u32 topology) {
    u32 o = r[0x65C];
    if (!(r[0x652] & 1) || !o) return topology;
    switch (o) {
        case 0x1: return 0; /* points */
        case 0x2: return 1; /* lines */
        case 0x1001: return 0;
        case 0x1002:
        case 0x100F: return 1;
        case 0x1003:
        case 0x1012: return 4;
        case 0x1010:
        case 0x1011: return 3;
        case 0x1013:
        case 0x1014: return 5;
        case 0x1015: return 6;
        default: return o & 15;
    }
}

/* draw_state_check=1: each draw's state, kept from the register groups, is compared with its registers read again */
static int dirty_check(void) {
    static int on = -1;
    if (on < 0) on = g_settings.draw_state_check != 0;
    return on;
}
void (*g_gpu_verify_draw)(GpuChannel* ch, const DrawCall* dc);
void (*g_gpu_verify_cb)(u64 gva, const u32* words, u32 n);
void r3d_draw(GpuChannel* ch, int indexed, u32 topology, u32 first, u32 count, u32 base_vertex, u32 base_instance,
              u32 instances) {
    SNX_ZONE(z, "gpu 3d draw");
    int verify = gpu_channel_verify(ch);
    if (ch->render_off || (!verify && !g_renderer->draw)) {
        SNX_ZONE_VALUE(z, ch->render_off ? 1u : 2u); /* 1: render enable is off, 2: no renderer draw */
        return;
    }
    mx_draw_state_sync(ch);
    const u32* quad = &ch->r3d[MAXWELL3D_SAMPLE_MASK];
    if (((quad[0] ^ quad[1]) | (quad[0] ^ quad[2]) | (quad[0] ^ quad[3])) & 0xFFFF)
        LOG_LIMIT(4, "gpu: the sample masks of a quad's pixels differ (%04x %04x %04x %04x): each pixel takes %04x\n",
                  quad[0] & 0xFFFF, quad[1] & 0xFFFF, quad[2] & 0xFFFF, quad[3] & 0xFFFF,
                  ch->ds.rkey.sample_mask & 0xFFFF);
    if (dirty_check()) {
        u32 stale = mx_draw_state_stale(ch);
        if (stale)
            WARN_LIMIT(32, "gpu: draw_state_check=1: the draw state's groups %x differ from the registers\n", stale);
    }
    DrawCall dc = {.topology = topology_of(ch->r3d, topology),
                   .indexed = (u32)indexed,
                   .first = first,
                   .count = count,
                   .base_vertex = base_vertex,
                   .base_instance = base_instance,
                   .instances = instances,
                   .inline_indices = ch->inline_indices};
    mx_draw_fixed(ch->r3d, &dc);
    SNX_ZONE_VALUE(z, verify ? 3u : 0u); /* 0: drawn, 3: verified only */
    if (verify)
        g_gpu_verify_draw(ch, &dc);
    else
        gpu_draw(&ch->ds, &dc, &ch->owner);
}
/* guest memory without the renderer's hooks: only for the clear below, made while no renderer runs */
static void raw_write(u64 gva, const u8* src, u32 n) {
    while (n) {
        u32 k = 0x1000 - (u32)(gva & 0xFFF);
        u64 cpu = gmmu_translate(gva);
        if (k > n) k = n;
        if (cpu) memcpy(GP(cpu), src, k);
        gva += k;
        src += k;
        n -= k;
    }
}
static u8 unorm8(const u32* r, int c) {
    float f;
    memcpy(&f, &r[0x360 + c], 4);
    if (!(f > 0)) return 0;
    return f >= 1 ? 255 : (u8)(f * 255.0f + 0.5f);
}
/* a full color clear of one target in guest memory, for a clear before the renderer runs. A pitch linear target
   holds its row pitch in bytes in the width register, as the renderer reads it */
static void clear_in_memory(GpuChannel* ch, u32 v) {
    const u32* r = ch->r3d;
    u32 t = (v >> 6) & 15, b = 0x200 + t * 16, fmt, bpp, linear, w, h, pitch, x, y, bh;
    u8 px[16], row[256];
    u64 a, span;
    if (t >= 8 || ((v >> 2) & 15) != 15 || !(fmt = r[b + 4])) return;
    a = ((u64)(r[b] & 0xFF) << 32) | r[b + 1];
    bpp = gpu_color_bpp(fmt);
    linear = (r[b + 5] >> 12) & 1;
    bh = (r[b + 5] >> 4) & 15;
    pitch = linear ? r[b + 2] : r[b + 2] * bpp;
    w = linear ? r[b + 2] / bpp : r[b + 2];
    h = r[b + 3];
    memset(px, 0, sizeof px);
    if (fmt == 0xCF || fmt == 0xD0) /* A8R8G8B8: B, G, R, A in memory */
        px[0] = unorm8(r, 2), px[1] = unorm8(r, 1), px[2] = unorm8(r, 0), px[3] = unorm8(r, 3);
    else if (bpp == 4) /* A8B8G8R8 and the other 4-byte formats taken as it */
        px[0] = unorm8(r, 0), px[1] = unorm8(r, 1), px[2] = unorm8(r, 2), px[3] = unorm8(r, 3);
    else if (bpp == 16) /* the four floats as they are, low byte first */
        for (x = 0; x < 4; x++) snx_st_le32(px + x * 4, r[0x360 + x]);
    else
        LOG_LIMIT(2, "gpu: a clear of format %x before the renderer runs writes zeros\n", fmt);
    for (x = 0; x < sizeof row; x += bpp) memcpy(row + x, px, bpp);
    if (!a || !w || !h) return;
    if (linear) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w * bpp; x += sizeof row)
                raw_write(a + (u64)y * pitch + x, row, w * bpp - x < sizeof row ? w * bpp - x : (u32)sizeof row);
        gpu_mem_written_by(a, (u64)pitch * (h - 1) + (u64)w * bpp, GPU_WRITE_CLEAR, 0, 0);
        return;
    }
    for (y = 0; y < h; y++) /* 16 byte runs in the layout, recorded once */
        for (x = 0; x < w * bpp; x += 16)
            raw_write(a + bl_offset(x, y, 0, w * bpp, h, bh, 0), row, w * bpp - x < 16 ? w * bpp - x : 16);
    span = (u64)((w * bpp + 63) / 64) * 64 * ((((u64)h + 7) / 8 + (1u << bh) - 1) >> bh << bh) * 8;
    gpu_mem_written_by(a, span, GPU_WRITE_CLEAR, 0, 0);
}
void r3d_clear(GpuChannel* ch, u32 v) {
    SNX_ZONE(z, "gpu 3d clear");
    if (ch->render_off) {
        SNX_ZONE_VALUE(z, 1u); /* render enable is off */
        return;
    }
    if (!g_renderer_up) {
        SNX_ZONE_VALUE(z, 2u); /* no renderer: cleared in guest memory */
        clear_in_memory(ch, v);
    } else if (g_renderer->clear) {
        /* the slot is taken through RT_CONTROL's count and permutation, like draws do. Whether the hardware takes the
           target registers of that index directly isn't settled: the first clear where the two differ is logged */
        u32 ctl = ch->r3d[0x487], slot = (v >> 6) & 15;
        /* RT_CONTROL maps 8 slots, in 3 bits each from bit 4: a slot past them is in no field of it */
        if (((v >> 2) & 15) && (slot >= 8 || slot >= (ctl & 15) || ((ctl >> (4 + slot * 3)) & 7) != slot))
            LOG_LIMIT(1, "vulkan: a clear of color slot %u under RT_CONTROL %08x\n", slot, ctl);
        DrawClear c;
        mx_draw_state_sync(ch);
        mx_draw_clear(ch->r3d, v, &c);
        SNX_ZONE_VALUE(z, 0u); /* cleared on the GPU */
        gpu_clear(&ch->ds, &c, &ch->owner);
    } else
        SNX_ZONE_VALUE(z, 3u); /* no renderer clear function: the clear is skipped */
}
/* DRAW_TEXTURE: not gated by the render enable here, the renderer reads its registers as Eden does */
void r3d_draw_texture(GpuChannel* ch) {
    if (!g_renderer->draw_texture || gpu_channel_verify(ch)) return;
    DrawTexture t;
    mx_draw_state_sync(ch);
    mx_draw_texture(ch->r3d, &t);
    gpu_draw_texture(&ch->ds, &t);
}
int r3d_blit(const Surf2D* s, const Surf2D* d, int dx, int dy, int dw, int dh, double sx, double sy, double sdx,
             double sdy) {
    return g_renderer->blit ? gpu_renderer_now()->blit(s, d, dx, dy, dw, dh, sx, sy, sdx, sdy) : 0;
}

/* ------------------------------------------------------------ constant buffers */
static u64 cb_address(const u32* r) { return ((u64)(r[0x8E1] & 0xFF) << 32) | r[0x8E2]; }
/* BIND_GROUP (0x904 + 8 * stage): bit 0 valid, bits 4-8 the slot, of the buffer at 0x8E1-0x8E2 of size 0x8E0 */
void r3d_cb_bind(GpuChannel* ch, int stage, u32 v) {
    u32 slot = (v >> 4) & 31;
    if (stage < 0 || stage >= 5 || slot >= 18) {
        LOG_LIMIT(4, "gpu: constant buffer bind %08x of stage %d is past the slots\n", v, stage);
        return;
    }
    ch->ds.bind.cb_addr[stage][slot] = (v & 1) ? cb_address(ch->r3d) : 0;
    ch->ds.bind.cb_size[stage][slot] = (v & 1) ? ch->r3d[0x8E0] : 0;
    ch->r3d_dirty |= R3D_CBIND;
}
/* LOAD_CONSTANT_BUFFER (0x8E4-0x8F3): a word at the buffer's address plus its offset (0x8E3), which moves on by 4.
   A batch's words are held and written in one go at its last, or before anything else */
void r3d_const_upload(GpuChannel* ch, u32 v, int last) {
    u32* r = ch->r3d;
    u64 a = cb_address(r) + r[0x8E3];
    if (ch->cb_n && (a != ch->cb_addr + (u64)ch->cb_n * 4 || ch->cb_n == sizeof ch->cb_words / 4))
        r3d_const_flush(ch);
    if (!ch->cb_n) ch->cb_addr = a;
    ch->cb_words[ch->cb_n++] = v;
    r[0x8E3] += 4;
    if (last) r3d_const_flush(ch);
}
void r3d_const_flush(GpuChannel* ch) {
    if (!ch->cb_n) return;
    if (gpu_channel_verify(ch)) { /* the words, kept beside the decode, never in guest memory */
        g_gpu_verify_cb(ch->cb_addr, ch->cb_words, ch->cb_n);
        ch->cb_n = 0;
        return;
    }
    snx_le32_array(ch->cb_words, ch->cb_n); /* guest memory's order: the words aren't read again */
    gmem_write_cb(ch->cb_addr, ch->cb_words, (u64)ch->cb_n * 4);
    ch->cb_n = 0;
}

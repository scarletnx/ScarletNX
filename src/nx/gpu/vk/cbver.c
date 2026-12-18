/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The versions of the pages that inline constant buffer writes gave (LOAD_CONSTANT_BUFFER, gmem_write_cb_now and
   gmem_write_cb_run): G2 of docs/dev/named-draws.md. Such a write did not go into guest memory when the renderer
   thread ran its record. Its words go into an entry for each guest page they fall on, with a mask of the words written.
   A draw's bank over such pages is the guest bytes with the entries' words over them, copied into the frame's ring
   (render.c's cb_get_), and the CPU's reads of constant words read the same (g_gpu_cb_read). The entries land in guest
   memory, with one stamp for each page, at each submission before the mirror's sync (which then copies them into the
   mirror, so the mirror serves those banks again from the next submission), before a release can go to the guest
   (release.c), before another write over them or a read that lands what is pending (renderer.c), and before another
   result, a target, an owner or a watch comes on their pages or their mapping changes. Their pages count in their own
   table of pending pages, which counts in g_pend_blk and g_pend_any: every reader that obeys the pending pages (the
   mirror, the reads in place, the memos of constant buffers, gmem_need) knows guest memory doesn't have them.

   The order with other results. Each word of an entry is newer in the stream than every result pending over its page:
   a write over a page that another result, a render target, a write in place or an owner covers takes the path of
   before (guest memory, at once), and an entry lands before another result gains its page (pend_set_gain_watch).

   Only where the banks are copied (no reads of guest memory in place for them: the copy path, or host imports where
   imports are dear). Where draws read the banks in place (a shared-memory GPU, dma-bufs, AHardwareBuffers) the writes
   go to guest memory as before.

   All under vk_lock. The stamps of a landing under pend_lock (a gain) are owed until the lock is let go: a stamp takes
   the write stamps' lock, which is not taken under pend_lock elsewhere */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/gpu/gpu.h"
#include "nx/gpu/renderer.h"
#include "nx/memory/mem.h"
#include "nx/memory/own.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/log.h"
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/pending_pages.h"
#include "common/utilities/bits.h"
#include "snx_settings.h"
#include "common/gpu/vk/vk_common.h"
#include "nx/gpu/vk/cbv_words_spv.h" /* compiled from cbv_words.comp by the build (cmake/glsl.cmake) */

#define CBV_MAX   512u  /* entries: about 4.7 KiB each */
#define CBV_LANDED 64u
#define CBV_HASH  2048u /* slots of the index by page, a power of two above twice CBV_MAX */
#define CBV_WORDS 1024u /* the 4-byte words of a page */

typedef struct {
    u64 page;   /* the guest page (address >> 12) */
    u64 gva;    /* the GPU address of the page that the writes used: the landing's stamp names it */
    u64 gen;    /* g_cbv.wgen at its last write */
    u64 copied; /* gen at the last copy of its words into the mirror (vk_cbv_mirror_copy), 0 for none */
    u32 lo, hi; /* the bytes of the page that writes cover, from lo to hi */
    u32 live;   /* its place in g_cbv.live */
    u64 mask[CBV_WORDS / 64];
    u64 wgen[CBV_WORDS / 64]; /* g_cbv.wgen at last write to each 256-byte chunk */
    u8 b[4096];
} CbvPage;

typedef struct {
    u64 gva, size;
} CbvOwed;

/* why an entry landed, and why a write took the path of before */
static const char* const k_land[VK_CBV_LAND_N] = {"submission", "release", "write over", "read",  "result gained",
                                                  "owner",      "mapping", "table full", "off", "signal",
                                                  "a write of the runtime"};
enum { CBV_FB_RESULT, CBV_FB_TARGET, CBV_FB_INPLACE, CBV_FB_OWNED, CBV_FB_UNALIGNED, CBV_FB_UNMAPPED, CBV_FB_WAY, CBV_FB_N };
static const char* const k_fallback[CBV_FB_N] = {"another result", "a render target", "a write in place", "an owner",
                                                 "off a word",     "not mapped",      "the way of guest memory"};

static struct {
    int way;    /* -1 until the first write; then 1 where the banks are copied */
    CbvPage* e; /* CBV_MAX entries */
    u16 slot[CBV_HASH];
    u16 live[CBV_MAX];
    u64 live_gva_pg[CBV_MAX];
    u16 free_[CBV_MAX];
    u32 n, nfree;
    u64 wgen;  /* moves at each write into an entry */
    u64 lands; /* moves at each landing */
    u64 mir_rel; /* vk_mirror_released at the last copy: a granule let go since makes the copies stale */
    u64 (*reg)[3]; /* the regions of a copy into the mirror (vk_cbv_mirror_copy) */
    u32 nreg, capreg;
    CbvOwed* owed;
    u32 nowed, owed_cap;
    /* the pages that entries landed on since the ring's last flush (vk_cbv_landed_alone), CBV_LANDED at most: over
       that, none is taken */
    u64 landed[CBV_LANDED];
    u32 nlanded;
    int landed_over;
    /* verified-page cache across cbv_write/cbv_read calls: caches gva_pg -> cpu_pg that passed gmmu_run + refused */
    u64 pgc_mmu, pgc_adds, pgc_own, pgc_uma;
    u32 pgc_surf, pgc_gen;
    struct {
        u64 gva_pg, cpu_pg, lands;
        u32 gen, e_slot;
    } pgc[512];
    struct {
        u64 writes, pages, versions, memo, reads, land[VK_CBV_LAND_N], land_pages[VK_CBV_LAND_N], fallback[CBV_FB_N];
        u64 equal, equal_calls; /* write runs dropped as they wrote the bytes there already, and calls of only those */
        u64 diff_version, diff_read, diff_land, first_diff;
        u64 mir_served, mir_copies, mir_regions, mir_bytes, mir_unbound;
    } st;
} g_cbv = {.way = -1};

PendPages g_vk_cbv_pend = {.also = &g_pend_blk};
#define g_cbv_pend g_vk_cbv_pend
u64 g_vk_cbv_wgen, g_vk_cbv_lands;
static _Atomic int g_cbv_landed_any; /* g_cbv.nlanded != 0, for the bank path's quick test */

/* the landings by cause and by the code that asked (its return address), for the log: the first CBV_SITES */
#define CBV_SITES 24u
static struct {
    const void* at;
    int why;
    u64 n, pages;
} g_cbv_site[CBV_SITES];
static void site_note(int why, const void* at, u64 pages) {
    for (u32 i = 0; i < CBV_SITES; i++)
        if (!g_cbv_site[i].n || (g_cbv_site[i].at == at && g_cbv_site[i].why == why)) {
            g_cbv_site[i].at = at;
            g_cbv_site[i].why = why;
            g_cbv_site[i].n++;
            g_cbv_site[i].pages += pages;
            return;
        }
}

static u32 hash_of(u64 page) { return (u32)((page * 0x9E3779B97F4A7C15ull) >> (64 - 11)); }
static CbvPage* find(u64 page) {
    for (u32 i = hash_of(page);; i = (i + 1) & (CBV_HASH - 1)) {
        const u32 s = g_cbv.slot[i];
        if (!s) return NULL;
        if (g_cbv.e[s - 1].page == page) return &g_cbv.e[s - 1];
    }
}
/* the slot of page in the index, which holds it */
static u32 slot_of(u64 page) {
    u32 i = hash_of(page);
    while (g_cbv.e[g_cbv.slot[i] - 1].page != page) i = (i + 1) & (CBV_HASH - 1);
    return i;
}
/* slot i emptied, and the slots after it moved up where their place is before it (linear probing) */
static void slot_clear(u32 i) {
    g_cbv.slot[i] = 0;
    for (u32 j = (i + 1) & (CBV_HASH - 1); g_cbv.slot[j]; j = (j + 1) & (CBV_HASH - 1)) {
        const u32 k = hash_of(g_cbv.e[g_cbv.slot[j] - 1].page);
        /* j's entry stays where its home k is cyclically in (i, j] */
        const int stays = i <= j ? (k > i && k <= j) : (k > i || k <= j);
        if (stays) continue;
        g_cbv.slot[i] = g_cbv.slot[j];
        g_cbv.slot[j] = 0;
        i = j;
    }
}

int vk_cbv_way(void) {
    /* the banks are copied: no read in place takes guest memory's bytes of them when the GPU runs (render.c's
       slots_in_place and cb_get_'s fast path read in place only where imports are not dear) */
    const int way = !vk_uma_fast() || vk_uma_imports_dear();
    if (way != g_cbv.way) {
        LOG("vulkan: cb versions: inline constant buffer writes %s\n",
            way ? "are kept as versions of their pages until they land (the banks are copied)"
                : "go to guest memory at once (the banks are read in place)");
        g_cbv.way = way;
        if (!way) vk_cbv_land(0, ~0ull, VK_CBV_LAND_OFF);
    }
    return way;
}

static void stamp(u64 gva, u64 size) {
    if (pend_lock_depth() == 0) {
        gpu_mem_written_cb(gva, size);
        return;
    }
    if (g_cbv.nowed == g_cbv.owed_cap) {
        const u32 cap = g_cbv.owed_cap ? g_cbv.owed_cap * 2 : 64;
        CbvOwed* o = (CbvOwed*)realloc(g_cbv.owed, sizeof *o * cap);
        if (!o) fatal("vulkan: out of memory for the stamps of constant buffer versions");
        g_cbv.owed = o;
        g_cbv.owed_cap = cap;
    }
    g_cbv.owed[g_cbv.nowed++] = (CbvOwed){gva, size};
}
/* the stamps owed by landings under pend_lock, once this thread holds it no more */
static void owed_take(void) {
    if (!g_cbv.nowed || pend_lock_depth()) return;
    for (u32 i = 0; i < g_cbv.nowed; i++) gpu_mem_written_cb(g_cbv.owed[i].gva, g_cbv.owed[i].size);
    g_cbv.nowed = 0;
}

static void diff_note(const char* what, u64 cpu, u32 at) {
    if (g_cbv.st.first_diff++) return;
    WARN("vulkan: cb versions: %s at %llx differs from guest memory's bytes of the path before (byte %u)\n", what,
         (unsigned long long)cpu, at);
}

/* page landed on since the ring's last flush */
static void landed_note(u64 page) {
    for (u32 i = 0; i < g_cbv.nlanded; i++)
        if (g_cbv.landed[i] == page) return;
    if (g_cbv.nlanded == CBV_LANDED) {
        g_cbv.landed_over = 1;
        return;
    }
    g_cbv.landed[g_cbv.nlanded++] = page;
    atomic_store_explicit(&g_cbv_landed_any, 1, memory_order_relaxed);
}
/* entry x into guest memory, stamped, and taken away */
static void land_one(CbvPage* x, int why) {
    const u64 base = x->page << 12;
    if (g_settings.draw_state_check) { /* the record wrote guest memory too: the entry must hold its bytes */
        for (u32 w = 0; w < CBV_WORDS / 64; w++)
            for (u64 m = x->mask[w]; m; m &= m - 1) {
                const u32 at = (w * 64 + (u32)snx_ctz64(m)) * 4;
                if (memcmp(GP(base + at), x->b + at, 4)) {
                    g_cbv.st.diff_land++;
                    diff_note("a landing", base + at, at);
                }
            }
    } else {
        for (u32 w = 0; w < CBV_WORDS / 64; w++) {
            u64 m = x->mask[w];
            while (m) { /* each run of words written */
                const u32 s = (u32)snx_ctz64(m);
                const u64 run = m >> s;
                const u32 len = run == ~0ull >> s ? 64 - s : (u32)snx_ctz64(~run);
                const u32 at = (w * 64 + s) * 4;
                memcpy(GP(base + at), x->b + at, (size_t)len * 4);
                m = len + s >= 64 ? 0 : m & ~(((1ull << len) - 1) << s);
            }
        }
        vk_mirror_cbv_landing(1); /* the mirror's pages dirty from these words alone: the ring takes them */
        stamp(x->gva + x->lo, x->hi - x->lo);
        vk_mirror_cbv_landing(0);
    }
    landed_note(x->page);
    g_cbv.st.land_pages[why]++;
    vk_mirror_cbv_landed(x->page); /* its words leave the entries: the ring's twin record takes the page no more */
    slot_clear(slot_of(x->page));
    const u32 idx = (u32)(x - g_cbv.e), li = x->live;
    g_cbv.live[li] = g_cbv.live[--g_cbv.n];
    g_cbv.live_gva_pg[li] = g_cbv.live_gva_pg[g_cbv.n];
    g_cbv.e[g_cbv.live[li]].live = li;
    memset(x->mask, 0, sizeof x->mask);
    memset(x->wgen, 0, sizeof x->wgen);
    g_cbv.free_[g_cbv.nfree++] = (u16)idx;
    pend_add_pages(&g_cbv_pend, x->page, x->page, -1);
}
static void any_set(void) {
    const int v = g_cbv.n != 0;
    if (atomic_load_explicit(&g_cbv_any, memory_order_relaxed) != v)
        atomic_store_explicit(&g_cbv_any, v, memory_order_relaxed);
}

static void land_range(u64 cpu, u64 len, int why, const void* site);
void vk_cbv_land(u64 cpu, u64 len, int why) { land_range(cpu, len, why, __builtin_return_address(0)); }
static void land_range(u64 cpu, u64 len, int why, const void* site) {
    if (!g_cbv.n) {
        owed_take();
        return;
    }
    const u64 had = g_cbv.st.land_pages[why];
    const u64 first = cpu >> 12, last = len == ~0ull ? ~0ull : (cpu + len - 1) >> 12;
    int any = 0;
    for (u32 i = 0; i < g_cbv.n;) {
        CbvPage* x = &g_cbv.e[g_cbv.live[i]];
        if (x->page < first || x->page > last) {
            i++;
            continue;
        }
        land_one(x, why); /* the last live entry takes place i */
        any = 1;
    }
    if (any) {
        g_cbv.st.land[why]++;
        g_vk_cbv_lands = ++g_cbv.lands;
        site_note(why, site, g_cbv.st.land_pages[why] - had);
    }
    any_set();
    owed_take();
}
void vk_cbv_land_all(int why) { land_range(0, ~0ull, why, __builtin_return_address(0)); }
/* The entries under GPU range [gva, gva + len) land. The mapped pages through the counts of their GPU pages (one
   lookup, pend_hit), and then the runs of the GMMU. An entry whose GPU page is in the range lands too, also where the
   page is not mapped now: one pass over the entries, not one for each page of the range (a buffer's window of 16 MiB
   had 4096 passes) */
void vk_cbv_land_gva(u64 gva, u64 len, int why, const void* site) {
    if (!g_cbv.n || !len) return;
    const u64 end = gva + len < gva ? ~0ull : gva + len;
    /* each mapped run by its guest pages' counts (pend_hit_guest), which are exact: the counts of the GPU pages miss a
       page that another GPU address maps */
    for (u64 at = gva; at < end && g_cbv.n;) {
        u64 cpu = 0, n = gmmu_run(at, end - at, &cpu);
        if (!n) { /* not mapped: the pass below finds its entries */
            n = 0x1000 - (at & 0xFFF);
            if (n > end - at) n = end - at;
        } else if (pend_hit_guest(&g_cbv_pend, cpu, n))
            land_range(cpu, n, why, site);
        at += n;
    }
    const u64 first = gva >> 12, last = (end - 1) >> 12;
    u64 pages = 0;
    for (u32 i = 0; i < g_cbv.n;) {
        if (g_cbv.live_gva_pg[i] < first || g_cbv.live_gva_pg[i] > last) {
            i++;
            continue;
        }
        land_one(&g_cbv.e[g_cbv.live[i]], why); /* the last live entry takes place i */
        pages++;
    }
    if (pages) {
        g_cbv.st.land[why]++;
        g_vk_cbv_lands = ++g_cbv.lands;
        site_note(why, site, pages);
    }
    any_set();
    owed_take();
}
/* pend_set_gain_watch's: another result gains guest pages first to last, or GPU range [gva, gva + size) */
static void gain_pages(u64 first, u64 last) {
    if (last < first || last - first >= (1ull << 36)) {
        vk_cbv_land(0, ~0ull, VK_CBV_LAND_GAIN);
        return;
    }
    vk_cbv_land(first << 12, (last - first + 1) << 12, VK_CBV_LAND_GAIN);
}
static void gain_va(u64 gva, u64 size) { vk_cbv_land_gva(gva, size, VK_CBV_LAND_GAIN, __builtin_return_address(0)); }

int vk_cbv_covers(u64 cpu, u64 len) {
    if (!g_cbv.n || !len) return 0;
    return pend_hit_guest(&g_cbv_pend, cpu, len) != 0;
}
/* a piece of a write or a read on guest page cpu..: nothing but the entries holds newer bytes of it (another result,
   a render target, a write in place, an owner or a watch). The reason it isn't, else */
static int refused(u64 gva, u64 cpu, u64 n) {
    if (pend_hit_beyond(&g_pend_any, &g_cbv_pend, cpu >> 12, (cpu + n - 1) >> 12)) return CBV_FB_RESULT + 1;
    if (vk_rt_pages_hit(gva, n)) return CBV_FB_TARGET + 1;
    if (vk_uma_fast() && vk_uma_pending_cpu(cpu, n)) return CBV_FB_INPLACE + 1;
    if (own_any() && own_trapped(cpu, n)) return CBV_FB_OWNED + 1;
    return 0;
}
int vk_cbv_alone(u64 gva, u64 cpu, u64 len) {
    if (!vk_cbv_covers(cpu, len)) return 0;
    owed_take();
    return !refused(gva, cpu, len) && !g_cbv.nowed;
}
int vk_cbv_landed_page(u64 page) {
    for (u32 i = 0; i < g_cbv.nlanded; i++)
        if (g_cbv.landed[i] == page) return 1;
    return g_cbv.landed_over;
}
int vk_cbv_landed_any(void) { return atomic_load_explicit(&g_cbv_landed_any, memory_order_relaxed); }
int vk_cbv_landed_alone(u64 gva, u64 cpu, u64 len) {
    if (!g_cbv.nlanded || g_cbv.landed_over || !len) return 0;
    int on = 0;
    for (u64 p = cpu >> 12, e = (cpu + len - 1) >> 12; p <= e && !on; p++)
        for (u32 i = 0; i < g_cbv.nlanded; i++)
            if (g_cbv.landed[i] == p) {
                on = 1;
                break;
            }
    if (!on) return 0;
    owed_take();
    return !refused(gva, cpu, len) && !g_cbv.nowed;
}
u64 vk_cbv_wgen(void) { return g_cbv.wgen; }
u64 vk_cbv_lands(void) { return g_cbv.lands; }
int vk_cbv_since(u64 cpu, u64 len, u64 wgen) {
    if (!g_cbv.n || !len || !pend_hit_guest(&g_cbv_pend, cpu, len)) return 0;
    const u64 end = cpu + len;
    for (u64 p = cpu >> 12, e = (end - 1) >> 12; p <= e; p++) {
        const CbvPage* x = find(p);
        if (!x || x->gen <= wgen) continue;
        const u64 base = p << 12;
        const u32 lo = base < cpu ? (u32)(cpu - base) : 0;
        const u32 hi = end - base < 4096 ? (u32)(end - base) : 4096;
        if (hi <= x->lo || lo >= x->hi) continue;
        for (u32 w = lo >> 8; w <= (hi - 1) >> 8; w++)
            if (x->wgen[w] > wgen) return 1;
    }
    return 0;
}
int vk_cbv_word_masked(u64 cpu) {
    if (!g_cbv.n) return 0;
    const CbvPage* const x = find(cpu >> 12);
    if (!x) return 0;
    const u32 w = (u32)(cpu & 0xFFF) >> 2;
    return (int)((x->mask[w >> 6] >> (w & 63)) & 1u);
}
void vk_cbv_patch(u64 cpu, u64 len, u8* dst) {
    if (!g_cbv.n || !len) return;
    const u64 end = cpu + len;
    for (u64 p = cpu >> 12, e = (end - 1) >> 12; p <= e; p++) {
        const CbvPage* x = find(p);
        if (!x) continue;
        const u64 base = p << 12;
        const u32 lo = base < cpu ? (u32)(cpu - base) : 0, hi = end - base < 4096 ? (u32)(end - base) : 4096;
        if (hi <= x->lo || lo >= x->hi) continue;
        for (u32 w = lo / 256; w <= (hi - 1) / 256; w++) {
            const u32 wlo = lo / 4 > w * 64 ? lo / 4 - w * 64 : 0;
            const u32 whi = (hi + 3) / 4 < (w + 1) * 64 ? (hi + 3) / 4 - w * 64 : 64;
            const u32 wn = whi - wlo;
            const u64 want = (wn == 64 ? ~0ull : ((1ull << wn) - 1)) << wlo;
            u64 m = x->mask[w] & want;
            if (!m) continue;
            if (m == want && !((lo | hi) & 3)) {
                const u32 at = (w * 64 + wlo) * 4;
                memcpy(dst + (base + at - cpu), x->b + at, (size_t)wn * 4);
                continue;
            }
            while (m) {
                const u32 s = (u32)snx_ctz64(m);
                const u64 run = m >> s;
                const u32 cnt = run == ~0ull >> s ? 64 - s : (u32)snx_ctz64(~run);
                const u32 at = (w * 64 + s) * 4;
                const u32 a = at < lo ? lo : at, b = at + cnt * 4 > hi ? hi : at + cnt * 4;
                memcpy(dst + (base + a - cpu), x->b + a, b - a);
                m = s + cnt >= 64 ? 0 : m & ~(((1ull << cnt) - 1) << s);
            }
        }
    }
}
void vk_cbv_version_made(int made, u64 cpu, u64 len, const u8* bytes) {
    if (made)
        g_cbv.st.versions++;
    else
        g_cbv.st.memo++;
    if (!bytes || !g_settings.draw_state_check) return;
    /* The record wrote guest memory too. The version is guest memory with the entries' words over it
       (vk_cbv_patch), so it has guest memory's bytes when each entry word there has them. Those words are compared, in
       cached memory: not the version's bytes, which are in the staging ring (write-combined on a BAR heap, where the
       reads of a 64 KiB bank cost tens of microseconds) */
    (void)bytes;
    const u64 end = cpu + len;
    for (u64 p = cpu >> 12, e = (end - 1) >> 12; p <= e; p++) {
        const CbvPage* x = find(p);
        if (!x) continue;
        const u64 base = p << 12;
        const u32 lo = base < cpu ? (u32)(cpu - base) : 0, hi = end - base < 4096 ? (u32)(end - base) : 4096;
        for (u32 w = lo / 256; w <= (hi - 1) / 256; w++)
            for (u64 m = x->mask[w]; m; m &= m - 1) {
                const u32 at = (w * 64 + (u32)snx_ctz64(m)) * 4;
                if (at + 4 <= lo || at >= hi) continue;
                const u32 a = at < lo ? lo : at, b = at + 4 > hi ? hi : at + 4;
                if (memcmp(x->b + a, GP(base + a), b - a)) {
                    g_cbv.st.diff_version++;
                    diff_note("a bank's version", base + a, (u32)(base + a - cpu));
                    return;
                }
            }
    }
}

/* g_gpu_cb_read: [gva, gva + size) with the entries' words, read by the thread that holds vk_lock */
static u32 pgc_sync(void) {
    const u64 st_mmu = gmmu_changes_fast();
    const u64 st_adds = atomic_load_explicit(&g_pend_any.adds, memory_order_acquire) -
                        atomic_load_explicit(&g_cbv_pend.adds, memory_order_relaxed);
    const u32 st_surf = atomic_load_explicit(&g_vk_surf_epoch, memory_order_relaxed);
    const u64 st_own = own_gen_fast();
    const u64 st_uma = vk_uma_fast() ? vk_uma_writes() : 0;
    if (!g_cbv.pgc_gen || g_cbv.pgc_mmu != st_mmu || g_cbv.pgc_adds != st_adds || g_cbv.pgc_surf != st_surf ||
        g_cbv.pgc_own != st_own || g_cbv.pgc_uma != st_uma) {
        g_cbv.pgc_mmu = st_mmu;
        g_cbv.pgc_adds = st_adds;
        g_cbv.pgc_surf = st_surf;
        g_cbv.pgc_own = st_own;
        g_cbv.pgc_uma = st_uma;
        if (++g_cbv.pgc_gen == 0) {
            memset(g_cbv.pgc, 0, sizeof g_cbv.pgc);
            g_cbv.pgc_gen = 1;
        }
    }
    return g_cbv.pgc_gen;
}
static int cbv_read(u64 gva, void* dst, u64 size) {
    if (!g_cbv.n || !size || !vk_lock_held()) return 0;
    if (!g_settings.draw_state_check && !g_cbv.nowed && (gva >> 12) == ((gva + size - 1) >> 12)) {
        const u32 pgc_gen = pgc_sync();
        const u64 pg = gva >> 12;
        const u32 slot = (u32)((pg ^ (pg >> 9)) & 511u);
        if (g_cbv.pgc[slot].gen == pgc_gen && g_cbv.pgc[slot].gva_pg == pg) {
            const u64 cpu_pg = g_cbv.pgc[slot].cpu_pg;
            const CbvPage* const x = find(cpu_pg);
            if (!x) return 0;
            const u32 o = (u32)(gva & 0xFFF);
            const u64 cpu = (cpu_pg << 12) | o;
            if (size == 4 && !(o & 3)) {
                const u32 w = o >> 2;
                const u8* const src = (x->mask[w >> 6] >> (w & 63)) & 1u ? x->b + o : GP(cpu);
                memcpy(dst, src, 4);
            } else if (o + (u32)size <= x->lo || o >= x->hi) {
                memcpy(dst, GP(cpu), (size_t)size);
            } else {
                memcpy(dst, GP(cpu), (size_t)size);
                vk_cbv_patch(cpu, size, (u8*)dst);
            }
            g_cbv.st.reads++;
            return 1;
        }
    }
    u64 cpu = 0;
    if (gmmu_run(gva, size, &cpu) != size || !vk_cbv_alone(gva, cpu, size)) return 0;
    memcpy(dst, GP(cpu), size);
    vk_cbv_patch(cpu, size, (u8*)dst);
    g_cbv.st.reads++;
    if (g_settings.draw_state_check && memcmp(dst, GP(cpu), size)) {
        g_cbv.st.diff_read++;
        diff_note("a read of constant words", cpu, 0);
    }
    return 1;
}

/* the writes of a run into the entries of their pages, the run already checked (cbv_write) */
/* the runs into the entries of their pages. pc: for each run, the CPU address of each of its pieces (a piece in each
   guest page, in order), as the caller's checks found them, or NULL to look them up */
static inline void log_run_reserve(u32 need_log, u64 need_bytes);
static inline void log_run(u64 cpu, const u8* src, u64 n);
static inline void log_run_u32_unchecked(u64 cpu, u32 v);
static inline void log_run_u64_unchecked(u64 cpu, u64 v);
static inline void log_run_unchecked(u64 cpu, const u8* src, u64 n);
static inline int log_on(void) { return g_vk_ring_pipe_on >= 0 && g_vk_mir_sync_on > 0; }
static void cbv_apply(u32 n, const u64* gva, const u8* const* src, const u64* size, u64 pieces, const u64* const* pc,
                      CbvPage* const* cpage) {
    if (!g_cbv.e && !(g_cbv.e = (CbvPage*)calloc(CBV_MAX, sizeof *g_cbv.e)))
        fatal("vulkan: out of memory for constant buffer versions");
    if (g_cbv.n + pieces > CBV_MAX) {
        vk_cbv_land_all(VK_CBV_LAND_FULL);
        cpage = NULL;
    }
    const int do_log = log_on();
    for (u32 i = 0; i < n; i++) {
        for (u64 at = 0, j = 0; at < size[i]; j++) {
            const u64 a = gva[i] + at, k = 0x1000 - (a & 0xFFF) < size[i] - at ? 0x1000 - (a & 0xFFF) : size[i] - at;
            u64 cpu = 0;
            if (pc)
                cpu = pc[i][j];
            else
                gmmu_run(a, k, &cpu);
            const u64 page = cpu >> 12;
            CbvPage* x = (j == 0 && cpage && cpage[i]) ? cpage[i] : find(page);
            /* D2: the page's words newer than the mirror's from here, so no bank there binds with no ask */
            if (!x || x->gen <= x->copied) vk_mirror_srv_inline(cpu);
            if (!x) {
                const u32 idx = g_cbv.nfree ? g_cbv.free_[--g_cbv.nfree] : g_cbv.n + g_cbv.nfree;
                x = &g_cbv.e[idx];
                x->page = page;
                x->gva = a & ~0xFFFull;
                x->lo = 4096;
                x->hi = 0;
                x->copied = 0;
                x->live = g_cbv.n;
                g_cbv.live_gva_pg[g_cbv.n] = a >> 12;
                g_cbv.live[g_cbv.n++] = (u16)idx;
                u32 s = hash_of(page);
                while (g_cbv.slot[s]) s = (s + 1) & (CBV_HASH - 1);
                g_cbv.slot[s] = (u16)(idx + 1);
                pend_add_pages(&g_cbv_pend, page, page, 1);
                g_cbv.st.pages++;
            }
            const u32 o = (u32)(cpu & 0xFFF);
            memcpy(x->b + o, src[i] + at, (size_t)k);
            if (do_log) log_run(cpu, src[i] + at, k); /* for the ring's versions */
            const u64 wgen = g_vk_cbv_wgen = ++g_cbv.wgen;
            for (u32 w = o / 4, e = (o + (u32)k) / 4; w < e;) { /* a mask for each 64 words, not a bit for each */
                const u32 s = w % 64, c = e - w < 64 - s ? e - w : 64 - s;
                x->mask[w / 64] |= (c == 64 ? ~0ull : ((1ull << c) - 1)) << s;
                x->wgen[w / 64] = wgen;
                w += c;
            }
            x->lo = o < x->lo ? o : x->lo;
            x->hi = o + (u32)k > x->hi ? o + (u32)k : x->hi;
            x->gen = wgen;
            at += k;
        }
    }
    g_cbv.st.writes += n;
    any_set();
}
/* draw_state_check: this thread's run was taken (cbv_write after 0), and the path of before writes it now, its twin.
   That write's check before it (vkr_before_write) leaves the entries over the run: the run goes into them after it.
   Landed there, each write of the check landed the entries that the write before it made, and no draw took a version */
static _Thread_local int t_cbv_twin;
/* the twin's pages (draw_state_check=1), under vk_lock from its after 0 to its after 1: their bytes before the write,
   for the mirror's twin record (vk_mirror_twin_begin and vk_mirror_twin_end) */
static struct {
    u64* page;
    u8* bytes;
    u32 n, cap;
} g_twin;
static u32 twin_find(u64 page) {
    for (u32 k = g_twin.n; k-- > 0;)
        if (g_twin.page[k] == page) return k;
    return UINT32_MAX;
}
/* each guest page of the runs, through fn(page, piece's offset in it, its source, its size) */
static void twin_pieces(u32 n, const u64* gva, const u8* const* src, const u64* size,
                        void (*fn)(u64 page, u32 at, const u8* src, u64 k)) {
    for (u32 i = 0; i < n; i++)
        for (u64 at = 0; at < size[i];) {
            const u64 a = gva[i] + at, k = 0x1000 - (a & 0xFFF) < size[i] - at ? 0x1000 - (a & 0xFFF) : size[i] - at;
            u64 cpu = 0;
            if (gmmu_run(a, k, &cpu) == k) fn(cpu >> 12, (u32)(cpu & 0xFFF), src[i] + at, k);
            at += k;
        }
}
static void twin_take(u64 page, u32 at, const u8* src, u64 k) {
    (void)at, (void)src, (void)k;
    if (twin_find(page) != UINT32_MAX) return;
    if (g_twin.n == g_twin.cap) {
        const u32 cap = g_twin.cap ? g_twin.cap * 2 : 16;
        u64* p = realloc(g_twin.page, (size_t)cap * sizeof *p);
        if (p) g_twin.page = p;
        u8* b = p ? realloc(g_twin.bytes, (size_t)cap * 4096) : NULL;
        if (!b) fatal("vulkan: out of memory for the check of constant buffer versions");
        g_twin.bytes = b;
        g_twin.cap = cap;
    }
    vk_mirror_twin_begin(page);
    memcpy(g_twin.bytes + (size_t)g_twin.n * 4096, GP(page << 12), 4096);
    g_twin.page[g_twin.n++] = page;
}
static void twin_put(u64 page, u32 at, const u8* src, u64 k) {
    const u32 i = twin_find(page);
    if (i != UINT32_MAX) memcpy(g_twin.bytes + (size_t)i * 4096 + at, src, (size_t)k);
}
/* after the twin's write: each page's bytes are those before it with the runs over them, or a write other than the
   twin's came in its window */
static void twin_end(u32 n, const u64* gva, const u8* const* src, const u64* size) {
    twin_pieces(n, gva, src, size, twin_put);
    for (u32 k = 0; k < g_twin.n; k++)
        vk_mirror_twin_end(g_twin.page[k], memcmp(g_twin.bytes + (size_t)k * 4096, GP(g_twin.page[k] << 12), 4096) != 0);
    g_twin.n = 0;
}
int vk_cbv_twin(void) { return t_cbv_twin; }
int vk_cbv_read(u64 gva, void* dst, u64 len) { return cbv_read(gva, dst, len); }
/* A run of a write that is no change: its bytes are those that guest memory with the entries' words over it holds
   now (the bytes each reader takes, cbv_read and the versions). In one game's world 46 % of the runs (about 9,900 a
   present) were such, and each moved the entries' generation, so the next draw of each bank made a new version. Only
   short runs are compared: those are the many, and a long one costs its copy. Under vk_lock, on pages that cbv_write
   found not owned and mapped (refused) */
#define CBV_SAME_BYTES 256
static int cbv_run_same(u64 gva, const u8* src, u64 size, const u64* pc, CbvPage** first_pg) {
    u8 now[CBV_SAME_BYTES];
    *first_pg = NULL;
    if (size > CBV_SAME_BYTES) return 0;
    for (u64 at = 0, j = 0; at < size; j++) { /* each piece at the CPU address that the checks found */
        const u64 a = gva + at, k = 0x1000 - (a & 0xFFF) < size - at ? 0x1000 - (a & 0xFFF) : size - at;
        const u64 cpu = pc[j];
        CbvPage* const x = g_cbv.n ? find(cpu >> 12) : NULL;
        if (j == 0) *first_pg = x;
        const u32 lo = (u32)(cpu & 0xFFF), hi = lo + (u32)k;
        if (!x || hi <= x->lo || lo >= x->hi) {
            if (memcmp(GP(cpu), src + at, (size_t)k)) return 0;
            at += k;
            continue;
        }
        /* fast check when all or none of [lo, hi) words are in x->mask: compare directly without copying */
        const u32 w0 = lo / 256, w1 = (hi - 1) / 256;
        if (w0 == w1) {
            const u32 wlo = lo / 4 - w0 * 64, wn = (u32)k / 4;
            const u64 want = (wn == 64 ? ~0ull : ((1ull << wn) - 1)) << wlo;
            const u64 m = x->mask[w0] & want;
            if (m == want) {
                if (memcmp(x->b + lo, src + at, (size_t)k)) return 0;
                at += k;
                continue;
            }
            if (!m) {
                if (memcmp(GP(cpu), src + at, (size_t)k)) return 0;
                at += k;
                continue;
            }
        }
        memcpy(now + at, GP(cpu), (size_t)k);
        vk_cbv_patch(cpu, k, now + at);
        if (memcmp(now + at, src + at, (size_t)k)) return 0;
        at += k;
    }
    return 1;
}
/* g_gpu_cb_write: the writes into the entries of their pages. A run takes the path of before whole where a piece of
   it can't (refused). The choice is made before the write (after 0) with and without the check, at the same place in
   the stream; the check then lets the path of before write guest memory too, and fills the entries after it */
static int cbv_write(u32 n, const u64* gva, const u8* const* src, const u64* size, int after) {
    if (after) {
        if (!t_cbv_twin) return 0;
        t_cbv_twin = 0;
        twin_end(n, gva, src, size);
        u64 pieces = 0;
        for (u32 i = 0; i < n; i++) pieces += (size[i] + 4095) / 4096 + 1;
        cbv_apply(n, gva, src, size, pieces, NULL, NULL);
        vk_unlock(); /* the twin's hold, from after 0 */
        return 0;
    }
    const int check = g_settings.draw_state_check != 0;
    const int held = vk_lock_held();
    if (!held) vk_lock();
    if ((g_cbv.way != 1 || vk_uma_fast()) && !vk_cbv_way()) {
        g_cbv.st.fallback[CBV_FB_WAY] += n;
        if (held)
            vk_rec_release();
        else
            vk_unlock();
        return 0;
    }
    owed_take();
    if (n == 1 && !check && !vk_uma_fast() && g_cbv.n && g_cbv.n < CBV_MAX) {
        const u64 k = size[0];
        if (!k) {
            g_cbv.st.equal_calls++;
            if (!held) vk_unlock();
            return 1;
        }
        const u64 a = gva[0];
        if (k <= CBV_SAME_BYTES && !((a | k) & 3) && a + k >= a && (a >> 12) == ((a + k - 1) >> 12)) {
            const u32 pgc_gen = pgc_sync();
            const u64 pg = a >> 12;
            const u32 slot = (u32)((pg ^ (pg >> 9)) & 511u);
            if (g_cbv.pgc[slot].gen == pgc_gen && g_cbv.pgc[slot].gva_pg == pg) {
                const u64 cpu_pg = g_cbv.pgc[slot].cpu_pg;
                const u32 es = g_cbv.pgc[slot].e_slot;
                CbvPage* x;
                if (es && g_cbv.pgc[slot].lands == g_cbv.lands) {
                    x = &g_cbv.e[es - 1];
                } else {
                    x = find(cpu_pg);
                    if (x) {
                        g_cbv.pgc[slot].e_slot = (u32)(x - g_cbv.e) + 1;
                        g_cbv.pgc[slot].lands = g_cbv.lands;
                    }
                }
                if (x) {
                    const u64 cpu = (cpu_pg << 12) | (a & 0xFFF);
                    const u32 o = (u32)(cpu & 0xFFF), hi = o + (u32)k;
                    const u32 w0 = o >> 8, w1 = (hi - 1) >> 8;
                    u64 want = 0;
                    if (w0 == w1) {
                        const u32 wlo = (o >> 2) - (w0 << 6), wn = (u32)k >> 2;
                        want = (wn == 64 ? ~0ull : ((1ull << wn) - 1)) << wlo;
                    }
                    const u8* cmp_src = NULL;
                    if (hi <= x->lo || o >= x->hi) {
                        cmp_src = GP(cpu);
                    } else if (w0 == w1) {
                        const u64 m = x->mask[w0] & want;
                        if (m == want)
                            cmp_src = x->b + o;
                        else if (!m)
                            cmp_src = GP(cpu);
                    }
                    int same = 0;
                    u32 v4 = 0;
                    u64 v8 = 0;
                    if (k == 4) memcpy(&v4, src[0], 4);
                    else if (k == 8) memcpy(&v8, src[0], 8);
                    if (cmp_src) {
                        if (k == 4) {
                            u32 cur4;
                            memcpy(&cur4, cmp_src, 4);
                            same = cur4 == v4;
                        } else if (k == 8) {
                            u64 cur8;
                            memcpy(&cur8, cmp_src, 8);
                            same = cur8 == v8;
                        } else if (k == 16)
                            same = memcmp(cmp_src, src[0], 16) == 0;
                        else
                            same = memcmp(cmp_src, src[0], (size_t)k) == 0;
                    } else {
                        u8 now[CBV_SAME_BYTES];
                        memcpy(now, GP(cpu), (size_t)k);
                        vk_cbv_patch(cpu, k, now);
                        same = memcmp(now, src[0], (size_t)k) == 0;
                    }
                    if (same) {
                        g_cbv.st.equal++;
                        g_cbv.st.equal_calls++;
                        if (!held) vk_unlock();
                        return 1;
                    }
                    const u64 wgen = g_cbv.wgen + 1;
                    if (x->gen <= x->copied) vk_mirror_srv_inline(cpu);
                    if (k == 4)
                        memcpy(x->b + o, &v4, 4);
                    else if (k == 8)
                        memcpy(x->b + o, &v8, 8);
                    else if (k == 16)
                        memcpy(x->b + o, src[0], 16);
                    else
                        memcpy(x->b + o, src[0], (size_t)k);
                    if (log_on()) {
                        log_run_reserve(1, k);
                        if (k == 4)
                            log_run_u32_unchecked(cpu, v4);
                        else if (k == 8)
                            log_run_u64_unchecked(cpu, v8);
                        else
                            log_run_unchecked(cpu, src[0], k);
                    }
                    if (w0 == w1) {
                        x->mask[w0] |= want;
                        x->wgen[w0] = wgen;
                    } else {
                        for (u32 w = o >> 2, e = hi >> 2; w < e;) {
                            const u32 s = w & 63, c = e - w < 64 - s ? e - w : 64 - s;
                            x->mask[w >> 6] |= (c == 64 ? ~0ull : ((1ull << c) - 1)) << s;
                            x->wgen[w >> 6] = wgen;
                            w += c;
                        }
                    }
                    if (o < x->lo) x->lo = o;
                    if (hi > x->hi) x->hi = hi;
                    x->gen = wgen;
                    g_vk_cbv_wgen = g_cbv.wgen = wgen;
                    g_cbv.st.writes++;
                    if (!held) vk_unlock();
                    return 1;
                }
            }
        }
    }
    if (n > 1 && n <= 64 && !check && !vk_uma_fast() && g_cbv.n && g_cbv.n < CBV_MAX) {
        const u32 pgc_gen = pgc_sync();
        u64 cpus[64];
        CbvPage* xs[64];
        u64 last_gva_pg = ~0ull, last_cpu_pg = 0, total_k = 0;
        CbvPage* last_x = NULL;
        int fast_ok = 1;
        for (u32 i = 0; i < n; i++) {
            const u64 k = size[i];
            if (!k) {
                xs[i] = NULL;
                continue;
            }
            const u64 a = gva[i];
            if (k > CBV_SAME_BYTES || ((a | k) & 3) || a + k < a || (a >> 12) != ((a + k - 1) >> 12)) {
                fast_ok = 0;
                break;
            }
            const u64 pg = a >> 12;
            u64 cpu_pg;
            CbvPage* x;
            if (pg == last_gva_pg) {
                cpu_pg = last_cpu_pg;
                x = last_x;
            } else {
                const u32 slot = (u32)((pg ^ (pg >> 9)) & 511u);
                if (g_cbv.pgc[slot].gen != pgc_gen || g_cbv.pgc[slot].gva_pg != pg) {
                    fast_ok = 0;
                    break;
                }
                cpu_pg = g_cbv.pgc[slot].cpu_pg;
                const u32 es = g_cbv.pgc[slot].e_slot;
                if (es && g_cbv.pgc[slot].lands == g_cbv.lands) {
                    x = &g_cbv.e[es - 1];
                } else {
                    x = find(cpu_pg);
                    if (!x) {
                        fast_ok = 0;
                        break;
                    }
                    g_cbv.pgc[slot].e_slot = (u32)(x - g_cbv.e) + 1;
                    g_cbv.pgc[slot].lands = g_cbv.lands;
                }
                last_gva_pg = pg;
                last_cpu_pg = cpu_pg;
                last_x = x;
            }
            cpus[i] = (cpu_pg << 12) | (a & 0xFFF);
            xs[i] = x;
            total_k += k;
        }
        if (fast_ok) {
            const int do_log = log_on();
            if (do_log) log_run_reserve(n, total_k);
            const u64 wgen = g_cbv.wgen + 1;
            u32 changed = 0;
            for (u32 i = 0; i < n; i++) {
                CbvPage* const x = xs[i];
                if (!x) continue;
                const u64 cpu = cpus[i], k = size[i];
                const u32 o = (u32)(cpu & 0xFFF), hi = o + (u32)k;
                const u32 w0 = o >> 8, w1 = (hi - 1) >> 8;
                u64 want = 0;
                if (w0 == w1) {
                    const u32 wlo = (o >> 2) - (w0 << 6), wn = (u32)k >> 2;
                    want = (wn == 64 ? ~0ull : ((1ull << wn) - 1)) << wlo;
                }
                int same = 0;
                const u8* cmp_src = NULL;
                if (hi <= x->lo || o >= x->hi) {
                    cmp_src = GP(cpu);
                } else if (w0 == w1) {
                    const u64 m = x->mask[w0] & want;
                    if (m == want)
                        cmp_src = x->b + o;
                    else if (!m)
                        cmp_src = GP(cpu);
                }
                u32 v4 = 0;
                u64 v8 = 0;
                if (k == 4) memcpy(&v4, src[i], 4);
                else if (k == 8) memcpy(&v8, src[i], 8);
                if (cmp_src) {
                    if (k == 4) {
                        u32 cur4;
                        memcpy(&cur4, cmp_src, 4);
                        same = cur4 == v4;
                    } else if (k == 8) {
                        u64 cur8;
                        memcpy(&cur8, cmp_src, 8);
                        same = cur8 == v8;
                    } else if (k == 16)
                        same = memcmp(cmp_src, src[i], 16) == 0;
                    else
                        same = memcmp(cmp_src, src[i], (size_t)k) == 0;
                } else {
                    u8 now[CBV_SAME_BYTES];
                    memcpy(now, GP(cpu), (size_t)k);
                    vk_cbv_patch(cpu, k, now);
                    same = memcmp(now, src[i], (size_t)k) == 0;
                }
                if (same) {
                    g_cbv.st.equal++;
                    continue;
                }
                if (x->gen <= x->copied) vk_mirror_srv_inline(cpu);
                if (k == 4)
                    memcpy(x->b + o, &v4, 4);
                else if (k == 8)
                    memcpy(x->b + o, &v8, 8);
                else if (k == 16)
                    memcpy(x->b + o, src[i], 16);
                else
                    memcpy(x->b + o, src[i], (size_t)k);
                if (do_log) {
                    if (k == 4)
                        log_run_u32_unchecked(cpu, v4);
                    else if (k == 8)
                        log_run_u64_unchecked(cpu, v8);
                    else
                        log_run_unchecked(cpu, src[i], k);
                }
                if (w0 == w1) {
                    x->mask[w0] |= want;
                    x->wgen[w0] = wgen;
                } else {
                    for (u32 w = o >> 2, e = hi >> 2; w < e;) {
                        const u32 s = w & 63, c = e - w < 64 - s ? e - w : 64 - s;
                        x->mask[w >> 6] |= (c == 64 ? ~0ull : ((1ull << c) - 1)) << s;
                        x->wgen[w >> 6] = wgen;
                        w += c;
                    }
                }
                if (o < x->lo) x->lo = o;
                if (hi > x->hi) x->hi = hi;
                x->gen = wgen;
                changed++;
            }
            if (changed) {
                g_vk_cbv_wgen = g_cbv.wgen = wgen;
                g_cbv.st.writes += changed;
            } else
                g_cbv.st.equal_calls++;
            if (!held) vk_unlock();
            return 1;
        }
    }
    /* each piece's CPU address, for the compare and the apply: one lookup of the GPU MMU for each piece */
    enum { PIECES = 256 };
    u64 pcpu[PIECES];
    u64 pieces = 0;
    u64 last_gva_pg = ~0ull, last_cpu_pg = 0;
    const u32 pgc_gen = pgc_sync();
    int why = 0;
    for (u32 i = 0; i < n && !why; i++) {
        if (!size[i]) continue;
        if ((gva[i] | size[i]) & 3 || gva[i] + size[i] < gva[i]) {
            why = CBV_FB_UNALIGNED + 1;
            break;
        }
        for (u64 at = 0; at < size[i] && !why;) {
            const u64 a = gva[i] + at, k = 0x1000 - (a & 0xFFF) < size[i] - at ? 0x1000 - (a & 0xFFF) : size[i] - at;
            const u64 pg = a >> 12;
            u64 cpu = 0;
            if (pg == last_gva_pg) {
                cpu = (last_cpu_pg << 12) | (a & 0xFFF);
            } else {
                const u32 slot = (u32)((pg ^ (pg >> 9)) & 511u);
                if (!check && g_cbv.pgc[slot].gen == pgc_gen && g_cbv.pgc[slot].gva_pg == pg) {
                    last_gva_pg = pg;
                    last_cpu_pg = g_cbv.pgc[slot].cpu_pg;
                    cpu = (last_cpu_pg << 12) | (a & 0xFFF);
                } else {
                    if (gmmu_run(a, k, &cpu) != k || (cpu & 0xFFF) != (a & 0xFFF))
                        why = CBV_FB_UNMAPPED + 1;
                    else
                        why = refused(a & ~0xFFFull, cpu & ~0xFFFull, 4096);
                    if (!why) {
                        last_gva_pg = pg;
                        last_cpu_pg = cpu >> 12;
                        if (!check) {
                            g_cbv.pgc[slot].gva_pg = pg;
                            g_cbv.pgc[slot].cpu_pg = last_cpu_pg;
                            g_cbv.pgc[slot].gen = pgc_gen;
                            g_cbv.pgc[slot].e_slot = 0;
                        }
                    }
                }
            }
            if (pieces < PIECES) pcpu[pieces] = cpu;
            pieces++;
            at += k;
        }
    }
    if (why) {
        g_cbv.st.fallback[why - 1] += n;
        if (held)
            vk_rec_release();
        else
            vk_unlock();
        return 0; /* the path of before, whose check before the write lands the entries over the bytes first */
    }
    if (!pieces || check) {
        /* A twin keeps vk_lock to its after 1: the path before writes guest memory, and the run goes into the entries,
           with no landing between the two. Let go between them, a landing on another thread (a mapping change) found
           guest memory with the new words and the entry with the old ones, and counted a difference that no run
           without the check has: there the run goes into the entries here, under the lock, and guest memory is not
           written. The pages are not owned (refused), and no owner comes while the lock is held */
        t_cbv_twin = pieces && check;
        if (t_cbv_twin) {
            g_twin.n = 0;
            twin_pieces(n, gva, src, size, twin_take);
        }
        if (!t_cbv_twin) {
            if (held && check)
                vk_rec_release();
            else if (!held)
                vk_unlock();
        }
        return !check;
    }
    /* the runs that change bytes go into the entries. A call of no such run is done: the readers have its bytes */
    enum { SAME_RUNS = 64 };
    u64 cgva[SAME_RUNS], csize[SAME_RUNS];
    const u8* csrc[SAME_RUNS];
    const u64* cpc[SAME_RUNS];
    CbvPage* cpage[SAME_RUNS];
    u32 cn = 0;
    const int kept = n <= SAME_RUNS && pieces <= PIECES;
    if (kept) {
        u64 p = 0;
        u64 c_pg_lo[SAME_RUNS], c_pg_hi[SAME_RUNS];
        for (u32 i = 0; i < n; i++) {
            if (!size[i]) continue;
            const u64* const pc = pcpu + p;
            const u64 np = ((gva[i] + size[i] - 1) >> 12) - (gva[i] >> 12) + 1; /* the run's pieces, one a guest page */
            p += np;
            u64 pg_lo = pc[0] >> 12, pg_hi = pg_lo;
            for (u64 k = 1; k < np; k++) {
                const u64 pg = pc[k] >> 12;
                if (pg < pg_lo) pg_lo = pg;
                if (pg > pg_hi) pg_hi = pg;
            }
            /* if an earlier kept run in this batch already writes any of this run's guest pages, we cannot drop this
               run by comparing against pre-batch memory (e.g. an A -> B -> A sequence would drop the restore to A) */
            int overlap = 0;
            for (u32 j = 0; j < cn; j++) {
                if (pg_lo <= c_pg_hi[j] && c_pg_lo[j] <= pg_hi) {
                    overlap = 1;
                    break;
                }
            }
            CbvPage* pg0 = NULL;
            if (!overlap && cbv_run_same(gva[i], src[i], size[i], pc, &pg0)) {
                g_cbv.st.equal++;
                continue;
            }
            cgva[cn] = gva[i];
            csrc[cn] = src[i];
            cpc[cn] = pc;
            cpage[cn] = pg0;
            c_pg_lo[cn] = pg_lo;
            c_pg_hi[cn] = pg_hi;
            csize[cn++] = size[i];
        }
        if (!cn) {
            g_cbv.st.equal_calls++;
            if (!held) vk_unlock();
            return 1;
        }
    }
    if (vk_uma_fast()) {
        if (kept) {
            for (u32 i = 0; i < cn; i++) vk_uma_before_write(cgva[i], csize[i]);
        } else {
            for (u32 i = 0; i < n; i++)
                if (size[i]) vk_uma_before_write(gva[i], size[i]);
        }
    } /* what reads the pages in place runs first */
    if (kept)
        cbv_apply(cn, cgva, csrc, csize, pieces, cpc, cpage);
    else
        cbv_apply(n, gva, src, size, pieces, NULL, NULL);
    if (!held) vk_unlock();
    return 1;
}

/* g_gpu_cb_land: the runtime is about to write guest memory [cpu, cpu + size) itself (an NVN write of the game that
   lands in stream order, a descriptor, a video picture). The path before wrote the entries' bytes at once, so that
   write replaced them: the entries there land first, and not later over its bytes. The count of guest pages comes
   first, with no lock: most writes meet no entry */
static void cbv_land_before(u64 cpu, u64 size, const void* site) {
    if (!size || !pend_hit_guest(&g_cbv_pend, cpu, size)) return;
    vk_lock();
    land_range(cpu, cpu + size < cpu ? ~0ull - cpu : size, VK_CBV_LAND_RUNTIME, site);
    vk_unlock();
}

/* ------------------------------------------------------------------- the entries' words in the mirror (part 2) */
const PendPages* vk_cbv_pend_table(void) { return &g_cbv_pend; }
/* a mirror granule let go since the last copy: the words copied there went with it */
static void mirror_stale(void) {
    const u64 rel = vk_mirror_released();
    if (rel == g_cbv.mir_rel) return;
    g_cbv.mir_rel = rel;
    vk_mirror_srv_new();
    for (u32 i = 0; i < g_cbv.n; i++) g_cbv.e[g_cbv.live[i]].copied = 0;
}
int vk_cbv_mirror_ready(u64 cpu, u64 len) {
    if (!g_cbv.n || !len || !pend_hit_guest(&g_cbv_pend, cpu, len)) return 1;
    mirror_stale();
    int any = 0;
    for (u64 p = cpu >> 12, e = (cpu + len - 1) >> 12; p <= e; p++) {
        const CbvPage* x = find(p);
        if (!x) continue;
        if (x->gen > x->copied) return 0;
        any = 1;
    }
    return any ? 2 : 1;
}
void vk_cbv_mirror_served(void) { g_cbv.st.mir_served++; }
/* a region of the copy: bytes at guest address cpu, from staging offset at */
static void reg_add(u64 at, u64 cpu, u64 bytes) {
    if (g_cbv.nreg && g_cbv.reg[g_cbv.nreg - 1][0] + g_cbv.reg[g_cbv.nreg - 1][2] == at &&
        g_cbv.reg[g_cbv.nreg - 1][1] + g_cbv.reg[g_cbv.nreg - 1][2] == cpu) {
        g_cbv.reg[g_cbv.nreg - 1][2] += bytes;
        return;
    }
    if (g_cbv.nreg == g_cbv.capreg) {
        const u32 cap = g_cbv.capreg ? g_cbv.capreg * 2 : 256;
        u64(*grown)[3] = realloc(g_cbv.reg, (size_t)cap * sizeof *grown);
        if (!grown) fatal("vulkan: out of memory for the copy of constant buffer words");
        g_cbv.reg = grown;
        g_cbv.capreg = cap;
    }
    g_cbv.reg[g_cbv.nreg][0] = at;
    g_cbv.reg[g_cbv.nreg][1] = cpu;
    g_cbv.reg[g_cbv.nreg++][2] = bytes;
}
void vk_cbv_mirror_copy(VkCommandBuffer cb) {
    if (!g_cbv.n || !vk_mirror_sync_on()) return;
    mirror_stale();
    u64 bytes = 0;
    u32 pages = 0;
    for (u32 i = 0; i < g_cbv.n; i++) {
        const CbvPage* x = &g_cbv.e[g_cbv.live[i]];
        if (x->gen <= x->copied) continue;
        if (!vk_mirror_bound(x->page << 12, 4096)) {
            g_cbv.st.mir_unbound++;
            continue;
        }
        bytes += x->hi - x->lo; /* at most: the runs of words written are inside */
        pages++;
    }
    if (!pages) return;
    VkBuffer sb;
    u64 so;
    u8* sp = vk_stage(bytes, 16, &sb, &so);
    if (!sp) fatal("vulkan: no staging for the copy of constant buffer words (%llu bytes)", (unsigned long long)bytes);
    u64 at = 0;
    g_cbv.nreg = 0;
    for (u32 i = 0; i < g_cbv.n; i++) {
        CbvPage* x = &g_cbv.e[g_cbv.live[i]];
        if (x->gen <= x->copied || !vk_mirror_bound(x->page << 12, 4096)) continue;
        const u64 base = x->page << 12;
        for (u32 w = 0; w < CBV_WORDS / 64; w++) {
            u64 m = x->mask[w];
            while (m) { /* each run of words written */
                const u32 s = (u32)snx_ctz64(m);
                const u64 run = m >> s;
                const u32 len = run == ~0ull >> s ? 64 - s : (u32)snx_ctz64(~run);
                const u32 o = (w * 64 + s) * 4;
                memcpy(sp + at, x->b + o, (size_t)len * 4);
                reg_add(at, base + o, (u64)len * 4);
                vk_gmmu_copy_in(base + o, (u64)len * 4);
                at += (u64)len * 4;
                m = len + s >= 64 ? 0 : m & ~(((1ull << len) - 1) << s);
            }
        }
        x->copied = x->gen;
    }
    vk_gmmu_copy_in_end();
    vk_mirror_copy_in(cb, sb, so, (const u64(*)[3])g_cbv.reg, g_cbv.nreg);
    g_cbv.st.mir_copies++;
    g_cbv.st.mir_regions += g_cbv.nreg;
    g_cbv.st.mir_bytes += at;
}

/* ------------------------------------------------------------------------ the ring of bank copies (part 3) */
static const char* const k_ring_fb[VK_RING_FB_N] = {
    "no mirror sync",  "not mapped",        "off a word",      "no mirror copy yet", "under a GPU result",
    "the runtime wrote", "the CPU wrote", "owned by the GPU", "a write in place",   "no slot"};
/* The word log: each run of words that an inline write put into the entries since the last flush, in the order of the
   stream, with its bytes. A ring version names the log's length at its place (CbvVer.seq), and cbv_words.comp puts the
   newest words before it over the mirror's bytes in its slot. The log keeps the runs of entries that landed in the
   submission too: the mirror has guest memory as the last sync left it, without those landings */
typedef struct {
    u64 cpu;       /* on a word, in one guest page */
    u32 off, size; /* its bytes in the log's bytes, a multiple of 4 */
} CbvLogEnt;
typedef struct {
    u64 cpu, dst; /* the bank's guest address, and its slot's device address */
    u32 size, seq;
} CbvVer;
typedef struct {
    u64 recs, log, bytes;
    u32 nrec;
} CbvWordsParams;
u32 g_vk_comp_n, g_vk_ring_nlog;
u64 g_vk_comp_bytes;
int g_vk_ring_pipe_on;
static struct {
    VkCopyMemoryIndirectCommandKHR* bank; /* from the mirror into the slots */
    u32 nbank, capbank;
    CbvLogEnt* log;
    u32 caplog;
    u8* bytes;
    u64 nbytes, capbytes;
    CbvVer* ver;
    u32 nver, capver;
    VkPipelineLayout layout;
    VkPipeline pipe;
    struct {
        u64 banks, bytes, copies, regions, fb[VK_RING_FB_N];
        u64 n[3], ns[3]; /* the bank path: CPU versions made, from the memo, from the ring */
        u64 words_recs, words_log; /* the versions that cbv_words.comp put words over, and the word log's entries */
    } st;
} g_ring;
static void ring_list_add(VkCopyMemoryIndirectCommandKHR** l, u32* n, u32* cap, u64 src, u64 dst, u64 size) {
    if (*n == *cap) {
        const u32 c = *cap ? *cap * 2 : 1024;
        VkCopyMemoryIndirectCommandKHR* grown = realloc(*l, (size_t)c * sizeof *grown);
        if (!grown) fatal("vulkan: out of memory for the ring of constant banks");
        *l = grown;
        *cap = c;
    }
    (*l)[(*n)++] = (VkCopyMemoryIndirectCommandKHR){src, dst, size};
}
static __attribute__((noinline)) void log_run_grow(u32 need_log, u64 need_bytes) {
    if (g_vk_ring_nlog + need_log > g_ring.caplog) {
        u32 c = g_ring.caplog ? g_ring.caplog * 2 : 1024;
        while (c < g_vk_ring_nlog + need_log) c *= 2;
        CbvLogEnt* grown = realloc(g_ring.log, (size_t)c * sizeof *grown);
        if (!grown) fatal("vulkan: out of memory for the word log of constant banks");
        g_ring.log = grown;
        g_ring.caplog = c;
    }
    if (g_ring.nbytes + need_bytes > g_ring.capbytes) {
        u64 c = g_ring.capbytes ? g_ring.capbytes * 2 : 65536;
        while (c < g_ring.nbytes + need_bytes) c *= 2;
        u8* grown = realloc(g_ring.bytes, (size_t)c);
        if (!grown) fatal("vulkan: out of memory for the word log of constant banks");
        g_ring.bytes = grown;
        g_ring.capbytes = c;
    }
}
static inline void log_run_reserve(u32 need_log, u64 need_bytes) {
    if (g_vk_ring_nlog + need_log > g_ring.caplog || g_ring.nbytes + need_bytes > g_ring.capbytes)
        log_run_grow(need_log, need_bytes);
}
static inline void log_run_u32_unchecked(u64 cpu, u32 v) {
    const u64 off = g_ring.nbytes;
    memcpy(g_ring.bytes + off, &v, 4);
    g_ring.log[g_vk_ring_nlog++] = (CbvLogEnt){.cpu = cpu, .off = (u32)off, .size = 4};
    g_ring.nbytes = off + 4;
}
static inline void log_run_u64_unchecked(u64 cpu, u64 v) {
    const u64 off = g_ring.nbytes;
    memcpy(g_ring.bytes + off, &v, 8);
    g_ring.log[g_vk_ring_nlog++] = (CbvLogEnt){.cpu = cpu, .off = (u32)off, .size = 8};
    g_ring.nbytes = off + 8;
}
static inline void log_run_unchecked(u64 cpu, const u8* src, u64 n) {
    const u64 off = g_ring.nbytes;
    u8* const dst = g_ring.bytes + off;
    if (n == 4)
        memcpy(dst, src, 4);
    else if (n == 8)
        memcpy(dst, src, 8);
    else if (n == 16)
        memcpy(dst, src, 16);
    else
        memcpy(dst, src, (size_t)n);
    g_ring.log[g_vk_ring_nlog++] = (CbvLogEnt){.cpu = cpu, .off = (u32)off, .size = (u32)n};
    g_ring.nbytes = off + n;
}
/* a run of words that went into the entries, into the word log */
static inline void log_run(u64 cpu, const u8* src, u64 n) {
    if (g_vk_ring_nlog == g_ring.caplog || g_ring.nbytes + n > g_ring.capbytes) log_run_reserve(1, n);
    log_run_unchecked(cpu, src, n);
}
static int words_pipe(void) {
    if (g_vk_ring_pipe_on) return g_vk_ring_pipe_on > 0;
    g_vk_ring_pipe_on = -1;
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CbvWordsParams)};
    const VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                           .pushConstantRangeCount = 1,
                                           .pPushConstantRanges = &push};
    if (!VK_OK(vkCreatePipelineLayout(g_vk.dev, &li, NULL, &g_ring.layout)) ||
        !VK_OK(snx_vk_compute_pipeline(g_vk.dev, vk_pipeline_cache(), g_ring.layout, cbv_words_spv, cbv_words_spv_size,
                                       &g_ring.pipe)))
        fatal("vulkan: cannot make the pipeline of the constant banks' words");
    g_vk_ring_pipe_on = 1;
    return 1;
}
void vk_cbv_ring_refused(int why) {
    if ((u32)why < VK_RING_FB_N) g_ring.st.fb[why]++;
}
void vk_cbv_bank_note(int kind, u64 ns) {
    if ((u32)kind >= 3) return;
    g_ring.st.n[kind]++;
    g_ring.st.ns[kind] += ns * 16;
}
/* D2b of the G2 design: the slots of the banks that the GPU composes in this submission (gmmu_resolve.comp), each at
   an offset that the record holds, staged whole at the flush with the word log they read */
#define COMPOSE_CAP (8u << 20)
static struct {
    u64 slots, log, wbytes; /* staged at the flush, for vk_gmmu_resolve_blocks (vk_cbv_compose_params) */
} g_comp;
int vk_cbv_compose_slot(u32 size, u64* off, u32* seq) {
    /* the slots are in staging, which the CPU writes beside them (vk_cbv_ring's reason) */
    if (g_vk_ring_pipe_on < 0 || !vk_devmem_coherent_fast() || g_vk_comp_bytes + size > COMPOSE_CAP) return 0;
    *off = g_vk_comp_bytes;
    *seq = g_vk_ring_nlog;
    g_vk_comp_bytes += (size + 255u) & ~255u;
    g_vk_comp_n++;
    return 1;
}
void vk_cbv_compose_params(u64* slots, u64* log, u64* bytes) {
    *slots = g_comp.slots;
    *log = g_comp.log;
    *bytes = g_comp.wbytes;
    g_comp.slots = g_comp.log = g_comp.wbytes = 0;
}
static void compose_stage(void) {
    g_comp.slots = g_comp.log = g_comp.wbytes = 0;
    if (!g_vk_comp_n) return;
    VkBuffer sb, lb, bb;
    u64 so, lo, bo;
    if (!vk_stage(g_vk_comp_bytes, 256, &sb, &so)) fatal("vulkan: no staging for %u composed banks", g_vk_comp_n);
    g_comp.slots = vk_buffer_address(sb) + so;
    if (g_vk_ring_nlog) {
        u8* lp = vk_stage((u64)g_vk_ring_nlog * sizeof *g_ring.log, 16, &lb, &lo);
        u8* bp = lp ? vk_stage(g_ring.nbytes, 16, &bb, &bo) : NULL;
        if (!bp) fatal("vulkan: no staging for the word log of constant banks (%u entries)", g_vk_ring_nlog);
        memcpy(lp, g_ring.log, (size_t)g_vk_ring_nlog * sizeof *g_ring.log);
        memcpy(bp, g_ring.bytes, (size_t)g_ring.nbytes);
        g_comp.log = vk_buffer_address(lb) + lo;
        g_comp.wbytes = vk_buffer_address(bb) + bo;
    }
    g_vk_comp_n = 0;
    g_vk_comp_bytes = 0;
}
int vk_cbv_ring(u64 cpu, u32 sz, VkBuffer buf, u64 off) {
    const u64 dst = vk_buffer_address(buf);
    /* on memory that is not host coherent, the slot is in a chunk that the submit flushes (vk_stage_upload_own's
       fallback): a flush of the CPU's bytes beside the slot can write its atom back over the GPU's copy */
    if (!dst || (cpu | sz | off) & 3 || !vk_devmem_coherent_fast()) {
        g_ring.st.fb[VK_RING_FB_SLOT]++;
        return 0;
    }
    if (!words_pipe()) return 0;
    const u64 at = dst + off;
    ring_list_add(&g_ring.bank, &g_ring.nbank, &g_ring.capbank, vk_mirror_address() + cpu, at, sz);
    /* the words of the submission's inline writes before this place go over the mirror's bytes on the GPU (the word
       log). With no entry in the log yet, there is nothing to put */
    if (g_vk_ring_nlog) {
        if (g_ring.nver == g_ring.capver) {
            const u32 c = g_ring.capver ? g_ring.capver * 2 : 1024;
            CbvVer* grown = realloc(g_ring.ver, (size_t)c * sizeof *grown);
            if (!grown) fatal("vulkan: out of memory for the ring of constant banks");
            g_ring.ver = grown;
            g_ring.capver = c;
        }
        g_ring.ver[g_ring.nver++] = (CbvVer){.cpu = cpu, .dst = at, .size = sz, .seq = g_vk_ring_nlog};
    }
    g_ring.st.banks++;
    g_ring.st.bytes += sz;
    return 1;
}
static void ring_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds,
                         VkAccessFlags2 da) {
    const VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = ss,
                                .srcAccessMask = sa,
                                .dstStageMask = ds,
                                .dstAccessMask = da};
    const VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &d);
}
/* one indirect copy of list l (n regions), its list staged now */
static void ring_copy(VkCommandBuffer cb, const VkCopyMemoryIndirectCommandKHR* l, u32 n, VkAddressCopyFlagsKHR src) {
    VkBuffer lb;
    u64 lo;
    const u64 size = (u64)n * sizeof *l;
    u8* p = vk_stage(size, 16, &lb, &lo);
    if (!p) fatal("vulkan: no staging for the ring of constant banks (%u regions)", n);
    memcpy(p, l, (size_t)size);
    const VkCopyMemoryIndirectInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_COPY_MEMORY_INDIRECT_INFO_KHR,
                                            .srcCopyFlags = src,
                                            .dstCopyFlags = 0, /* the upload ring's slots */
                                            .copyCount = n,
                                            .copyAddressRange = {vk_buffer_address(lb) + lo, size, sizeof *l}};
    rec_CmdCopyMemoryIndirectKHR(cb, &ci);
    g_ring.st.copies++;
    g_ring.st.regions += n;
}
/* the words of the word log over the versions' slots, after their banks' copies */
static void words_put(VkCommandBuffer up) {
    VkBuffer rb, lb, bb;
    u64 ro, lo, bo;
    const u64 rsize = (u64)g_ring.nver * sizeof *g_ring.ver, lsize = (u64)g_vk_ring_nlog * sizeof *g_ring.log;
    u8* rp = vk_stage(rsize, 16, &rb, &ro);
    u8* lp = rp ? vk_stage(lsize, 16, &lb, &lo) : NULL;
    u8* bp = lp ? vk_stage(g_ring.nbytes, 16, &bb, &bo) : NULL;
    if (!bp) fatal("vulkan: no staging for the word log of constant banks (%u entries)", g_vk_ring_nlog);
    memcpy(rp, g_ring.ver, (size_t)rsize);
    memcpy(lp, g_ring.log, (size_t)lsize);
    memcpy(bp, g_ring.bytes, (size_t)g_ring.nbytes);
    const CbvWordsParams pc = {.recs = vk_buffer_address(rb) + ro,
                               .log = vk_buffer_address(lb) + lo,
                               .bytes = vk_buffer_address(bb) + bo,
                               .nrec = g_ring.nver};
    rec_CmdBindPipeline(up, VK_PIPELINE_BIND_POINT_COMPUTE, g_ring.pipe);
    rec_CmdPushConstants(up, g_ring.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    rec_CmdDispatch(up, g_ring.nver < 65535 ? g_ring.nver : 65535, (g_ring.nver + 65534) / 65535, 1);
    g_ring.st.words_recs += g_ring.nver;
    g_ring.st.words_log += g_vk_ring_nlog;
}
void vk_cbv_ring_flush(VkCommandBuffer up) {
    /* the word log starts again: the words of the landings so far are in the mirror from the sync on */
    g_cbv.nlanded = 0;
    g_cbv.landed_over = 0;
    atomic_store_explicit(&g_cbv_landed_any, 0, memory_order_relaxed);
    compose_stage(); /* before the log starts again */
    if (!g_ring.nbank) {
        g_ring.nver = 0;
        g_vk_ring_nlog = 0;
        g_ring.nbytes = 0;
        return;
    }
    /* the work before (the mirror's first copies, earlier submissions' writes of the mirror) before the copies */
    ring_barrier(up, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR,
                 VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    ring_copy(up, g_ring.bank, g_ring.nbank, VK_ADDRESS_COPY_SPARSE_BIT_KHR); /* the mirror is sparse */
    if (g_ring.nver) {
        /* the words go over the banks' bytes: after them */
        ring_barrier(up, VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                     VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        words_put(up);
        /* before the draws of the frame's command buffer read the slots */
        ring_barrier(up, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
    } else {
        ring_barrier(up, VK_PIPELINE_STAGE_2_COPY_INDIRECT_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
    }
    g_ring.nbank = 0;
    g_ring.nver = 0;
    g_vk_ring_nlog = 0;
    g_ring.nbytes = 0;
}

void vk_cbv_init(void) {
    g_gpu_cb_land = cbv_land_before;
    g_gpu_cb_write = cbv_write;
    g_gpu_cb_read = cbv_read;
    pend_set_gain_watch(&g_cbv_pend, gain_pages, gain_va);
}

void vk_cbv_log(void) {
    vk_lock();
    const double P = 600.0;
    if (g_cbv.st.writes || g_cbv.st.fallback[CBV_FB_WAY]) {
        char lands[512], fb[512];
        int at = 0;
        for (int i = 0; i < VK_CBV_LAND_N && at < (int)sizeof lands - 64; i++)
            if (g_cbv.st.land[i])
                at += snprintf(lands + at, sizeof lands - (size_t)at, "%s %s %.1f (%.0f pages)", at ? "," : "",
                               k_land[i], (double)g_cbv.st.land[i] / P, (double)g_cbv.st.land_pages[i] / P);
        if (!at) snprintf(lands, sizeof lands, " none");
        at = 0;
        for (int i = 0; i < CBV_FB_N && at < (int)sizeof fb - 64; i++)
            if (g_cbv.st.fallback[i])
                at += snprintf(fb + at, sizeof fb - (size_t)at, "%s %s %.0f", at ? "," : "", k_fallback[i],
                               (double)g_cbv.st.fallback[i] / P);
        if (!at) snprintf(fb, sizeof fb, " none");
        /* the sites, as offsets from vk_cbv_log in this program (llvm-nm or llvm-addr2line name them) */
        char sites[1536];
        int sat = 0;
        for (u32 k = 0; k < CBV_SITES && sat < (int)sizeof sites - 96; k++) {
            u32 best = CBV_SITES;
            for (u32 i = 0; i < CBV_SITES; i++)
                if (g_cbv_site[i].n && (best == CBV_SITES || g_cbv_site[i].n > g_cbv_site[best].n)) best = i;
            if (best == CBV_SITES) break;
            uintptr_t f = (uintptr_t)g_cbv_site[best].at, b = 0;
            void (*const base)(void) = vk_cbv_log;
            memcpy(&b, &base, sizeof b);
            sat += snprintf(sites + sat, sizeof sites - (size_t)sat, "%s %s at vk_cbv_log%+lld %.1f (%.0f pages)",
                            sat ? "," : "", k_land[g_cbv_site[best].why], (long long)((intptr_t)f - (intptr_t)b),
                            (double)g_cbv_site[best].n / P, (double)g_cbv_site[best].pages / P);
            g_cbv_site[best].n = 0;
        }
        if (sat) LOG("vulkan: cb versions: landings a present by the code that asked:%s\n", sites);
        LOG("vulkan: cb versions: a present: %.0f writes kept (%.0f pages added), %.0f banks from a version (%.0f "
            "versions made, %.0f from the memo), %.0f CPU reads of constant words served; landings by cause:%s; "
            "writes to guest memory at once by cause:%s; 0 GPU copies and 0 trap landings (not in this form); %u "
            "entries now; %.0f runs that wrote the bytes there dropped (%.0f calls of only those)\n",
            (double)g_cbv.st.writes / P, (double)g_cbv.st.pages / P,
            (double)(g_cbv.st.versions + g_cbv.st.memo) / P, (double)g_cbv.st.versions / P,
            (double)g_cbv.st.memo / P, (double)g_cbv.st.reads / P, lands, fb, g_cbv.n, (double)g_cbv.st.equal / P,
            (double)g_cbv.st.equal_calls / P);
        LOG("vulkan: cb versions: mirror: a present: %.0f banks served over copied entries; %.0f copies recorded, "
            "%.0f regions, %.0f bytes; %.0f entries not copied as the mirror had no memory there\n",
            (double)g_cbv.st.mir_served / P, (double)g_cbv.st.mir_copies / P, (double)g_cbv.st.mir_regions / P,
            (double)g_cbv.st.mir_bytes / P, (double)g_cbv.st.mir_unbound / P);
        {
            char fb[512];
            int at = 0;
            for (int i = 0; i < VK_RING_FB_N && at < (int)sizeof fb - 64; i++)
                if (g_ring.st.fb[i])
                    at += snprintf(fb + at, sizeof fb - (size_t)at, "%s %s %.0f", at ? "," : "", k_ring_fb[i],
                                   (double)g_ring.st.fb[i] / P);
            if (!at) snprintf(fb, sizeof fb, " none");
            LOG("vulkan: cb versions: ring: a present: %.0f banks from the ring, %.0f bytes, %.1f copies, %.0f regions; "
                "%.0f versions with the word log's words put over them, from %.0f log entries; not from the ring by "
                "cause:%s\n",
                (double)g_ring.st.banks / P, (double)g_ring.st.bytes / P, (double)g_ring.st.copies / P,
                (double)g_ring.st.regions / P, (double)g_ring.st.words_recs / P, (double)g_ring.st.words_log / P, fb);
            static const char* const kinds[3] = {"CPU versions made", "versions from the memo", "ring versions"};
            char bp[384];
            int bat = 0;
            for (int k = 0; k < 3; k++)
                bat += snprintf(bp + bat, sizeof bp - (size_t)bat, "%s %s %.0f (%.3f ms, %.0f ns each)", k ? "," : "",
                                kinds[k], (double)g_ring.st.n[k] / P, (double)g_ring.st.ns[k] / P / 1e6,
                                g_ring.st.n[k] ? (double)g_ring.st.ns[k] / (double)g_ring.st.n[k] : 0.0);
            LOG("vulkan: cb versions: bank path: a present:%s\n", bp);
            g_ring.st = (typeof(g_ring.st)){0}; /* only the counts: the lists of the open submission stay */
        }
        if (g_settings.draw_state_check)
            LOG("vulkan: cb versions: check: %llu versions, %llu reads and %llu landings differed from guest memory\n",
                (unsigned long long)g_cbv.st.diff_version, (unsigned long long)g_cbv.st.diff_read,
                (unsigned long long)g_cbv.st.diff_land);
    }
    memset(g_cbv_site, 0, sizeof g_cbv_site);
    const u64 first = g_cbv.st.first_diff;
    memset(&g_cbv.st, 0, sizeof g_cbv.st);
    g_cbv.st.first_diff = first;
    vk_unlock();
}

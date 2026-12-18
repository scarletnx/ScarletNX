/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include <stdlib.h>
#include <stdatomic.h>
#include "common/utilities/bits.h"
#include "nx/gpu/vk/pending_pages.h"
#include "nx/gpu/vk/addr_gens.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/tracy.h"
#include "common/platform/thread.h" /* PMutex */

/* Changes take g_pend_lk as well as the vk_lock their callers hold: a thread without vk_lock (a change of guest memory
   that skips the renderer, vk_mem_pending) reads the tables with g_pend_lk held. Reentrant on its thread */
static PMutex g_pend_lk = PMUTEX_INIT;
static _Thread_local u32 t_pend_depth;
static _Thread_local const PendPages* t_pend_changing; /* pend_watch_table's */
void pend_lock(void) {
    if (!t_pend_depth++) pm_lock(&g_pend_lk);
}
void pend_unlock(void) {
    if (!--t_pend_depth) pm_unlock(&g_pend_lk);
}
int pend_lock_depth(void) { return (int)t_pend_depth; }

PendPages g_pend_any;
PendPages g_pend_blk = {.also = &g_pend_any};
/* the fields that a lookup with no lock reads (the texture memo of draws) while a change writes them
   under pend_lock: a table's total, its leaf pointers, and a leaf's pages and group bits. A leaf is published whole
   (release, zeroed by calloc), and the other fields are single words (relaxed). A change's own reads under the lock
   need neither */
#define PEND_LOAD(x)     atomic_load_explicit(&(x), memory_order_relaxed)
#define PEND_STORE(x, v) atomic_store_explicit(&(x), (v), memory_order_relaxed)
#define PEND_LEAF(x)     atomic_load_explicit(&(x), memory_order_acquire)
#define LEAF_PAGES  4096u
#define TABLE_PAGES ((u64)LEAF_PAGES << 16) /* the pages a table's leaves cover: 2^40 bytes, all of the GPU's */
/* A result that covers a whole group of 64 pages is counted once for the group (whole), not at each of its pages. A
   page's count is its own plus its group's. One game binds 16 MiB windows of storage, 4096 pages each, about 800 a
   present, each added to four tables and taken away again. Counted page by page that was a quarter of its GPU thread */
struct PendLeaf {
    u32 count[LEAF_PAGES];      /* the results covering each page, less those its group counts whole */
    _Atomic u64 group[LEAF_PAGES / 64]; /* one bit for each page with a count, its own or its group's */
    u64 own[LEAF_PAGES / 64];   /* one bit for each page with a count of its own */
    u32 whole[LEAF_PAGES / 64]; /* the results covering all 64 pages of each group */
    _Atomic u32 pages;          /* the leaf's pages with a count */
};
/* a group's whole count handed down to each of its pages, so that one of them can change alone */
static void group_down(PendLeaf* l, u32 g) {
    const u32 w = l->whole[g];
    if (!w) return;
    for (u32 k = 0; k < 64; k++) l->count[g * 64 + k] += w;
    l->whole[g] = 0;
    l->own[g] = ~0ull;
}
/* the tables that count guest pages, each listed when it first gains one, for pend_remap to redo their GPU pages; and
   gpu_page_check, which has pend_hit answer the old way too, translating the GPU range, and warn when only that way
   finds a result (-1 until read) */
static struct {
    PendPages* table[16]; /* uma.c's cross-check (draw_state_check=1) counts in one more */
    u32 n;
    _Atomic int check;
    void (*any_watch[2])(u64 first, u64 last); /* pend_set_any_watch's: uma.c's and the mirror's sync */
    /* pend_set_gain_watch's: the table whose own gains it does not hear of, and the watches of guest and GPU pages */
    PendPages* gain_own;
    void (*gain)(u64 first, u64 last);
    void (*gain_va)(u64 gva, u64 size);
} g_pending_pages = {{0}, 0, -1, {NULL}, NULL, NULL, NULL};
/* another table than the watch's own gains pages while the watch's own table holds some */
static int gain_heard(const PendPages* t, int delta) {
    return delta > 0 && g_pending_pages.gain && t != g_pending_pages.gain_own &&
           PEND_LOAD(g_pending_pages.gain_own->total);
}

/* page p's count, 0 when no leaf holds it */
static u32 leaf_count(_Atomic(PendLeaf*) const* leaf, u64 p) {
    const PendLeaf* l = PEND_LOAD(leaf[p / LEAF_PAGES]);
    return l ? l->count[p % LEAF_PAGES] + l->whole[p % LEAF_PAGES / 64] : 0;
}
/* page p's count becomes v, and the leaf's counts of pages with one follow */
static void leaf_set(_Atomic(PendLeaf*)* leaf, u64 p, u32 v) {
    PendLeaf* l = PEND_LOAD(leaf[p / LEAF_PAGES]);
    u32 i = (u32)(p % LEAF_PAGES), before;
    if (!l) {
        if (!v) return;
        if (!(l = calloc(1, sizeof *l))) fatal("vulkan: out of memory for pending result pages");
        atomic_store_explicit(&leaf[p / LEAF_PAGES], l, memory_order_release);
        static const char k_grown[] = "vk mem pending pages leaf made";
        SNX_MSG(k_grown, sizeof k_grown - 1);
    }
    group_down(l, i / 64);
    before = l->count[i];
    l->count[i] = v;
    if (!before != !v) {
        u64 bit = 1ull << (i & 63u);
        if (v)
            l->own[i / 64] |= bit;
        else
            l->own[i / 64] &= ~bit;
        PEND_STORE(l->group[i / 64], l->own[i / 64]);
        PEND_STORE(l->pages, (u32)((i64)PEND_LOAD(l->pages) + (v ? 1 : -1)));
    }
}
/* pages [first, last], below TABLE_PAGES, gain delta each: a leaf at a time. A whole group of 64 pages changes its
   whole count alone, and its bits follow from that count and the pages' own. A group that loses more than its whole
   count holds (a result added page by page, or through a mapping since changed) takes the rest from its pages. The
   pages at the range's ends change one by one */
static void leaves_add(_Atomic(PendLeaf*)* leaf, u64 first, u64 last, int delta) {
    if (!delta) return;
    for (u64 p = first; p <= last;) {
        const u64 li = p / LEAF_PAGES, end = li * LEAF_PAGES + LEAF_PAGES - 1, stop = last < end ? last : end;
        PendLeaf* l = PEND_LOAD(leaf[li]);
        if (!l) {
            if (!(l = calloc(1, sizeof *l))) fatal("vulkan: out of memory for pending result pages");
            atomic_store_explicit(&leaf[li], l, memory_order_release);
            static const char k_grown[] = "vk mem pending pages leaf made";
            SNX_MSG(k_grown, sizeof k_grown - 1);
        }
        i64 pages = 0;
        for (u32 i = (u32)(p % LEAF_PAGES), e = (u32)(stop % LEAF_PAGES); i <= e;) {
            const u32 g = i / 64;
            if (!(i & 63u) && i + 63u <= e) {
                const u64 was = PEND_LOAD(l->group[g]);
                u64 now = ~0ull;
                int d = 0; /* what the pages themselves lose */
                if (delta > 0)
                    l->whole[g] += (u32)delta;
                else if (l->whole[g] >= (u32)-delta)
                    l->whole[g] -= (u32)-delta;
                else {
                    d = delta + (int)l->whole[g];
                    l->whole[g] = 0;
                }
                if (d) {
                    u32* c = &l->count[i];
                    u64 zero = 0;
                    for (u32 k = 0; k < 64; k++) {
                        c[k] += (u32)d;
                        zero |= (u64)(c[k] == 0) << k;
                    }
                    l->own[g] = ~zero;
                }
                if (!l->whole[g]) now = l->own[g];
                PEND_STORE(l->group[g], now);
                pages += (i64)snx_popcount64(now) - (i64)snx_popcount64(was);
                i += 64;
                continue;
            }
            /* a page that loses more than it has of its own takes its group's whole count first */
            if (delta < 0 && l->whole[g] && l->count[i] < (u32)-delta) group_down(l, g);
            const u32 w = l->whole[g], before = l->count[i], v = (u32)((i64)before + delta);
            l->count[i] = v;
            if (!before != !v) l->own[g] ^= 1ull << (i & 63u);
            if (!(before + w) != !(v + w)) {
                PEND_STORE(l->group[g], PEND_LOAD(l->group[g]) ^ (1ull << (i & 63u)));
                pages += v + w ? 1 : -1;
            }
            i++;
        }
        PEND_STORE(l->pages, (u32)((i64)PEND_LOAD(l->pages) + pages));
        p = stop + 1;
    }
}
/* Whether a page of [first, last], below TABLE_PAGES, has a count. The bitmap answers each group with one load,
   including partial groups: a sparse group used to scan up to 64 individual counters merely to find no overlap.
   Counts still retain every reference; only transitions between zero and nonzero change a bit. */
static int leaves_hit(_Atomic(PendLeaf*) const* leaf, u64 first, u64 last) {
    if ((first >> 6) == (last >> 6)) {
        const PendLeaf* const l = PEND_LEAF(leaf[first >> 12]);
        if (!l || !PEND_LOAD(l->pages)) return 0;
        const u32 i = (u32)(first & (LEAF_PAGES - 1)), e = (u32)(last & (LEAF_PAGES - 1));
        const u64 mask = (~0ull << (i & 63u)) & (~0ull >> (63u - (e & 63u)));
        return (PEND_LOAD(l->group[i >> 6]) & mask) != 0;
    }
    for (u64 p = first; p <= last;) {
        u64 li = p / LEAF_PAGES, leaf_end = (li + 1) * LEAF_PAGES - 1, stop = last < leaf_end ? last : leaf_end;
        const PendLeaf* l = PEND_LEAF(leaf[li]);
        if (l && PEND_LOAD(l->pages))
            while (p <= stop) {
                u32 i = (u32)(p % LEAF_PAGES);
                u64 gstop = p + (63u - (i & 63u)) < stop ? p + (63u - (i & 63u)) : stop;
                u64 mask = (~0ull << (i & 63u)) & (~0ull >> (63u - (gstop & 63u)));
                if (PEND_LOAD(l->group[i / 64]) & mask) return 1;
                p = gstop + 1;
            }
        p = stop + 1;
    }
    return 0;
}
/* pages [first, last] of one table gain delta each: those past TABLE_PAGES in its overflow */
static void count_pages(PendPages* t, u64 first, u64 last, int delta) {
    PEND_STORE(t->total, PEND_LOAD(t->total) + (last - first + 1) * (u64)(i64)delta);
    if (last >= TABLE_PAGES) {
        atomic_store_explicit(&t->overflow,
                              atomic_load_explicit(&t->overflow, memory_order_relaxed) +
                                  (last - (first > TABLE_PAGES ? first : TABLE_PAGES) + 1) * (u64)(i64)delta,
                              memory_order_relaxed);
        if (first >= TABLE_PAGES) return;
        last = TABLE_PAGES - 1;
    }
    leaves_add(t->leaf, first, last, delta);
}
/* GPU pages that show guest pages a result gained or lost: they gain or lose it in its table and in the ones counting
   it as well */
typedef struct {
    PendPages* t;
    int delta;
    int any; /* g_pend_any counts it too: the GPU pages' generations move (addr_gens.h) */
} AliasAdd;
static void alias_add(void* ctx, u64 gva, u64 n) {
    const AliasAdd* a = ctx;
    for (PendPages* t = a->t; t; t = t->also) leaves_add(t->gpu, gva >> 12, (gva + n - 1) >> 12, a->delta);
    /* after the counts: a reader whose sum holds this bump finds the result at the GPU pages (pend_hit) */
    if (a->any) addr_gens_bump(ADDR_GENS_GPU, gva, n);
}
/* whether g_pend_any counts what t counts */
static int counts_any(const PendPages* t) {
    for (; t; t = t->also)
        if (t == &g_pend_any) return 1;
    return 0;
}
/* the guest pages [first, last] gain or lose a result, and so does every GPU page showing one of them: the aliases are
   found here, once for a result, so that pend_hit, asked far more often, needs no translation */
static int add_pages(void* table, u64 first, u64 last, int delta) {
    AliasAdd a;
    int any = 0;
    if (gain_heard(table, delta)) g_pending_pages.gain(first, last); /* before the counts change */
    for (PendPages* t = table; t; t = t->also) {
        count_pages(t, first, last, delta);
        any |= t == &g_pend_blk;
        if (!t->listed) {
            if (g_pending_pages.n == sizeof g_pending_pages.table / sizeof *g_pending_pages.table)
                fatal("vulkan: more tables of pending result pages than pend_remap has room for");
            g_pending_pages.table[g_pending_pages.n++] = t;
            t->listed = 1;
        }
    }
    t_pend_changing = table;
    for (u32 i = 0; any && delta && i < 2 && g_pending_pages.any_watch[i]; i++)
        g_pending_pages.any_watch[i](first, last);
    t_pend_changing = NULL;
    a.any = delta && counts_any(table);
    /* guest pages past the table: no GPU page shows them here, so every range's generation moves */
    if (a.any && last >= TABLE_PAGES) addr_gens_bump_all(ADDR_GENS_GPU);
    if (first >= TABLE_PAGES) return 0; /* the overflow answers for them */
    if (last >= TABLE_PAGES) last = TABLE_PAGES - 1;
    a.t = table;
    a.delta = delta;
    gmmu_aliases(first << 12, (last - first + 1) << 12, alias_add, &a);
    return 0;
}
/* calls fn for each run of guest pages behind [gva, gva + size), skipping unmapped GPU pages, until it returns nonzero */
static int each_run(u64 gva, u64 size, int (*fn)(void* t, u64 first, u64 last, int delta), void* t, int delta) {
    u64 a = gva, left = gva && size > 0 - gva ? 0 - gva : size; /* up to the top of the address space */
    while (left) {
        u64 cpu, n = gmmu_run(a, left, &cpu);
        if (!n) { /* an unmapped page: nothing of guest memory behind it */
            n = 0x1000 - (a & 0xFFF);
            if (n >= left) break;
        } else if (fn(t, cpu >> 12, (cpu + n - 1) >> 12, delta))
            return 1;
        a += n;
        left -= n;
    }
    return 0;
}
/* a result added counts in the table it is added to and in those counting it as well, up to one whose adds count its
   own alone (adds_alone): g_pend_any.adds unchanged is then no result of any kind added (tex_resolve and stage_set in
   render.c keep what they read while it is), but a write in place (uma.c) */
/* after the pages' counts change, with a release: a reader with no lock that loads the new adds (acquire) then sees
   those counts, and one that sees the old counts keeps the old adds, so its next lookup checks again (render.c's
   texture memo) */
static void count_add(PendPages* t, int delta) {
    if (delta <= 0) return;
    for (PendPages* u = t; u; u = u->also) {
        atomic_store_explicit(&u->adds, atomic_load_explicit(&u->adds, memory_order_relaxed) + 1, memory_order_release);
        if (u->adds_alone) return;
    }
}
void pend_add(PendPages* t, u64 gva, u64 size, int delta) {
    pend_lock();
    each_run(gva, size, add_pages, t, delta);
    count_add(t, delta);
    pend_unlock();
}
/* whether a guest page of [first, last] has a count: pend_hit's answer before the GPU pages, for gpu_page_check */
static int hit_pages(void* table, u64 first, u64 last, int delta) {
    const PendPages* t = table;
    (void)delta;
    if (first >= TABLE_PAGES) return 0;
    return leaves_hit(t->leaf, first, last < TABLE_PAGES ? last : TABLE_PAGES - 1);
}
/* the GPU pages of [gva, gva + size), up to the top of the address space, as the GMMU numbers them, dropping the bits
   past its 40 (nvdrv.c): one range, or two where they wrap. Returns how many */
static int gpu_ranges(u64 gva, u64 size, u64 r[4]) {
    u64 first = gva >> 12, last = (gva + size - 1 < gva ? ~0ull : gva + size - 1) >> 12;
    if (last - first >= TABLE_PAGES - 1) {
        r[0] = 0;
        r[1] = TABLE_PAGES - 1;
        return 1;
    }
    first &= TABLE_PAGES - 1;
    last &= TABLE_PAGES - 1;
    r[0] = first;
    r[1] = first <= last ? last : TABLE_PAGES - 1;
    r[2] = 0;
    r[3] = last;
    return first <= last ? 1 : 2;
}
/* read by threads with vk_lock and by threads with g_pend_lk, so atomic */
static int alias_check_on(void) {
    int check = atomic_load_explicit(&g_pending_pages.check, memory_order_relaxed);
    if (check < 0) {
        check = g_settings.gpu_page_check != 0;
        if (atomic_exchange_explicit(&g_pending_pages.check, check, memory_order_relaxed) < 0 && check)
            LOG("vulkan: gpu_page_check=1: pending results are checked through the GMMU too\n");
    }
    return check;
}
int pend_hit(const PendPages* t, u64 gva, u64 size) {
    u64 r[4];
    int n, i;
    if (!PEND_LOAD(t->total) || !size) return 0;
    if (atomic_load_explicit(&t->overflow, memory_order_relaxed)) return 1;
    for (i = 0, n = gpu_ranges(gva, size, r); i < n; i++)
        if (leaves_hit(t->gpu, r[2 * i], r[2 * i + 1])) return 1;
    if (alias_check_on() && each_run(gva, size, hit_pages, (void*)t, 0)) {
        WARN_LIMIT(16, "vulkan: a result is pending behind GPU range %llx+%llx, but not counted at its GPU pages\n",
                   (unsigned long long)gva, (unsigned long long)size);
        return 1;
    }
    return 0;
}
int pend_hit_guest(const PendPages* t, u64 a, u64 size) {
    if (!PEND_LOAD(t->total) || !size) return 0;
    if (atomic_load_explicit(&t->overflow, memory_order_relaxed)) return 1;
    u64 first = a >> 12, last = (a + size - 1 < a ? ~0ull : a + size - 1) >> 12;
    if (first >= TABLE_PAGES) return 0;
    return leaves_hit(t->leaf, first, last < TABLE_PAGES ? last : TABLE_PAGES - 1);
}
/* GPU pages from gva on show guest pages from cpu on now: each takes their count */
static void remap_piece(void* ctx, u64 gva, u64 cpu, u64 n) {
    PendPages* t = ctx;
    int gained = 0;
    for (u64 k = 0; k < n >> 12; k++) {
        u64 c = (cpu >> 12) + k;
        u32 v = c < TABLE_PAGES ? leaf_count(t->leaf, c) : 0;
        if (v) leaf_set(t->gpu, (gva >> 12) + k, v);
        gained |= v != 0;
    }
    /* a GPU page that shows a counted guest page now is one more that a lookup by GPU address meets: what kept a
       miss while adds stayed the same checks again */
    count_add(t, gained);
}
void pend_remap(u64 gva, u64 size) {
    u64 r[4];
    int n, i;
    if (!size) return;
    n = gpu_ranges(gva, size, r);
    pend_lock();
    for (u32 k = 0; k < g_pending_pages.n; k++) {
        PendPages* t = g_pending_pages.table[k];
        if (!PEND_LOAD(t->total)) continue; /* no guest page counted, so no GPU page either */
        for (i = 0; i < n; i++) {
            u64 first = r[2 * i], last = r[2 * i + 1];
            for (u64 p = first; p <= last; p++) { /* what the pages showed before is gone */
                const PendLeaf* l = PEND_LOAD(t->gpu[p / LEAF_PAGES]);
                if (!l || !PEND_LOAD(l->pages))
                    p |= LEAF_PAGES - 1;
                else
                    leaf_set(t->gpu, p, 0);
            }
            gmmu_pieces(first << 12, (last - first + 1) << 12, remap_piece, t);
        }
    }
    /* what the pages show changed, and their counts with it: after the counts, as alias_add bumps */
    for (i = 0; i < n; i++) addr_gens_bump(ADDR_GENS_GPU, r[2 * i] << 12, (r[2 * i + 1] - r[2 * i] + 1) << 12);
    pend_unlock();
}
void pend_add_pages(PendPages* t, u64 first, u64 last, int delta) {
    pend_lock();
    add_pages(t, first, last, delta);
    count_add(t, delta);
    pend_unlock();
}
void pend_add_va(PendPages* t, u64 gva, u64 size, int delta) {
    pend_lock();
    if (size && gain_heard(t, delta)) g_pending_pages.gain_va(gva, size);
    for (PendPages* u = t; size && u; u = u->also)
        count_pages(u, gva >> 12, (gva + size - 1 < gva ? ~0ull : gva + size - 1) >> 12, delta);
    count_add(t, delta);
    pend_unlock();
}
int pend_hit_va(const PendPages* t, u64 gva, u64 size) {
    u64 first = gva >> 12, last = (gva + size - 1 < gva ? ~0ull : gva + size - 1) >> 12;
    if (!PEND_LOAD(t->total)) return 0;
    if (atomic_load_explicit(&t->overflow, memory_order_relaxed)) return 1;
    return size && first < TABLE_PAGES && leaves_hit(t->leaf, first, last < TABLE_PAGES ? last : TABLE_PAGES - 1);
}
int pend_empty(const PendPages* t) { return !PEND_LOAD(t->total); }
u64 pend_guest_group(const PendPages* t, u64 g) {
    if (!PEND_LOAD(t->total)) return 0;
    if (atomic_load_explicit(&t->overflow, memory_order_relaxed)) return ~0ull;
    if (g >= TABLE_PAGES / 64) return 0;
    const PendLeaf* l = PEND_LEAF(t->leaf[g / (LEAF_PAGES / 64)]);
    return l && PEND_LOAD(l->pages) ? PEND_LOAD(l->group[g % (LEAF_PAGES / 64)]) : 0;
}
u64 pend_guest_group_beyond(const PendPages* t, const PendPages* than, u64 g) {
    u64 bits = pend_guest_group(t, g);
    if (!bits || !PEND_LOAD(than->total) || g >= TABLE_PAGES / 64) return bits;
    for (u64 m = bits; m; m &= m - 1) {
        const u32 k = (u32)snx_ctz64(m);
        if (leaf_count(t->leaf, g * 64 + k) <= leaf_count(than->leaf, g * 64 + k)) bits &= ~(1ull << k);
    }
    return bits;
}
const PendPages* pend_watch_table(void) { return t_pend_changing; }
void pend_set_any_watch(void (*fn)(u64 first, u64 last)) {
    for (u32 i = 0; i < 2; i++)
        if (!g_pending_pages.any_watch[i] || g_pending_pages.any_watch[i] == fn) {
            g_pending_pages.any_watch[i] = fn;
            return;
        }
    fatal("vulkan: more watches of pending result pages than pend_set_any_watch has room for");
}
void pend_set_gain_watch(PendPages* own, void (*gain)(u64 first, u64 last), void (*gain_va)(u64 gva, u64 size)) {
    g_pending_pages.gain_own = own;
    g_pending_pages.gain_va = gain_va;
    g_pending_pages.gain = gain;
}
int pend_hit_beyond(const PendPages* t, const PendPages* than, u64 first, u64 last) {
    if (!PEND_LOAD(t->total)) return 0;
    if (atomic_load_explicit(&t->overflow, memory_order_relaxed) || last >= TABLE_PAGES) return 1;
    for (u64 p = first; p <= last; p++)
        if (leaf_count(t->leaf, p) > leaf_count(than->leaf, p)) return 1;
    return 0;
}
int pend_hit_pages(const PendPages* t, u64 first, u64 last) {
    if (!PEND_LOAD(t->total)) return 0;
    if (atomic_load_explicit(&t->overflow, memory_order_relaxed)) return 1;
    return first < TABLE_PAGES && leaves_hit(t->leaf, first, last < TABLE_PAGES ? last : TABLE_PAGES - 1);
}

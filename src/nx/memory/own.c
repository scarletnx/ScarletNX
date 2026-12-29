/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The map of guest memory the GPU holds, and the traps over it (docs/layers/gpu/ownership.md; the trap model is Skyline's,
   read for its design). Entries are byte exact and never overlap; a host page with any owned byte on it is armed
   (plat_trap_arm), so every access to it, the guest's or the runtime's, waits while own_fault lands the entries on
   it through the pool's mirror, and the page is let go. Owned memory is always pool pages mapped at one address
   only (mem_own_prepare): a second mapping of them lands them first, so a fault has one entry to find.

   Locks: the producer's (the renderer's vk_lock), then the renderer's pend_lock, then mem.c's, then g_own.trap_lk, then
   g_own.lk, which is never held across landing, a resource's release or a wait for the GPU; the producer's lock is
   never taken under g_own.trap_lk or g_own.lk. A change of guest memory the renderer lets go on without its lock
   (GPU_MAPPING_GUEST_ONLY) has no entry on its pages, and none comes while it runs (own_begin's caller holds pend_lock
   too), so its own_drop and own_acquire find nothing to wait for. Before a landing takes the producer's lock it waits
   for the GPU's work on its entries with no lock held (OwnHooks' wait). A landing takes the producer's lock before it
   marks its entries, and holds it until they are let go and released: every thread that waits on g_own.cv for a mark
   (own_begin, own_drop, a landing) holds that lock too, so the mark is its own, never one of a thread that waits for
   the lock in turn. A landing in two steps (OwnHooks' land_start) lets go of the producer's lock while the GPU copies,
   with its entries marked. From then on it takes no lock of the producer's, so a holder that waits for its marks
   (own_begin, own_drop, another landing) sees them go. Its pages are noted (OwnState's inflight), and no owner or
   watch comes on them until it has let them go and released its resources (own_begin, own_watch): the producer's
   lock kept them away before. The
   landing runs with no lock of ours held, so a thread holding the kernel's lock may fault on
   owned memory, as long as no holder of the producer's lock waits for the kernel's (nvdrv.c's syncpt_add_quiet). One
   holding mem.c's lock may not: holders of the producer's lock wait for it (own_begin, every mapping change), so mem.c
   lands what it touches first (own_acquire). Nor may one holding the producer's lock, on an owned page (its landing
   needs the lock): own_fault ends the process with the address, as that is a bug in the runtime. Its fault on a page no
   entry is on any more goes on.

   A host with no pool (Windows: SNX_PLAT_TRAPS_IN_PLACE) has no mirror. Owned memory is the reservation's own pages,
   which nothing else maps (views are copies there), and a landing writes them in place: the GPU's bytes go to a staging
   copy while the pages stay trapped, then plat_trap_fill opens and fills them, and they are let go. Every entry on a
   page it opens lands with it (close_pages_nl), as a page opened with an entry left on it would show that entry's stale
   bytes. The CPU's bytes on a trapped page can't be read through a mirror either: an edge page's are copied when it is
   first armed (its shadow, which own_stage reads), and a page with none (bytes own_drop uncovered on a page that stays
   trapped) lands before own_stage reads it.

   A watch (own_watch) is an entry with no resource (res NULL): its pages are trapped, but it holds no bytes. A landing
   that finds watches on its pages asks the producer to publish its result there first (OwnHooks' resolve), with the
   producer's lock held and no mark taken. Then the watches left there go, and the owners the publish made land as any
   other. The thread that held the producer's lock before cannot wait for that publish: it drops the watches and reads
   the CPU's bytes, as it would with no watch. Their bytes are owed then (owe): the producer watches them again when
   that thread lets go of its lock (own_owed_take), so the next CPU access still asks it for its result. In place, a watch's
   pages each get a shadow when it arms them */
#include "common/utilities/bits.h"
#include "common/platform/time.h"
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "nx/memory/own.h"
#include "nx/memory/mem.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include "snx_settings.h"

OwnState g_own = {.lk = PMUTEX_INIT, .trap_lk = PMUTEX_INIT};
_Atomic u64 g_own_adds; /* own_adds */
/* this thread lets go of the producer's lock in a landing that goes on without it (land_pages, land_start) */
static _Thread_local int t_own_window;
#define OWN_REGION_SHIFT 16 /* the 64 KiB regions of g_own.region (OwnState.region) */
static void cover_nl(const Own* o, u32 d) {
    if (d == 1) /* pages the GPU owns now: own_gen moves (render.c's slots ask their own pages then) */
        atomic_store_explicit(&g_own.gen, atomic_load_explicit(&g_own.gen, memory_order_relaxed) + 1,
                              memory_order_release);
    if (!g_own.region || o->hi <= o->lo) return;
    for (u64 r = o->lo >> OWN_REGION_SHIFT, e = (o->hi - 1) >> OWN_REGION_SHIFT; r <= e && r < g_own.nregion; r++)
        atomic_fetch_add_explicit(&g_own.region[r], d, memory_order_release);
}
/* an entry's extent changed from was to now: the regions of now counted first, then those of was let go. region_owned
   reads the counts without g_own.lk, so a region that the entry stays on must never read 0 between the two (a fault
   there would take "nothing owned" and return with its page still trapped) */
static void recover_nl(const Own* was, const Own* now) {
    cover_nl(now, 1);
    cover_nl(was, (u32)-1);
}
/* whether an entry may be on [lo, hi): 0 only when none is */
static int region_owned(u64 lo, u64 hi) {
    if (!g_own.region) return 1;
    if (hi <= lo) return 0;
    for (u64 r = lo >> OWN_REGION_SHIFT, e = (hi - 1) >> OWN_REGION_SHIFT; r <= e; r++)
        if (r >= g_own.nregion || atomic_load_explicit(&g_own.region[r], memory_order_acquire)) return 1;
    return 0;
}

/* ---------------------------------------------------------------- in place (no mirror) */
/* the shadows (OwnState's shadow, own.h): the CPU's bytes of trapped pages where there is no mirror, by page */
#define SHADOW_LEAF (1u << OWN_SHADOW_LEAF_SHIFT)
static u32 page_shift(void) { return snx_ctz64(g_own.page); }
static u8* slot_bytes(u32 slot) { return g_own.slab + (size_t)slot * g_own.page; }
/* page's entry in the table (its slot + 1, 0 for none), made with its leaf when make is set: NULL where there is no
   leaf for it */
static u32* shadow_entry_nl(u64 page, int make) {
    const u64 pn = page >> page_shift(), l = pn >> OWN_SHADOW_LEAF_SHIFT;
    if (!g_own.shadow) {
        if (!make) return NULL;
        g_own.shadow_leaves = ((AS_SIZE >> page_shift()) + SHADOW_LEAF - 1) >> OWN_SHADOW_LEAF_SHIFT;
        g_own.shadow = (u32**)calloc((size_t)g_own.shadow_leaves, sizeof *g_own.shadow);
        g_own.shadow_n = (u32*)calloc((size_t)g_own.shadow_leaves, sizeof *g_own.shadow_n);
        if (!g_own.shadow || !g_own.shadow_n) fatal("Out of memory for the map of GPU-owned memory");
    }
    if (l >= g_own.shadow_leaves) {
        if (make) fatal("memory: a shadow for page %llx, past the address space", (unsigned long long)page);
        return NULL;
    }
    if (!g_own.shadow[l]) {
        if (!make) return NULL;
        if (!(g_own.shadow[l] = (u32*)calloc(SHADOW_LEAF, sizeof **g_own.shadow)))
            fatal("Out of memory for the map of GPU-owned memory");
    }
    return &g_own.shadow[l][pn & (SHADOW_LEAF - 1)];
}
static const u8* shadow_get_nl(u64 page) {
    const u32* e = shadow_entry_nl(page, 0);
    return e && *e ? slot_bytes(*e - 1) : NULL;
}
static u32 slot_take_nl(void) {
    if (g_own.nfree) return g_own.slot_free[--g_own.nfree];
    if (g_own.slot_top == g_own.nslot) {
        u32 cap = g_own.nslot ? g_own.nslot * 2 : 64;
        u8* slab = (u8*)realloc(g_own.slab, (size_t)cap * g_own.page);
        if (!slab) fatal("Out of memory for the map of GPU-owned memory");
        g_own.slab = slab;
        u32* free_list = (u32*)realloc(g_own.slot_free, sizeof *free_list * (size_t)cap);
        if (!free_list) fatal("Out of memory for the map of GPU-owned memory");
        g_own.slot_free = free_list;
        g_own.nslot = cap;
    }
    return g_own.slot_top++;
}
/* the n pages page[] (sorted, apart), with bytes[i * g_own.page] as page[i]'s, as their shadows: a page with one keeps it,
   from when it was first armed */
static void shadow_add_nl(const u64* page, const u8* bytes, u32 n) {
    for (u32 j = 0; j < n; j++) {
        u32* e = shadow_entry_nl(page[j], 1);
        if (*e) continue;
        const u32 slot = slot_take_nl();
        memcpy(slot_bytes(slot), bytes + (size_t)j * g_own.page, (size_t)g_own.page);
        *e = slot + 1;
        g_own.shadow_n[(page[j] >> page_shift()) >> OWN_SHADOW_LEAF_SHIFT]++;
        g_own.nshadow++;
    }
}
/* the pages [lo, hi) let go: their shadows go, and their slots are free. A leaf with none is skipped whole */
static void shadow_drop_nl(u64 lo, u64 hi) {
    const u32 sh = page_shift();
    for (u64 pn = (lo + g_own.page - 1) >> sh, end = (hi + g_own.page - 1) >> sh; g_own.nshadow && pn < end;) {
        const u64 l = pn >> OWN_SHADOW_LEAF_SHIFT;
        u64 stop = (l + 1) << OWN_SHADOW_LEAF_SHIFT;
        if (l >= g_own.shadow_leaves) break;
        if (stop > end) stop = end;
        for (u32* leaf = g_own.shadow_n[l] ? g_own.shadow[l] : NULL; leaf && pn < stop; pn++) {
            u32* e = &leaf[pn & (SHADOW_LEAF - 1)];
            if (!*e) continue;
            g_own.slot_free[g_own.nfree++] = *e - 1;
            *e = 0;
            g_own.nshadow--;
            if (!--g_own.shadow_n[l]) break;
        }
        pn = stop;
    }
    if (g_own.nshadow) return;
    free(g_own.slab); /* none left: the slab goes, as a burst of watches made it big */
    free(g_own.slot_free);
    g_own.slab = NULL;
    g_own.slot_free = NULL;
    g_own.nslot = g_own.slot_top = g_own.nfree = 0;
}
/* a Scratch buffer (own.h) of size bytes, kept for the next use up to keep bytes */
static u8* scratch_get(Scratch* s, u64 size, u64 keep) {
    int none = 0;
    if (size <= keep &&
        atomic_compare_exchange_strong_explicit(&s->busy, &none, 1, memory_order_acquire, memory_order_relaxed)) {
        if (size <= s->cap) return s->p;
        free(s->p);
        s->p = (u8*)malloc((size_t)size);
        s->cap = s->p ? size : 0;
        if (s->p) return s->p;
        atomic_store_explicit(&s->busy, 0, memory_order_release);
    }
    u8* p = (u8*)malloc((size_t)(size ? size : 1));
    if (!p) fatal("Out of memory for GPU-owned memory (%llu KiB)", (unsigned long long)(size >> 10));
    return p;
}
static void scratch_put(Scratch* s, u8* p) {
    if (p && p == s->p && atomic_load_explicit(&s->busy, memory_order_relaxed))
        atomic_store_explicit(&s->busy, 0, memory_order_release);
    else
        free(p);
}
#define STAGE_KEEP ((u64)64 << 20) /* g_own.stage's */
#define SNAP_KEEP  ((u64)8 << 20)  /* g_own.snap's */
#define HELD_KEEP  ((u64)1 << 20)  /* g_own.held's, a byte a page */
#define OWN_READY_NS 20000u          /* a wait for the GPU shorter than this found the result done (g_own.ready) */

/* ---------------------------------------------------------------- the entries, under g_own.lk */
/* the first entry ending after a */
static u32 first_after_nl(u64 a) {
    u32 lo = 0, hi = atomic_load_explicit(&g_own.nown, memory_order_relaxed);
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (g_own.ent[mid].hi <= a)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}
static void insert_nl(u32 i, const Own* o) {
    if (atomic_load_explicit(&g_own.nown, memory_order_relaxed) == g_own.capown) {
        u32 cap = g_own.capown ? g_own.capown * 2 : 64;
        Own* n = (Own*)realloc(g_own.ent, sizeof *n * (size_t)cap);
        if (!n) fatal("Out of memory for the map of GPU-owned memory");
        g_own.ent = n;
        g_own.capown = cap;
    }
    memmove(&g_own.ent[i + 1], &g_own.ent[i],
            sizeof *g_own.ent * (size_t)(atomic_load_explicit(&g_own.nown, memory_order_relaxed) - i));
    g_own.ent[i] = *o;
    cover_nl(o, 1);
    atomic_store_explicit(&g_own.nown, atomic_load_explicit(&g_own.nown, memory_order_relaxed) + 1,
                          memory_order_release);
    atomic_fetch_add_explicit(&g_own_adds, 1, memory_order_release);
}
static int page_owned_nl(u64 page) {
    u32 i = first_after_nl(page);
    return i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < page + g_own.page;
}
/* whether an entry overlapping [lo, hi) is being landed */
static int landing_nl(u64 lo, u64 hi) {
    u32 i;
    for (i = first_after_nl(lo); i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi;
         i++)
        if (g_own.ent[i].landing) return 1;
    return 0;
}
/* whether a landing that let go of the producer's lock is on a host page of [lo, hi) (OwnState's inflight) */
static int inflight_nl(u64 lo, u64 hi) {
    u64 plo = lo & ~(g_own.page - 1), phi = (hi + g_own.page - 1) & ~(g_own.page - 1);
    for (u32 i = 0; i < atomic_load_explicit(&g_own.ninflight, memory_order_relaxed); i++)
        if (g_own.inflight[i][0] < phi && plo < g_own.inflight[i][1]) return 1;
    return 0;
}
/* waits until no landing that let go of the producer's lock is on the host pages of [lo, hi). An owner or a watch waits
   before it reads the pages' CPU bytes (snap_pages): a landing that opens a page after that read leaves it armed with
   no copy of them. No new landing comes meanwhile, as the caller holds the producer's lock, which a landing takes
   first */
static void inflight_wait(u64 lo, u64 hi) {
    if (!atomic_load_explicit(&g_own.ninflight, memory_order_acquire)) return;
    pm_lock(&g_own.lk);
    while (inflight_nl(lo, hi)) pc_wait(&g_own.cv, &g_own.lk, -1);
    pm_unlock(&g_own.lk);
}

/* resources to release once g_own.lk is let go (release may take the producer's lock) */
typedef struct {
    void** res;
    u32 n, cap;
} ResList;
static void res_push(ResList* l, void* res) {
    if (!res) return; /* a watch's */
    if (l->n == l->cap) {
        u32 cap = l->cap ? l->cap * 2 : 8;
        void** r = (void**)realloc(l->res, sizeof *r * (size_t)cap);
        if (!r) fatal("Out of memory for the map of GPU-owned memory");
        l->res = r;
        l->cap = cap;
    }
    l->res[l->n++] = res;
}
static void res_release(ResList* l) {
    u32 i;
    for (i = 0; i < l->n; i++) g_own.hooks.release(l->res[i]);
    free(l->res);
}

static void own_bytes_plot_nl(void) { /* under g_own.lk */
    [[maybe_unused]] double bytes = 0;
    if (!snx_tracy_attached()) return;
    for (u32 i = 0; i < atomic_load_explicit(&g_own.nown, memory_order_relaxed); i++)
        bytes += (double)(g_own.ent[i].hi - g_own.ent[i].lo);
    SNX_PLOT("own bytes", bytes);
}

/* the bytes [lo, hi) owned by nobody any more: entries cut back or split, their resources to release in rel */
static void cut_nl(u64 lo, u64 hi, ResList* rel) {
    u32 i = first_after_nl(lo);
    while (i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi) {
        Own* o = &g_own.ent[i];
        if (o->lo < lo && o->hi > hi) { /* the middle goes: two entries */
            Own right = *o;
            right.res_off += hi - o->lo;
            right.pool += hi - o->lo;
            right.lo = hi;
            Own was = *o;
            if (right.res) g_own.hooks.retain(right.res);
            insert_nl(i + 1, &right); /* counts right's regions, and may move g_own.ent */
            o = &g_own.ent[i];
            o->hi = lo;
            recover_nl(&was, o);
            break; /* the range is cut whole: the loop would find the left part again */
        }
        if (o->lo < lo) { /* its end goes */
            Own was = *o;
            o->hi = lo;
            recover_nl(&was, o);
            i++;
        } else if (o->hi > hi) { /* its start goes */
            Own was = *o;
            o->res_off += hi - o->lo;
            o->pool += hi - o->lo;
            o->lo = hi;
            recover_nl(&was, o);
            break; /* the entry starts at hi now, so the range is cut whole */
        } else { /* all of it */
            /* Entries are sorted and apart, so all fully covered entries form one run. Move the suffix only once:
               dropping or replacing a range over many owners must not shift that suffix once for every owner. */
            u32 past = i;
            do {
                res_push(rel, g_own.ent[past].res);
                cover_nl(&g_own.ent[past], (u32)-1);
                past++;
            } while (past < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[past].lo < hi &&
                     g_own.ent[past].hi <= hi);
            memmove(&g_own.ent[i], &g_own.ent[past],
                    sizeof *g_own.ent * (size_t)(atomic_load_explicit(&g_own.nown, memory_order_relaxed) - past));
            atomic_store_explicit(&g_own.nown, atomic_load_explicit(&g_own.nown, memory_order_relaxed) - (past - i),
                                  memory_order_release);
        }
    }
    own_bytes_plot_nl();
}

/* own_begin's taking of [lo, hi) in one move: the entries over it go (their resources to release in rel), and the n
   entries nw (sorted by lo, apart, within [lo, hi)) take their place. cut_nl then one insert_nl per entry would move
   the suffix once for the cut and once for each insert, though a range re-owned with the same count ends where it
   began. Here it moves once, and not at all when n is the count it replaces */
static void own_replace(u64 lo, u64 hi, const Own* nw, u32 n, ResList* rel) {
    u32 i = first_after_nl(lo), past = i;
    while (past < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[past].lo < hi) past++;
    int left = i < past && g_own.ent[i].lo < lo;         /* the first sticks out below lo */
    int right = past > i && g_own.ent[past - 1].hi > hi; /* the last sticks out above hi */
    u32 from = i, to = past, added = n;
    Own up;                                          /* the upper part of an entry split by [lo, hi) */
    int split = left && right && i + 1 == past;      /* one entry spans [lo, hi) wholly */
    if (split) {
        Own* o = &g_own.ent[i];
        up = *o;
        up.res_off += hi - o->lo;
        up.pool += hi - o->lo;
        up.lo = hi;
        Own was = *o;
        o->hi = lo;
        cover_nl(&up, 1); /* before the whole entry's counts go: up's regions keep an owner throughout */
        recover_nl(&was, o);
        if (up.res) g_own.hooks.retain(up.res); /* the upper part keeps the resource beside the lower one */
        from = to = i + 1;      /* nothing removed: the new entries follow the lower part */
        added = n + 1;
    } else {
        if (left) {
            Own was = g_own.ent[i];
            g_own.ent[i].hi = lo;
            recover_nl(&was, &g_own.ent[i]);
            from = i + 1;
        }
        if (right) {
            Own* o = &g_own.ent[past - 1];
            Own was = *o;
            o->res_off += hi - o->lo;
            o->pool += hi - o->lo;
            o->lo = hi;
            recover_nl(&was, o);
            to = past - 1;
        }
    }
    u32 removed = to - from;
    u32 total = atomic_load_explicit(&g_own.nown, memory_order_relaxed) - removed + added;
    if (total > g_own.capown) {
        u32 cap = g_own.capown ? g_own.capown : 64;
        while (cap < total) cap *= 2;
        Own* grown = (Own*)realloc(g_own.ent, sizeof *grown * (size_t)cap);
        if (!grown) fatal("Out of memory for the map of GPU-owned memory");
        g_own.ent = grown;
        g_own.capown = cap;
    }
    /* the new entries' regions counted before the replaced ones' go, as recover_nl does for one entry */
    for (u32 k = 0; k < n; k++) cover_nl(&nw[k], 1);
    for (u32 k = from; k < to; k++) {
        res_push(rel, g_own.ent[k].res);
        cover_nl(&g_own.ent[k], (u32)-1);
    }
    /* one move for the net change (none when the count is replaced), then the new entries fill the gap */
    if (added != removed && atomic_load_explicit(&g_own.nown, memory_order_relaxed) > to)
        memmove(&g_own.ent[from + added], &g_own.ent[to],
                sizeof *g_own.ent * (size_t)(atomic_load_explicit(&g_own.nown, memory_order_relaxed) - to));
    atomic_store_explicit(&g_own.nown, atomic_load_explicit(&g_own.nown, memory_order_relaxed) - removed + added,
                          memory_order_release);
    if (added) atomic_fetch_add_explicit(&g_own_adds, 1, memory_order_release);
    for (u32 k = 0; k < n; k++) g_own.ent[from + k] = nw[k];
    if (split) g_own.ent[from + n] = up;
    own_bytes_plot_nl();
}

/* the host pages [lo, hi) (page aligned): those no entry is on any more let go, and trapped no more */
static void let_go(u64 lo, u64 hi) {
    u64 a = lo;
    pm_lock(&g_own.trap_lk);
    while (a < hi) {
        u64 run;
        int free_page;
        pm_lock(&g_own.lk);
        free_page = !page_owned_nl(a);
        pm_unlock(&g_own.lk);
        if (!free_page) {
            a += g_own.page;
            continue;
        }
        for (run = a + g_own.page; run < hi; run += g_own.page) {
            int owned;
            pm_lock(&g_own.lk);
            owned = page_owned_nl(run);
            pm_unlock(&g_own.lk);
            if (owned) break;
        }
        /* maps the pages (waking a thread waiting on one) before the trap goes, which would leave it waiting */
        plat_trap_continue(GP(a), run - a);
        plat_trap_disarm(GP(a), run - a);
        if (!g_own.mirror) shadow_drop_nl(a, run);
        a = run;
    }
    pm_unlock(&g_own.trap_lk);
}

/* whether an entry is on [lo, hi) */
static int owned_nl(u64 lo, u64 hi) {
    u32 i = first_after_nl(lo);
    return i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi;
}
static void producer_lock(void) {
    if (g_own.hooks.lock) g_own.hooks.lock();
}
static void producer_unlock(void) {
    if (g_own.hooks.unlock) g_own.hooks.unlock();
}

/* ---------------------------------------------------------------- watches (res NULL) */
/* the first entry at or after i that is a real owner, or the first that starts at or after end: the caller asks only
   for an owner before end. Without the bound, a lookup with no owner in its range walked over every watch after it to
   the next owner: with about 1,000 render targets watched, that walk took half of the GPU thread's time while one game
   loaded an area */
static u32 next_real_nl(u32 i, u64 end) {
    while (i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && !g_own.ent[i].res && g_own.ent[i].lo < end)
        i++;
    return i;
}
/* whether a watch is on [lo, hi) */
static int watched_nl(u64 lo, u64 hi) {
    for (u32 i = first_after_nl(lo);
         i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi; i++)
        if (!g_own.ent[i].res) return 1;
    return 0;
}
/* the bytes [a, b) of a watch over a GPU's buffer go, and its pages [lo, hi) open where no entry is left: what the
   producer's hook calls (OwnHooks' open). Cut before that, a fault on one of them would find no entry there and open it
   (own_fault), before the producer read its bytes */
typedef struct {
    u64 a, b, lo, hi;
} WatchGone;
static void watch_gone(void* ctx) {
    const WatchGone* w = (const WatchGone*)ctx;
    ResList rel = {0};
    pm_lock(&g_own.lk);
    cut_nl(w->a, w->b, &rel);
    pm_unlock(&g_own.lk);
    let_go(w->lo, w->hi);
    res_release(&rel);
}
/* the watches on [lo, hi) go, one at a time: whole when whole is set, else only their bytes in [lo, hi). Their pages
   open where no entry is left, now, or with keep the caller's landing's let_go opens them: the pages widen [*keep,
   keep[1]). In place, opening a page wakes every thread that waits in a trap, and one on a page the landing fills
   then can read it half written (plat_trap_fill). Never under a lock of own.c's. One over a GPU's buffer
   (own_watch_in_place) opens now, with keep too: no landing is on its pages */
static void unwatch(u64 lo, u64 hi, int whole, u64* keep) {
    for (u64 c = lo; c < hi;) {
        ResList rel = {0};
        pm_lock(&g_own.lk);
        u32 i = first_after_nl(c);
        while (i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi && g_own.ent[i].res)
            i++;
        if (i >= atomic_load_explicit(&g_own.nown, memory_order_relaxed) || g_own.ent[i].lo >= hi) {
            pm_unlock(&g_own.lk);
            return;
        }
        u64 a = g_own.ent[i].lo, b = g_own.ent[i].hi;
        const int in_place = g_own.ent[i].in_place;
        const u64 view = g_own.ent[i].pool - a; /* where the guest's byte 0 would be in an in place one's view */
        if (!whole) {
            if (a < c) a = c;
            if (b > hi) b = hi;
        }
        u64 plo = a & ~(g_own.page - 1), phi = (b + g_own.page - 1) & ~(g_own.page - 1);
        if (in_place && g_own.hooks.open) {
            WatchGone w = {a, b, plo, phi};
            pm_unlock(&g_own.lk);
            g_own.hooks.open(plo, phi, (const u8*)(uintptr_t)(view + plo), watch_gone, &w);
            c = b;
            continue;
        }
        cut_nl(a, b, &rel); /* the watch's bytes alone: no other entry is on them */
        pm_unlock(&g_own.lk);
        if (!keep)
            let_go(plo, phi);
        else {
            if (plo < keep[0]) keep[0] = plo;
            if (phi > keep[1]) keep[1] = phi;
        }
        res_release(&rel);
        c = b;
    }
}
/* [lo, hi) widened to the whole watches on it. A watch is an entry for each run of pool pages, and its pages come into
   the pool at different times (an owner's own_begin moves its own first): the watch entries that continue the ones on
   [lo, hi) are the same watch. Under g_own.lk */
static void watch_span_nl(u64* lo, u64* hi) {
    u32 i = first_after_nl(*lo), first = atomic_load_explicit(&g_own.nown, memory_order_relaxed), last = 0;
    for (; i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < *hi; i++)
        if (!g_own.ent[i].res) {
            if (first == atomic_load_explicit(&g_own.nown, memory_order_relaxed)) first = i;
            last = i;
        }
    if (first == atomic_load_explicit(&g_own.nown, memory_order_relaxed)) return;
    while (first && !g_own.ent[first - 1].res && g_own.ent[first - 1].hi == g_own.ent[first].lo) first--;
    while (last + 1 < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && !g_own.ent[last + 1].res &&
           g_own.ent[last + 1].lo == g_own.ent[last].hi)
        last++;
    if (g_own.ent[first].lo < *lo) *lo = g_own.ent[first].lo;
    if (g_own.ent[last].hi > *hi) *hi = g_own.ent[last].hi;
}
/* watched bytes [lo, hi) whose watch goes with no publish, by a thread that held the producer's lock before: the
   producer watches them again when that thread lets go of its lock (own_owed_take). A span that touches an owed one
   joins it. When the list is full, the last span grows to take it in: that watches more targets, never fewer */
static void owe(u64 lo, u64 hi) {
    pm_lock(&g_own.lk);
    u32 i = 0, n = atomic_load_explicit(&g_own.nowed, memory_order_relaxed);
    while (i < n && (g_own.owed[i][1] < lo || g_own.owed[i][0] > hi)) i++;
    if (i == n && n < OWN_OWED_MAX) {
        g_own.owed[n][0] = lo;
        g_own.owed[n][1] = hi;
        atomic_store_explicit(&g_own.nowed, n + 1, memory_order_release);
    } else {
        if (i == n) i = n - 1;
        if (lo < g_own.owed[i][0]) g_own.owed[i][0] = lo;
        if (hi > g_own.owed[i][1]) g_own.owed[i][1] = hi;
    }
    pm_unlock(&g_own.lk);
}
/* the watches on [lo, hi), found by a landing with the producer's lock held and no mark taken: the producer publishes
   its result over them, then every watch on them goes whole. A thread that held the producer's lock before (busy)
   cannot wait for a publish there: their bytes are owed instead. Their pages widen keep, which the landing lets go of
   when it is done (unwatch) */
static void watch_hit(u64 lo, u64 hi, int busy, u64* keep) {
    pm_lock(&g_own.lk);
    watch_span_nl(&lo, &hi);
    pm_unlock(&g_own.lk);
    if (g_own.hooks.resolve) {
        if (busy)
            owe(lo, hi);
        else
            g_own.hooks.resolve(lo, hi - lo);
    }
    unwatch(lo, hi, 1, keep);
}

/* In place (no mirror): every entry on the pages of the entries [*first, *first + *n) joins them, until no page they
   are on holds another, so the pages the landing opens hold no entry it leaves behind. 0 when one of those is being
   landed (by a thread without the producer's lock: a test's), to be waited for */
static int close_pages_nl(u32* first, u32* n) {
    for (;;) {
        u64 plo = g_own.ent[*first].lo & ~(g_own.page - 1), phi = (g_own.ent[*first + *n - 1].hi + g_own.page - 1) & ~(g_own.page - 1);
        u32 f = first_after_nl(plo), e = f, i;
        while (e < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[e].lo < phi) e++;
        for (i = f; i < e; i++)
            if ((i < *first || i >= *first + *n) && g_own.ent[i].landing) return 0;
        if (f == *first && e == *first + *n) return 1;
        *first = f;
        *n = e - f;
    }
}

/* every entry on the host pages [lo, hi) landed and let go, the pages with them, once. The producer's lock is taken
   only when entries are there (a fault with none, the trap thread's, never waits for it), before any is marked, then
   the entries are looked for again: they may have landed or changed while it waited. No owner can come while it is
   held (own_begin's callers hold it), so every page lands and is let go; an owner that publishes over them after the
   lock is let go stays until something touches its bytes, as any other */
static void land_pages(u64 lo, u64 hi, int by) {
    OwnRange* r;
    u8** dst;
    u8* mirror = g_own.mirror;
    u8* stage = NULL;
    u64 elo = lo, ehi = hi, writer = 0, total = 0, at;
    u32 i, first, n = 0;
    int any, real = 0;
    ResList rel = {0};
    u64 kept[2] = {~0ull, 0}; /* the pages of the watches it dropped, let go of at its end */
    /* A fault (own_fault) found an owner on its page under g_own.lk, and its thread waits until the page is let go:
       it looks under the lock alone. The region counts, read without the lock, only spare the runtime's own accesses
       a lock: a count read in the middle of another thread's change must not send a fault back with its page still
       trapped and nothing to let it go */
    const int fault = by == OWN_BY_READ || by == OWN_BY_WRITE;
    if (!fault && !region_owned(lo, hi)) return;
    /* asked before the producer's lock is taken: after it, every thread holds it */
    int busy = g_own.hooks.busy_tid && g_own.hooks.busy_tid() == plat_tid();
    pm_lock(&g_own.lk);
    any = owned_nl(lo, hi);
    for (i = first_after_nl(lo);
         any && i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi; i++) {
        if (!g_own.ent[i].res) continue; /* a watch: no GPU work of its own */
        real = 1;
        if (!g_own.hooks.writer) break;
        u64 w = g_own.hooks.writer(g_own.ent[i].res);
        if (w > writer) writer = w;
    }
    pm_unlock(&g_own.lk);
    if (!any) return;
    /* the GPU's work first, with no lock held: under the producer's lock, every thread that takes it waited too
       (in one game's menus a landing held it 7.9 s, waiting for a draw's pipeline, and the GPU thread and the
       game's memory thread with it). Once: an entry published again meanwhile lands under the lock, as before */
    if (real && g_own.hooks.wait) {
        u64 t0 = plat_ns();
        g_own.hooks.wait(writer);
        u64 waited = plat_ns() - t0;
        atomic_fetch_add_explicit(&g_own.wait_ns[by], waited, memory_order_relaxed);
        if (waited < OWN_READY_NS) atomic_fetch_add_explicit(&g_own.ready[by], 1, memory_order_relaxed);
        if (!fault && !region_owned(lo, hi)) return;
        pm_lock(&g_own.lk);
        any = owned_nl(lo, hi);
        pm_unlock(&g_own.lk);
        if (!any) return;
    }
    producer_lock();
    /* An owner's bytes can be older than what the producer holds for them (OwnHooks' refresh): the producer brings
       the owners here up to date first, once, before any mark, as it answers a watch. Not when this thread held
       its lock before: its own reads take what is pending from the producer */
    if (real && !busy && g_own.hooks.refresh) g_own.hooks.refresh(lo, hi - lo);
    if (g_own.hooks.claim) g_own.hooks.claim(lo, hi);
    pm_lock(&g_own.lk);
    for (;;) {
        while (landing_nl(lo, hi)) pc_wait(&g_own.cv, &g_own.lk, -1);
        /* watches first, before any mark: the producer's publish over them may wait for marks (own_begin) */
        if (watched_nl(lo, hi)) {
            pm_unlock(&g_own.lk);
            watch_hit(lo, hi, busy, kept);
            pm_lock(&g_own.lk);
            continue;
        }
        first = first_after_nl(lo);
        for (n = 0, i = first; i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi; i++)
            n++;
        if (!n) {
            pm_unlock(&g_own.lk);
            if (kept[1]) let_go(kept[0], kept[1]);
            producer_unlock();
            return;
        }
        /* what one publish made lands whole (it is split by the pool's runs): the entries beside these that continue
           them, of the same resource, are landed with them: one wait for the GPU rather than one a piece */
        while (first && g_own.ent[first - 1].res == g_own.ent[first].res && g_own.ent[first - 1].hi == g_own.ent[first].lo &&
               !g_own.ent[first - 1].landing)
            first--, n++;
        while (first + n < atomic_load_explicit(&g_own.nown, memory_order_relaxed) &&
               g_own.ent[first + n].res == g_own.ent[first + n - 1].res &&
               g_own.ent[first + n].lo == g_own.ent[first + n - 1].hi && !g_own.ent[first + n].landing)
            n++;
        /* no mirror (Windows): every entry on the pages being opened lands with them */
        if (mirror) break;
        if (close_pages_nl(&first, &n)) {
            /* a watch among them, on a page that an owner here shares: answered as one on [lo, hi) */
            u32 w = first;
            while (w < first + n && g_own.ent[w].res) w++;
            if (w == first + n) break;
            u64 wlo = g_own.ent[w].lo & ~(g_own.page - 1), whi = (g_own.ent[w].hi + g_own.page - 1) & ~(g_own.page - 1);
            pm_unlock(&g_own.lk);
            watch_hit(wlo, whi, busy, kept);
            pm_lock(&g_own.lk);
            continue;
        }
        pc_wait(&g_own.cv, &g_own.lk, -1);
    }
    r = (OwnRange*)malloc(sizeof *r * n);
    dst = (u8**)malloc(sizeof *dst * n);
    if (!r || !dst) fatal("Out of memory landing GPU-owned memory");
    for (i = 0; i < n; i++) total += g_own.ent[first + i].hi - g_own.ent[first + i].lo;
    /* in place: the GPU's bytes wait there while the pages stay trapped */
    if (!mirror) stage = scratch_get(&g_own.stage, total, STAGE_KEEP);
    for (i = 0, at = 0; i < n; i++) {
        Own* o = &g_own.ent[first + i];
        o->landing = 1;
        r[i].addr = o->lo;
        r[i].size = o->hi - o->lo;
        r[i].res = o->res;
        r[i].res_off = o->res_off;
        dst[i] = mirror ? mirror + o->pool : stage + at;
        at += r[i].size;
        if (o->lo < elo) elo = o->lo;
        if (o->hi > ehi) ehi = o->hi;
    }
    /* The GPU's copy with the producer's lock let go (OwnHooks' land_start): a draw or a dispatch then goes on while
       the GPU copies, and does not wait for the copy. Only a thread that did not hold that lock before can let go of
       it, and only while there is room to note its pages. Until this landing is done, no owner or watch comes on its
       pages (own_begin, own_watch): the producer's lock kept them away before */
    u64 plo = elo & ~(g_own.page - 1), phi = (ehi + g_own.page - 1) & ~(g_own.page - 1);
    int two = !busy && g_own.hooks.land_start && g_own.hooks.land_end &&
              atomic_load_explicit(&g_own.ninflight, memory_order_relaxed) < OWN_INFLIGHT_MAX,
        let = 0;
    if (two) {
        g_own.inflight[atomic_load_explicit(&g_own.ninflight, memory_order_relaxed)][0] = plo;
        g_own.inflight[atomic_load_explicit(&g_own.ninflight, memory_order_relaxed)][1] = phi;
        atomic_store_explicit(&g_own.ninflight, atomic_load_explicit(&g_own.ninflight, memory_order_relaxed) + 1,
                              memory_order_release);
    }
    pm_unlock(&g_own.lk);
    atomic_fetch_add_explicit(&g_own.land_bytes, total, memory_order_relaxed);
    SNX_ZONE_TV(z_land, "own land", total, "%u ranges", n);
    atomic_fetch_add_explicit(&g_own.by_bytes[by], total, memory_order_relaxed);
    u64 t_copy = plat_ns();
    if (two) {
        /* With no handle, land_start landed the bytes itself (an early copy had them, or a landing too big for one
           copy): they are in dst, as they are after land_end. The rest goes on without the lock as well, the pages
           kept from owners and watches by the inflight entry. Held to the end, the lock kept the trap fill from every
           draw: on Windows it opens and writes a page at a time, and one game's draws waited 0.8 ms a present */
        void* handle = g_own.hooks.land_start(r, dst, n, by);
        t_own_window = 1;
        producer_unlock();
        t_own_window = 0;
        let = 1;
        if (handle) g_own.hooks.land_end(handle);
    } else
        g_own.hooks.land(r, dst, n, by);
    u64 t_fill = plat_ns();
    atomic_fetch_add_explicit(&g_own.copy_ns[by], t_fill - t_copy, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_own.lands, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_own.lands_by[by], 1, memory_order_relaxed);
    if (!mirror) {
        for (i = 0; i < n; i++)
            if (plat_trap_fill(GP(r[i].addr), dst[i], r[i].size))
                fatal("Could not land GPU-owned memory at %llx (%llu bytes)", (unsigned long long)r[i].addr,
                      (unsigned long long)r[i].size);
        atomic_fetch_add_explicit(&g_own.fill_ns[by], plat_ns() - t_fill, memory_order_relaxed);
    }
    SNX_ZONE_END(z_land);
    /* the landed pages through the mirror, still trapped: no thread can write them before let_go below. An entry is
       a run of pool pages, so its pages lie in the mirror as they do in guest memory, the edges' CPU bytes too.
       Without a mirror, the pages that plat_trap_fill filled */
    if (g_own.hooks.landed)
        for (i = 0; i < n; i++) {
            u64 plo = r[i].addr & ~(g_own.page - 1), phi = (r[i].addr + r[i].size + g_own.page - 1) & ~(g_own.page - 1);
            g_own.hooks.landed(plo, phi - plo, mirror ? dst[i] - (r[i].addr - plo) : GP(plo));
        }
    pm_lock(&g_own.lk);
    /* The snapshot is a consecutive run of entries, and the producer's lock prevents another owner coming between
       them while they land. Remove the run at once, including empty gaps, instead of moving the suffix n times. */
    cut_nl(r[0].addr, r[n - 1].addr + r[n - 1].size, &rel);
    pc_broadcast(&g_own.cv);
    pm_unlock(&g_own.lk);
    free(r);
    free(dst);
    scratch_put(&g_own.stage, stage);
    /* the pages go before the resources: no page is left armed with no entry on it past this landing (own_stage
       reads such a page directly) */
    let_go(plo, phi);
    if (kept[1]) let_go(kept[0], kept[1]);
    /* and the resources before its pages take owners again: the producer's lock kept them away until the release
       before. A thread whose own_begin waited for this landing (inflight_wait) then sees the release too: it is
       ordered before the inflight entry goes, under g_own.lk and with the release store of ninflight */
    res_release(&rel);
    if (two) { /* its pages take owners and watches again */
        pm_lock(&g_own.lk);
        for (i = 0; i < atomic_load_explicit(&g_own.ninflight, memory_order_relaxed); i++)
            if (g_own.inflight[i][0] == plo && g_own.inflight[i][1] == phi) {
                g_own.inflight[i][0] =
                    g_own.inflight[atomic_load_explicit(&g_own.ninflight, memory_order_relaxed) - 1][0];
                g_own.inflight[i][1] =
                    g_own.inflight[atomic_load_explicit(&g_own.ninflight, memory_order_relaxed) - 1][1];
                atomic_store_explicit(&g_own.ninflight,
                                      atomic_load_explicit(&g_own.ninflight, memory_order_relaxed) - 1,
                                      memory_order_release);
                break;
            }
        pc_broadcast(&g_own.cv);
        pm_unlock(&g_own.lk);
    }
    if (!let) producer_unlock();
}

/* ---------------------------------------------------------------- traps */
static void report_owned_fault(u64 a, int write, u32 tid, int fault_state) {
    Own owners[16];
    u64 page = a & ~(g_own.page - 1);
    u32 i, n = 0, total = 0;
    atomic_fetch_add_explicit(&g_own.faults, 1, memory_order_relaxed);
    /* Snapshot metadata only: no guest reads, renderer lock, or logging under the map lock. */
    pm_lock(&g_own.lk);
    for (i = first_after_nl(page);
         i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < page + g_own.page; i++) {
        if (n < sizeof owners / sizeof *owners) owners[n++] = g_own.ent[i];
        total++;
    }
    pm_unlock(&g_own.lk);
    log_crash_mode();
    WARN("ownership-fault: thread=%u renderer-holder=%u access=%s guest-page=%llx page-size=%llu "
         "host-page=%p wait=%s\n",
         tid, tid, write ? "write" : "read", (unsigned long long)page, (unsigned long long)g_own.page, (void*)GP(page),
         fault_state == 1 ? "confirmed" : "unknown");
    for (i = 0; i < n; i++) {
        const Own* o = &owners[i];
        WARN("ownership-fault: owner guest=[%llx,%llx) pool=%llx resource=%p resource-offset=%llx landing=%d\n",
             (unsigned long long)o->lo, (unsigned long long)o->hi, (unsigned long long)o->pool, o->res,
             (unsigned long long)o->res_off, o->landing);
    }
    if (total > n) WARN("ownership-fault: %u additional owners omitted\n", total - n);
    plat_dump_fault_thread(tid);
}

static void own_fault(u8* p, int write, u32 tid) {
    u64 a, page;
    int owned;
    if (p < g_mem || (u64)(p - g_mem) >= AS_SIZE) { /* not the guest's memory: nothing of ours, let it go */
        plat_trap_continue(p, g_own.page);
        return;
    }
    a = GA(p);
    page = a & ~(g_own.page - 1);
    /* A page no entry is on goes on: landed meanwhile (the message is late), or cut and not let go yet. Checked and
       let go under g_own.trap_lk, so an owner can't arm it between the two: own_begin arms under it */
    pm_lock(&g_own.trap_lk);
    pm_lock(&g_own.lk);
    owned = page_owned_nl(page);
    pm_unlock(&g_own.lk);
    if (!owned) {
        plat_trap_continue(p, g_own.page);
        if (!g_own.mirror) shadow_drop_nl(page, page + g_own.page);
    }
    pm_unlock(&g_own.trap_lk);
    if (!owned) return;
    /* An owned page faulted by the producer's lock holder: nothing can land it while that thread waits here. The holder
       is asked now, not when it faulted: a late message's thread may have taken the lock since, and republished the
       page, so it ends the process only when that thread is waiting in a fault (or it can't be told); otherwise the
       landing waits for the lock as any other */
    if (tid && g_own.hooks.busy_tid && tid == g_own.hooks.busy_tid()) {
        int fault_state = plat_thread_in_fault(tid);
        if (fault_state != 0) {
            /* only watches there: they go, and the thread reads the CPU's bytes, as with no watch. The page is owed:
               the holder watches the targets over it again when it lets go of its lock (own_watch) */
            pm_lock(&g_own.lk);
            u32 i = next_real_nl(first_after_nl(page), page + g_own.page);
            int real =
                i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < page + g_own.page;
            pm_unlock(&g_own.lk);
            if (!real) {
                if (g_own.hooks.resolve) owe(page, page + g_own.page);
                unwatch(page, page + g_own.page, 1, NULL);
                return;
            }
            report_owned_fault(a, write, tid, fault_state);
            fatal("Thread %u touched GPU-owned guest memory at %llx while it held the renderer: the runtime must call "
                  "own_acquire first",
                  tid, (unsigned long long)a);
        }
    }
    /* never under g_own.trap_lk: the landing takes the producer's lock. Its let_go wakes the faulting thread, which may
       publish over the page again before this returns: that owner lands when an access faults on it, not here (a VIC
       job's picture, written over the one just read, stays on the GPU for the display) */
    atomic_fetch_add_explicit(&g_own.faults, 1, memory_order_relaxed);
    land_pages(page, page + g_own.page, write ? OWN_BY_WRITE : OWN_BY_READ);
}

int own_init(const OwnHooks* h) {
    g_own.hooks = *h;
    g_own.page = plat_vm_page();
    pc_init(&g_own.cv);
    /* memory_traps=2: as a host without traps (macOS, FreeBSD), to measure and test that path here. Without a mirror
       only a host whose traps land in place traps (Windows) */
    g_own.mirror = plat_alias_mirror();
    if (g_settings.memory_traps == 2 || (!g_own.mirror && !SNX_PLAT_TRAPS_IN_PLACE) || plat_trap_init(own_fault)) {
        LOG("memory: no traps (%s): GPU engines land their results in guest memory at their fence\n",
            g_settings.memory_traps == 2   ? "memory_traps=2"
            : g_settings.memory_traps == 1 ? "memory_traps=1, page protection, has none on this host"
                                           : "none on this host");
        g_own.mirror = NULL;
        return -1;
    }
    g_own.traps = 1;
    g_own.nregion = (AS_SIZE + (1ull << OWN_REGION_SHIFT) - 1) >> OWN_REGION_SHIFT;
    g_own.region = (_Atomic u32*)calloc((size_t)g_own.nregion, sizeof *g_own.region);
    LOG("memory: GPU engines keep their results, guest memory is trapped until the CPU needs it%s\n",
        g_own.mirror ? "" : " (page protection and an exception handler, landing in place)");
    return 0;
}

/* In place: the pages of [lo, hi) that no entry arms yet (so readable), appended to page[] from *n on, with page[i]'s
   bytes at bytes + i * g_own.page. Read without faulting: the caller holds the producer's lock, which a landing the trap's
   thread may be in needs. Each run of such pages is one read. A page that can't be read was armed since (by an
   own_begin with no producer's lock: a test's) and keeps what it has */
static void snap_pages(u64 lo, u64 hi, u64* page, u8* bytes, u32* n) {
    u32 from = *n, w = from;
    pm_lock(&g_own.lk);
    for (u64 p = lo; p < hi; p += g_own.page)
        if (!page_owned_nl(p)) page[(*n)++] = p;
    pm_unlock(&g_own.lk);
    for (u32 i = from; i < *n;) {
        u32 e = i + 1;
        while (e < *n && page[e] == page[e - 1] + g_own.page) e++;
        if (!plat_vm_read(GP(page[i]), bytes + (size_t)w * g_own.page, (u64)(e - i) * g_own.page))
            for (u32 k = i; k < e; k++) page[w++] = page[k];
        else /* one of them armed meanwhile: page by page, the readable ones */
            for (u32 k = i; k < e; k++)
                if (!plat_vm_read(GP(page[k]), bytes + (size_t)w * g_own.page, g_own.page)) page[w++] = page[k];
        i = e;
    }
    *n = w;
}

/* which host pages of [lo, hi) an entry is on, a byte each, into held: taken under the same hold of g_own.lk as the
   caller's own entries go in */
static void held_pages_nl(u64 lo, u64 hi, u8* held) {
    for (u64 k = 0, p = lo; p < hi; p += g_own.page, k++) held[k] = (u8)page_owned_nl(p);
}
/* arms the pages of [lo, hi) no entry was on before the caller's (held, held_pages_nl): one an entry was on is armed,
   and stays so. Arming it again lets it go first, as userfaultfd unregisters a range before it registers it, and a
   thread that touches it between the two maps it with the bytes it had, the GPU's not landed. Under g_own.trap_lk */
static int arm_new(u64 lo, u64 hi, const u8* held) {
    u64 n = (hi - lo) / g_own.page;
    for (u64 k = 0; k < n;) {
        u64 e = k;
        if (held[k]) {
            k++;
            continue;
        }
        while (e < n && !held[e]) e++;
        if (plat_trap_arm(GP(lo + k * g_own.page), (e - k) * g_own.page)) return -1;
        k = e;
    }
    return 0;
}

/* The runs of pool pages of [lo, hi) (mem_own_prepare), in buf when there are no more than cap of them, else in
   memory of their own, which own_runs_free lets go of. NULL when the range can't be owned. A range of more runs than
   buf holds is owned as one of fewer: it used to land at once instead, its owner's whole range (one game's 2.4 MiB of
   63 to 83 runs, once a present, under vk_lock) */
static MemPoolRun* own_runs(u64 lo, u64 hi, MemPoolRun* buf, u32 cap, u32* n) {
    if (!mem_own_prepare(lo, hi - lo, buf, cap, n)) return buf;
    if (*n <= cap) return NULL; /* refused for another reason than room */
    u32 want = *n;
    MemPoolRun* runs = (MemPoolRun*)malloc(sizeof *runs * want);
    if (!runs) fatal("Out of memory owning GPU results");
    /* the caller holds the renderer's lock, as host memory changes do: the runs are the ones counted */
    if (mem_own_prepare(lo, hi - lo, runs, want, n)) {
        free(runs);
        return NULL;
    }
    return runs;
}
static void own_runs_free(MemPoolRun* runs, const MemPoolRun* buf) {
    if (runs != buf) free(runs);
}

int own_begin(u64 addr, u64 size, void* res, u64 res_off) {
    u64 lo = addr & ~(g_own.page - 1), hi, end = addr + size, edge[2];
    MemPoolRun buf[16];
    ResList rel = {0};
    u8* snap = NULL;
    u32 i, n, nedge = 0;
    if (!g_own.traps || !size || addr >= AS_SIZE || size > AS_SIZE - addr) return -1;
    hi = (end + g_own.page - 1) & ~(g_own.page - 1);
    inflight_wait(lo, hi);
    /* the pages in the pool, mapped here only (the caller holds the renderer's lock, as host memory changes do) */
    atomic_fetch_add_explicit(&g_own.begins, 1, memory_order_relaxed);
    MemPoolRun* runs = own_runs(lo, hi, buf, sizeof buf / sizeof *buf, &n);
    if (!runs) {
        atomic_fetch_add_explicit(&g_own.refused, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_own.refused_bytes, hi - lo, memory_order_relaxed);
        return -1;
    }
    if (runs != buf) atomic_fetch_add_explicit(&g_own.many_runs, 1, memory_order_relaxed);
    /* in place: an edge page with CPU bytes on it, armed by no owner yet (so readable), keeps a copy of them for
       own_stage. One armed already has its copy from then, or none to keep (the older owners' bytes are the GPU's) */
    if (!g_own.mirror) {
        u64 last = hi - g_own.page;
        int first_edge = addr > lo || (last == lo && end < hi), last_edge = last != lo && end < hi;
        if (first_edge || last_edge) snap = scratch_get(&g_own.snap, 2 * g_own.page, SNAP_KEEP);
        if (first_edge) snap_pages(lo, lo + g_own.page, edge, snap, &nedge);
        if (last_edge) snap_pages(last, hi, edge, snap, &nedge);
    }
    pm_lock(&g_own.lk);
    while (landing_nl(addr, end) || inflight_nl(lo, hi)) pc_wait(&g_own.cv, &g_own.lk, -1);
    u8* held = scratch_get(&g_own.held, (hi - lo) / g_own.page, HELD_KEEP);
    held_pages_nl(lo, hi, held);
    /* an entry a run of pool pages, so each has one place in the mirror */
    Own nw_buf[sizeof buf / sizeof *buf];
    Own* nw = n <= sizeof nw_buf / sizeof *nw_buf ? nw_buf : (Own*)malloc(sizeof *nw * n);
    if (!nw) fatal("Out of memory owning GPU results");
    for (i = 0; i < n; i++) {
        u64 elo = runs[i].addr > addr ? runs[i].addr : addr;
        u64 ehi = runs[i].addr + runs[i].size < end ? runs[i].addr + runs[i].size : end;
        nw[i] = (Own){.lo = elo,
                      .hi = ehi,
                      .pool = runs[i].pool + (elo - runs[i].addr),
                      .res = res,
                      .res_off = res_off + (elo - addr),
                      .landing = 0};
        g_own.hooks.retain(res);
    }
    own_replace(addr, end, nw, n, &rel);
    pm_unlock(&g_own.lk);
    if (nw != nw_buf) free(nw);
    own_runs_free(runs, buf);
    res_release(&rel);
    /* the pages trapped from now on: the CPU's bytes on them stay in the pool, the owned ones are stale there */
    pm_lock(&g_own.trap_lk);
    if (nedge) shadow_add_nl(edge, snap, nedge);
    if (arm_new(lo, hi, held)) fatal("Could not trap guest memory at %llx", (unsigned long long)lo);
    pm_unlock(&g_own.trap_lk);
    scratch_put(&g_own.held, held);
    if (snap) scratch_put(&g_own.snap, snap);
    return 0;
}

u64 own_adds(void) { return atomic_load_explicit(&g_own_adds, memory_order_acquire); }
static u32 own_collect_nl(u64 addr, u64 end, u32 f, u32 nown, OwnRange* out, u32 max) {
    u32 n = 0;
    for (u32 i = f; i < nown && g_own.ent[i].lo < end; i++) {
        const Own* const o = &g_own.ent[i];
        if (!o->res || o->hi <= addr) continue;
        if (n < max) {
            const u64 olo = o->lo > addr ? o->lo : addr, ohi = o->hi < end ? o->hi : end;
            out[n].addr = olo;
            out[n].size = ohi - olo;
            out[n].res = o->res;
            out[n].res_off = o->res_off + (olo - o->lo);
        }
        n++;
    }
    return n;
}
u32 own_lookup(u64 addr, u64 size, OwnRange* out, u32 max) {
    u64 end = addr + size;
    if (!own_any() || !region_owned(addr, end)) return 0;
    pm_lock(&g_own.lk);
    const u32 nown = atomic_load_explicit(&g_own.nown, memory_order_relaxed);
    const u32 n = own_collect_nl(addr, end, first_after_nl(addr), nown, out, max);
    pm_unlock(&g_own.lk);
    return n;
}

/* the CPU's bytes of [a, end) of a watch over a GPU buffer's pages (own_watch_in_place), which are no pool pages: read
   through the buffer's view, into a buffer of this thread's first, as dst can be guest memory and mem.c's lock is held
   for the read. 1, or 0 when they aren't such pages */
static int ext_stage(u64 a, u64 end, u8* dst) {
    for (u64 at = a; at < end;) {
        u8 part[1024];
        const u64 n = end - at < sizeof part ? end - at : sizeof part;
        if (mem_ext_read(at, part, n)) return 0;
        memcpy(dst + (at - a), part, (size_t)n);
        at += n;
    }
    return 1;
}
/* the CPU's bytes of [a, b) into dst at a - addr: each run of pages entries are on through the mirror (their CPU bytes
   are in the pool), a block's pool memory at a time, and each run of pages no entry is on as it is, with one look under
   the lock for each run. A page landed meanwhile reads the same through either. A look for each page, in a range of 16
   MiB with two small owners that one game's draws bound whole, was most of the renderer thread's locks (17 million in
   a minute); a watch over a whole render target staged page by page was, with a look at the pool for each page, the
   largest part of another game's renderer thread */
static void stage_cpu(u64 addr, u64 a, u64 b, u8* dst, const u8* mirror) {
    while (a < b) {
        u64 page = a & ~(g_own.page - 1), end = page + g_own.page, off;
        int owned;
        pm_lock(&g_own.lk);
        atomic_fetch_add_explicit(&g_own.stage_looks, 1, memory_order_relaxed);
        const u32 n = atomic_load_explicit(&g_own.nown, memory_order_relaxed);
        u32 i = first_after_nl(page);
        owned = i < n && g_own.ent[i].lo < end;
        /* none: no entry before the page of the next one, which starts past this page */
        if (!owned) end = i < n ? g_own.ent[i].lo & ~(g_own.page - 1) : b;
        /* through the mirror: every page of the entries that each start before the pages of the ones before end */
        else if (mirror)
            for (; i < n && g_own.ent[i].lo < end && end < b; i++) {
                const u64 e = (g_own.ent[i].hi + g_own.page - 1) & ~(g_own.page - 1);
                if (e > end) end = e;
            }
        pm_unlock(&g_own.lk);
        if (end > b) end = b;
        if (owned && !mirror) { /* in place: the page's shadow (own_stage landed a page with none first) */
            const u8* sh = NULL;
            /* through a buffer of this thread's: dst is written with no lock of ours held, as a write to it that
               faulted (dst in guest memory) would wait for a trap that needs g_own.trap_lk */
            for (u64 at = a; at < end;) {
                u8 part[1024];
                u64 n = end - at < sizeof part ? end - at : sizeof part;
                pm_lock(&g_own.trap_lk);
                sh = shadow_get_nl(page);
                if (sh) memcpy(part, sh + (at - page), (size_t)n);
                pm_unlock(&g_own.trap_lk);
                if (!sh) break;
                memcpy(dst + (at - addr), part, (size_t)n);
                at += n;
            }
            if (!sh) {
                memset(dst + (a - addr), 0, (size_t)(end - a));
                if (!atomic_exchange_explicit(&g_own.said_unshadowed, 1, memory_order_relaxed))
                    WARN("memory: the CPU's bytes of trapped page %llx have no copy: read as zero\n",
                         (unsigned long long)page);
            }
        } else if (owned) {
            /* a block's pool memory at a time; a page out of the pool through a buffer's view, or as it is */
            for (u64 at = a; at < end;) {
                u64 run = mem_pool_run(at, end - at, &off);
                atomic_fetch_add_explicit(&g_own.stage_pool_looks, 1, memory_order_relaxed);
                if (run) {
                    memcpy(dst + (at - addr), mirror + off, (size_t)run);
                    at += run;
                    continue;
                }
                run = ((at & ~(g_own.page - 1)) + g_own.page < end ? (at & ~(g_own.page - 1)) + g_own.page : end) - at;
                if (!ext_stage(at, at + run, dst + (at - addr))) memcpy(dst + (at - addr), GP(at), (size_t)run);
                at += run;
            }
        } else
            memcpy(dst + (a - addr), GP(a), (size_t)(end - a));
        a = end;
    }
}
/* In place: the first page of [addr, end) whose CPU bytes the range reads and no shadow holds (bytes own_drop
   uncovered on a page an owner keeps trapped), in *at. Only a gap between the entries can be on such a page, and only
   on its first and last pages: an entry on a page within it would be in it. Under g_own.trap_lk and g_own.lk */
static int unshadowed_nl(u64 addr, u64 end, u64* at) {
    u64 c = addr;
    u32 i = next_real_nl(first_after_nl(addr), end); /* a watch's bytes are the CPU's: a gap's */
    for (;;) {
        u64 next = i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < end
                       ? (g_own.ent[i].lo > addr ? g_own.ent[i].lo : addr)
                       : end;
        if (next > c) {
            u64 p0 = c & ~(g_own.page - 1), p1 = (next - 1) & ~(g_own.page - 1);
            if (page_owned_nl(p0) && !shadow_get_nl(p0)) {
                *at = p0;
                return 1;
            }
            if (p1 != p0 && page_owned_nl(p1) && !shadow_get_nl(p1)) {
                *at = p1;
                return 1;
            }
        }
        if (next >= end || g_own.ent[i].hi >= end) return 0;
        c = g_own.ent[i].hi;
        i = next_real_nl(i + 1, end);
    }
}

u32 own_stage(u64 addr, u64 size, u8* dst, OwnRange* out, u32 max) {
    u64 lo = addr & ~(g_own.page - 1), hi = (addr + size + g_own.page - 1) & ~(g_own.page - 1), at = addr;
    u32 n, i;
    int trapped;
    /* No entry on its pages or region: read directly as guest memory */
    if (!own_any() || !region_owned(lo, hi)) {
        memcpy(dst, GP(addr), (size_t)size);
        return 0;
    }
    /* First pass under one lock: check whether [lo, hi) is trapped, collect real owners up to max, and exit
       immediately if un-trapped or if caller only needed to know n > max (e.g. max == 0). */
    {
        pm_lock(&g_own.lk);
        const u32 nown = atomic_load_explicit(&g_own.nown, memory_order_relaxed);
        const u32 f = first_after_nl(lo);
        trapped = f < nown && g_own.ent[f].lo < hi;
        n = trapped ? own_collect_nl(addr, addr + size, f, nown, out, max) : 0;
        pm_unlock(&g_own.lk);
        if (!trapped) {
            memcpy(dst, GP(addr), (size_t)size);
            return 0;
        }
        if (n > max) return n;
    }
    /* in place, a trapped page whose CPU bytes it reads and no shadow holds lands first; re-read trapped & out under
       the same (trap_lk, lk) pair once clean so we never re-lock g_own.lk afterward. */
    if (!g_own.mirror && g_own.traps && own_any() && region_owned(lo, hi)) {
        for (;;) {
            u64 page;
            int need;
            pm_lock(&g_own.trap_lk);
            pm_lock(&g_own.lk);
            need = unshadowed_nl(addr, addr + size, &page);
            if (!need) {
                const u32 nown = atomic_load_explicit(&g_own.nown, memory_order_relaxed);
                const u32 f = first_after_nl(lo);
                trapped = f < nown && g_own.ent[f].lo < hi;
                n = trapped ? own_collect_nl(addr, addr + size, f, nown, out, max) : 0;
            }
            pm_unlock(&g_own.lk);
            pm_unlock(&g_own.trap_lk);
            if (!need) break;
            land_pages(page, page + g_own.page, OWN_BY_RUNTIME);
        }
        if (n > max) return n;
        if (!trapped) {
            memcpy(dst, GP(addr), (size_t)size);
            return n;
        }
    }
    /* only the gaps between the owned parts (sorted, apart, clipped to the range): the caller copies those from
       their resources over dst. Copying them too made the CPU copy every target a publish staged (55 of the 58 GB
       the CPU staged in 40 s of one game) for the GPU to overwrite */
    for (i = 0; i <= n; i++) {
        u64 end = i < n ? out[i].addr : addr + size;
        if (end > at) stage_cpu(addr, at, end, dst, g_own.mirror);
        if (i < n) at = out[i].addr + out[i].size;
    }
    return n;
}

int own_hash(u64 addr, u64 size, u64* h) {
    u64 lo = addr & ~(g_own.page - 1), hi = (addr + size + g_own.page - 1) & ~(g_own.page - 1);
    u32 i;
    int any = 0;
    if (!size || !own_any() || !region_owned(lo, hi)) return 0;
    pm_lock(&g_own.lk);
    for (i = first_after_nl(lo); i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < hi;
         i++) {
        const Own* o = &g_own.ent[i];
        u64 v[4];
        v[0] = o->lo;
        v[1] = o->hi;
        v[2] = (u64)(uintptr_t)o->res;
        v[3] = o->res_off;
        for (u32 k = 0; k < 4; k++) *h = snx_fnv_step(*h, v[k]);
        any = 1;
    }
    pm_unlock(&g_own.lk);
    return any;
}

/* own_watch, own_watch_in_place: in place, the pages stay a GPU buffer's (mem_ext_runs) where mem_own_prepare would
   move them into the pool */
static int watch(u64 addr, u64 size, int in_place) {
    u64 lo = addr & ~(g_own.page - 1), hi, end = addr + size;
    MemPoolRun buf[16];
    ResList rel = {0};
    u64* snap_page = NULL;
    u8* snap = NULL;
    u32 i, n, nsnap = 0;
    if (!g_own.traps || !size || addr >= AS_SIZE || size > AS_SIZE - addr) return -1;
    hi = (end + g_own.page - 1) & ~(g_own.page - 1);
    inflight_wait(lo, hi);
    MemPoolRun* runs = in_place ? (mem_ext_runs(lo, hi - lo, buf, sizeof buf / sizeof *buf, &n) ? NULL : buf)
                                : own_runs(lo, hi, buf, sizeof buf / sizeof *buf, &n);
    if (!runs) return -1;
    /* in place: each page armed by no entry yet keeps a copy of its bytes, all of them the CPU's, for own_stage. Read
       without faulting, as own_begin's edges: a page that can't be read is armed already and keeps what it has */
    if (!g_own.mirror) { /* the pages' bytes, then the list of them, in one buffer kept for the next */
        u64 pages = (hi - lo) / g_own.page;
        snap = scratch_get(&g_own.snap, pages * (g_own.page + sizeof *snap_page), SNAP_KEEP);
        snap_page = (u64*)(void*)(snap + pages * g_own.page);
        snap_pages(lo, hi, snap_page, snap, &nsnap);
    }
    pm_lock(&g_own.lk);
    while (landing_nl(addr, end) || inflight_nl(lo, hi)) pc_wait(&g_own.cv, &g_own.lk, -1);
    u8* held = scratch_get(&g_own.held, (hi - lo) / g_own.page, HELD_KEEP);
    held_pages_nl(lo, hi, held);
    /* each run of pool pages, in the gaps between the owners on it: an older watch there is replaced */
    for (i = 0; i < n; i++) {
        u64 rlo = runs[i].addr > addr ? runs[i].addr : addr;
        u64 rhi = runs[i].addr + runs[i].size < end ? runs[i].addr + runs[i].size : end;
        for (u64 c = rlo; c < rhi;) {
            u32 j = next_real_nl(first_after_nl(c), rhi);
            u64 gap = j < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[j].lo < rhi
                          ? g_own.ent[j].lo
                          : rhi;
            u64 next = gap < rhi ? g_own.ent[j].hi : rhi; /* before the replace moves the entries */
            if (gap > c) {
                Own w = {
                    .lo = c, .hi = gap, .pool = runs[i].pool + (c - runs[i].addr), .res = NULL, .in_place = in_place};
                own_replace(c, gap, &w, 1, &rel);
            }
            c = next;
        }
    }
    pm_unlock(&g_own.lk);
    own_runs_free(runs, buf);
    res_release(&rel);
    pm_lock(&g_own.trap_lk);
    if (nsnap) shadow_add_nl(snap_page, snap, nsnap);
    if (arm_new(lo, hi, held)) fatal("Could not trap guest memory at %llx", (unsigned long long)lo);
    pm_unlock(&g_own.trap_lk);
    scratch_put(&g_own.held, held);
    if (snap) scratch_put(&g_own.snap, snap);
    return 0;
}
int own_watch(u64 addr, u64 size) { return watch(addr, size, 0); }
int own_watch_in_place(u64 addr, u64 size) { return watch(addr, size, 1); }

int own_watched(u64 addr, u64 size) {
    u64 c = addr, end = addr + size;
    int all = 1;
    if (!size || !own_any() || !region_owned(addr, end)) return 0;
    pm_lock(&g_own.lk);
    for (u32 i = first_after_nl(addr); c < end; i++) {
        if (i >= atomic_load_explicit(&g_own.nown, memory_order_relaxed) || g_own.ent[i].lo > c || g_own.ent[i].res) {
            all = 0;
            break;
        }
        c = g_own.ent[i].hi;
    }
    pm_unlock(&g_own.lk);
    return all;
}

int own_covered(u64 addr, u64 size) {
    u64 c = addr, end = addr + size;
    int all = 1;
    if (!size || !own_any() || !region_owned(addr, end)) return 0;
    pm_lock(&g_own.lk);
    for (u32 i = first_after_nl(addr); c < end; i++) {
        if (i >= atomic_load_explicit(&g_own.nown, memory_order_relaxed) || g_own.ent[i].lo > c ||
            g_own.ent[i].landing) {
            all = 0;
            break;
        }
        c = g_own.ent[i].hi;
    }
    pm_unlock(&g_own.lk);
    return all;
}

int own_owed_take(u64* addr, u64* size) {
    int any = 0;
    /* not in a landing's own let go of the producer's lock: a watch there could wait for that landing's pages
       (own_watch). The spans stay for the next thread that lets go of the lock */
    if (t_own_window || !atomic_load_explicit(&g_own.nowed, memory_order_acquire)) return 0;
    pm_lock(&g_own.lk);
    u32 n = atomic_load_explicit(&g_own.nowed, memory_order_relaxed);
    if (n) {
        *addr = g_own.owed[n - 1][0];
        *size = g_own.owed[n - 1][1] - g_own.owed[n - 1][0];
        atomic_store_explicit(&g_own.nowed, n - 1, memory_order_release);
        any = 1;
    }
    pm_unlock(&g_own.lk);
    return any;
}

void own_unwatch(u64 addr, u64 size) {
    if (size && own_any() && region_owned(addr, addr + size)) unwatch(addr, addr + size, 0, NULL);
}

int own_trapped(u64 addr, u64 size) {
    u64 lo = addr & ~(g_own.page - 1), hi = (addr + size + g_own.page - 1) & ~(g_own.page - 1);
    int any;
    if (!size) return 0;
    /* a landing in two steps: its entries go before its traps do (let_go), so its pages count until its inflight
       entry goes. A move of them meanwhile (mem_migrate) would map other pages over a trap */
    int inflight = atomic_load_explicit(&g_own.ninflight, memory_order_acquire) != 0;
    if (!inflight && (!own_any() || !region_owned(lo, hi))) return 0;
    pm_lock(&g_own.lk);
    any = owned_nl(lo, hi) || inflight_nl(lo, hi);
    pm_unlock(&g_own.lk);
    return any;
}

u64 own_first_trapped(u64 addr, u64 size) {
    u64 lo = addr & ~(g_own.page - 1), hi = (addr + size + g_own.page - 1) & ~(g_own.page - 1), at = addr + size;
    if (!size || !own_any() || !region_owned(lo, hi)) return at;
    pm_lock(&g_own.lk);
    u32 i = first_after_nl(lo);
    if (i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) &&
        g_own.ent[i].lo < hi) { /* the entries are in address order: the first is the lowest */
        u64 page = g_own.ent[i].lo & ~(g_own.page - 1);
        at = page > addr ? page : addr;
    }
    pm_unlock(&g_own.lk);
    return at;
}

void own_acquire(u64 addr, u64 size) {
    if (!size || !own_any()) return;
    land_pages(addr & ~(g_own.page - 1), (addr + size + g_own.page - 1) & ~(g_own.page - 1), OWN_BY_RUNTIME);
}

void own_drop(u64 addr, u64 size) {
    ResList rel = {0};
    if (!size || !own_any()) return;
    pm_lock(&g_own.lk);
    while (landing_nl(addr, addr + size)) pc_wait(&g_own.cv, &g_own.lk, -1);
    u32 first = first_after_nl(addr);
    if (first == atomic_load_explicit(&g_own.nown, memory_order_relaxed) || g_own.ent[first].lo >= addr + size) {
        pm_unlock(&g_own.lk);
        return;
    }
    /* The caller holds the producer's lock (or, without it, there was no entry: see Locks above), so a landing cannot
       leave an entry removed but its trap still armed.
       Only pages of entries cut here can need opening. Continuing an unrelated unmap faults its whole range into
       userfaultfd's mappings just before mem.c releases those pages again. */
    u64 lo = g_own.ent[first].lo > addr ? g_own.ent[first].lo : addr, hi = g_own.ent[first].hi;
    for (u32 i = first + 1;
         i < atomic_load_explicit(&g_own.nown, memory_order_relaxed) && g_own.ent[i].lo < addr + size; i++)
        hi = g_own.ent[i].hi;
    if (hi > addr + size) hi = addr + size;
    cut_nl(addr, addr + size, &rel);
    pm_unlock(&g_own.lk);
    let_go(lo & ~(g_own.page - 1), (hi + g_own.page - 1) & ~(g_own.page - 1)); /* before the release, as land_pages */
    if (g_own.hooks.dropped) g_own.hooks.dropped(lo, hi - lo);
    res_release(&rel);
}
u64 own_gen(void) { return atomic_load_explicit(&g_own.gen, memory_order_acquire); }
u64 own_landings(void) { return atomic_load_explicit(&g_own.lands, memory_order_relaxed); }
u64 own_faults(void) { return atomic_load_explicit(&g_own.faults, memory_order_relaxed); }
u64 own_land_bytes(void) { return atomic_load_explicit(&g_own.land_bytes, memory_order_relaxed); }
void own_begin_stats(u64* begins, u64* refused, u64* refused_bytes, u64* many_runs) {
    *begins = atomic_load_explicit(&g_own.begins, memory_order_relaxed);
    *refused = atomic_load_explicit(&g_own.refused, memory_order_relaxed);
    *refused_bytes = atomic_load_explicit(&g_own.refused_bytes, memory_order_relaxed);
    *many_runs = atomic_load_explicit(&g_own.many_runs, memory_order_relaxed);
}
void own_stage_stats(u64* looks, u64* pool_looks) {
    *looks = atomic_load_explicit(&g_own.stage_looks, memory_order_relaxed);
    *pool_looks = atomic_load_explicit(&g_own.stage_pool_looks, memory_order_relaxed);
}
void own_land_times(u64 bytes[OWN_BY_N], u64 wait_ns[OWN_BY_N], u64 copy_ns[OWN_BY_N], u64 fill_ns[OWN_BY_N]) {
    for (int i = 0; i < OWN_BY_N; i++) {
        bytes[i] = atomic_load_explicit(&g_own.by_bytes[i], memory_order_relaxed);
        wait_ns[i] = atomic_load_explicit(&g_own.wait_ns[i], memory_order_relaxed);
        copy_ns[i] = atomic_load_explicit(&g_own.copy_ns[i], memory_order_relaxed);
        fill_ns[i] = atomic_load_explicit(&g_own.fill_ns[i], memory_order_relaxed);
    }
}
void own_land_ready(u64 ready[OWN_BY_N]) {
    for (int i = 0; i < OWN_BY_N; i++) ready[i] = atomic_load_explicit(&g_own.ready[i], memory_order_relaxed);
}
void own_landings_by(u64 by[OWN_BY_N]) {
    for (int i = 0; i < OWN_BY_N; i++) by[i] = atomic_load_explicit(&g_own.lands_by[i], memory_order_relaxed);
}
int own_traps(void) { return g_own.traps; }

/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Releases the game can observe: a semaphore or report written for the CPU to poll, a syncpoint incremented. The
   console's GPU makes everything before a release visible in memory first, so storage results recorded before it
   land before it happens. Landing them with a vk_finish at each release left the GPU thread waiting for most of
   one game's frame. A release now waits in a queue instead, gated on the submit that holds the work before it, and the
   GPU thread goes on recording. The release thread waits for that submit on the GPU, lands its results and performs
   the releases it gates, in order. Whoever needs a queued release sooner (a stream that reads the semaphore, or writes
   over it) performs it itself.
   The compute queue's results are waited for the same way (its batches, put aside, land in order), and so are
   fragment programs' storage images (their copies recorded at the release, vk_gfx_image_put_aside).
   A release also tells the CPU that the GPU got there, and the CPU may then write what the commands after it read: on
   the console those run at once, ahead of the CPU. One game rewrites its characters' bone matrices and the bone slots
   in their vertices once a release in the middle of its frame shows. Performed as soon as the GPU thread met it, the
   draws after it read the next frame's slots there, and vertices flew to other characters. So the stream holds its
   releases until it stops, at its end or at a wait (vk_release_submit), when the commands after them have read guest
   memory, and the ones no GPU work holds are performed then. */
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include "common/utilities/common.h"
#include "common/utilities/endian.h"
#include "nx/gpu/gpu.h"
#include "nx/gpu/vk/vk.h"
#include "nx/gpu/vk/pending_pages.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h" /* tests/vulkan_release.c stubs vk.h */

typedef struct {
    _Atomic u64 gate;  /* the graphics submit whose completion it waits for */
    _Atomic u64 cgate; /* and the compute batch, 0 for none */
    u64 gva;   /* the payload's address, or 0 for a syncpoint increment */
    u32 id, len;
    u8 data[16];
    /* samples: a samples-passed report of query.c's counter qch, whose value is the count of its segments [qfirst,
       qend), known once the gate is done. data holds the timestamp after it. Its gate is the submit being recorded when
       it came, which whoever needs the release submits (submit_through), and the end of the GPFIFO submission */
    int samples;
    u32 qch;
    u64 qfirst, qend;
    /* a samples report's render enable predicate (query.c): 0 none made, slot + 1 while it holds one, or what the count
       is known to be without the GPU, PRED_ZERO or PRED_NONZERO, or PRED_NONE when no predicate can be had */
    int pred;
    /* and its predicate against a report of its counter's epoch queued before it, the one ending at dfrom: whether
       their counts differ, which is whether the segments [dfrom, qend) counted. The same values as pred */
    int dpred;
    u64 dfrom;
    /* a timestamp report's timestamp (stamp.c), 0 for none: performed with the GPU thread's ticks, and given the GPU's
       time once its submission is done (fix_through) */
    u64 stamp;
    u64 cpu; /* the guest address of its payload, translated when it was queued, 0 when it isn't in the word index */
} Release;
enum { PRED_NONE = -3, PRED_ZERO = -2, PRED_NONZERO = -1 };
#define RQ_N   1024 /* queued releases at most: a full queue performs its oldest at once */
#define SYNC_N 128  /* nvdrv's syncpoint ids */

static Release g_rq[RQ_N];
static _Atomic u64 g_rhead, g_rtail; /* releases queued, performed */
static u64 g_rheld;          /* the first release the stream still holds: those from it on aren't performed yet */
static _Atomic u32 g_rincr[SYNC_N]; /* increments queued per syncpoint */
static PMutex g_rlock = PMUTEX_INIT;
static PCond g_rcv;
static int g_rthread;
/* the guest pages queued payloads cover, so a read or write that meets none (almost all) skips the queue: added when a
   payload is queued, removed when it is written, both under vk_lock, and a change of the GMMU performs the releases
   whose payloads meet its range, with those before them, before their translation changes (vk_release_drain_gpu from
   vkr_mapping_begin), so a payload loses the pages it gained. A payload in the word index counts its page once for
   all the payloads queued there (rix_track): the first one queued adds it, the last one performed takes it away */
static PendPages g_rpages = {.also = &g_pend_blk};
_Atomic u64 g_vk_release_forwards;

/* The queued payloads by the guest words they write: for each 4-byte word, the latest release queued over it and how
   many are, so the render enable finds the release that decides a count without looking through the queue
   (count_queued), where one game keeps hundreds of reports a frame. And by the host pages they are in, each page's
   latest release with how many are, and for each release the one queued in its page before it (g_rprev), so a range
   the stream reads finds the latest release over it by the pages it covers (latest_over): looking through the queue
   for each constant buffer read over a page that holds a payload was a twenty-fifth of an open-world game's GPU
   thread. A payload that isn't whole words of one mapped page is counted in g_rodd instead, and while there is one
   the queue is looked through. Under g_rlock */
#define RIX_N 8192 /* twice four words for each release the queue holds: half full at most */
#define RPG_N 2048 /* twice a page for each */
typedef struct {
    u64 key; /* its guest word's or page's host address, 0 for an empty entry */
    u64 seq; /* the latest release queued over it, by its queue number */
    u32 n;   /* the releases queued over it */
} Rix;
static Rix g_rix[RIX_N], g_rpg[RPG_N];
static u64 g_rprev[RQ_N]; /* by a release's queue slot: the release queued in its page before it */
static u64 g_rodd;
static u32 rix_home(u64 key, u32 mask) { return (u32)((key >> 2) * 0x9E3779B97F4A7C15ull >> 51) & mask; }
static u32 rix_find(const Rix* t, u32 mask, u64 key) {
    u32 i = rix_home(key, mask);
    while (t[i].key && t[i].key != key) i = (i + 1) & mask;
    return i;
}
/* the key of the release queued as seq: its latest. The latest before it, ~0 for none */
static u64 rix_add(Rix* t, u32 mask, u64 key, u64 seq) {
    u32 i = rix_find(t, mask, key);
    u64 before = t[i].key ? t[i].seq : ~0ull;
    t[i].key = key;
    t[i].seq = seq;
    t[i].n++;
    return before;
}
/* the oldest release over key is performed: an entry left with none goes, the ones after it in its run moving back
   (linear probing's deletion, without tombstones). 1 when it went */
static int rix_remove(Rix* t, u32 mask, u64 key) {
    u32 i = rix_find(t, mask, key), j, k;
    if (!t[i].key || --t[i].n) return 0;
    t[i].key = 0;
    for (j = (i + 1) & mask; t[j].key; j = (j + 1) & mask) {
        k = rix_home(t[j].key, mask);
        /* it stays when its home is cyclically within (i, j] */
        if (i <= j ? i < k && k <= j : i < k || k <= j) continue;
        t[i] = t[j];
        /* emptied whole: rix_add counts up from the slot's n, and a count left here made the next word there never
           go, until the full table left rix_find probing forever (the GPU thread hung in release) */
        t[j].key = 0;
        t[j].n = 0;
        i = j;
    }
    return 1;
}
/* a payload release is queued as seq or performed (delta -1): performed in queue order, it is the oldest of its words
   and of its page. 1 when its pages gain or lose it in g_rpages (rix_pages): a payload in the word index only when it
   is the first queued in its page or the last performed there. The others met their page counted already, so a
   lookup there finds the queue all the same, and nothing that was looked up without a hit had that page. One game
   queues about 1,300 reports a present in a few pages, and each one counted its page in three tables and moved the
   count of results added, which made the draws after it check their textures and buffers again */
static int rix_track(Release* r, u64 seq, int delta) {
    if (delta > 0) {
        u64 c = gmmu_translate(r->gva);
        r->cpu = c && !(c & 3) && !(r->len & 3) && (c & 4095) + r->len <= 4096 ? c : 0;
    }
    if (!r->cpu) {
        g_rodd += delta;
        return 1;
    }
    for (u32 o = 0; o < r->len; o += 4) {
        if (delta > 0)
            rix_add(g_rix, RIX_N - 1, r->cpu + o, seq);
        else
            rix_remove(g_rix, RIX_N - 1, r->cpu + o);
    }
    if (delta > 0) return (g_rprev[seq % RQ_N] = rix_add(g_rpg, RPG_N - 1, r->cpu & ~4095ull, seq)) == ~0ull;
    return rix_remove(g_rpg, RPG_N - 1, r->cpu & ~4095ull);
}
/* the pages of r's payload gain (delta 1) or lose it in g_rpages: its one page, as it was translated when queued, in
   the word index, else as its GPU range translates */
static void rix_pages(const Release* r, int delta) {
    if (r->cpu)
        pend_add_pages(&g_rpages, r->cpu >> 12, r->cpu >> 12, delta);
    else
        pend_add(&g_rpages, r->gva, r->len, delta);
}

/* Timestamp reports (stamp.c) go when the stream lets them, as the other releases do, with the GPU thread's time:
   waiting for their submissions held the game's fences behind them. One game makes about 2,200 of them a second, and
   it ran at 41 frames a second where it had run at 53. Once a report's submission is done, its timestamp is written
   again with the GPU's time, where guest memory still holds the report as it went and its mapping and GPU writers
   haven't changed. Under vk_lock */
#define FIX_N     4096
#define FIX_TAG_N 256 /* lock-free filter for vk_release_stamp_sync, keyed by (cpu >> 4) */
static struct {
    u64 stamp, gva, cpu;
    u8 data[16];
} g_fix[FIX_N];
static u64 g_fhead, g_ftail;
static _Atomic u32 g_fix_tag[FIX_TAG_N];
static u32 fix_tag(u64 cpu) { return (u32)((cpu >> 4) & (FIX_TAG_N - 1)); }
static void fix_drop_slot(u64 s) {
    if (g_fix[s].cpu) {
        atomic_fetch_sub_explicit(&g_fix_tag[fix_tag(g_fix[s].cpu)], 1, memory_order_release);
        g_fix[s].cpu = 0;
    }
    g_fix[s].gva = 0;
}
static void fix_add(const Release* r) {
    const u64 cpu = r->cpu ? r->cpu : gmmu_translate(r->gva);
    /* invalidate any older pending fixup at the same address so a matching tick cannot overwrite a newer report */
    for (u64 i = g_ftail; i != g_fhead; i++) {
        const u64 s = i % FIX_N;
        if (g_fix[s].gva == r->gva || (cpu && g_fix[s].cpu == cpu)) fix_drop_slot(s);
    }
    if (g_fhead - g_ftail == FIX_N) {
        fix_drop_slot(g_ftail % FIX_N);
        g_ftail++; /* full: the oldest keeps the GPU thread's time */
    }
    const u64 s = g_fhead % FIX_N;
    g_fix[s].stamp = r->stamp;
    g_fix[s].gva = r->gva;
    g_fix[s].cpu = cpu;
    memcpy(g_fix[s].data, r->data, sizeof r->data);
    if (cpu) atomic_fetch_add_explicit(&g_fix_tag[fix_tag(cpu)], 1, memory_order_release);
    g_fhead++;
}
/* the reports whose submissions are done get the GPU's time, in order */
static void fix_through(void) {
    while (g_ftail != g_fhead) {
        const u64 s = g_ftail % FIX_N;
        const u64 gva = g_fix[s].gva, cpu = g_fix[s].cpu;
        if (!gva) {
            g_ftail++;
            continue;
        }
        u64 ticks = 0;
        const int got = vk_stamp_ticks(g_fix[s].stamp, &ticks);
        if (got < 0) break; /* its submission isn't done, nor are the later ones' */
        /* the slot goes, and its tag with it, only after the write: vk_release_stamp_sync's filter must not let a
           read past while the report still holds the GPU thread's time */
        if (got && (!cpu || gmmu_translate(gva) == cpu) && !vk_buf_pending(gva, 16) && !vk_compute_pending(gva, 16) &&
            !vk_gfx_image_pending(gva, 16)) {
            /* in place, a GPU write over the report that is still pending lands first: the bytes compared are then
               the ones the write below replaces, and a newer write wins */
            if (vk_uma_pending(gva, 16)) vk_uma_before_write(gva, 16);
            u8 now[16] = {0};
            gmem_read_raw(gva, now, sizeof now);
            if (!memcmp(now, g_fix[s].data, sizeof now)) {
                u8 t[8];
                snx_st_le64(t, ticks);
                vk_result_begin();
                gmem_write_by(gva + 8, t, sizeof t, GPU_WRITE_RELEASE, 0, 0);
                vk_result_end();
            }
        }
        fix_drop_slot(s);
        g_ftail++;
    }
}
/* the reports done get the GPU's time, under vk_lock */
static void fold_fix(void) {
    u64 done = 0;
    vk_submit_progress(&(u64){0}, &done);
    vk_stamp_fold(done);
    fix_through();
}
int vk_release_stamp_sync(u64 cpu, int may_wait) {
    if (!cpu || !atomic_load_explicit(&g_fix_tag[fix_tag(cpu)], memory_order_acquire)) return 0;
    vk_lock();
    fix_through();
    u64 wait = 0;
    if (atomic_load_explicit(&g_fix_tag[fix_tag(cpu)], memory_order_relaxed))
        for (u64 i = g_ftail; i != g_fhead; i++) {
            const u64 s = i % FIX_N;
            if (g_fix[s].gva && g_fix[s].cpu == cpu) {
                u64 v = vk_stamp_submit_of(g_fix[s].stamp);
                if (v > wait) wait = v;
            }
        }
    if (wait && may_wait) {
        vk_unlock();
        vk_wait_submit(wait);
        vk_lock();
        fold_fix();
        wait = 0;
    }
    vk_unlock();
    return wait != 0;
}
void vk_release_stamp_reset(void) {
    while (g_ftail != g_fhead) {
        fix_drop_slot(g_ftail % FIX_N);
        g_ftail++;
    }
}
static void perform(Release* r) {
    if (r->samples) { /* the count, as the report's structure size says: one word, or the value and the timestamp */
        u64 v = vk_query_value(r->qch, r->qfirst, r->qend);
        if (r->len == 4)
            snx_st_le32(r->data, (u32)v);
        else
            snx_st_le64(r->data, v);
    }
    vk_result_begin();
    if (r->gva)
        gmem_write_by(r->gva, r->data, r->len, GPU_WRITE_RELEASE, 0, 0);
    else
        syncpt_add_quiet(r->id, 1); /* under vk_lock: the events it reaches are signaled as it is let go */
    vk_result_end();
    if (r->stamp) fix_add(r);
}
void vk_release_events(void) { syncpt_events(); }
int vk_release_events_due(void) { return syncpt_events_due(); }
/* lands the results of every submit up to gate and compute batch up to cgate (they have finished) and performs the
   releases they gate, in order */
static void release_through(u64 gate, u64 cgate) {
    int wrote = 0;
    vk_lock();
    vk_result_begin();
    vk_compute_land_through(cgate);
    vk_land_through(gate);
    vk_result_end();
    /* the GPU mirror's pages those submits wrote: GPU-owned before the releases let the game read them */
    vk_mirror_publish();
    vk_uma_front_batch(1); /* the reports' writes below, under this hold */
    for (;;) {
        Release r;
        pm_lock(&g_rlock);
        if (atomic_load_explicit(&g_rtail, memory_order_relaxed) == g_rheld ||
            atomic_load_explicit(&g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N].gate,
                                 memory_order_relaxed) > gate ||
            atomic_load_explicit(&g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N].cgate,
                                 memory_order_relaxed) > cgate) {
            pm_unlock(&g_rlock);
            break;
        }
        r = g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N];
        const int pages = r.gva && rix_track(&r, atomic_load_explicit(&g_rtail, memory_order_relaxed), -1);
        atomic_store_explicit(&g_rtail, atomic_load_explicit(&g_rtail, memory_order_relaxed) + 1, memory_order_relaxed);
        if (r.pred > 0) vk_query_pred_drop((u32)r.pred - 1); /* the draws recorded with it may still hold it */
        if (r.dpred > 0) vk_query_pred_drop((u32)r.dpred - 1);
        if (pages) rix_pages(&r, -1);
        if (!r.gva) {
            /* release_value sees the transfer from queued to completed atomically. */
            perform(&r);
            if (r.id < SYNC_N) atomic_fetch_sub_explicit(&g_rincr[r.id], 1, memory_order_release);
        }
        if (atomic_load_explicit(&g_rtail, memory_order_relaxed) ==
            atomic_load_explicit(&g_rhead, memory_order_relaxed))
            atomic_store_explicit(&g_gpu_releases, 0, memory_order_release);
        pm_unlock(&g_rlock);
        if (r.gva) perform(&r);
        wrote |= r.gva != 0;
    }
    vk_uma_front_batch(0);
    fix_through();
    vk_unlock();
    /* a replay's event wait may look at what they wrote, which no other wake reaches (a syncpoint kicks): once for
       them all, not for each of one game's thousands of reports */
    if (wrote) gpu_kick_polls();
}
static void release_thread(void* p) {
    (void)p;
    SNX_THREAD_NAME("Vulkan release");
    for (;;) {
        u64 gate, cgate;
        pm_lock(&g_rlock);
        while (atomic_load_explicit(&g_rtail, memory_order_relaxed) == g_rheld) pc_wait(&g_rcv, &g_rlock, -1);
        gate = atomic_load_explicit(&g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N].gate,
                                    memory_order_relaxed);
        cgate = atomic_load_explicit(&g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N].cgate,
                                     memory_order_relaxed);
        pm_unlock(&g_rlock);
        SNX_ZONE(z_release, "vk release");
        SNX_ZONE_TEXT(z_release, "gate %llu, compute %llu", (unsigned long long)gate, (unsigned long long)cgate);
        SNX_ZONE_END(z_release); /* the waits below block on the GPU: their cost is in the wait plots, not this zone */
        vk_wait_submit(gate);
        vk_compute_wait(cgate);
        {
            /* the gates the release thread waited for name why these releases can go now */
            SNX_ZONE_TV(z, "vk: land and release", gate, "through submit %llu, compute %llu",
                        (unsigned long long)gate, (unsigned long long)cgate);
            release_through(gate, cgate);
            SNX_ZONE_END(z);
        }
    }
}

/* Guest memory read in place (uma.c, vk_memory): the GPU reads those bytes when it runs the commands, not when they are
   recorded. The guest writes them again once it sees a release, so the releases the stream stops holding, [from, to),
   wait for every command recorded up to now that read guest memory in place: the commands after them too, which
   the console's GPU runs at once (the stream's hold above). Gates stay in order: what the queue holds before from
   waits for less, and the submit that read in place last only grows. Under g_rlock */
static void hold_inplace(u64 from, u64 to) {
    u64 bound = vk_uma() ? vk_uma_bound() : 0;
    for (u64 i = from; bound && i < to; i++)
        if (atomic_load_explicit(&g_rq[i % RQ_N].gate, memory_order_relaxed) < bound)
            atomic_store_explicit(&g_rq[i % RQ_N].gate, bound, memory_order_relaxed);
}
/* the submit gate names, recorded still: submitted now, so waiting for it ends (vk_lock) */
static void submit_through(u64 gate) {
    if (gate > vk_last_submit()) vk_submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
}
/* r once everything recorded before it has landed and the stream has stopped (g_rheld) */
static void release(Release* r) {
    SNX_ZONE_V(z, "vk release queue", r->samples);
    vk_lock();
    vk_rt_publish_drawn();
    vk_gfx_image_put_aside();
    atomic_store_explicit(&r->cgate, vk_compute_put_aside(), memory_order_relaxed);
    /* the work before it: none when nothing is pending (a samples-passed report always waits for the GPU, its count
       is the draws'). Else results of earlier submits are older, and the submit being recorded holds the rest (and a
       samples-passed report's counts). The release waits for that submit without submitting it now: whoever needs the
       release submits it (submit_through), and so do the end of the GPFIFO submission and a wait in it (stream_end).
       Submitting at each release made one game submit about 150 times a frame, with storage results
       pending through most of its releases */
    u64 recording = vk_submit_number();
    if (!r->samples && !vk_buf_pending_any() && !vk_gfx_image_in_flight(0) &&
        !atomic_load_explicit(&r->cgate, memory_order_relaxed))
        atomic_store_explicit(&r->gate, 0, memory_order_relaxed);
    else {
        int unsubmitted = vk_buf_pending_unsubmitted(), img_unsubmitted = vk_gfx_image_in_flight(1);
        atomic_store_explicit(&r->gate, r->samples || unsubmitted || img_unsubmitted ? recording : vk_last_submit(),
                              memory_order_relaxed);
        /* why the release waits for the GPU instead of being performed now: what still holds it */
        SNX_ZONE_TEXT(z, "%s, gate %llu", r->samples        ? "a samples count waits for its submit"
                                          : unsubmitted     ? "storage results not submitted"
                                          : img_unsubmitted ? "fragment writes in flight"
                                          : atomic_load_explicit(&r->cgate, memory_order_relaxed)
                                                                ? "a compute batch is pending"
                                                                : "earlier results still pending",
                       (unsigned long long)atomic_load_explicit(&r->gate, memory_order_relaxed));
    }
    int freed = 0; /* the stream's hold ended for the queue: the release thread may perform the rest */
    /* a full queue ends the stream's hold below: the constant buffer writes kept land first (cbver.c). Only the
       release thread moves the tail, so a queue read full may only have become less full */
    if (atomic_load_explicit(&g_rhead, memory_order_relaxed) - atomic_load_explicit(&g_rtail, memory_order_relaxed) ==
        RQ_N)
        vk_cbv_land_all(VK_CBV_LAND_RELEASE);
    pm_lock(&g_rlock);
    if (atomic_load_explicit(&g_rhead, memory_order_relaxed) - atomic_load_explicit(&g_rtail, memory_order_relaxed) ==
        RQ_N) { /* full: the oldest goes now, held or not */
        hold_inplace(g_rheld, atomic_load_explicit(&g_rhead, memory_order_relaxed));
        g_rheld = atomic_load_explicit(&g_rhead, memory_order_relaxed);
        freed = 1;
        u64 oldest = atomic_load_explicit(&g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N].gate,
                                          memory_order_relaxed),
            coldest = atomic_load_explicit(&g_rq[atomic_load_explicit(&g_rtail, memory_order_relaxed) % RQ_N].cgate,
                                           memory_order_relaxed);
        pm_unlock(&g_rlock);
        submit_through(oldest);
        vk_wait_submit(oldest);
        vk_compute_wait(coldest);
        release_through(oldest, coldest);
        pm_lock(&g_rlock);
    }
    /* Gates cover the entire queued prefix even if ordinary reads already landed
       the batches belonging to earlier releases. */
    if (atomic_load_explicit(&g_rhead, memory_order_relaxed) != atomic_load_explicit(&g_rtail, memory_order_relaxed)) {
        const Release* prev = &g_rq[(atomic_load_explicit(&g_rhead, memory_order_relaxed) - 1) % RQ_N];
        if (atomic_load_explicit(&r->gate, memory_order_relaxed) <
            atomic_load_explicit(&prev->gate, memory_order_relaxed))
            atomic_store_explicit(&r->gate, atomic_load_explicit(&prev->gate, memory_order_relaxed),
                                  memory_order_relaxed);
        if (atomic_load_explicit(&r->cgate, memory_order_relaxed) <
            atomic_load_explicit(&prev->cgate, memory_order_relaxed))
            atomic_store_explicit(&r->cgate, atomic_load_explicit(&prev->cgate, memory_order_relaxed),
                                  memory_order_relaxed);
    }
    const int pages = r->gva && rix_track(r, atomic_load_explicit(&g_rhead, memory_order_relaxed), 1);
    g_rq[atomic_load_explicit(&g_rhead, memory_order_relaxed) % RQ_N] = *r;
    atomic_store_explicit(&g_rhead, atomic_load_explicit(&g_rhead, memory_order_relaxed) + 1, memory_order_relaxed);
    if (pages) rix_pages(r, 1);
    if (!r->gva && r->id < SYNC_N) atomic_fetch_add_explicit(&g_rincr[r->id], 1, memory_order_release);
    atomic_store_explicit(&g_gpu_releases, 1, memory_order_release);
    if (!g_rthread) {
        pc_init(&g_rcv);
        g_rthread = 1;
        if (plat_thread(release_thread, NULL, (size_t)1 << 20)) {
            char why[256];
            fatal("could not start the GPU release thread: %s", snx_os_error(why, sizeof why));
        }
    }
    /* The release just queued is held (g_rheld), so the thread has nothing new to perform unless the full queue's
       hold ended above: whatever ends the hold wakes it (vk_release_submit, release_match, read_queued). Woken for
       each of them, it found nothing and slept again: one game's thousands of reports a frame cost its GPU thread a
       thirtieth of its time in the system's wake-ups */
    if (freed) pc_broadcast(&g_rcv);
    pm_unlock(&g_rlock);
    vk_unlock();
}

void vk_release_write(u64 gva, const void* data, u32 len) {
    Release r;
    memset(&r, 0, sizeof r);
    r.gva = gva;
    r.len = len < sizeof r.data ? len : (u32)sizeof r.data;
    memcpy(r.data, data, r.len);
    release(&r);
}
/* the GPFIFO submission ended or waits: the stream's releases go, those no GPU work holds at once, and a release still
   gated on the submit being recorded goes to the GPU, as the guest may look at it now */
_Atomic u64 g_vk_texture_epoch; /* vk.h: the points that make draws' writes visible to texture reads */
void vk_release_submit(void) {
    /* the stream stops at the submission's end or a wait, so its held releases go: the text says how many were queued */
    [[maybe_unused]] u64 queued = atomic_load_explicit(&g_rhead, memory_order_relaxed) -
                 atomic_load_explicit(&g_rtail, memory_order_relaxed);
    SNX_ZONE_T(z, "vk release submit", "%llu queued releases go", (unsigned long long)queued);
    atomic_fetch_add_explicit(&g_vk_texture_epoch, 1,
                              memory_order_relaxed); /* the console's GPU idles its caches here */
    /* contention on vk_lock is part of this zone's cost. The holder's thread id names the phase that had the device
       lock (the recorder's, a landing's or a game thread's); only a trace reads the clock or formats the extra text */
    int trace = snx_tracy_attached();
    u32 held = trace ? vk_lock_owner() : 0;
    u64 t = trace ? plat_ns() : 0;
    vk_lock();
    if (trace && held) {
        u64 us = (plat_ns() - t) / 1000;
        SNX_ZONE_TEXT(z, "%llu queued, lock %llu us by tid %u", (unsigned long long)queued,
                      (unsigned long long)us, held);
        SNX_PLOT("vk submit lock wait us", (double)us);
    }
    vk_cbv_land_all(VK_CBV_LAND_RELEASE); /* before the guest can see the releases (cbver.c) */
    pm_lock(&g_rlock);
    hold_inplace(g_rheld, atomic_load_explicit(&g_rhead, memory_order_relaxed));
    g_rheld = atomic_load_explicit(&g_rhead,
                                   memory_order_relaxed); /* the commands after the releases have read guest memory */
    u64 gate =
        atomic_load_explicit(&g_rhead, memory_order_relaxed) != atomic_load_explicit(&g_rtail, memory_order_relaxed)
            ? atomic_load_explicit(&g_rq[(atomic_load_explicit(&g_rhead, memory_order_relaxed) - 1) % RQ_N].gate,
                                   memory_order_relaxed)
            : 0; /* the gates only grow */
    if (g_rthread) pc_broadcast(&g_rcv);
    pm_unlock(&g_rlock);
    release_through(0, 0); /* those no GPU work holds */
    submit_through(gate);
    if (g_vk_cs_open && g_vk_cs_open == vk_submit_number()) /* the dispatches compute.c left for the stream's end */
        vk_submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
    vk_unlock();
}
void vk_release_samples(u64 gva, u32 len, u32 counter, u64 first, u64 end, u64 ticks) {
    Release r;
    memset(&r, 0, sizeof r);
    r.gva = gva;
    r.len = len == 4 ? 4 : 16;
    r.samples = 1;
    r.qch = counter;
    r.qfirst = first;
    r.qend = end;
    snx_st_le64(r.data + 8, ticks); /* guest bytes, as release_write's payloads are */
    release(&r);
}
void vk_release_stamp(u64 gva, const void* data, int top) {
    Release r = {0};
    r.gva = gva;
    r.len = 16;
    memcpy(r.data, data, 16); /* the GPU thread's ticks at data + 8, kept where the report gets no timestamp */
    vk_lock();
    r.stamp = vk_stamp_report(top);
    release(&r);
    vk_unlock();
}
/* the releases queued, and the submissions the oldest waits for: read unlocked, for the stall report */
void vk_release_queued(u64* n, u64* gate, u64* cgate) {
    u64 tail = atomic_load_explicit(&g_rtail, memory_order_relaxed);
    const Release* r = &g_rq[tail % RQ_N];
    *n = atomic_load_explicit(&g_rhead, memory_order_relaxed) - tail;
    *gate = *n ? atomic_load_explicit(&r->gate, memory_order_relaxed) : 0;
    *cgate = *n ? atomic_load_explicit(&r->cgate, memory_order_relaxed) : 0;
}
void vk_release_incr(u32 id) {
    Release r;
    memset(&r, 0, sizeof r);
    r.id = id;
    release(&r);
}
/* A change of the GMMU holds vk_lock and performs the releases whose payloads meet its range before it changes their
   translation (vk_release_drain_gpu): a queued payload's translation names the backing it had when it was queued */
/* A range a stream reads or writes, as the guest memory behind it: its runs (gmmu_run), each compared with a payload
   in a step. release_overlaps translated each page of the range again for every release queued, the payload's
   aliases through other GPU addresses: with a few hundred releases queued, a constant buffer read over a page that
   holds one cost thousands of translations, a tenth of one game's GPU thread. A range of more runs than RUNS_N is
   compared a page at a time, and its unmapped pages meet nothing */
#define RUNS_N 8
typedef struct {
    u64 gva, len;
    u64 cpu[RUNS_N], n[RUNS_N];
    u32 runs;
    int paged; /* more runs than RUNS_N */
} Backing;
static void backing_of(Backing* b, u64 gva, u64 len) {
    b->gva = gva;
    b->len = len;
    b->runs = 0;
    b->paged = 0;
    for (u64 off = 0; off < len;) {
        u64 cpu = 0, n = gmmu_run(gva + off, len - off, &cpu);
        if (!n) { /* an unmapped page: nothing of it to meet */
            u64 left = GMMU_PAGE_SIZE - ((gva + off) & GMMU_PAGE_MASK);
            off += left < len - off ? left : len - off;
            continue;
        }
        if (b->runs && b->cpu[b->runs - 1] + b->n[b->runs - 1] == cpu)
            b->n[b->runs - 1] += n;
        else if (b->runs == RUNS_N) {
            b->paged = 1;
            return;
        } else {
            b->cpu[b->runs] = cpu;
            b->n[b->runs++] = n;
        }
        off += n;
    }
}
/* [cpu, cpu + n) of guest memory meets the range */
static int backing_meets(const Backing* b, u64 cpu, u64 n) {
    if (b->paged) {
        for (u64 off = 0; off < b->len;) {
            u64 at = b->gva + off, other = gmmu_translate(at), span = GMMU_PAGE_SIZE - (at & GMMU_PAGE_MASK);
            if (span > b->len - off) span = b->len - off;
            if (other && (other >= cpu ? other - cpu < n : cpu - other < span)) return 1;
            off += span;
        }
        return 0;
    }
    for (u32 i = 0; i < b->runs; i++)
        if (b->cpu[i] >= cpu ? b->cpu[i] - cpu < n : cpu - b->cpu[i] < b->n[i]) return 1;
    return 0;
}
static int release_overlaps(const Release* r, const Backing* b) {
    if (!r->gva || !r->len || !b->len) return 0;
    if (b->gva >= r->gva ? b->gva - r->gva < r->len : r->gva - b->gva < b->len) return 1;
    if (r->cpu) return backing_meets(b, r->cpu, r->len); /* one page's words, translated when it was queued */
    for (u32 at = 0; at < r->len;) {
        u64 a = r->gva + at, cpu = gmmu_translate(a);
        u32 n = GMMU_PAGE_SIZE - (u32)(a & GMMU_PAGE_MASK);
        if (n > r->len - at) n = r->len - at;
        if (cpu && backing_meets(b, cpu, n)) return 1;
        at += n;
    }
    return 0;
}
/* the latest release over [cpu, cpu + n) of guest memory later than best (a queue number, -1 for none), page by page:
   by the words' index for the range's words in a page, or by the page's releases from its newest back, until one
   meets the range or is no later than best, whichever is shorter. A page that holds a game's semaphores and reports
   also holds its constants often, and its hundreds of releases were looked at for each read of them that met none.
   With g_rlock held and g_rodd 0 */
static i64 latest_in(u64 cpu, u64 n, i64 best) {
    for (u64 page = cpu & ~4095ull; page < cpu + n; page += 4096) {
        const Rix* e = &g_rpg[rix_find(g_rpg, RPG_N - 1, page)];
        if (!e->key || (i64)e->seq <= best) continue;
        u64 lo = (cpu > page ? cpu : page) & ~3ull, hi = cpu + n < page + 4096 ? cpu + n : page + 4096;
        if ((hi - lo + 3) / 4 < e->n) {
            for (u64 w = lo; w < hi; w += 4) {
                const Rix* x = &g_rix[rix_find(g_rix, RIX_N - 1, w)];
                if (x->key && (i64)x->seq > best) best = (i64)x->seq;
            }
            continue;
        }
        u64 seq = e->seq;
        for (u32 k = 0; k < e->n && (i64)seq > best; k++, seq = g_rprev[seq % RQ_N]) {
            const Release* r = &g_rq[seq % RQ_N];
            if (r->cpu >= cpu ? r->cpu - cpu < n : cpu - r->cpu < r->len) {
                best = (i64)seq;
                break;
            }
        }
    }
    return best;
}
/* the latest release queued over the range, -1 for none. By the pages of its runs (latest_in) while every payload is
   in the page index and the range has fewer pages than the queue has releases, else through the queue */
static i64 latest_over(const Backing* b) {
    i64 best = -1;
    u64 queued =
        atomic_load_explicit(&g_rhead, memory_order_relaxed) - atomic_load_explicit(&g_rtail, memory_order_relaxed);
    if (!g_rodd && b->len / 4096 + b->runs < queued) {
        if (!b->paged)
            for (u32 i = 0; i < b->runs; i++) best = latest_in(b->cpu[i], b->n[i], best);
        else
            for (u64 off = 0; off < b->len;) {
                u64 at = b->gva + off, cpu = gmmu_translate(at), span = GMMU_PAGE_SIZE - (at & GMMU_PAGE_MASK);
                if (span > b->len - off) span = b->len - off;
                if (cpu) best = latest_in(cpu, span, best);
                off += span;
            }
        return best;
    }
    for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed);
         i < atomic_load_explicit(&g_rhead, memory_order_relaxed); i++)
        if (release_overlaps(&g_rq[i % RQ_N], b)) best = (i64)i;
    return best;
}
/* Drain through the latest matching release. Gates are monotonic prefix maxima. */
static void release_match(u64 gva, u64 len, u32 id, int all) {
    i64 last = -1;
    if (vk_result_landing()) return;
    vk_lock();
    if (len && !all && !pend_hit(&g_rpages, gva, len)) { /* no queued payload there */
        vk_unlock();
        return;
    }
    Backing range = {0};
    if (len && !all) backing_of(&range, gva, len);
    vk_cbv_land_all(VK_CBV_LAND_RELEASE); /* before the guest can see the releases (cbver.c) */
    pm_lock(&g_rlock);
    hold_inplace(g_rheld, atomic_load_explicit(&g_rhead, memory_order_relaxed));
    g_rheld = atomic_load_explicit(&g_rhead, memory_order_relaxed); /* needed now: the stream holds them no longer */
    if (g_rthread) pc_broadcast(&g_rcv);
    if (all)
        last =
            atomic_load_explicit(&g_rhead, memory_order_relaxed) != atomic_load_explicit(&g_rtail, memory_order_relaxed)
                ? (i64)atomic_load_explicit(&g_rhead, memory_order_relaxed) - 1
                : -1;
    else if (len)
        last = latest_over(&range);
    else
        for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed);
             i < atomic_load_explicit(&g_rhead, memory_order_relaxed); i++)
            if (!g_rq[i % RQ_N].gva && g_rq[i % RQ_N].id == id) last = (i64)i;
    u64 gate = last >= 0 ? atomic_load_explicit(&g_rq[last % RQ_N].gate, memory_order_relaxed) : 0,
        cgate = last >= 0 ? atomic_load_explicit(&g_rq[last % RQ_N].cgate, memory_order_relaxed) : 0;
    pm_unlock(&g_rlock);
    if (last >= 0) {
        submit_through(gate);
        vk_wait_submit(gate);
        vk_compute_wait(cgate);
        release_through(gate, cgate);
    }
    vk_unlock();
}
/* [gva, gva + len) as the stream sees it: memory, then the payloads of the releases queued over it in their order (1),
   or 0 when none is queued there, or -1 when one there can't be read past now. Under vk_lock, which release_through
   holds while it takes releases from the queue and writes them, so a release is either still queued or in memory.
   Storage results still pending there may be newer than the releases (a release lands storage images and puts the
   compute batch aside before it is queued), so they are waited for instead. The queue is looked at first: almost no
   read meets a release, and those go on at once.
   A samples-passed report's count is known once its submit is done. With room in counts (max), a report whole in the
   range, its count 4-byte aligned and no release after it over the count, is read past with its count left out (zeros)
   for the GPU to write where the read goes (vk_query_counts): no wait. Any other is read once its submit is done: a
   render enable comparing two of them read them so, and landed every queued result on the GPU thread to get them (a
   twentieth of one game's GPU thread) */
static int read_queued(u64 gva, void* dst, u64 len, SamplesCount* counts, u32 max, u32* n) {
    int r = 0;
    u64 sgate = 0, listed[4]; /* the submit the reports read here count up to; the queue numbers of those in counts */
    /* the report whose gate is sgate: its counter and segment range, named in the stall message */
    u32 stall_ch = 0;
    u64 stall_first = 0, stall_end = 0;
    *n = 0;
    if (max > sizeof listed / sizeof *listed) max = sizeof listed / sizeof *listed;
    if (!len || vk_result_landing()) return len ? -1 : 0;
    vk_lock();
    if (!pend_hit(&g_rpages, gva, len)) {
        vk_unlock();
        return 0;
    }
    Backing range = {0};
    backing_of(&range, gva, len);
    pm_lock(&g_rlock);
    u64 head = atomic_load_explicit(&g_rhead, memory_order_relaxed),
        from = latest_over(&range) < 0
                   ? head
                   : atomic_load_explicit(&g_rtail, memory_order_relaxed); /* the queue only when a release is there */
    for (u64 i = from; i < head && r >= 0; i++) {
        const Release* q = &g_rq[i % RQ_N];
        if (!release_overlaps(q, &range)) continue;
        /* the same memory through another address: not known here */
        r = gva < q->gva + q->len && q->gva < gva + len && len <= 0x10000 ? 1 : -1;
        if (r <= 0 || !q->samples) continue;
        u32 bytes = q->len == 4 ? 4 : 8;
        int gpu = *n < max && q->gva >= gva && q->gva + q->len <= gva + len && !((q->gva - gva) & 3);
        for (u64 j = i + 1; j < head && gpu; j++) { /* a later payload over the count goes on top of it */
            const Release* later = &g_rq[j % RQ_N];
            if (later->gva && later->gva < q->gva + bytes && q->gva < later->gva + later->len) gpu = 0;
        }
        if (gpu) {
            listed[*n] = i;
            counts[(*n)++] = (SamplesCount){q->qch, (u32)(q->gva - gva), bytes, q->qfirst, q->qend};
        } else if (atomic_load_explicit(&q->gate, memory_order_relaxed) > sgate) {
            sgate = atomic_load_explicit(&q->gate, memory_order_relaxed);
            stall_ch = q->qch;
            stall_first = q->qfirst;
            stall_end = q->qend;
        }
    }
    pm_unlock(&g_rlock);
    if (r > 0 && (vk_compute_pending(gva, len) || vk_buf_pending(gva, len) || vk_gfx_image_pending(gva, len) ||
                  vk_uma_pending(gva, len)))
        r = -1;
    if (r > 0 && sgate) {
        /* the releases are needed now, as release_match has them: the stream holds them no longer, and the release
           thread performs them (and lands the results before them) while the stream goes on. Held to the stream's end,
           a game's threads waited longer for them. They stay queued until this read is done: vk_lock keeps
           release_through from taking them */
        /* An occlusion count read has to wait for its submit: a rare decision that stalls the CPU. The wait itself is
           never inside a zone; its cost goes in a plot and its reason in a message. */
        if (snx_tracy_attached()) {
            char stall_msg[128];
            int nmsg = snprintf(stall_msg, sizeof stall_msg,
                                "vk pres: occlusion count read of counter %u [%llu,%llu) waits for submit %llu",
                                stall_ch, (unsigned long long)stall_first, (unsigned long long)stall_end,
                                (unsigned long long)sgate);
            if (nmsg > 0) SNX_MSG(stall_msg, (size_t)(nmsg < (int)sizeof stall_msg ? nmsg : (int)sizeof stall_msg - 1));
        }
        u64 t_stall = snx_tracy_attached() ? plat_ns() : 0; /* a plot's alone */
        vk_cbv_land_all(VK_CBV_LAND_RELEASE); /* before the guest can see the releases (cbver.c) */
        pm_lock(&g_rlock);
        hold_inplace(g_rheld, atomic_load_explicit(&g_rhead, memory_order_relaxed));
        g_rheld = atomic_load_explicit(&g_rhead, memory_order_relaxed);
        if (g_rthread) pc_broadcast(&g_rcv);
        pm_unlock(&g_rlock);
        submit_through(sgate);
        vk_wait_submit(sgate);
        SNX_PLOT("vk pres query read stalls", 1.0);
        SNX_PLOT("vk pres query read stall ms", (double)(plat_ns() - t_stall) / 1e6);
    }
    if (r > 0) {
        pm_lock(&g_rlock);
        gmem_read_raw(gva, dst, len);
        for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed); i < head; i++) {
            const Release* q = &g_rq[i % RQ_N];
            u64 lo, hi;
            if (!q->gva || gva >= q->gva + q->len || q->gva >= gva + len) continue;
            lo = q->gva > gva ? q->gva : gva;
            hi = q->gva + q->len < gva + len ? q->gva + q->len : gva + len;
            u8 data[sizeof q->data];
            const u8* from_data = q->data;
            int gpu = 0;
            for (u32 k = 0; k < *n; k++) gpu |= listed[k] == i;
            if (q->samples && !gpu) { /* the count as perform writes it, with the timestamp after it */
                u64 v = vk_query_peek(q->qch, q->qfirst, q->qend);
                memcpy(data, q->data, sizeof data);
                if (q->len == 4)
                    snx_st_le32(data, (u32)v);
                else
                    snx_st_le64(data, v);
                from_data = data;
            }
            memcpy((u8*)dst + (lo - gva), from_data + (lo - q->gva), (size_t)(hi - lo));
        }
        pm_unlock(&g_rlock);
        atomic_fetch_add_explicit(&g_vk_release_forwards, 1, memory_order_relaxed);
    } else
        *n = 0;
    vk_unlock();
    return r;
}
int vk_release_pending(u64 gva, u64 len) {
    int hit;
    vk_lock();
    hit = len && pend_hit(&g_rpages, gva, len);
    vk_unlock();
    return hit;
}
int vk_release_read(u64 gva, void* dst, u64 len) {
    u32 n;
    return read_queued(gva, dst, len, NULL, 0, &n);
}
int vk_release_read_counts(u64 gva, void* dst, u64 len, SamplesCount* counts, u32 max, u32* n) {
    return read_queued(gva, dst, len, counts, max, n);
}
void vk_release_need(u64 gva, u64 len) {
    if (len && atomic_load_explicit(&g_gpu_releases, memory_order_acquire)) release_match(gva, len, 0, 0);
}
void vk_release_drain(void) {
    release_match(0, 0, 0, 1);
    /* with no release queued, release_through didn't run: the reports whose submissions are done get the GPU's time
       now, before a save state copies them or a translation changes */
    vk_lock();
    fold_fix();
    vk_unlock();
}
void vk_release_drain_gpu(u64 gva, u64 size) {
    const int scan = size && !vk_result_landing(); /* a landing in progress drains nothing, as in release_match */
    vk_lock();
    vk_cbv_land_all(VK_CBV_LAND_RELEASE); /* before the guest can see the releases (cbver.c) */
    pm_lock(&g_rlock);
    i64 last = -1;
    for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed);
         scan && i < atomic_load_explicit(&g_rhead, memory_order_relaxed); i++) {
        const Release* r = &g_rq[i % RQ_N];
        if (r->gva && r->len && (r->gva >= gva ? r->gva - gva < size : gva - r->gva < r->len)) last = (i64)i;
    }
    u64 gate = 0, cgate = 0;
    if (last >= 0) {
        hold_inplace(g_rheld, atomic_load_explicit(&g_rhead, memory_order_relaxed));
        g_rheld = atomic_load_explicit(&g_rhead, memory_order_relaxed); /* needed now, as in release_match */
        if (g_rthread) pc_broadcast(&g_rcv);
        gate = atomic_load_explicit(&g_rq[last % RQ_N].gate, memory_order_relaxed);
        cgate = atomic_load_explicit(&g_rq[last % RQ_N].cgate, memory_order_relaxed);
    }
    pm_unlock(&g_rlock);
    if (last >= 0) {
        submit_through(gate);
        vk_wait_submit(gate);
        vk_compute_wait(cgate);
        release_through(gate, cgate);
    }
    fold_fix(); /* as vk_release_drain: the reports done get the GPU's time before the translation changes */
    vk_unlock();
}
void vk_release_retire(u32 id) { release_match(0, 0, id, 0); }
/* The queued increments of syncpoint id up to the one that brings it to thresh, counted from its value now (increments
   are performed under g_rlock, so the two agree), with every release before them: performed on the waiting thread once
   the submit and the compute batch the last one waits for are done, as the release thread would perform them, so that
   no wake of that thread comes between the GPU and the waiter. Only releases the stream holds no longer, whose submit
   is made; with block 0, only when the GPU has done it already */
int vk_release_wait(u32 id, u32 thresh, int block) {
    if (id >= SYNC_N || !atomic_load_explicit(&g_rincr[id], memory_order_acquire)) return 0;
    u64 gate = 0, cgate = 0;
    int found = 0;
    pm_lock(&g_rlock);
    u32 v = syncpt_read(id);
    for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed); i < g_rheld; i++) {
        const Release* r = &g_rq[i % RQ_N];
        if (r->gva || r->id != id || (i32)(++v - thresh) < 0) continue;
        gate = atomic_load_explicit(&r->gate, memory_order_relaxed);
        cgate = atomic_load_explicit(&r->cgate, memory_order_relaxed);
        found = 1;
        break;
    }
    pm_unlock(&g_rlock);
    if (!found || gate > vk_last_submit()) return 0;
    if (!block) {
        u64 submitted = 0, done = 0;
        vk_submit_progress(&submitted, &done);
        if (done < gate) return 0;
        if (cgate) {
            vk_compute_progress(&submitted, &done);
            if (done < cgate) return 0;
        }
    }
    SNX_ZONE(z, "vk release wait");
    vk_wait_submit(gate);
    vk_compute_wait(cgate);
    release_through(gate, cgate);
    return 1;
}
/* The render enable's comparison of a count with zero (renderer.h render_predicate), when the count is a samples report
   still queued: made on the GPU (query.c's predicates), or known without it. The report must be the last release
   queued over the count's 8 bytes, and the other side of the comparison zero, read without waiting for anything, or
   such a report too, of the same counter's epoch (compare_queued) */
/* the queued release that is the last over [gva, gva + 8): its queue number, -1 when none is, -2 when the last isn't
   a whole samples count there. With g_rlock held */
static i64 count_queued(u64 gva) {
    i64 last = -1;
    u64 c = gmmu_translate(gva);
    if (!g_rodd && c && !(c & 3) && (c & 4095) <= 4096 - 8) /* by the words' index */
        for (u32 o = 0; o < 8; o += 4) {
            u32 i = rix_find(g_rix, RIX_N - 1, c + o);
            if (g_rix[i].key && (i64)g_rix[i].seq > last) last = (i64)g_rix[i].seq;
        }
    else {
        Backing range;
        backing_of(&range, gva, 8);
        last = latest_over(&range);
    }
    if (last >= 0) {
        const Release* r = &g_rq[last % RQ_N];
        if (!r->samples || r->gva != gva || r->len != 16) return -2;
    }
    return last;
}
/* the 8 bytes at gva are zero now, as the stream sees them, nothing pending over them. With vk_lock held */
static int reads_zero(u64 gva) {
    u64 v = 0;
    if (vk_compute_pending(gva, 8) || vk_buf_pending(gva, 8) || vk_gfx_image_pending(gva, 8)) return 0;
    gmem_read_raw(gva, &v, 8);
    return v == 0;
}
/* two values results the GPU hasn't landed hold, no release queued over them: compared on the GPU too, where the
   CPU would wait for the results to land. With vk_lock held: 2 with *pred, else -1 */
static int compare_on_gpu(u64 a, int equal, u32* pred) {
    u32 slot = 0;
    int queued = 0;
    if (!(vk_compute_pending(a, 24) || vk_buf_pending(a, 24) || vk_gfx_image_pending(a, 24))) return -1;
    if (atomic_load_explicit(&g_gpu_releases, memory_order_acquire)) {
        pm_lock(&g_rlock);
        queued = count_queued(a) != -1 || count_queued(a + 16) != -1;
        pm_unlock(&g_rlock);
    }
    if (queued || !vk_query_pred_compare(a, &slot)) return -1;
    *pred = (slot + 1) | (equal ? VK_PRED_EQUAL : 0);
    return 2;
}
/* Both sides counts still queued, the releases ia and ib, of one counter's epoch: a game reports before and after a
   depth pass and draws when the two differ. A counter's reports in an epoch are cumulative, so the two differ when a
   segment between their ends counted a sample: a predicate over those segments, as a count's against zero is over all
   of its own. With the targets scaled up, a difference that vk_query_value's rounding to the guest's size would lose
   still draws. With vk_lock held: 2 with *pred, 0 or 1 when known without the GPU, -1 when no predicate can be had */
static int compare_queued(i64 ia, i64 ib, int equal, u32* pred) {
    i64 lo = ia < ib ? ia : ib, hi = ia < ib ? ib : ia;
    Release* h = &g_rq[hi % RQ_N];
    u32 slot = 0;
    int k;
    pm_lock(&g_rlock);
    u64 from = g_rq[lo % RQ_N].qend;
    if (!h->dpred) {
        /* every whole count queued gets its predicate against the count before it of its counter, in one batch, as
           the predicates against zero are made: a frame's tests come before the draws they decide */
        u64 batch[RQ_N];
        i64 last[VK_QUERY_COUNTERS];
        u32 nb = 0, j;
        for (j = 0; j < VK_QUERY_COUNTERS; j++) last[j] = -1;
        for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed);
             i < atomic_load_explicit(&g_rhead, memory_order_relaxed); i++) {
            Release* r = &g_rq[i % RQ_N];
            const Release* p;
            if (!r->samples || r->qch >= VK_QUERY_COUNTERS) continue;
            p = last[r->qch] >= 0 ? &g_rq[last[r->qch] % RQ_N] : NULL;
            last[r->qch] = (i64)i;
            if (r->dpred || !p || p->qfirst != r->qfirst || p->len != 16 || r->len != 16) continue;
            k = p->qend == r->qend ? 0 : vk_query_pred_job(r->qch, p->qend, r->qend, 0, VK_PRED_PREV_NONE, 0, &slot);
            r->dpred = k == 2 ? (int)slot + 1 : k == 1 ? PRED_NONZERO : k == 0 ? PRED_ZERO : PRED_NONE;
            r->dfrom = p->qend;
            if (k == 2) batch[nb++] = i;
        }
        pm_unlock(&g_rlock);
        if (nb && !vk_query_pred_flush()) { /* no predicates: the counts are waited for */
            pm_lock(&g_rlock);
            for (j = 0; j < nb; j++) g_rq[batch[j] % RQ_N].dpred = PRED_NONE;
            pm_unlock(&g_rlock);
        }
        pm_lock(&g_rlock);
    }
    if (h->dpred && h->dfrom == from) {
        k = h->dpred;
        pm_unlock(&g_rlock);
        if (k > 0) vk_query_pred_hold((u32)k - 1);
    } else {
        /* not the count before it (another report of the counter came between them): a predicate for this render
           enable alone, held by the caller only */
        u32 qch = h->qch;
        u64 end = h->qend;
        pm_unlock(&g_rlock);
        k = from == end ? 0 : vk_query_pred_job(qch, from, end, 0, VK_PRED_PREV_NONE, 0, &slot);
        k = k == 2   ? (vk_query_pred_flush() ? (int)slot + 1 : PRED_NONE)
            : k == 1 ? PRED_NONZERO
            : k == 0 ? PRED_ZERO
                     : PRED_NONE;
    }
    if (k > 0) {
        *pred = (u32)k | (equal ? VK_PRED_EQUAL : 0);
        return 2;
    }
    return k == PRED_ZERO || k == PRED_NONZERO ? (k == PRED_ZERO) == !!equal : -1;
}
/* vk_render_predicate's cases since the last stats, under vk_lock. The two last are the pairs of compare_queued */
enum {
    RP_NO_PRED,
    RP_NONE_GPU,
    RP_NONE_CPU,
    RP_ONE_GPU,
    RP_ONE_KNOWN,
    RP_ONE_CPU,
    RP_BOTH_CPU,
    RP_OTHER_CPU,
    RP_BOTH_GPU,
    RP_BOTH_KNOWN,
    RP_N
};
static u64 g_rp_cases[RP_N];
void vk_render_predicate_log(void) {
    static const char* const name[RP_N] = {"no predicate support (CPU)", "neither queued, on the GPU",
                                           "neither queued (CPU)",         "one queued, on the GPU",
                                           "one queued, known",            "one queued (CPU)",
                                           "both queued (CPU)",            "other (CPU)",
                                           "both queued, on the GPU",      "both queued, known"};
    char line[512];
    int at = 0;
    u64 total = 0;
    if (g_settings.log_level < 2) return;
    vk_lock();
    for (int i = 0; i < RP_N; i++) {
        total += g_rp_cases[i];
        if (g_rp_cases[i] && at < (int)sizeof line)
            at += snprintf(line + at, sizeof line - (size_t)at, "%s %llu %s", at ? "," : "",
                           (unsigned long long)g_rp_cases[i], name[i]);
        g_rp_cases[i] = 0;
    }
    vk_unlock();
    if (total) LOG("vulkan: %llu render enables:%s\n", (unsigned long long)total, line);
}
int vk_render_predicate(u64 a, int equal, u32* pred) {
    i64 ia, ib, at;
    u32 slot = 0;
    int got = -1, k, pair;
    if (!atomic_load_explicit(&g_gpu_releases, memory_order_acquire)) {
        vk_lock();
        got = vk_query_pred_ok() ? compare_on_gpu(a, equal, pred) : -1;
        g_rp_cases[!vk_query_pred_ok() ? RP_NO_PRED : got == 2 ? RP_NONE_GPU : RP_NONE_CPU]++;
        vk_unlock();
        return got;
    }
    vk_lock();
    if (!vk_query_pred_ok()) { /* outside g_rlock, which the game's threads take: it may make the shader */
        g_rp_cases[RP_NO_PRED]++;
        /* Without VK_EXT_conditional_rendering, reading a still-queued occlusion count stalls the CPU/GPU
           pipeline in vkWaitSemaphores. For standard occlusion culling (!equal: draw if samples != 0),
           conservatively drawing avoids the GPU drain while the depth buffer still culls occluded pixels. */
        if (!equal) {
            pm_lock(&g_rlock);
            ia = count_queued(a);
            ib = count_queued(a + 16);
            pm_unlock(&g_rlock);
            if (ia >= 0 || ib >= 0) {
                vk_unlock();
                return 1;
            }
        }
        vk_unlock();
        return -1;
    }
    pm_lock(&g_rlock);
    ia = count_queued(a);
    ib = count_queued(a + 16);
    pair = ia >= 0 && ib >= 0 && g_rq[ia % RQ_N].qch == g_rq[ib % RQ_N].qch &&
           g_rq[ia % RQ_N].qch < VK_QUERY_COUNTERS && g_rq[ia % RQ_N].qfirst == g_rq[ib % RQ_N].qfirst;
    pm_unlock(&g_rlock);
    if (pair) {
        got = compare_queued(ia, ib, equal, pred);
        g_rp_cases[got == 2 ? RP_BOTH_GPU : got >= 0 ? RP_BOTH_KNOWN : RP_BOTH_CPU]++;
        vk_unlock();
        return got;
    }
    /* one side a count still queued, the other zero */
    if (ia >= 0 && ib == -1 && reads_zero(a + 16))
        at = ia;
    else if (ib >= 0 && ia == -1 && reads_zero(a))
        at = ib;
    else {
        got = ia == -1 && ib == -1 ? compare_on_gpu(a, equal, pred) : -1;
        g_rp_cases[ia == -1 && ib == -1 ? (got == 2 ? RP_NONE_GPU : RP_NONE_CPU)
                   : ia >= 0 && ib >= 0 ? RP_BOTH_CPU
                                        : RP_OTHER_CPU]++; /* other: a -2, or a side queued over a count not zero */
        vk_unlock();
        return got;
    }
    pm_lock(&g_rlock);
    if (!g_rq[at % RQ_N].pred) {
        /* every samples report queued without a predicate gets one now, in one batch: a frame's occlusion tests
           come before the draws they decide */
        u64 batch[RQ_N];
        i64 last[VK_QUERY_COUNTERS]; /* each counter's report before, in the queue */
        u32 nb = 0, j;
        for (j = 0; j < VK_QUERY_COUNTERS; j++) last[j] = -1;
        for (u64 i = atomic_load_explicit(&g_rtail, memory_order_relaxed);
             i < atomic_load_explicit(&g_rhead, memory_order_relaxed); i++) {
            Release* r = &g_rq[i % RQ_N];
            const Release* p;
            int prev = VK_PRED_PREV_NONE;
            if (!r->samples || r->qch >= VK_QUERY_COUNTERS) continue;
            p = last[r->qch] >= 0 ? &g_rq[last[r->qch] % RQ_N] : NULL;
            last[r->qch] = (i64)i;
            if (r->pred) continue;
            if (p && p->qfirst == r->qfirst)
                prev = p->pred > 0             ? VK_PRED_PREV_SLOT
                       : p->pred == PRED_ZERO    ? VK_PRED_PREV_ZERO
                       : p->pred == PRED_NONZERO ? VK_PRED_PREV_NONZERO
                                                 : VK_PRED_PREV_NONE;
            u32 pslot = p && p->pred > 0 ? (u32)p->pred - 1 : 0;
            k = vk_query_pred_job(r->qch, r->qfirst, r->qend, p ? p->qend : 0, prev, pslot, &slot);
            r->pred = k == 2 ? (int)slot + 1 : k == 1 ? PRED_NONZERO : k == 0 ? PRED_ZERO : PRED_NONE;
            if (k == 2) batch[nb++] = i;
        }
        pm_unlock(&g_rlock);
        if (!vk_query_pred_flush()) { /* no predicates: the counts are waited for */
            pm_lock(&g_rlock);
            for (j = 0; j < nb; j++) g_rq[batch[j] % RQ_N].pred = PRED_NONE;
            pm_unlock(&g_rlock);
        }
        pm_lock(&g_rlock);
    }
    k = g_rq[at % RQ_N].pred;
    pm_unlock(&g_rlock);
    if (k > 0) {
        vk_query_pred_hold((u32)k - 1);
        *pred = (u32)k | (equal ? VK_PRED_EQUAL : 0);
        got = 2;
    } else if (k == PRED_ZERO || k == PRED_NONZERO)
        got = (k == PRED_ZERO) == !!equal;
    g_rp_cases[got == 2 ? RP_ONE_GPU : got >= 0 ? RP_ONE_KNOWN : RP_ONE_CPU]++;
    vk_unlock();
    return got;
}
void vk_render_predicate_drop(u32 pred) {
    vk_lock();
    vk_query_pred_drop((pred & ~VK_PRED_EQUAL) - 1);
    vk_unlock();
}
u32 vk_release_value(u32 id) {
    pm_lock(&g_rlock);
    /* acquire: a count with an increment of gpu_stream_incr's in it comes with that increment taken (gpu_release_value) */
    u32 n = syncpt_read(id) + (id < SYNC_N ? atomic_load_explicit(&g_rincr[id], memory_order_acquire) : 0);
    pm_unlock(&g_rlock);
    return n;
}
/* the queued count first: an increment performs (syncpt_add) before it leaves the count, so one that moves between the
   two reads is counted twice, never missed */
u32 vk_release_value_at_least(u32 id) {
    u32 queued = id < SYNC_N ? atomic_load_explicit(&g_rincr[id], memory_order_acquire) : 0;
    return syncpt_read(id) + queued;
}

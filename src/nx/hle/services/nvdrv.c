/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   Ported from Eden (src/core/hle/service/nvdrv/devices/nvmap.cpp, nvhost_as_gpu.cpp, nvhost_ctrl.cpp,
   nvhost_ctrl_gpu.cpp, nvhost_gpu.cpp, src/core/hle/service/nvdrv/core/syncpoint_manager.h,
   src/video_core/memory_manager.h):
   SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
   SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
   SPDX-FileCopyrightText: 2021 yuzu Emulator Project
   SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
   SPDX-FileCopyrightText: 2022 yuzu Emulator Project
   SPDX-FileCopyrightText: 2022 Skyline Team and Contributors */
/* nvdrv's devices, as nvservices serves them to the game's NVIDIA libraries (NVN, NvRm): nvmap's handles to guest
   memory, the GPU's address space and its page table (read by the GPU thread and the renderer through
   gmmu_translate and gmmu_run), nvhost-ctrl's syncpoints and event slots, ctrl-gpu's description of the GM20B, the GPU
   channels (whose GPFIFO submissions go to gpu.c's queue, never run in the ioctl), and the NVDEC and VIC fds that
   gpu/video/host1x.c serves. Every syncpoint user, here and in host1x, takes its ids from syncpt_alloc. The ioctl
   numbers and argument layouts are in the device headers beside this file (nvdrv_*.h) */
#include "nx/hle/hle.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/hle/services/nvdrv_ioctl.h"
#include "nx/hle/services/nvdrv_nvmap.h"
#include "nx/hle/services/nvdrv_as_gpu.h"
#include "nx/hle/services/nvdrv_ctrl.h"
#include "nx/hle/services/nvdrv_ctrl_gpu.h"
#include "nx/hle/services/nvdrv_gpu.h"
#include <stddef.h>
#include "nx/gpu/gpu.h"
#include "nx/hle/kernel/ipc.h"
#include "nx/memory/mem.h"
#include "hle/services/nvdrv.swipc.inc"
#include "nx/hle/kernel/kernel.h"
#include "common/utilities/bits.h"
#include "common/utilities/endian.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/gpu/video/host1x.h"
#include "nx/runtime/clock.h"
#include "nx/runtime/main.h"
#include "nx/runtime/platform/tracy.h"
#include "snx_settings.h"
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
static void nv_events_check(void);

/* host1x (nvmap_get) and vi (nvmap_addr_by_id) read handles on the game's other threads while they create, alloc
   and free them, so under the lock, the address and the size in one hold: two would let them describe two handles */
int nvmap_get(u32 h, u64* addr, u32* size) {
    pm_lock(&g_host.nvdrv.lock);
    int alive = h && h < NVMAP_HANDLES && g_hle.nvdrv.nvh[h].alive && g_hle.nvdrv.nvh[h].allocated;
    *addr = alive ? g_hle.nvdrv.nvh[h].addr : 0;
    *size = alive ? g_hle.nvdrv.nvh[h].size : 0;
    pm_unlock(&g_host.nvdrv.lock);
    return alive;
}
/* the live handle an id names, 0 for none. Called with the lock held */
/* CREATE gives a handle its own number as its id, so the id is the index (Eden's IocFromId: handles and ids are the
   same value); the check on id keeps that an assumption this function states rather than one it hides */
static u32 nvmap_from_id(u32 id) {
    const NvMapH* m;
    if (!id || id >= NVMAP_HANDLES) return 0;
    m = &g_hle.nvdrv.nvh[id];
    return m->alive && m->id == id ? id : 0;
}
u64 nvmap_addr_by_id(u32 id) {
    pm_lock(&g_host.nvdrv.lock);
    u32 h = nvmap_from_id(id);
    u64 a = h && g_hle.nvdrv.nvh[h].allocated ? g_hle.nvdrv.nvh[h].addr : 0;
    pm_unlock(&g_host.nvdrv.lock);
    return a;
}

/* The GPU's 40-bit address space: a two-level table from GPU page to guest page (the geometry is nvdrv.h's GMMU_*).
   The GPU thread reads it while ioctl_as changes it on others: a second-level table is installed with a CAS and loaded
   with acquire, entries are relaxed atomics */
/* the first-level index of a GPU page. Bits past the 40 the table covers are dropped, as the GPU's MMU does */
static inline u32 gmmu_l1_index(u64 page) { return (u32)(page >> GMMU_L2_BITS) & (NV_GMMU_L1 - 1); }
/* a GPU page's entry within its second-level table */
static inline u32 gmmu_l2_index(u64 page) { return (u32)(page & (GMMU_L2_ENTRIES - 1)); }
/* A page entry: the guest address of the page (bits 12 to 55, page aligned), its PTE kind in bits 56 to 63, a run hint
   in bits 1 to 11, and bit 0 set when the page is mapped; 0 when it isn't. The hint counts the pages after the entry, in its table, that are mapped
   and follow on in guest memory: a lower bound, so gmmu_run steps over a run of them in one load instead of one per
   page. A map writes its pages from the last, each counting those after it already written, and a change first
   shortens the counts before it that reach into it (gmmu_clip). The hint has the bits between the valid bit and the
   page address, so it saturates at 2047 */
#define GMMU_PTE_VALID      1ull
#define GMMU_PTE_HINT_SHIFT 1
#define GMMU_PTE_KIND_SHIFT 56
#define GMMU_PTE_KIND_MASK  (0xFFull << GMMU_PTE_KIND_SHIFT)
#define GMMU_PTE_ADDR_MASK  (~GMMU_PAGE_MASK & ~GMMU_PTE_KIND_MASK)
#define GHINT_MAX           ((1u << (GMMU_PAGE_BITS - GMMU_PTE_HINT_SHIFT)) - 1)
#define GHINT_MASK          ((u64)GHINT_MAX << GMMU_PTE_HINT_SHIFT)
static inline u64 gmmu_pte_hint(u64 e) { return (e & GHINT_MASK) >> GMMU_PTE_HINT_SHIFT; }
/* ---- changes of the page table that the GPU thread makes later (gmmu_later), in the ring g_host.nvdrv.later */
/* a queued map's pages, as gmmu_space_map rounds them */
static u64 later_size(u64 size) { return (size + GMMU_PAGE_MASK) & ~(u64)GMMU_PAGE_MASK; }
/* whether sequence number a comes after b, across the wrap */
static int later_after(u32 a, u32 b) { return a != b && (u32)(a - b) < 0x80000000u; }
/* the bytes from gva on, at most max, that the newest map queued for the GPU thread over gva shows, and in *cpu the
   guest address of gva: 0 when none is, and always on the GPU thread. Asked only where the table has no entry, so the
   common translation doesn't take the lock. Queued unmaps aren't answered for: their pages show what they showed until
   the GPU thread unmaps them, and the results pending over them land first, as with any unmap */
static u64 later_run(u64 gva, u64 max, u64* cpu) {
    const HostNvdrv* h = &g_host.nvdrv;
    u64 n = 0;
    if (!atomic_load_explicit(&h->nlater, memory_order_acquire) || gpu_on_thread()) return 0;
    pm_lock(&g_host.nvdrv.later_lock);
    for (u32 i = atomic_load_explicit(&h->nlater, memory_order_relaxed); i-- > 0;) {
        const GLater* l = &h->later[(h->later_head + i) & (h->caplater - 1)];
        if (l->kind != GMMU_LATER_MAP || gva - l->gva >= later_size(l->size)) continue;
        *cpu = l->cpu + (gva - l->gva);
        n = later_size(l->size) - (gva - l->gva);
        break;
    }
    pm_unlock(&g_host.nvdrv.later_lock);
    return n ? mem_mapped_run(*cpu, n < max ? n : max) : 0;
}
u32 gmmu_later(GmmuLaterKind kind, u64 gva, u64 cpu, u64 size, u32 nvmap) {
    HostNvdrv* h = &g_host.nvdrv;
    pm_lock(&h->later_lock);
    if (atomic_load_explicit(&h->nlater, memory_order_relaxed) ==
        h->caplater) { /* a ring twice as big, the oldest first again */
        u32 cap = h->caplater ? h->caplater * 2 : 64;
        GLater* l = malloc((size_t)cap * sizeof *l);
        if (!l) fatal("nvdrv: out of memory for %u queued changes of the GPU page table\n", cap);
        for (u32 i = 0; i < atomic_load_explicit(&h->nlater, memory_order_relaxed); i++)
            l[i] = h->later[(h->later_head + i) & (h->caplater - 1)];
        free(h->later);
        h->later = l;
        h->later_head = 0;
        h->caplater = cap;
    }
    u32 seq = ++h->later_seq ? h->later_seq : ++h->later_seq; /* 0 is none to the caller */
    h->later[(h->later_head + atomic_load_explicit(&h->nlater, memory_order_relaxed)) & (h->caplater - 1)] =
        (GLater){gva, cpu, size, seq, nvmap, kind};
    atomic_store_explicit(&h->nlater, atomic_load_explicit(&h->nlater, memory_order_relaxed) + 1, memory_order_release);
    pm_unlock(&h->later_lock);
    return seq;
}
/* On the GPU thread: the queued changes up to the sequence number in arg, the oldest first, each left in the ring until
   it is made, so that other threads see a map until the table shows it. Another thread's change older than that goes
   too, and its own call then finds it gone: it was queued before this call, and so was the work queued before it. Only
   this thread takes changes out, so the ring's head is still the change it made */
static void later_apply(void* arg) {
    HostNvdrv* h = &g_host.nvdrv;
    u32 upto = (u32)(uintptr_t)arg;
    for (;;) {
        pm_lock(&h->later_lock);
        if (!atomic_load_explicit(&h->nlater, memory_order_relaxed) || later_after(h->later[h->later_head].seq, upto)) {
            pm_unlock(&h->later_lock);
            return;
        }
        GLater c = h->later[h->later_head];
        pm_unlock(&h->later_lock);
        if (c.kind == GMMU_LATER_MAP)
            gmmu_space_map(c.gva, c.cpu, c.size);
        else if (c.kind == GMMU_LATER_UNMAP) { /* the handle goes once its pages show nothing, as with a free */
            gmmu_space_unmap(c.gva, c.size);
            nvmap_handle_drop(c.nvmap);
        } else {
            gmmu_space_free(c.gva, c.size);
            nvmap_handle_drop(c.nvmap);
        }
        pm_lock(&h->later_lock);
        h->later_head = (h->later_head + 1) & (h->caplater - 1);
        atomic_store_explicit(&h->nlater, atomic_load_explicit(&h->nlater, memory_order_relaxed) - 1,
                              memory_order_release);
        pm_unlock(&h->later_lock);
        pm_lock(&h->sync_lk);
        h->later_done = c.seq;
        pc_broadcast(&h->sync_cv);
        pm_unlock(&h->sync_lk);
    }
}
void gmmu_later_post(u32 seq) { gpu_call(later_apply, (void*)(uintptr_t)seq, NULL, 0); }
int gmmu_later_wait(u32 seq, i64 timeout_ns) {
    HostNvdrv* h = &g_host.nvdrv;
    if (gpu_on_thread()) {
        later_apply((void*)(uintptr_t)seq);
        return 1;
    }
    u64 deadline = timeout_ns > 0 ? guest_ns() + (u64)timeout_ns : 0;
    int done;
    pm_lock(&h->sync_lk);
    while (!(done = !later_after(seq, h->later_done))) {
        i64 left = -1;
        if (timeout_ns >= 0) {
            u64 now = guest_ns();
            if (!timeout_ns || now >= deadline) break;
            left = (i64)(deadline - now);
        }
        kthread_wait(&h->sync_cv, &h->sync_lk, left);
    }
    pm_unlock(&h->sync_lk);
    return done;
}
/* the guest address of a GPU address, 0 when its page isn't mapped. On the GPU thread, while ioctl_as maps and unmaps
   on others */
u64 gmmu_translate(u64 gva) {
    u64 page = gva >> GMMU_PAGE_BITS;
    _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(page)], memory_order_acquire);
    u64 e;
    if (!t || !((e = atomic_load_explicit(&t[gmmu_l2_index(page)], memory_order_relaxed)) & GMMU_PTE_VALID))
        return later_run(gva, 1, &e) ? e : 0;
    e = (e & GMMU_PTE_ADDR_MASK) | (gva & GMMU_PAGE_MASK);
    return mem_mapped_run(e, 1) ? e : 0; /* a page the guest freed after mapping it here: as unmapped */
}
/* the bytes from gva on, at most max, whose pages map to consecutive guest pages, and in *cpu the guest address of gva:
   0 when gva's page isn't mapped. One walk of the table for a range, where gmmu_translate per page walks it again */
#define GRUN_SLOTS 256u
#define GRUN_SLOT(a) (((u32)((a) >> 15) * 2654435761u) >> 24)
#define GRUN_MRU 8u
_Atomic u64 g_nv_gmmu_changes = 1;
#define g_gmmu_changes g_nv_gmmu_changes
static _Atomic u32 g_gmmu_active;
static _Thread_local struct {
    u32 lo[GRUN_SLOTS], hi[GRUN_SLOTS], cpu[GRUN_SLOTS];
    u8 exact[GRUN_SLOTS];
    u8 mru_exact[GRUN_MRU];
    u32 mru_next;
    u64 mru_lo[GRUN_MRU], mru_hi[GRUN_MRU], mru_cpu[GRUN_MRU], chg, ugen;
} t_grun;
u64 gmmu_run(u64 gva, u64 max, u64* cpu) {
    if (!max) return 0;
    const u64 chg = atomic_load_explicit(&g_gmmu_changes, memory_order_acquire);
    const u64 ugen = mem_unmap_gen();
    const u32 active = atomic_load_explicit(&g_gmmu_active, memory_order_acquire);
    if (!active && gva < (1ull << 40) && max <= (1ull << 40) - gva && chg == t_grun.chg && ugen == t_grun.ugen) {
        for (u32 k = 0; k < GRUN_MRU; k++) {
            const u64 mlo = t_grun.mru_lo[k], mhi = t_grun.mru_hi[k];
            if (gva >= mlo && gva < mhi) {
                const u64 avail = mhi - gva;
                if (max <= avail || t_grun.mru_exact[k]) {
                    *cpu = t_grun.mru_cpu[k] + (gva - mlo);
                    return max <= avail ? max : avail;
                }
            }
        }
        const u32 slot = GRUN_SLOT(gva);
        const u64 slo = (u64)t_grun.lo[slot] << GMMU_PAGE_BITS;
        const u64 shi = (u64)t_grun.hi[slot] << GMMU_PAGE_BITS;
        if (gva >= slo && gva < shi) {
            const u64 avail = shi - gva;
            const u8 ex = t_grun.exact[slot];
            if (max <= avail || ex) {
                const u64 scpu = (u64)t_grun.cpu[slot] << GMMU_PAGE_BITS;
                const u32 h = t_grun.mru_next++ & (GRUN_MRU - 1);
                t_grun.mru_lo[h] = slo;
                t_grun.mru_hi[h] = shi;
                t_grun.mru_cpu[h] = scpu;
                t_grun.mru_exact[h] = ex;
                *cpu = scpu + (gva - slo);
                return max <= avail ? max : avail;
            }
        }
    }
    u64 page = gva >> GMMU_PAGE_BITS, e;
    _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(page)], memory_order_acquire);
    /* a page with no entry: a queued map's run, which keeps its guest memory contiguous */
    if (!t || !((e = atomic_load_explicit(&t[gmmu_l2_index(page)], memory_order_relaxed)) & GMMU_PTE_VALID))
        return later_run(gva, max, cpu);
    const u64 off = gva & GMMU_PAGE_MASK;
    const u64 gva_pg = gva - off;
    const u64 cpu_pg = e & GMMU_PTE_ADDR_MASK;
    *cpu = cpu_pg | off;
    const u64 h0 = gmmu_pte_hint(e);
    u64 n_pg = (1ull + h0) << GMMU_PAGE_BITS;
    if (n_pg - off < max) {
        u64 want = cpu_pg + n_pg;
        if (h0) {
            page += h0;
            e = atomic_load_explicit(&t[gmmu_l2_index(page)], memory_order_relaxed);
        }
        while (n_pg - off < max) {
            u64 h = gmmu_pte_hint(e);
            if (h) { /* the next h pages follow on: to the last of them, whose entry tells what follows it */
                page += h;
                n_pg += h << GMMU_PAGE_BITS;
                want += h << GMMU_PAGE_BITS;
                if (n_pg - off >= max) break;
                e = atomic_load_explicit(&t[gmmu_l2_index(page)], memory_order_relaxed);
                continue;
            }
            page++;
            if (!gmmu_l2_index(page)) /* into the next second-level table */
                t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(page)], memory_order_acquire);
            if (!t) break;
            e = atomic_load_explicit(&t[gmmu_l2_index(page)], memory_order_relaxed);
            if (!(e & GMMU_PTE_VALID) || (e & GMMU_PTE_ADDR_MASK) != want) break;
            n_pg += GMMU_PAGE_SIZE;
            want += GMMU_PAGE_SIZE;
        }
    }
    /* a game's GPU mappings can outlive the guest memory behind them, which has no host memory left: the run stops
       there, as at a page with no entry */
    const u64 n = n_pg - off;
    const u64 want_n = n < max ? n : max;
    u64 probe = off + want_n;
    if (probe < (16u << 20)) probe = (16u << 20);
    if (probe > n_pg) probe = n_pg;
    const u64 m = mem_mapped_run_max(cpu_pg, off + want_n, probe);
    if (m <= off) return 0;
    const u8 is_exact = (u8)((n < max && m == n_pg) || m < off + want_n);
    if (!active && gva < (1ull << 40) && m <= (1ull << 40) - gva_pg &&
        chg == atomic_load_explicit(&g_gmmu_changes, memory_order_acquire) &&
        !atomic_load_explicit(&g_gmmu_active, memory_order_acquire) && ugen == mem_unmap_gen()) {
        if (t_grun.chg != chg || t_grun.ugen != ugen) {
            memset(&t_grun, 0, sizeof t_grun);
            t_grun.chg = chg;
            t_grun.ugen = ugen;
        }
        const u32 h = t_grun.mru_next++ & (GRUN_MRU - 1);
        t_grun.mru_lo[h] = gva_pg;
        t_grun.mru_hi[h] = gva_pg + m;
        t_grun.mru_cpu[h] = cpu_pg;
        t_grun.mru_exact[h] = is_exact;
        if (!(m & GMMU_PAGE_MASK) && cpu_pg <= (0xFFFFFFFFull << GMMU_PAGE_BITS) - m) {
            const u32 slot = GRUN_SLOT(gva);
            t_grun.lo[slot] = (u32)(gva_pg >> GMMU_PAGE_BITS);
            t_grun.hi[slot] = (u32)((gva_pg + m) >> GMMU_PAGE_BITS);
            t_grun.cpu[slot] = (u32)(cpu_pg >> GMMU_PAGE_BITS);
            t_grun.exact[slot] = is_exact;
        }
    }
    return (m - off) < want_n ? (m - off) : want_n;
}
u32 gmmu_kind(u64 gva) {
    u64 page = gva >> GMMU_PAGE_BITS, e;
    _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(page)], memory_order_acquire);
    if (!t || !((e = atomic_load_explicit(&t[gmmu_l2_index(page)], memory_order_relaxed)) & GMMU_PTE_VALID))
        return GMMU_KIND_PITCH;
    return (u32)(e >> GMMU_PTE_KIND_SHIFT);
}
static _Atomic u64* gmmu_l2(u32 i) {
    _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[i], memory_order_acquire);
    if (t) return t;
    _Atomic u64* n = calloc(GMMU_L2_ENTRIES, sizeof *n);
    if (!n) fatal("nvdrv: out of memory for the GPU page table\n");
    if (atomic_compare_exchange_strong_explicit(&g_hle.nvdrv.gmmu[i], &t, n, memory_order_acq_rel,
                                                memory_order_acquire))
        return n;
    free(n);
    return t;
}
/* the renderer's caches may describe what was mapped at [gva, gva+size) before: they hear of every change */
/* the table's changes so far, at the start and at the end of each: a cache of translations made between the two sees
   another count after them (gmmu_changes) */
u64 gmmu_changes(void) { return atomic_load_explicit(&g_gmmu_changes, memory_order_acquire); }
static void gmmu_change_begin(u64 gva, u64 size) {
    atomic_fetch_add_explicit(&g_gmmu_active, 1, memory_order_acq_rel);
    atomic_fetch_add_explicit(&g_gmmu_changes, 1, memory_order_acq_rel);
    if (g_gpu_mapping_begin) g_gpu_mapping_begin(gva, size, GPU_MAPPING_GMMU);
}
static void gmmu_change_end(u64 gva, u64 size) {
    atomic_fetch_add_explicit(&g_gmmu_changes, 1, memory_order_acq_rel);
    atomic_fetch_sub_explicit(&g_gmmu_active, 1, memory_order_acq_rel);
    gpu_mem_remapped(gva, size);
    if (g_gpu_mapping_end) g_gpu_mapping_end();
}
/* the counts of the entries before page first stop short of it, before it changes */
static void gmmu_clip(u64 first) {
    for (u64 k = 1; k <= GHINT_MAX && k <= first; k++) {
        u64 q = first - k, e;
        _Atomic u64* t;
        if ((q ^ first) >> GMMU_L2_BITS) break; /* counts stay in their table */
        t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(q)], memory_order_acquire);
        if (!t) break;
        e = atomic_load_explicit(&t[gmmu_l2_index(q)], memory_order_relaxed);
        if (gmmu_pte_hint(e) >= k)
            atomic_store_explicit(&t[gmmu_l2_index(q)], (e & ~GHINT_MASK) | ((k - 1) << GMMU_PTE_HINT_SHIFT),
                                  memory_order_relaxed);
    }
}
/* ---- the page table again as runs, and their index by guest page, for gmmu_aliases. Mappings change a few times a
   frame at most, while the renderer asks, hundreds of thousands of times a frame, about GPU ranges where results it
   keeps per page may have been written through another GPU address: the index lets it record those once, at every
   alias, when a result is made (vk/pending_pages.c, maxwell/maxwell3d.c) instead of translating each range it asks
   about. The runs follow the table's page numbers, which wrap at GMMU_PAGES as gmmu_l1_index drops the bits past
   them */
static void grun_room(u32 more) {
    u32 nc = g_hle.nvdrv.capgruns ? g_hle.nvdrv.capgruns : 1024;
    GRun* r;
    if (g_hle.nvdrv.ngruns + more <= g_hle.nvdrv.capgruns) return;
    while (nc < g_hle.nvdrv.ngruns + more) nc *= 2;
    r = realloc(g_hle.nvdrv.gruns, (size_t)nc * sizeof *r);
    if (!r) fatal("nvdrv: out of memory for the GPU page table's runs\n");
    g_hle.nvdrv.gruns = r;
    g_hle.nvdrv.capgruns = nc;
}
/* the first run that ends past page g */
static u32 grun_find(u64 g) {
    const GRun* r = g_hle.nvdrv.gruns;
    u32 lo = 0, hi = g_hle.nvdrv.ngruns;
    while (lo < hi) {
        u32 m = lo + (hi - lo) / 2;
        if (r[m].gpage + r[m].pages <= g)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}
/* The runs' edges in guest order (GAlias.edge), kept at each change of the runs: the index's build
   was a qsort of 2 * ngruns edges after each mapping change, most of its time (gmmu_aliases' callers ask after each
   change, and one game changes its mappings many times a frame). Each edge names its run by its place in gruns, so a
   run put in or taken out moves the places after it (edge_shift). Not kept while edges_ok is 0: the next build sorts
   them again */
static int edges_kept(void) { return g_hle.nvdrv.alias.edges_ok; }
/* the first edge of key `key` or after */
static u32 edge_find(u64 key) {
    const GEdge* e = g_hle.nvdrv.alias.edge;
    u32 lo = 0, hi = g_hle.nvdrv.alias.nedge;
    while (lo < hi) {
        u32 m = lo + (hi - lo) / 2;
        if (e[m].key < key)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}
static void edge_insert(u64 key, u32 run) {
    GAlias* x = &g_hle.nvdrv.alias;
    if (x->nedge == x->capedge) {
        u32 nc = x->capedge ? x->capedge * 2 : 2048;
        GEdge* e = realloc(x->edge, (size_t)nc * sizeof *e);
        if (!e) fatal("nvdrv: out of memory for the GPU mappings' edges\n");
        x->edge = e;
        x->capedge = nc;
    }
    u32 k = edge_find(key);
    memmove(&x->edge[k + 1], &x->edge[k], (x->nedge - k) * sizeof *x->edge);
    x->edge[k] = (GEdge){key, run};
    x->nedge++;
}
static void edge_remove(u64 key, u32 run) {
    GAlias* x = &g_hle.nvdrv.alias;
    u32 k = edge_find(key);
    while (k < x->nedge && x->edge[k].key == key && x->edge[k].run != run) k++;
    if (k == x->nedge || x->edge[k].key != key) { /* not there: the edges no longer match the runs */
        WARN_LIMIT(4, "nvdrv: no edge of GPU mapping run %u at guest page %llx: the edges are sorted again\n", run,
                   (unsigned long long)(key >> 1));
        x->edges_ok = 0;
        return;
    }
    memmove(&x->edge[k], &x->edge[k + 1], (x->nedge - k - 1) * sizeof *x->edge);
    x->nedge--;
}
/* run k's two edges in, or out */
static void run_edges(u32 k, int in) {
    const GRun* r = &g_hle.nvdrv.gruns[k];
    if (!edges_kept()) return;
    if (in) {
        edge_insert(r->cpage << 1 | 1, k);
        edge_insert((r->cpage + r->pages) << 1, k);
    } else {
        edge_remove(r->cpage << 1 | 1, k);
        edge_remove((r->cpage + r->pages) << 1, k);
    }
}
/* the runs at from on moved by delta places (a run put in before them, or runs taken out) */
static void edge_shift(u32 from, u32 delta, int up) {
    GAlias* x = &g_hle.nvdrv.alias;
    if (!edges_kept()) return;
    for (u32 i = 0; i < x->nedge; i++)
        if (x->edge[i].run >= from) x->edge[i].run = up ? x->edge[i].run + delta : x->edge[i].run - delta;
}
/* takes pages [g0, g1) out of the runs. With own, only from the runs still showing guest page c0 + (p - g0) at each
   page p, which are the pages gmmu_unmap's own clears: a run shows them at all its pages or at none */
static void grun_cut(u64 g0, u64 g1, int own, u64 c0) {
    GRun* r = g_hle.nvdrv.gruns;
    u32 n = g_hle.nvdrv.ngruns, k = grun_find(g0), w;
    if (k < n && r[k].gpage < g0 && r[k].gpage + r[k].pages > g1) { /* inside one run: its head and tail stay */
        GRun tail;
        if (own && r[k].cpage - r[k].gpage != c0 - g0) return;
        tail.gpage = g1;
        tail.pages = r[k].gpage + r[k].pages - g1;
        tail.cpage = r[k].cpage + (g1 - r[k].gpage);
        run_edges(k, 0);
        r[k].pages = g0 - r[k].gpage;
        run_edges(k, 1);
        grun_room(1);
        r = g_hle.nvdrv.gruns;
        memmove(&r[k + 2], &r[k + 1], (n - k - 1) * sizeof *r);
        r[k + 1] = tail;
        g_hle.nvdrv.ngruns++;
        edge_shift(k + 1, 1, 1);
        run_edges(k + 1, 1);
        return;
    }
    const u32 k0 = k;
    u32 kend = k;
    while (kend < n && r[kend].gpage < g1) kend++;
    for (u32 j = k0; j < kend; j++) run_edges(j, 0); /* in again below, as they are after the cut */
    for (w = k; k < n && r[k].gpage < g1; k++) {
        GRun e = r[k];
        u64 end = e.gpage + e.pages;
        if (!own || e.cpage - e.gpage == c0 - g0) {
            if (e.gpage < g0) { /* its head stays */
                e.pages = g0 - e.gpage;
            } else if (end > g1) { /* its tail stays */
                e.cpage += g1 - e.gpage;
                e.gpage = g1;
                e.pages = end - g1;
            } else /* all of it goes */
                continue;
        }
        r[w++] = e;
    }
    if (w != k) {
        memmove(&r[w], &r[k], (n - k) * sizeof *r);
        g_hle.nvdrv.ngruns = n - (k - w);
        edge_shift(kend, kend - w, 0);
    }
    for (u32 j = k0; j < w; j++) run_edges(j, 1);
}
/* the table's pages first to last (gmmu_map's and gmmu_unmap's numbers) changed: mapped to guest memory from cpu on,
   or cleared (with own, only those still mapped where a mapping of cpu put them) */
static void grun_change(u64 first, u64 last, int map, int own, u64 cpu) {
    pm_lock(&g_host.nvdrv.alias_lock);
    for (;;) {
        u64 g = first & (GMMU_PAGES - 1), n = last - first + 1;
        if (n > GMMU_PAGES - g) n = GMMU_PAGES - g; /* the rest wraps to page 0 */
        if (map) {
            u32 k;
            grun_cut(g, g + n, 0, 0);
            grun_room(1);
            k = grun_find(g);
            memmove(&g_hle.nvdrv.gruns[k + 1], &g_hle.nvdrv.gruns[k],
                    (g_hle.nvdrv.ngruns - k) * sizeof *g_hle.nvdrv.gruns);
            g_hle.nvdrv.gruns[k].gpage = g;
            g_hle.nvdrv.gruns[k].pages = n;
            g_hle.nvdrv.gruns[k].cpage = cpu >> GMMU_PAGE_BITS;
            g_hle.nvdrv.ngruns++;
            edge_shift(k, 1, 1);
            run_edges(k, 1);
        } else if (!own || !(cpu & GHINT_MASK)) /* an own unmap compares its address's hint bits too: set, none match */
            grun_cut(g, g + n, own, cpu >> GMMU_PAGE_BITS);
        if (n >= last - first + 1) break;
        first += n;
        cpu += n << GMMU_PAGE_BITS;
    }
    g_hle.nvdrv.alias.stale = 1;
    pm_unlock(&g_host.nvdrv.alias_lock);
}
static int gedge_cmp(const void* a, const void* b) {
    u64 x = ((const GEdge*)a)->key, y = ((const GEdge*)b)->key;
    return (x > y) - (x < y);
}
/* the runs' edges into e (2 * ngruns of them), sorted */
static void edges_sort(GEdge* e) {
    const GRun* r = g_hle.nvdrv.gruns;
    u32 n = g_hle.nvdrv.ngruns;
    for (u32 i = 0; i < n; i++) {
        e[2 * i].key = r[i].cpage << 1 | 1;
        e[2 * i].run = i;
        e[2 * i + 1].key = (r[i].cpage + r[i].pages) << 1;
        e[2 * i + 1].run = i;
    }
    qsort(e, 2 * (size_t)n, sizeof *e, gedge_cmp);
}
/* the index from the runs: a sweep over their edges in guest order, keeping the runs over the current interval in
   act (pos[r] is run r's place there). The first pass counts what the second writes. The edges are the ones kept in
   order at each change (sorted again once where they don't match the runs) */
static void alias_build(void) {
    GAlias* x = &g_hle.nvdrv.alias;
    u32 n = g_hle.nvdrv.ngruns, ne = 2 * n, i, nb = 0, nact, pass;
    u64 ncover = 0, t0 = plat_ns();
    GEdge* e;
    u32 *act, *pos;
    x->stale = 0;
    x->nbound = 0;
    x->query = 0;
    x->builds++;
    if (x->edges_ok && x->nedge != ne)
        WARN_LIMIT(4, "nvdrv: %u edges kept for %u GPU mapping runs: sorted again\n", x->nedge, n);
    if (!x->edges_ok || x->nedge != ne) { /* after a state's load, or edges that went wrong: once */
        if (ne > x->capedge) {
            GEdge* grown = realloc(x->edge, (size_t)(ne ? ne : 1) * sizeof *grown);
            if (!grown) fatal("nvdrv: out of memory for the GPU mappings' edges\n");
            x->edge = grown;
            x->capedge = ne ? ne : 1;
        }
        edges_sort(x->edge);
        x->nedge = ne;
        x->edges_ok = 1;
    }
    if (!n) return;
    if (n > 0x40000000u) fatal("nvdrv: too many GPU mappings for their index\n");
    act = malloc(2 * (size_t)n * sizeof *act);
    if (!act) fatal("nvdrv: out of memory for the GPU mappings' index\n");
    pos = act + n;
    e = x->edge;
    for (pass = 0; pass < 2; pass++) {
        nb = 0;
        ncover = 0;
        nact = 0;
        for (i = 0; i < ne;) {
            u64 page = e[i].key >> 1;
            for (; i < ne && e[i].key >> 1 == page; i++) {
                u32 k = e[i].run, moved;
                if (e[i].key & 1) {
                    pos[k] = nact;
                    act[nact++] = k;
                    continue;
                }
                moved = act[--nact];
                act[pos[k]] = moved;
                pos[moved] = pos[k];
            }
            if (pass) {
                x->bound[nb] = page;
                x->first[nb] = (u32)ncover;
                memcpy(x->cover + ncover, act, nact * sizeof *act);
            }
            nb++;
            ncover += nact;
        }
        if (!pass) {
            size_t need;
            if (ncover > 0xFFFFFFFFu - nb) fatal("nvdrv: the GPU mappings' index is too large\n");
            need = (size_t)nb * sizeof *x->bound + ((size_t)nb + 1 + n + (size_t)ncover) * sizeof *x->first;
            if (need > x->cap) {
                free(x->bound);
                x->bound = malloc(need);
                if (!x->bound) fatal("nvdrv: out of memory for the GPU mappings' index\n");
                x->cap = need;
            }
            x->first = (u32*)(x->bound + nb);
            x->seen = x->first + nb + 1;
            x->cover = x->seen + n;
            memset(x->seen, 0, n * sizeof *x->seen);
        }
    }
    x->first[nb] = (u32)ncover;
    x->nbound = nb;
    free(act);
    x->build_ns += plat_ns() - t0;
}
void gmmu_alias_log(void) {
    GAlias* x = &g_hle.nvdrv.alias;
    pm_lock(&g_host.nvdrv.alias_lock);
    const u32 builds = x->builds, runs = g_hle.nvdrv.ngruns;
    const u64 ns = x->build_ns;
    x->builds = 0;
    x->build_ns = 0;
    pm_unlock(&g_host.nvdrv.alias_lock);
    LOG("gmmu: %u alias index builds over 600 presents, %u runs, %.2f ms\n", builds, runs, (double)ns / 1e6);
}
void gmmu_aliases(u64 cpu, u64 size, void (*fn)(void* ctx, u64 gva, u64 n), void* ctx) {
    GAlias* x = &g_hle.nvdrv.alias;
    u64 end = cpu + size < cpu ? ~(u64)0 : cpu + size, c0 = cpu >> GMMU_PAGE_BITS, c1 = (end - 1) >> GMMU_PAGE_BITS;
    u32 lo = 0, hi, i, k;
    if (!size) return;
    pm_lock(&g_host.nvdrv.alias_lock);
    if (x->stale) alias_build();
    if (!++x->query && x->nbound) { /* the stamps wrapped: none may look current */
        memset(x->seen, 0, g_hle.nvdrv.ngruns * sizeof *x->seen);
        x->query = 1;
    }
    for (hi = x->nbound; lo < hi;) { /* past the last bound at or before c0 */
        u32 m = lo + (hi - lo) / 2;
        if (x->bound[m] <= c0)
            lo = m + 1;
        else
            hi = m;
    }
    for (i = lo ? lo - 1 : 0; i + 1 < x->nbound && x->bound[i] <= c1; i++)
        for (k = x->first[i]; k < x->first[i + 1]; k++) {
            u32 ri = x->cover[k];
            const GRun* r = &g_hle.nvdrv.gruns[ri];
            u64 rlo = r->cpage << GMMU_PAGE_BITS, rhi = (r->cpage + r->pages) << GMMU_PAGE_BITS, a, b;
            if (x->seen[ri] == x->query) continue;
            x->seen[ri] = x->query;
            a = rlo > cpu ? rlo : cpu;
            b = rhi < end ? rhi : end;
            if (a < b) fn(ctx, (r->gpage << GMMU_PAGE_BITS) + (a - rlo), b - a);
        }
    pm_unlock(&g_host.nvdrv.alias_lock);
}
void gmmu_pieces(u64 gva, u64 size, void (*fn)(void* ctx, u64 gva, u64 cpu, u64 n), void* ctx) {
    u64 g0 = gva >> GMMU_PAGE_BITS, g1;
    if (!size) return;
    g1 = ((gva + size - 1) >> GMMU_PAGE_BITS) + 1;
    pm_lock(&g_host.nvdrv.alias_lock);
    for (u32 k = grun_find(g0); k < g_hle.nvdrv.ngruns && g_hle.nvdrv.gruns[k].gpage < g1; k++) {
        const GRun* r = &g_hle.nvdrv.gruns[k];
        u64 a = r->gpage > g0 ? r->gpage : g0, b = r->gpage + r->pages < g1 ? r->gpage + r->pages : g1;
        fn(ctx, a << GMMU_PAGE_BITS, (r->cpage + (a - r->gpage)) << GMMU_PAGE_BITS, (b - a) << GMMU_PAGE_BITS);
    }
    pm_unlock(&g_host.nvdrv.alias_lock);
}
void gmmu_map(u64 gva, u64 cpu, u64 size) { gmmu_map_kind(gva, cpu, size, GMMU_KIND_PITCH); }
void gmmu_map_kind(u64 gva, u64 cpu, u64 size, u32 kind) {
    u64 first, last, p;
    if (!size) return;
    gmmu_change_begin(gva, size);
    first = gva >> GMMU_PAGE_BITS;
    last = (gva + size - 1) >> GMMU_PAGE_BITS;
    gmmu_clip(first);
    for (p = last;; p--) { /* from the last, so a page's count covers only pages already written */
        _Atomic u64* t = gmmu_l2(gmmu_l1_index(p));
        u64 h = last - p, room = (GMMU_L2_ENTRIES - 1) - gmmu_l2_index(p); /* counts stay in their table */
        u64 e;
        if (h > room) h = room;
        if (h > GHINT_MAX) h = GHINT_MAX;
        e = (cpu + ((p - first) << GMMU_PAGE_BITS)) | (u64)(kind & 0xFFu) << GMMU_PTE_KIND_SHIFT |
            (h << GMMU_PTE_HINT_SHIFT) | GMMU_PTE_VALID;
        atomic_store_explicit(&t[gmmu_l2_index(p)], e, memory_order_relaxed);
        if (p == first) break;
    }
    grun_change(first, last, 1, 0, cpu);
    gmmu_change_end(gva, size);
}
/* clears the pages of [gva, gva+size). With own set, only the pages still pointing where a mapping of cpu put them:
   unmapping a buffer leaves alone what was mapped over it since */
static void gmmu_unmap(u64 gva, u64 size, int own, u64 cpu) {
    u64 first, last, p;
    if (!size) return;
    gmmu_change_begin(gva, size);
    first = gva >> GMMU_PAGE_BITS;
    last = (gva + size - 1) >> GMMU_PAGE_BITS;
    /* no count may reach a page about to be cleared: the ones before the range stop short of it, and the pages in it
       that an own unmap keeps lose theirs */
    gmmu_clip(first);
    for (p = first; p <= last; p++) {
        _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(p)], memory_order_acquire);
        u64 e;
        if (!t) {
            p |= GMMU_L2_ENTRIES - 1;
            continue;
        }
        e = atomic_load_explicit(&t[gmmu_l2_index(p)], memory_order_relaxed);
        if (e & GHINT_MASK) atomic_store_explicit(&t[gmmu_l2_index(p)], e & ~GHINT_MASK, memory_order_relaxed);
    }
    for (p = first; p <= last; p++) {
        _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(p)], memory_order_acquire);
        _Atomic u64* e;
        if (!t) { /* nothing was ever mapped in this table's range: skip to the next table */
            p |= GMMU_L2_ENTRIES - 1;
            continue;
        }
        e = &t[gmmu_l2_index(p)];
        if (own && (atomic_load_explicit(e, memory_order_relaxed) & ~(GHINT_MASK | GMMU_PTE_KIND_MASK)) !=
                       ((cpu + ((p - first) << GMMU_PAGE_BITS)) | GMMU_PTE_VALID))
            continue;
        atomic_store_explicit(e, 0, memory_order_relaxed);
    }
    grun_change(first, last, 0, own, cpu);
    gmmu_change_end(gva, size);
}
/* A GPU mapping of a handle's memory pins it, as the console's nvmap does: the handle object lives until the mapping
   goes, even when FREE has given back the game's reference, and FREE reports no memory meanwhile. A pin is one piece
   of a mapping, since a split keeps a piece of its own; every pin's piece unpins it in turn */
static void nvmap_retire(u32 h);

static void nvmap_pin(u32 h) {
    if (!h || h >= NVMAP_HANDLES) return;
    pm_lock(&g_host.nvdrv.lock);
    if (g_hle.nvdrv.nvh[h].alive) g_hle.nvdrv.nvh[h].pins++;
    pm_unlock(&g_host.nvdrv.lock);
}
static void nvmap_unpin(u32 h) {
    int retire = 0;
    if (!h || h >= NVMAP_HANDLES) return;
    pm_lock(&g_host.nvdrv.lock);
    if (g_hle.nvdrv.nvh[h].alive && g_hle.nvdrv.nvh[h].pins) {
        if (!--g_hle.nvdrv.nvh[h].pins && !g_hle.nvdrv.nvh[h].refs) {
            g_hle.nvdrv.nvh[h].alive = g_hle.nvdrv.nvh[h].allocated = 0;
            retire = 1;
        }
    }
    pm_unlock(&g_host.nvdrv.lock);
    if (retire) nvmap_retire(h);
}
static GMap* gmap_add(void) {
    if (g_hle.nvdrv.ngmaps == g_hle.nvdrv.capgmaps) {
        u32 nc = g_hle.nvdrv.capgmaps ? g_hle.nvdrv.capgmaps * 2 : 1024;
        GMap* g = realloc(g_hle.nvdrv.gmaps, nc * sizeof *g);
        if (!g) fatal("nvdrv: out of memory for GPU mappings\n");
        g_hle.nvdrv.gmaps = g;
        g_hle.nvdrv.capgmaps = nc;
    }
    return &g_hle.nvdrv.gmaps[g_hle.nvdrv.ngmaps++];
}
/* a piece of a mapping of handle h, pinned */
static GMap* gmap_new(u32 h) {
    GMap* g = gmap_add();
    g->h = h;
    nvmap_pin(h);
    return g;
}
/* takes [gva, gva+size) out of the tracked pieces, splitting a piece that straddles it */
static void gmap_cut(u64 gva, u64 size) {
    u64 e = gva + size;
    for (u32 k = 0; k < g_hle.nvdrv.ngmaps;) {
        GMap* g = &g_hle.nvdrv.gmaps[k];
        u64 ge = g->gva + g->size;
        if (ge <= gva || g->gva >= e) {
            k++;
        } else if (g->gva < gva && ge > e) { /* the cut is inside: keep the head, add the tail */
            GMap tail = *g;
            tail.cpu += e - g->gva;
            tail.gva = e;
            tail.size = ge - e;
            g->size = gva - g->gva;
            *gmap_new(tail.h) = tail; /* two pieces now, each with its own pin */
            k++;
        } else if (g->gva < gva) {
            g->size = gva - g->gva;
            k++;
        } else if (ge > e) {
            g->cpu += e - g->gva;
            g->size = ge - e;
            g->gva = e;
            k++;
        } else {
            u32 h = g->h;
            g_hle.nvdrv.gmaps[k] = g_hle.nvdrv.gmaps[--g_hle.nvdrv.ngmaps];
            nvmap_unpin(h);
        }
    }
}
/* GPU VA for ALLOC_SPACE and MAP_BUFFER_EX: first fit from where the big-page region starts (Eden's
   DEFAULT_VA_SPLIT, 0x04_0000_0000, MemoryManager's split_address) to the end of the 40-bit space the gmmu covers, in
   units of the smaller big page (64 KiB). Not bounded to the big page region GET_VA_REGIONS reports: a game maps more
   than its 0x1BFFF big pages (its NVN init maps 0x20000000 bytes past it) and checks nothing against the regions.
   Free ranges are kept sorted and merged.

   An Ounce program's GPU addresses below the end of its guest address space are kept for the ones that equal a guest
   address (gmmu_space_alloc_at, nvn's memory pools): the free ranges start at the first unit, and the allocator's own
   addresses start past the guest's, so that none of them is a guest address a pool's storage may later have */
#define VA_BASE    AS_DEFAULT_VA_SPLIT
#define VA_END     (1ull << GMMU_ADDRESS_SPACE_BITS)
#define VA_UNIT    (1ull << AS_BIG_PAGE_BITS_64K) /* the allocator's unit and least alignment */
/* where the free ranges start, and where the allocator's own addresses do */
static u64 va_lo(void) { return g_ounce ? VA_UNIT : VA_BASE; }
static u64 va_alloc_lo(void) {
    u64 past = (AS_SIZE + VA_UNIT - 1) & ~(VA_UNIT - 1);
    return g_ounce && past > VA_BASE && past < VA_END ? past : VA_BASE;
}
static void va_insert(u32 k, u64 a, u64 e) {
    if (g_hle.nvdrv.nvafree == g_hle.nvdrv.capvafree) {
        u32 nc = g_hle.nvdrv.capvafree ? g_hle.nvdrv.capvafree * 2 : 64;
        VaRange* v = realloc(g_hle.nvdrv.vafree, nc * sizeof *v);
        if (!v) fatal("nvdrv: out of memory for the GPU address space\n");
        g_hle.nvdrv.vafree = v;
        g_hle.nvdrv.capvafree = nc;
    }
    memmove(&g_hle.nvdrv.vafree[k + 1], &g_hle.nvdrv.vafree[k], (g_hle.nvdrv.nvafree - k) * sizeof *g_hle.nvdrv.vafree);
    g_hle.nvdrv.vafree[k].a = a;
    g_hle.nvdrv.vafree[k].e = e;
    g_hle.nvdrv.nvafree++;
}
static void va_remove(u32 k) {
    memmove(&g_hle.nvdrv.vafree[k], &g_hle.nvdrv.vafree[k + 1],
            (g_hle.nvdrv.nvafree - k - 1) * sizeof *g_hle.nvdrv.vafree);
    g_hle.nvdrv.nvafree--;
}
static void va_init(void) {
    if (g_hle.nvdrv.va_ready) return;
    g_hle.nvdrv.va_ready = 1;
    va_insert(0, va_lo(), VA_END);
}
static u64 va_round(u64 size) { return (size + VA_UNIT - 1) & ~(VA_UNIT - 1); }
/* a GPU range the game names: inside the 40 bit space the page table covers. One past it would wrap the table's
   index onto low addresses */
static int gva_ok(u64 gva, u64 size) { return size <= VA_END && gva <= VA_END - size; }
/* guest memory a mapping points at: inside the guest's address space (GP() of an address past it is host memory) */
static int cpu_ok(u64 cpu, u64 size) { return size <= AS_SIZE && cpu <= AS_SIZE - size; }
/* takes [a, e) out of the free ranges */
static void va_take(u64 a, u64 e) {
    va_init();
    for (u32 k = 0; k < g_hle.nvdrv.nvafree;) {
        VaRange r = g_hle.nvdrv.vafree[k];
        if (r.e <= a || r.a >= e) {
            k++;
            continue;
        }
        va_remove(k);
        if (r.a < a) va_insert(k++, r.a, a);
        if (e < r.e) va_insert(k++, e, r.e);
    }
}
static void va_reserve(u64 a, u64 size) { va_take(a, a + va_round(size)); }
/* gives [a, e) back (va_free: a and size in the allocator's units); only the part inside the region counts */
static void va_give(u64 a, u64 e) {
    u64 lo = va_lo(), hi = VA_END;
    va_init();
    if (a < lo) a = lo;
    if (e > hi) e = hi;
    if (a >= e) return;
    va_take(a, e); /* what is already free isn't added twice */
    u32 k = 0;
    while (k < g_hle.nvdrv.nvafree && g_hle.nvdrv.vafree[k].a < a) k++;
    if (k > 0 && g_hle.nvdrv.vafree[k - 1].e == a) {
        a = g_hle.nvdrv.vafree[k - 1].a;
        va_remove(--k);
    }
    if (k < g_hle.nvdrv.nvafree && g_hle.nvdrv.vafree[k].a == e) {
        e = g_hle.nvdrv.vafree[k].e;
        va_remove(k);
    }
    va_insert(k, a, e);
}
static void va_free(u64 a, u64 size) { va_give(a, a + va_round(size)); }
/* a range at its own address, in whole pages: pools packed a page apart each keep theirs */
static u64 page_round(u64 size) { return (size + GMMU_PAGE_MASK) & ~(u64)GMMU_PAGE_MASK; }
/* 0 when the region has no room */
static u64 va_alloc(u64 size, u64 align) {
    u64 lo = va_alloc_lo();
    va_init();
    align = align > VA_UNIT ? align : VA_UNIT;
    for (u32 k = 0; k < g_hle.nvdrv.nvafree; k++) {
        u64 from = g_hle.nvdrv.vafree[k].a > lo ? g_hle.nvdrv.vafree[k].a : lo;
        u64 a = (from + align - 1) & ~(align - 1);
        if (a < from || a >= g_hle.nvdrv.vafree[k].e || va_round(size) > g_hle.nvdrv.vafree[k].e - a) continue;
        va_reserve(a, size);
        return a;
    }
    WARN("nvdrv: no room left in the GPU address space for %llx bytes\n", (unsigned long long)size);
    return 0;
}

/* ---- syncpoints: host1x's counters, as Eden's two syncpoint managers split them. syncpt is the value the engines
   have reached (Eden's counter_min, host1x's guest value), syncpt_max what submissions have promised it will reach
   (counter_max): a fence is a value, reached once the counter gets there across the 32-bit wrap. syncpt_alloc and
   syncpt_free are Eden's AllocateSyncpoint and FreeSyncpoint, syncpt_promise its IncrementSyncpointMaxExt, syncpt_add
   host1x's IncrementGuest, syncpt_wait its WaitGuest */
/* the syncpoint's value (ReadSyncpointMinValue); 0 for an id past the table */
u32 syncpt_read(u32 id) {
    return id < SYNCPT_IDS ? atomic_load_explicit(&g_hle.nvdrv.syncpt[id], memory_order_seq_cst) : 0;
}
u64 g_sync_shim_cpu; /* the syncpoint shim's guest CPU page (GET_SYNC_RO_MAP), 0 until bound */
/* who last bumped/promised each syncpoint, so a wait-for chain can pass through a syncpoint. The guest id when a
   guest thread did it, else the host tid: display and queue fences move on the GPU thread, which has no guest
   thread. Diagnostics only: a plain u32, written under sync_lk with the value's advance and read without the lock. */
static u32 syncpt_causer[SYNCPT_IDS];
static void syncpt_causer_mark(u32 id) {
    if (!snx_tracy_attached()) return; /* syncpt_wait reads it only with a client */
    KThread* t = kthread_cur();
    syncpt_causer[id] = t ? (u32)t->id : plat_tid();
}
/* the value moved and its waiters woken: 0 for no increment */
static int syncpt_bump(u32 id, u32 n) {
    if (id >= SYNCPT_IDS || !n) return 0;
    pm_lock(&g_host.nvdrv.sync_lk);
    u32 v = (atomic_fetch_add_explicit(&g_hle.nvdrv.syncpt[id], n, memory_order_seq_cst) + n);
    syncpt_causer_mark(id);
    if ((i32)(v - g_hle.nvdrv.syncpt_max[id]) > 0) g_hle.nvdrv.syncpt_max[id] = v; /* the CPU promises nothing first */
    pc_broadcast(&g_host.nvdrv.sync_cv);
    pm_unlock(&g_host.nvdrv.sync_lk);
    return 1;
}
void syncpt_add(u32 id, u32 n) {
    if (!syncpt_bump(id, n)) return;
    /* seq_cst, as the arm's fetch_or: an arm meanwhile is seen here or sees this increment in its own check */
    if (atomic_load_explicit(&g_hle.nvdrv.armed_tables, memory_order_seq_cst)) nv_events_check();
    gsv_syncpt_changed(); /* the Ounce syncpoint supervisor's armed waits */
    gpu_kick(); /* a GPU channel's stream may wait for it */
}
_Atomic u32 g_syncpt_events_due_any;
void syncpt_add_quiet(u32 id, u32 n) {
    if (!syncpt_bump(id, n)) return;
    if (!t_hle.nvdrv.events_due) {
        t_hle.nvdrv.events_due = 1;
        atomic_fetch_add_explicit(&g_syncpt_events_due_any, 1, memory_order_release);
    }
    gpu_kick();
}
void syncpt_events(void) {
    if (!t_hle.nvdrv.events_due) return;
    t_hle.nvdrv.events_due = 0;
    atomic_fetch_sub_explicit(&g_syncpt_events_due_any, 1, memory_order_release);
    if (atomic_load_explicit(&g_hle.nvdrv.armed_tables, memory_order_seq_cst)) nv_events_check();
    gsv_syncpt_changed(); /* the Ounce syncpoint supervisor's armed waits */
}
int syncpt_events_due(void) { return t_hle.nvdrv.events_due != 0; }
void syncpt_incr(u32 id) { syncpt_add(id, 1); }
/* raises the promised maximum by n, from at least the current value: what a fence handed back now will reach */
u32 syncpt_promise(u32 id, u32 n) {
    u32 cur, v;
    if (id >= SYNCPT_IDS) return 0;
    pm_lock(&g_host.nvdrv.sync_lk);
    cur = syncpt_read(id);
    if ((i32)(cur - g_hle.nvdrv.syncpt_max[id]) > 0) g_hle.nvdrv.syncpt_max[id] = cur;
    g_hle.nvdrv.syncpt_max[id] += n;
    syncpt_causer_mark(id);
    v = g_hle.nvdrv.syncpt_max[id];
    pm_unlock(&g_host.nvdrv.sync_lk);
    return v;
}
/* whether syncpoint id has reached thresh, counting across the 32-bit wrap */
static int syncpt_reached(u32 id, u32 thresh) { return (i32)(syncpt_read(id) - thresh) >= 0; }
/* 1 once id reaches thresh, 0 when the time runs out first. timeout_ns 0 looks once, negative waits for good. The
   deadline is absolute, so a spurious wakeup doesn't extend it, and in guest time, which a game pause stops */
int syncpt_wait(u32 id, u32 thresh, i64 timeout_ns) {
    u64 deadline;
    int reached;
    if (id >= SYNCPT_IDS) return 0;
    if (syncpt_reached(id, thresh)) return 1;
    if (!timeout_ns) return 0;
    deadline = timeout_ns > 0 ? guest_ns() + (u64)timeout_ns : 0;
    u64 started = plat_ns();
    /* the increments the renderer queued up to thresh, performed here once their GPU work is done rather than by its
       release thread, which wakes this one after; the GPU is waited for only by a wait with no limit */
    reached = gpu_release_wait(id, thresh, timeout_ns < 0) && syncpt_reached(id, thresh);
    if (!reached) {
        /* syncpt_bump broadcasts under it, so no increment slips between the check and the wait */
        pm_lock(&g_host.nvdrv.sync_lk);
        for (;;) {
            i64 left = -1;
            reached = syncpt_reached(id, thresh);
            if (reached) break;
            if (timeout_ns > 0) {
                u64 now = guest_ns();
                if (now >= deadline) break;
                left = (i64)(deadline - now);
            }
            kthread_wait(&g_host.nvdrv.sync_cv, &g_host.nvdrv.sync_lk, left);
        }
        pm_unlock(&g_host.nvdrv.sync_lk);
    }
    u64 waited_ns = plat_ns() - started;
    atomic_fetch_add_explicit(&g_host.nvdrv.syncpt_waits, 1, memory_order_relaxed);
    [[maybe_unused]] double ms = (double)waited_ns / 1e6;
    SNX_PLOT("syncpt wait ms", ms);
    char causer[16] = "<none>";
    if (snx_tracy_attached()) {
        u32 by = syncpt_causer[id];
        if (by) snprintf(causer, sizeof causer, "%u", by);
    }
    SNX_ZONE_TV(z_nv_sync, "svc nvdrv syncpt", (u64)(waited_ns / 1000), "sync %u to %u at %u, %s, by %s", id, thresh,
                syncpt_read(id), reached ? "reached" : "timed out", causer);
    if (!reached) atomic_fetch_add_explicit(&g_host.nvdrv.syncpt_timeouts, 1, memory_order_relaxed);
    if (ms > 1.0 && snx_tracy_attached()) {
        char msg[96];
        int n = snprintf(msg, sizeof msg, "syncpt %u>%u at %u %s %llu us by %s", id, thresh, syncpt_read(id),
                         reached ? "met" : "timeout", (unsigned long long)(waited_ns / 1000), causer);
        if (n > 0 && n < (int)sizeof msg) SNX_MSG(msg, (size_t)n);
    }
    return reached;
}
void syncpt_wait_stats(u64* waits, u64* timeouts) {
    *waits = atomic_load_explicit(&g_host.nvdrv.syncpt_waits, memory_order_relaxed);
    *timeouts = atomic_load_explicit(&g_host.nvdrv.syncpt_timeouts, memory_order_relaxed);
}
/* every syncpoint user (GPU channels here, host1x channels in host1x.c) allocates here, lowest free id first, so ids
   stay unique and below SYNCPT_N (nvdrv.h: NVIDIA's stream library sizes its per-syncpoint tables at 128, and an id
   past them writes into the game's heap). Running out is fatal, and a closed channel (GPU or host1x) gives its ids
   back */
u32 syncpt_alloc(void) {
    pm_lock(&g_host.nvdrv.sync_lk);
    for (u32 id = SYNCPT_FIRST; id < SYNCPT_N; id++)
        if (!g_hle.nvdrv.syncpt_used[id]) {
            g_hle.nvdrv.syncpt_used[id] = 1;
            /* an id used before starts with nothing promised past its value */
            g_hle.nvdrv.syncpt_max[id] = atomic_load_explicit(&g_hle.nvdrv.syncpt[id], memory_order_relaxed);
            pm_unlock(&g_host.nvdrv.sync_lk);
            LOG("nvdrv: syncpt_alloc -> %u\n", id);
            return id;
        }
    pm_unlock(&g_host.nvdrv.sync_lk);
    fatal("nvdrv: all %u syncpoints are in use (NVIDIA's stream library has room for %u ids)\n",
          SYNCPT_N - SYNCPT_FIRST, SYNCPT_N);
}
void syncpt_free(u32 id) {
    if (id >= SYNCPT_N) return;
    pm_lock(&g_host.nvdrv.sync_lk);
    g_hle.nvdrv.syncpt_used[id] = 0;
    g_hle.nvdrv.syncpt_gpu[id] = 0;
    pm_unlock(&g_host.nvdrv.sync_lk);
}
/* whether a present can leave a fence to the GPU thread: a GPU channel's value that submissions already promised is
   reached by that channel's jobs queued ahead of the present (a promise and its job are queued in one hold of
   submit_lk, which the caller takes after this). Any other fence (a host1x engine's, one the CPU increments, or one
   nothing promised yet) is waited for here, on the calling thread: a call on the GPU thread can't stand aside to wait
   as a stream can (gpu_park) */
#define NV_CALL_FENCES 4u             /* the fences a present carries at most (nv_gpu_call_after) */
#define NS_PER_MS      ((i64)1000000)
#define FENCE_WAIT_NS  (1000 * NS_PER_MS) /* how long a present waits for a fence on its own thread: 1 s */
static int fence_on_gpu_thread(u32 id, u32 val) {
    if (id == NV_FENCE_NO_SYNCPT) return 0;
    pm_lock(&g_host.nvdrv.sync_lk);
    int gpu = id < SYNCPT_N && g_hle.nvdrv.syncpt_gpu[id] && (i32)(val - g_hle.nvdrv.syncpt_max[id]) <= 0;
    pm_unlock(&g_host.nvdrv.sync_lk);
    if (gpu) {
        SNX_ZONE_T(z_nv_fence, "svc nvdrv fence", "fence %u>%u at %u on GPU thread", id, val, syncpt_read(id));
        return 1;
    }
    [[maybe_unused]] u64 started = snx_tracy_attached() ? plat_ns() : 0; /* a plot's alone */
    if (!syncpt_wait(id, val, FENCE_WAIT_NS))
        WARN_LIMIT(
            8,
            "gpu: a present waited %u ms on its own thread for syncpoint %u to reach %u (it is at %u), and goes "
            "on\n",
            (unsigned)(FENCE_WAIT_NS / NS_PER_MS), id, val, syncpt_read(id));
    SNX_PLOT("present fence wait ms", (double)(plat_ns() - started) / 1e6);
    if (snx_tracy_attached()) {
        char msg[96];
        int n = snprintf(msg, sizeof msg, "present fence %u>%u at %u waited on calling thread", id, val,
                         syncpt_read(id));
        if (n > 0 && n < (int)sizeof msg) SNX_MSG(msg, (size_t)n);
    }
    return 0;
}
void nv_gpu_call_after(u32 n, u32* id, const u32* val, void (*fn)(void*), void* arg) {
    u32 chans[NV_CALL_FENCES], nchans = 0;
    for (u32 i = 0; i < n && i < NV_CALL_FENCES; i++)
        if (fence_on_gpu_thread(id[i], val[i]))
            chans[nchans++] = id[i]; /* a GPU channel's syncpoint id is the channel */
        else
            id[i] = NV_FENCE_NO_SYNCPT; /* done with here */
    pm_lock(&g_host.nvdrv.submit_lk); /* after the submissions promising the fences left to the GPU thread */
    gpu_call_renderer(fn, arg, chans, nchans); /* a present: it reads none of the front end's state */
    pm_unlock(&g_host.nvdrv.submit_lk);
}
/* a GPU channel's syncpoint, allocated on first use. Two ioctls on the fd at once may both allocate: the one that
   stores it first under nv.lock wins, the other gives its id back (there are SYNCPT_N - SYNCPT_FIRST to hand out) */
static u32 gpu_channel_syncpt(NvFile* f) {
    pm_lock(&g_host.nvdrv.lock);
    u32 sp = f->syncpt;
    pm_unlock(&g_host.nvdrv.lock);
    if (sp) return sp;
    u32 mine = syncpt_alloc();
    pm_lock(&g_host.nvdrv.sync_lk); /* a GPU channel's before any ioctl can submit on it */
    g_hle.nvdrv.syncpt_gpu[mine] = 1;
    pm_unlock(&g_host.nvdrv.sync_lk);
    pm_lock(&g_host.nvdrv.lock);
    if (!f->syncpt) f->syncpt = mine;
    sp = f->syncpt;
    pm_unlock(&g_host.nvdrv.lock);
    if (sp != mine) syncpt_free(mine); /* clears its syncpt_gpu too */
    return sp;
}
/* on the GPU thread, after the jobs queued on the channel before its fd closed */
static void gpu_channel_retire(void* p) {
    u32 id = (u32)(uintptr_t)p;
    gpu_release_retire(id);
    gpu_channel_close(id);
    syncpt_free(id);
}

static void nvev_lock(void) { pm_lock(&g_host.nvdrv.nvev_lk); }
static void nvev_unlock(void) { pm_unlock(&g_host.nvdrv.nvev_lk); }
/* ctrl fd fd's event slot, its table made if make is set (NULL without memory, or when it isn't made). Called with the
   lock held, for an fd that stays open meanwhile */
static NvEvent* nvev_slot(u32 fd, u32 slot, int make) {
    if (!g_hle.nvdrv.ctrl_ev[fd] && make) {
        NvEventTable* t = POOL_TAKE(g_hle.nvdrv.ctrl_evt, g_hle.nvdrv.ctrl_evt_next, "nvhost-ctrl fds with events");
        t->fd = fd + 1;
        g_hle.nvdrv.ctrl_ev[fd] = POOL_INDEX(g_hle.nvdrv.ctrl_evt, t) + 1;
    }
    return g_hle.nvdrv.ctrl_ev[fd] ? &g_hle.nvdrv.ctrl_evt[g_hle.nvdrv.ctrl_ev[fd] - 1].slot[nv_ctrl_event_slot(slot)]
                                   : NULL;
}
/* ctrl fd fd's event slot is armed: its bit in its table's armed_mask, the only record of it. Called with the lock
   held, for an fd with a table */
static int nvev_armed(u32 fd, u32 slot) {
    return (int)(atomic_load_explicit(&g_hle.nvdrv.armed_mask[g_hle.nvdrv.ctrl_ev[fd] - 1], memory_order_relaxed) >>
                     slot &
                 1);
}
/* the KEvent of an event slot, made on first use (NULL without memory). nvdrv keeps a reference of its own, so the
   game closing its handle doesn't free an event a later syncpoint increment signals. Called with the lock held */
static KEvent* nvev_get(u32 fd, u32 slot) {
    NvEvent* e = nvev_slot(fd, slot, 1);
    if (!e) return NULL;
    if (!e->ev) {
        KEvent* k = kevent_new("nvhost event");
        kobj_ref(&k->o);
        e->ev = kobj_id(&k->o);
    }
    return kev(e->ev);
}
/* the fd's slots, copied into out[NV_CTRL_EVENT_SLOTS] and their table given back when its entry is cleared (with
   nv.lock held, so a new fd with the number doesn't meet them): out, or NULL when the fd had none. nv_release drops
   them */
static NvEvent* nvev_detach(u32 fd, NvEvent* out) {
    NvEventTable* t;
    nvev_lock();
    t = g_hle.nvdrv.ctrl_ev[fd] ? &g_hle.nvdrv.ctrl_evt[g_hle.nvdrv.ctrl_ev[fd] - 1] : NULL;
    if (t) {
        u32 ti = (u32)(t - g_hle.nvdrv.ctrl_evt);
        memcpy(out, t->slot, sizeof t->slot);
        atomic_store_explicit(&g_hle.nvdrv.armed_mask[ti], 0, memory_order_release);
        atomic_fetch_and_explicit(&g_hle.nvdrv.armed_tables, ~(1ull << ti), memory_order_release);
        POOL_PUT(t);
    }
    g_hle.nvdrv.ctrl_ev[fd] = 0;
    nvev_unlock();
    return t ? out : NULL;
}
/* signals the armed event slots whose syncpoint got where they wait for, and disarms them */
static void nv_events_check(void) {
    u64 tables;
    nvev_lock();
    tables = atomic_load_explicit(&g_hle.nvdrv.armed_tables, memory_order_relaxed);
    while (tables) {
        u32 t = snx_ctz64(tables);
        u64 mask =
            g_hle.nvdrv.ctrl_evt[t].fd ? atomic_load_explicit(&g_hle.nvdrv.armed_mask[t], memory_order_relaxed) : 0;
        tables &= tables - 1;
        while (mask) {
            u32 bit = snx_ctz64(mask);
            NvEvent* e = &g_hle.nvdrv.ctrl_evt[t].slot[bit];
            mask &= mask - 1;
            if (!syncpt_reached(e->id, e->thresh)) continue;
            atomic_fetch_and_explicit(&g_hle.nvdrv.armed_mask[t], ~(1ull << bit), memory_order_release);
            if (e->ev) kevent_signal(kev(e->ev));
        }
        if (!g_hle.nvdrv.ctrl_evt[t].fd || !atomic_load_explicit(&g_hle.nvdrv.armed_mask[t], memory_order_relaxed))
            atomic_fetch_and_explicit(&g_hle.nvdrv.armed_tables, ~(1ull << t), memory_order_release);
    }
    nvev_unlock();
}

/* ---- the devices. Each handler gets the ioctl's argument in d (nv_ioctl's scratch buffer, so reads and writes stay
   inside it whatever n says), n the bytes the device may use, and answers an NvResult (nvdrv_ioctl.h; an fd that
   isn't open is nv_ioctl's). Layouts are Switchbrew's ("NV services") and Eden's, by field offset in the device
   headers. The handlers switch on the command byte alone, not its group: each device has one group but for a GPU
   channel's user data ('G' beside 'H'), and none of its commands collide */
enum { DEV_NONE, DEV_NVMAP, DEV_AS, DEV_CTRL, DEV_CTRLGPU, DEV_GPU, DEV_NVDEC, DEV_VIC, DEV_OTHER, DEV_TSG };
/* an ioctl's argument block is a copy of the guest's buffer, so its words are little-endian */
/* an ioctl's second output (Ioctl3), up to its size */
static void copy_extra(u8* extra, u32 nextra, const void* src, u32 size) {
    if (extra) memcpy(extra, src, size < nextra ? size : nextra);
}
/* a guest page's alignment, for the addresses mappings and allocations take */
static int page_aligned(u64 a) { return !(a & GMMU_PAGE_MASK); }

/* /dev/nvmap: handles to guest memory, numbered 1..NVMAP_HANDLES - 1. Every access to a handle is under nv.lock:
   host1x and vi read them on other threads */
static NvMapH* nvmap_live(u32 h) {
    return h && h < NVMAP_HANDLES && g_hle.nvdrv.nvh[h].alive ? &g_hle.nvdrv.nvh[h] : NULL;
}
/* CREATE: a new handle of the size, its number its id, with one reference. A freed number goes out last, after the
   numbers never used and the ones freed before it (Eden's nvmap never hands one out twice): the game's NvRm library
   drops its own record of a number after FREE returns, and until then takes a new handle under that number for the
   one it freed, with FROM_ID and FREE calls that no longer pair */
static u32 nvmap_ioc_create(u8* d) {
    u32 h = 0;
    pm_lock(&g_host.nvdrv.lock);
    if (g_hle.nvdrv.nvh_next < NVMAP_HANDLES)
        h = g_hle.nvdrv.nvh_next++;
    else if (g_hle.nvdrv.nvh_nfree) {
        h = g_hle.nvdrv.nvh_free[0];
        memmove(g_hle.nvdrv.nvh_free, g_hle.nvdrv.nvh_free + 1,
                --g_hle.nvdrv.nvh_nfree * sizeof g_hle.nvdrv.nvh_free[0]);
    }
    if (h) {
        NvMapH* m = &g_hle.nvdrv.nvh[h];
        memset(m, 0, sizeof *m);
        m->size = snx_ld_le32(d + NVMAP_CREATE_SIZE);
        m->id = h;
        m->refs = 1;
        m->alive = 1;
    }
    pm_unlock(&g_host.nvdrv.lock);
    snx_st_le32(d + NVMAP_CREATE_HANDLE, h);
    if (!h) {
        WARN_LIMIT(4, "nvdrv: nvmap has no handle left for %#x bytes\n", snx_ld_le32(d + NVMAP_CREATE_SIZE));
        return NV_RESULT_INSUFFICIENT_MEMORY;
    }
    LOGV("nvdrv: nvmap create %#x bytes -> %u\n", snx_ld_le32(d + NVMAP_CREATE_SIZE), h);
    return NV_RESULT_SUCCESS;
}
/* FROM_ID: another reference on the live handle with the id */
static u32 nvmap_ioc_from_id(u8* d) {
    u32 h;
    pm_lock(&g_host.nvdrv.lock);
    h = nvmap_from_id(snx_ld_le32(d + NVMAP_FROM_ID_ID));
    if (h) g_hle.nvdrv.nvh[h].refs++;
    pm_unlock(&g_host.nvdrv.lock);
    if (!h) return NV_RESULT_NOT_IMPLEMENTED;
    snx_st_le32(d + NVMAP_FROM_ID_HANDLE, h);
    return NV_RESULT_SUCCESS;
}
/* ALLOC: backs the handle with the guest memory at the address, when it is page aligned and inside guest memory */
static u32 nvmap_ioc_alloc(const u8* d) {
    u64 addr = snx_ld_le64(d + NVMAP_ALLOC_ADDRESS);
    u32 h = snx_ld_le32(d + NVMAP_ALLOC_HANDLE), r = NV_RESULT_SUCCESS;
    NvMapH* m;
    if (!h || h >= NVMAP_HANDLES) return NV_RESULT_NOT_IMPLEMENTED;
    pm_lock(&g_host.nvdrv.lock);
    m = nvmap_live(h);
    if (!m)
        r = NV_RESULT_NOT_IMPLEMENTED;
    else if (!m->size || !page_aligned(addr) || !cpu_ok(addr, m->size))
        r = NV_RESULT_BAD_PARAMETER; /* the handle stays as it was */
    else {
        m->heap = snx_ld_le32(d + NVMAP_ALLOC_HEAP_MASK);
        m->flags = snx_ld_le32(d + NVMAP_ALLOC_FLAGS);
        m->align = snx_ld_le32(d + NVMAP_ALLOC_ALIGN);
        m->kind = d[NVMAP_ALLOC_KIND];
        m->addr = addr;
        m->allocated = 1;
    }
    pm_unlock(&g_host.nvdrv.lock);
    if (!r) LOGV("nvdrv: nvmap alloc %u at %llx\n", h, (unsigned long long)addr);
    return r;
}
/* the last reference and pin gone: NVDEC and VIC drop what they mapped of it before the number can name another buffer */
static void nvmap_retire(u32 h) {
    host1x_forget_handle(h);
    pm_lock(&g_host.nvdrv.lock);
    g_hle.nvdrv.nvh_free[g_hle.nvdrv.nvh_nfree++] = h;
    pm_unlock(&g_host.nvdrv.lock);
}
/* FREE: drops a reference and, only when that was the last one, reports the handle's memory: a zero address says the
   handle lives on (a GPU mapping pins it, another reference, or a mapping of the memory itself), which the SDK relies
   on to know whether it may change the memory's attributes. The last reference ends the handle, and its number goes
   back once NVDEC and VIC have dropped what they mapped of it */
static u32 nvmap_ioc_free(u8* d) {
    int last = 0, retire = 0;
    u32 h = snx_ld_le32(d + NVMAP_FREE_HANDLE);
    NvMapH* m;
    if (!h || h >= NVMAP_HANDLES) return NV_RESULT_NOT_IMPLEMENTED;
    pm_lock(&g_host.nvdrv.lock);
    m = nvmap_live(h);
    snx_st_le64(d + NVMAP_FREE_ADDRESS, 0);
    snx_st_le32(d + NVMAP_FREE_SIZE, 0);
    snx_st_le32(d + NVMAP_FREE_FLAGS, 0);
    if (m) {
        if (m->refs) m->refs--;
        last = !m->refs && !m->pins;
        if (last) {
            if (!svc_mem_range_locked(m->addr, m->size)) {
                snx_st_le64(d + NVMAP_FREE_ADDRESS, m->addr);
                snx_st_le32(d + NVMAP_FREE_SIZE, m->size);
                snx_st_le32(d + NVMAP_FREE_FLAGS, (m->flags & NVMAP_ALLOC_UNCACHED) ? NVMAP_FREE_WAS_UNCACHED : 0);
            }
            m->alive = m->allocated = 0;
            retire = 1;
        }
    }
    pm_unlock(&g_host.nvdrv.lock);
    if (!m) return NV_RESULT_NOT_IMPLEMENTED;
    if (retire) nvmap_retire(h);
    return NV_RESULT_SUCCESS;
}
u32 nvmap_handle_new(u64 addr, u64 size) {
    u8 d[NVMAP_ALLOC_ADDRESS + 8]; /* the largest of the arguments */
    u32 h;
    if (!size || size > 0xffffffffull || !page_aligned(addr)) return 0;
    memset(d, 0, sizeof d);
    snx_st_le32(d + NVMAP_CREATE_SIZE, (u32)size);
    if (nvmap_ioc_create(d)) return 0;
    h = snx_ld_le32(d + NVMAP_CREATE_HANDLE);
    memset(d, 0, sizeof d);
    snx_st_le32(d + NVMAP_ALLOC_HANDLE, h);
    snx_st_le64(d + NVMAP_ALLOC_ADDRESS, addr);
    if (!nvmap_ioc_alloc(d)) return h;
    nvmap_handle_drop(h);
    return 0;
}
void nvmap_handle_drop(u32 h) {
    u8 d[NVMAP_FREE_FLAGS + 4];
    if (!h) return;
    memset(d, 0, sizeof d);
    snx_st_le32(d + NVMAP_FREE_HANDLE, h);
    nvmap_ioc_free(d);
}
/* PARAM: one of the handle's properties (Eden's IocParam) */
static u32 nvmap_ioc_param(u8* d) {
    u32 v = 0, r = NV_RESULT_SUCCESS;
    const NvMapH* m;
    pm_lock(&g_host.nvdrv.lock);
    m = nvmap_live(snx_ld_le32(d + NVMAP_PARAM_HANDLE));
    if (!m)
        r = NV_RESULT_NOT_IMPLEMENTED;
    else
        switch (snx_ld_le32(d + NVMAP_PARAM_PARAM)) {
            case NVMAP_PARAM_SIZE: v = m->size; break;
            case NVMAP_PARAM_ALIGNMENT: v = m->align ? m->align : NVMAP_DEFAULT_ALIGNMENT; break;
            case NVMAP_PARAM_BASE: v = (u32)m->addr; break; /* as Ryujinx answers it (Eden answers EINVAL) */
            case NVMAP_PARAM_HEAP: v = m->allocated ? NVMAP_HEAP_ALLOCATED : 0; break;
            case NVMAP_PARAM_KIND: v = m->kind; break;
            case NVMAP_PARAM_IS_SHARED_MEM_MAPPED: v = 0; break;
            default: r = NV_RESULT_NOT_IMPLEMENTED; break;
        }
    pm_unlock(&g_host.nvdrv.lock);
    if (!r) snx_st_le32(d + NVMAP_PARAM_RESULT, v);
    return r;
}
static u32 nvmap_ioc_get_id(u8* d) {
    const NvMapH* m;
    pm_lock(&g_host.nvdrv.lock);
    m = nvmap_live(snx_ld_le32(d + NVMAP_GET_ID_HANDLE));
    if (m) snx_st_le32(d + NVMAP_GET_ID_ID, m->id);
    pm_unlock(&g_host.nvdrv.lock);
    return m ? NV_RESULT_SUCCESS : NV_RESULT_NOT_IMPLEMENTED;
}
static u32 ioctl_nvmap(u32 cmd, u8* d, u32 n) {
    (void)n;
    switch (nv_ioctl_cmd(cmd)) {
        case NVMAP_IOC_CREATE: return nvmap_ioc_create(d);
        case NVMAP_IOC_FROM_ID: return nvmap_ioc_from_id(d);
        case NVMAP_IOC_ALLOC: return nvmap_ioc_alloc(d);
        case NVMAP_IOC_FREE: return nvmap_ioc_free(d);
        case NVMAP_IOC_PARAM: return nvmap_ioc_param(d);
        case NVMAP_IOC_GET_ID: return nvmap_ioc_get_id(d);
        default: WARN_LIMIT(16, "nvdrv: nvmap ioctl %08x not implemented\n", cmd); return NV_RESULT_SUCCESS;
    }
}

/* /dev/nvhost-as-gpu. The caller holds nv.aslock, which covers nv.gmaps and the VA allocator */
static int pow2(u64 v) { return !(v & (v - 1)); }
/* ALLOC_SPACE: reserves GPU VA, at the address with NVHOST_AS_MAP_FIXED, else wherever the allocator finds room at
   the alignment (at least the page size), which goes back in the offset field */
static u32 as_alloc_space(u8* d) {
    u32 page_size = snx_ld_le32(d + AS_ALLOC_SPACE_PAGE_SIZE);
    u64 size = (u64)snx_ld_le32(d + AS_ALLOC_SPACE_PAGES) * page_size, field = snx_ld_le64(d + AS_ALLOC_SPACE_OFFSET),
        gva;
    if (snx_ld_le32(d + AS_ALLOC_SPACE_FLAGS) & NVHOST_AS_MAP_FIXED) { /* the field is the address */
        gva = field;
        if (!gva_ok(gva, size)) {
            WARN_LIMIT(8, "nvdrv: ALLOC_SPACE at %llx of %llx bytes is outside the GPU address space\n",
                       (unsigned long long)gva, (unsigned long long)size);
            return NV_RESULT_BAD_PARAMETER;
        }
        va_reserve(gva, size);
    } else {
        u64 align = field > page_size ? field : page_size;
        if (!align || !pow2(align) || !gva_ok(0, size)) {
            WARN_LIMIT(8, "nvdrv: ALLOC_SPACE of %llx bytes aligned to %llx refused\n", (unsigned long long)size,
                       (unsigned long long)align);
            return NV_RESULT_BAD_PARAMETER;
        }
        gva = va_alloc(size, align);
        if (!gva) return NV_RESULT_INSUFFICIENT_MEMORY;
        snx_st_le64(d + AS_ALLOC_SPACE_OFFSET, gva);
    }
    LOGV("nvdrv: ALLOC_SPACE %llx bytes at %llx\n", (unsigned long long)size, (unsigned long long)gva);
    return NV_RESULT_SUCCESS;
}
/* FREE_SPACE: unmaps the range, forgets the mappings in it, and gives its VA back */
static u32 as_free_space(const u8* d) {
    u64 gva = snx_ld_le64(d + AS_FREE_SPACE_OFFSET);
    u64 size = (u64)snx_ld_le32(d + AS_FREE_SPACE_PAGES) * snx_ld_le32(d + AS_FREE_SPACE_PAGE_SIZE);
    if (!gva_ok(gva, size)) return NV_RESULT_BAD_PARAMETER;
    gmmu_unmap(gva, size, 0, 0);
    gmap_cut(gva, size);
    va_free(gva, size);
    return NV_RESULT_SUCCESS;
}
/* GPU address space for a front end that maps guest memory itself, without nvhost-as-gpu's ioctls (nvn's
   memory pools): the same allocator and page table, under the same lock */
u64 gmmu_space_alloc(u64 size, u64 align) {
    u64 gva;
    if (!size || !gva_ok(0, size)) return 0;
    pm_lock(&g_host.nvdrv.aslock);
    gva = va_alloc(size, align && pow2(align) ? align : VA_UNIT);
    pm_unlock(&g_host.nvdrv.aslock);
    return gva;
}
u64 gmmu_space_alloc_at(u64 gva, u64 size) {
    u64 e;
    int free = 0;
    if (!size || (gva & GMMU_PAGE_MASK) || !gva_ok(gva, page_round(size))) return 0;
    e = gva + page_round(size);
    pm_lock(&g_host.nvdrv.aslock);
    va_init();
    for (u32 k = 0; k < g_hle.nvdrv.nvafree && !free; k++)
        free = g_hle.nvdrv.vafree[k].a <= gva && e <= g_hle.nvdrv.vafree[k].e;
    if (free) va_take(gva, e);
    pm_unlock(&g_host.nvdrv.aslock);
    return free ? gva : 0;
}
void gmmu_space_give_back(u64 gva, u64 size) {
    if (!size || !gva_ok(gva, page_round(size))) return;
    pm_lock(&g_host.nvdrv.aslock);
    va_give(gva, gva + page_round(size));
    pm_unlock(&g_host.nvdrv.aslock);
}
void gmmu_space_map(u64 gva, u64 cpu, u64 size) {
    if (!size || !gva_ok(gva, size) || !cpu_ok(cpu, size) || !page_aligned(gva) || !page_aligned(cpu)) {
        WARN_LIMIT(8, "nvdrv: a mapping of %llx bytes of %llx at %llx is outside the address spaces or unaligned\n",
                   (unsigned long long)size, (unsigned long long)cpu, (unsigned long long)gva);
        return;
    }
    pm_lock(&g_host.nvdrv.aslock);
    gmmu_map(gva, cpu, (size + GMMU_PAGE_MASK) & ~GMMU_PAGE_MASK);
    pm_unlock(&g_host.nvdrv.aslock);
}
/* the kind of the mapped pages of [gva, gva + size): MAP_BUFFER_EX's remap of a mapping's kind alone */
static void gmmu_set_kind(u64 gva, u64 size, u32 kind) {
    u64 first = gva >> GMMU_PAGE_BITS, last = (gva + size - 1) >> GMMU_PAGE_BITS;
    if (!size) return;
    gmmu_change_begin(gva, size);
    for (u64 p = first; p <= last; p++) {
        _Atomic u64* t = atomic_load_explicit(&g_hle.nvdrv.gmmu[gmmu_l1_index(p)], memory_order_acquire);
        u64 e;
        if (!t) {
            p |= GMMU_L2_ENTRIES - 1;
            continue;
        }
        e = atomic_load_explicit(&t[gmmu_l2_index(p)], memory_order_relaxed);
        if (e & GMMU_PTE_VALID)
            atomic_store_explicit(&t[gmmu_l2_index(p)],
                                  (e & ~GMMU_PTE_KIND_MASK) | (u64)(kind & 0xFFu) << GMMU_PTE_KIND_SHIFT,
                                  memory_order_relaxed);
    }
    gmmu_change_end(gva, size);
}
void gmmu_space_unmap(u64 gva, u64 size) {
    if (!size || !gva_ok(gva, size)) return;
    pm_lock(&g_host.nvdrv.aslock);
    gmmu_unmap(gva, (size + GMMU_PAGE_MASK) & ~GMMU_PAGE_MASK, 0, 0);
    pm_unlock(&g_host.nvdrv.aslock);
}
void gmmu_space_free(u64 gva, u64 size) {
    if (!size || !gva_ok(gva, size)) return;
    pm_lock(&g_host.nvdrv.aslock);
    gmmu_unmap(gva, (size + GMMU_PAGE_MASK) & ~GMMU_PAGE_MASK, 0, 0);
    va_free(gva, size);
    pm_unlock(&g_host.nvdrv.aslock);
}
/* UNMAP_BUFFER: every piece of the mapping MAP_BUFFER_EX made at base, and its allocator VA */
static u32 as_unmap_buffer(u64 base) {
    u64 va = 0;
    u32 k = 0;
    while (k < g_hle.nvdrv.ngmaps) {
        GMap g = g_hle.nvdrv.gmaps[k];
        if (g.base != base) {
            k++;
            continue;
        }
        gmmu_unmap(g.gva, g.size, 1, g.cpu);
        if (g.va) va = g.va;
        g_hle.nvdrv.gmaps[k] = g_hle.nvdrv.gmaps[--g_hle.nvdrv.ngmaps];
        nvmap_unpin(g.h);
    }
    if (va) va_free(base, va);
    return NV_RESULT_SUCCESS;
}
/* MAP_BUFFER_EX: maps an nvmap handle's memory from buffer_offset at a GPU address, the game's (NVHOST_AS_MAP_FIXED)
   or the allocator's (handed back in the offset field). With NVHOST_AS_MAP_REMAP it replaces part of an earlier
   mapping, which keeps its base */
static u32 as_map_buffer(u8* d) {
    u32 flags = snx_ld_le32(d + AS_MAP_BUFFER_FLAGS), h = snx_ld_le32(d + AS_MAP_BUFFER_HANDLE);
    u32 kind = snx_ld_le32(d + AS_MAP_BUFFER_KIND) & 0xFFu;
    u32 page = snx_ld_le32(d + AS_MAP_BUFFER_PAGE_SIZE), hsize;
    i64 boff = (i64)snx_ld_le64(d + AS_MAP_BUFFER_BUFFER_OFFSET);
    u64 msize = snx_ld_le64(d + AS_MAP_BUFFER_MAPPING_SIZE), gva = snx_ld_le64(d + AS_MAP_BUFFER_OFFSET), haddr, size,
        span, cpu, base, va = 0;
    GMap* g;
    if ((flags & NVHOST_AS_MAP_REMAP) && !h) { /* only the kind changes: the pages keep their memory */
        u64 at = gva + (u64)boff;
        if (boff < 0 || !gva_ok(at, msize)) {
            WARN_LIMIT(8,
                       "nvdrv: MAP_BUFFER_EX asks kind %#x for %llx bytes at %llx%+lld, outside the GPU address "
                       "space, which ends at %llx: refused with BadParameter\n",
                       kind, (unsigned long long)msize, (unsigned long long)gva, (long long)boff,
                       (unsigned long long)VA_END);
            return NV_RESULT_BAD_PARAMETER;
        }
        gmmu_set_kind(at, msize, kind);
        return NV_RESULT_SUCCESS;
    }
    if (!nvmap_get(h, &haddr, &hsize)) return NV_RESULT_NOT_IMPLEMENTED;
    if (!haddr) WARN_LIMIT(4, "nvdrv: MAP_BUFFER_EX of nvmap handle %u, which has no address\n", h);
    size = msize ? msize : hsize;
    if (boff < 0 || size > ~(u64)0 - GMMU_PAGE_MASK) return NV_RESULT_BAD_PARAMETER;
    span = (size + GMMU_PAGE_MASK) & ~GMMU_PAGE_MASK; /* a page table entry exposes a whole page */
    if (!span || (u64)boff > AS_SIZE) return NV_RESULT_BAD_PARAMETER;
    cpu = haddr + (u64)boff;
    if (!page_aligned(cpu) || !cpu_ok(cpu, span)) return NV_RESULT_BAD_PARAMETER;
    if (flags & (NVHOST_AS_MAP_FIXED | NVHOST_AS_MAP_REMAP)) {
        if (!page_aligned(gva) || !gva_ok(gva, span)) return NV_RESULT_BAD_PARAMETER;
    } else if (!pow2(page))
        return NV_RESULT_BAD_PARAMETER;
    if (flags & NVHOST_AS_MAP_REMAP) { /* the pieces it replaces keep naming the mapping UNMAP_BUFFER will end */
        u32 k;
        base = gva;
        for (k = 0; k < g_hle.nvdrv.ngmaps; k++)
            if (gva >= g_hle.nvdrv.gmaps[k].gva && gva - g_hle.nvdrv.gmaps[k].gva < g_hle.nvdrv.gmaps[k].size) {
                base = g_hle.nvdrv.gmaps[k].base;
                va = g_hle.nvdrv.gmaps[k].va;
                break;
            }
        gmap_cut(gva, span);
    } else if (flags & NVHOST_AS_MAP_FIXED) {
        base = gva;
    } else {
        gva = va_alloc(span, page ? page : VA_UNIT);
        if (!gva) return NV_RESULT_INSUFFICIENT_MEMORY;
        base = gva;
        va = span;
    }
    gmmu_map_kind(gva, cpu, span, kind);
    g = gmap_new(h);
    g->gva = gva;
    g->size = span;
    g->cpu = cpu;
    g->base = base;
    g->va = va;
    snx_st_le64(d + AS_MAP_BUFFER_OFFSET, gva);
    LOGV("nvdrv: MAP_BUFFER_EX handle %u +%llx: %llx bytes at %llx -> %llx\n", h, (unsigned long long)boff,
         (unsigned long long)span, (unsigned long long)gva, (unsigned long long)cpu);
    return NV_RESULT_SUCCESS;
}
/* GET_VA_REGIONS: report the address-space range and split chosen by ALLOC_AS_EX. */
static void as_va_regions(u8* d, u8* extra, u32 nextra) {
    u32 bits = g_hle.nvdrv.big_page_bits;
    u64 big = (u64)1 << bits, start = g_hle.nvdrv.as_range_start, end = g_hle.nvdrv.as_range_end;
    u64 split = g_hle.nvdrv.as_range_split;
    u8 r[AS_VA_REGIONS * AS_VA_REGION_BYTES];
    u8 *small_pages = r, *big_pages = r + AS_VA_REGION_BYTES;
    memset(r, 0, sizeof r);
    snx_st_le64(small_pages + AS_VA_REGION_OFFSET, start);
    snx_st_le32(small_pages + AS_VA_REGION_PAGE_SIZE, AS_SMALL_PAGE_SIZE);
    snx_st_le64(small_pages + AS_VA_REGION_PAGES, (split - start) >> GMMU_PAGE_BITS);
    snx_st_le64(big_pages + AS_VA_REGION_OFFSET, split);
    snx_st_le32(big_pages + AS_VA_REGION_PAGE_SIZE, (u32)big);
    snx_st_le64(big_pages + AS_VA_REGION_PAGES, (end - split) >> bits);
    snx_st_le32(d + AS_GET_VA_REGIONS_BUF_SIZE, sizeof r);
    memcpy(d + AS_GET_VA_REGIONS_REGIONS, r, sizeof r);
    copy_extra(extra, nextra, r, sizeof r);
}
/* ALLOC_AS_EX: the big page size, 64 KiB or 128 KiB, 0 meaning Eden's default; another size leaves it as it was */
static u32 as_alloc_as_ex(const u8* d) {
    u64 start = snx_ld_le64(d + AS_ALLOC_AS_EX_VA_START), end = snx_ld_le64(d + AS_ALLOC_AS_EX_VA_END);
    u64 requested_split = snx_ld_le64(d + AS_ALLOC_AS_EX_VA_SPLIT);
    u32 big = snx_ld_le32(d + AS_ALLOC_AS_EX_BIG_PAGE_SIZE) ? snx_ld_le32(d + AS_ALLOC_AS_EX_BIG_PAGE_SIZE)
                                                            : AS_DEFAULT_BIG_PAGE_SIZE;
    if (big == 1u << AS_BIG_PAGE_BITS_64K) g_hle.nvdrv.big_page_bits = AS_BIG_PAGE_BITS_64K;
    if (big == 1u << AS_BIG_PAGE_BITS_128K) g_hle.nvdrv.big_page_bits = AS_BIG_PAGE_BITS_128K;
    if (start && end > start && end <= VA_END) {
        g_hle.nvdrv.as_range_start = start;
        g_hle.nvdrv.as_range_end = end;
        /* The Ounce's zero split exposes the entire requested range as 4 KiB pages. */
        g_hle.nvdrv.as_range_split = requested_split > start && requested_split < end ? requested_split
                                     : !requested_split                               ? end
                                                                                      : VA_BASE;
    } else if (!start && !end) {
        g_hle.nvdrv.as_range_start = (u64)1 << (g_hle.nvdrv.big_page_bits + AS_VA_START_SHIFT);
    }
    LOG("nvdrv: GPU address space with %u KB big pages, range %llx..%llx\n", (1u << g_hle.nvdrv.big_page_bits) >> 10,
        (unsigned long long)g_hle.nvdrv.as_range_start, (unsigned long long)g_hle.nvdrv.as_range_end);
    return NV_RESULT_SUCCESS;
}
/* REMAP: entries of IoctlRemapEntry filling the argument, offsets and sizes in big pages. A bad entry is skipped and
   the rest go on: what the SDK makes of an error here is unknown */
static u32 as_remap(const u8* d, u32 n) {
    u32 bits = g_hle.nvdrv.big_page_bits, i;
    for (i = 0; i < n / AS_REMAP_ENTRY_BYTES; i++) {
        const u8* e = d + i * AS_REMAP_ENTRY_BYTES;
        u32 h = snx_ld_le32(e + AS_REMAP_ENTRY_HANDLE), hsize;
        u64 gva = (u64)snx_ld_le32(e + AS_REMAP_ENTRY_AS_OFFSET) << bits,
            size = (u64)snx_ld_le32(e + AS_REMAP_ENTRY_BIG_PAGES) << bits;
        u64 haddr, cpu;
        if (!gva_ok(gva, size)) {
            WARN_LIMIT(8, "nvdrv: REMAP at %llx of %llx bytes is outside the GPU address space\n",
                       (unsigned long long)gva, (unsigned long long)size);
            continue;
        }
        if (!h) {
            gmmu_unmap(gva, size, 0, 0);
            gmap_cut(gva, size);
            LOG_LIMIT(16, "nvdrv: REMAP unmaps %llx bytes at %llx\n", (unsigned long long)size,
                      (unsigned long long)gva);
            continue;
        }
        if (!nvmap_get(h, &haddr, &hsize)) {
            WARN_LIMIT(8, "nvdrv: REMAP of nvmap handle %u, which isn't allocated\n", h);
            continue;
        }
        if (!haddr) WARN_LIMIT(4, "nvdrv: REMAP of nvmap handle %u, which has no address\n", h);
        cpu = haddr + ((u64)snx_ld_le32(e + AS_REMAP_ENTRY_HANDLE_OFFSET) << bits);
        if (!cpu_ok(cpu, size)) {
            WARN_LIMIT(8, "nvdrv: REMAP of handle %u past guest memory\n", h);
            continue;
        }
        gmmu_map_kind(gva, cpu, size, snx_ld_le16(e + AS_REMAP_ENTRY_KIND) & 0xFFu);
        gmap_cut(gva, size);
        {
            GMap* g = gmap_new(h);
            g->gva = gva;
            g->size = size;
            g->cpu = cpu;
            g->base = gva;
            g->va = 0;
        }
        LOG_LIMIT(16, "nvdrv: REMAP handle %u: %llx bytes at %llx -> %llx\n", h, (unsigned long long)size,
                  (unsigned long long)gva, (unsigned long long)cpu);
    }
    return NV_RESULT_SUCCESS;
}
static u32 ioctl_as(u32 cmd, u8* d, u32 n, u8* extra, u32 nextra) {
    switch (nv_ioctl_cmd(cmd)) {
        case NVHOST_AS_GPU_BIND_CHANNEL: return NV_RESULT_SUCCESS;
        case NVHOST_AS_GPU_ALLOC_SPACE: return as_alloc_space(d);
        case NVHOST_AS_GPU_FREE_SPACE: return as_free_space(d);
        case NVHOST_AS_GPU_UNMAP_BUFFER: return as_unmap_buffer(snx_ld_le64(d + AS_UNMAP_BUFFER_OFFSET));
        case NVHOST_AS_GPU_MAP_BUFFER_EX: return as_map_buffer(d);
        case NVHOST_AS_GPU_GET_VA_REGIONS:
            LOG("nvdrv: GET_VA_REGIONS second output %u bytes\n", nextra);
            as_va_regions(d, extra, nextra);
            return NV_RESULT_SUCCESS;
        case NVHOST_AS_GPU_ALLOC_AS_EX: return as_alloc_as_ex(d);
        case NVHOST_AS_GPU_GET_SYNC_RO_MAP: { /* the syncpoint shim: 192 counters, 4 bytes each, the game polls */
            /* The game maps this address through MAP_BUFFER_EX; gmmu_map records where so the shim can be fed. */
            snx_st_le64(d + 0, 0x1000000ull);
            snx_st_le32(d + 8, 4);
            snx_st_le32(d + 12, 192);
            return NV_RESULT_SUCCESS;
        }
        case NVHOST_AS_GPU_REMAP: return as_remap(d, n);
        default: WARN_LIMIT(16, "nvdrv: nvhost-as-gpu ioctl %08x not implemented\n", cmd); return NV_RESULT_SUCCESS;
    }
}

/* /dev/nvhost-ctrl: syncpoints and the event slots NvRm waits on */
static void nvev_disarm(u32 fd, u32 slot) { /* under nvev_lk; the event stays unsignaled: the wait was canceled */
    NvEvent* e = nvev_slot(fd, slot, 0);
    if (!e || !e->ev) return;
    if (nvev_armed(fd, slot)) {
        u32 t = g_hle.nvdrv.ctrl_ev[fd] - 1;
        u64 remain;
        remain = atomic_fetch_and_explicit(&g_hle.nvdrv.armed_mask[t], ~(1ull << slot), memory_order_release) &
                 ~(1ull << slot);
        if (!remain) atomic_fetch_and_explicit(&g_hle.nvdrv.armed_tables, ~(1ull << t), memory_order_release);
    }
    kevent_clear(kev(e->ev));
}
/* a ctrl wait's timeout in ms as syncpt_wait's ns: negative waits for good */
static i64 ctrl_timeout_ns(i32 timeout_ms) { return timeout_ms < 0 ? -1 : (i64)timeout_ms * NS_PER_MS; }
/* EVENT_WAIT and EVENT_WAIT_ASYNC. The asynchronous one arms the slot of fd's that value names and answers Timeout
   with value naming that slot (an allocated SyncpointEventValue), which the SDK then waits on as an event. A timeout
   of 0 only asks: Timeout without arming the slot or clearing its event, which another wait on the slot may hold
   signaled, as Ryujinx's EventWait answers it */
static u32 ctrl_event_wait(u32 fd, u8* d, int async) {
    u32 id = snx_ld_le32(d + CTRL_SYNCPT_ID), thresh = snx_ld_le32(d + CTRL_SYNCPT_THRESH);
    u32 slot = nv_ctrl_event_slot(snx_ld_le32(d + CTRL_EVENT_WAIT_VALUE));
    i32 timeout = (i32)snx_ld_le32(d + CTRL_SYNCPT_TIMEOUT);
    NvEvent* e;
    if (syncpt_reached(id, thresh)) {
        snx_st_le32(d + CTRL_EVENT_WAIT_VALUE, syncpt_read(id));
        return NV_RESULT_SUCCESS;
    }
    if (!timeout) return NV_RESULT_TIMEOUT;
    if (!async) {
        if (syncpt_wait(id, thresh, ctrl_timeout_ns(timeout))) {
            snx_st_le32(d + CTRL_EVENT_WAIT_VALUE, syncpt_read(id));
            return NV_RESULT_SUCCESS;
        }
        return NV_RESULT_TIMEOUT;
    }
    nvev_lock();
    e = nvev_slot(fd, slot, 0);
    if (e && e->ev) {
        kevent_clear(kev(e->ev)); /* before arming: see nvev_lk */
        e->id = id;
        e->thresh = thresh;
        if (!nvev_armed(fd, slot)) {
            u32 t = g_hle.nvdrv.ctrl_ev[fd] - 1;
            atomic_fetch_or_explicit(&g_hle.nvdrv.armed_mask[t], 1ull << slot, memory_order_release);
            atomic_fetch_or_explicit(&g_hle.nvdrv.armed_tables, 1ull << t, memory_order_seq_cst);
        }
    }
    nvev_unlock();
    nv_events_check(); /* it may have got there meanwhile */
    snx_st_le32(d + CTRL_EVENT_WAIT_VALUE, nv_event_value(id, slot));
    return NV_RESULT_TIMEOUT;
}
/* the ctrl commands whose first word is a syncpoint id, refused past the table (MODULE_MUTEX and MODULE_REGRDWR name
   a module instead) */
static int ctrl_takes_syncpt(u32 c) {
    return (c >= NVHOST_CTRL_SYNCPT_READ && c <= NVHOST_CTRL_SYNCPT_READ_MAX && c != NVHOST_CTRL_MODULE_MUTEX &&
            c != NVHOST_CTRL_MODULE_REGRDWR) ||
           c == NVHOST_CTRL_EVENT_WAIT || c == NVHOST_CTRL_EVENT_WAIT_ASYNC;
}
static u32 ioctl_ctrl(u32 fd, u32 cmd, u8* d, u32 n) {
    u32 c = nv_ioctl_cmd(cmd), id = snx_ld_le32(d + CTRL_SYNCPT_ID), i;
    if (ctrl_takes_syncpt(c) && id >= SYNCPT_IDS) {
        WARN_LIMIT(8, "nvdrv: nvhost-ctrl ioctl %08x on syncpoint %u, past the table\n", cmd, id);
        return NV_RESULT_BAD_PARAMETER;
    }
    switch (c) {
        case NVHOST_CTRL_SYNCPT_READ: snx_st_le32(d + CTRL_SYNCPT_VALUE, syncpt_read(id)); return NV_RESULT_SUCCESS;
        case NVHOST_CTRL_SYNCPT_INCR: /* a GPU stream's wait on it takes in what the CPU wrote before */
            gpu_cpu_signal();
            syncpt_incr(id);
            return NV_RESULT_SUCCESS;
        case NVHOST_CTRL_SYNCPT_WAIT:
        case NVHOST_CTRL_SYNCPT_WAITEX: { /* WAITEX has the value back at its end */
            int ok = syncpt_wait(id, snx_ld_le32(d + CTRL_SYNCPT_THRESH),
                                 ctrl_timeout_ns((i32)snx_ld_le32(d + CTRL_SYNCPT_TIMEOUT)));
            if (n >= CTRL_SYNCPT_WAITEX_BYTES) snx_st_le32(d + CTRL_SYNCPT_WAITEX_VALUE, syncpt_read(id));
            return ok ? NV_RESULT_SUCCESS : NV_RESULT_TIMEOUT;
        }
        case NVHOST_CTRL_SYNCPT_READ_MAX: /* submissions raise it under sync_lk */
            pm_lock(&g_host.nvdrv.sync_lk);
            snx_st_le32(d + CTRL_SYNCPT_VALUE, g_hle.nvdrv.syncpt_max[id]);
            pm_unlock(&g_host.nvdrv.sync_lk);
            return NV_RESULT_SUCCESS;
        /* the SDK's debug switches (NvOsGetConfigU32, NvOsGetConfigString), none of which a production console has: the
           SDK takes one found as set, and an empty NVWSI_FILL had the window clear each buffer it hands out, on the CPU */
        case NVHOST_CTRL_GET_CONFIG:
            if (n >= CTRL_GET_CONFIG_PARAM_STR + CTRL_GET_CONFIG_NAME_BYTES)
                LOGV("nvdrv: GET_CONFIG %.*s!%.*s: not found, as on a production console\n", CTRL_GET_CONFIG_NAME_BYTES,
                     (const char*)d + CTRL_GET_CONFIG_DOMAIN_STR, CTRL_GET_CONFIG_NAME_BYTES,
                     (const char*)d + CTRL_GET_CONFIG_PARAM_STR);
            return NV_RESULT_CONFIG_VAR_NOT_FOUND;
        case NVHOST_CTRL_EVENT_CLEAR_WAIT: /* cancels without signaling */
            nvev_lock();
            nvev_disarm(fd, nv_ctrl_event_slot(id));
            nvev_unlock();
            LOG_LIMIT(8, "nvdrv: event slot %u wait canceled\n", nv_ctrl_event_slot(id));
            return NV_RESULT_SUCCESS;
        case NVHOST_CTRL_EVENT_WAIT: return ctrl_event_wait(fd, d, 0);
        case NVHOST_CTRL_EVENT_WAIT_ASYNC: return ctrl_event_wait(fd, d, 1);
        case NVHOST_CTRL_EVENT_REGISTER: {
            KEvent* k;
            nvev_lock();
            k = nvev_get(fd, nv_ctrl_event_slot(snx_ld_le32(d + CTRL_EVENT_SLOT)));
            nvev_unlock();
            return k ? NV_RESULT_SUCCESS : NV_RESULT_INSUFFICIENT_MEMORY;
        }
        case NVHOST_CTRL_EVENT_UNREGISTER:
            nvev_lock();
            nvev_disarm(fd, nv_ctrl_event_slot(snx_ld_le32(d + CTRL_EVENT_SLOT)));
            nvev_unlock();
            return NV_RESULT_SUCCESS;
        case NVHOST_CTRL_EVENT_KILL: {
            u64 mask = snx_ld_le64(d + CTRL_EVENT_KILL_MASK);
            nvev_lock();
            for (i = 0; i < NV_CTRL_EVENT_SLOTS; i++)
                if (mask >> i & 1) nvev_disarm(fd, i);
            nvev_unlock();
            return NV_RESULT_SUCCESS;
        }
        default: WARN_LIMIT(16, "nvdrv: nvhost-ctrl ioctl %08x not implemented\n", cmd); return NV_RESULT_SUCCESS;
    }
}

/* /dev/nvhost-ctrl-gpu: what a Tegra X1's GM20B reports, values from Eden's nvhost_ctrl_gpu.h, whose comments name
   each (the NVGPU_GPU_* constants of Linux nvgpu) */
static const NvgpuGpuCharacteristics gm20b_characteristics = {
    .arch = 0x120,                          /* NVGPU_GPU_ARCH_GM200 */
    .impl = 0xB,                            /* NVGPU_GPU_IMPL_GM20B */
    .rev = 0xA1,                            /* revision A1 */
    .num_gpc = NVGPU_NUM_GPCS,
    .l2_cache_size = 0x40000,               /* 256 KiB */
    .on_board_video_memory_size = 0,        /* none: the GPU uses system memory */
    .num_tpc_per_gpc = NVGPU_NUM_SMS / NVGPU_NUM_GPCS,
    .bus_type = 0x20,                       /* NVGPU_GPU_BUS_TYPE_AXI */
    .big_page_size = 0x20000,
    .compression_page_size = 0x20000,
    .pde_coverage_bit_count = 0x1B,         /* a page directory entry covers 2^27 bytes */
    .available_big_page_sizes = 0x30000,    /* 64 KiB | 128 KiB */
    .gpc_mask = 1,
    .sm_arch_sm_version = 0x503,            /* SM 5.3 */
    .sm_arch_spa_version = 0x503,
    .sm_arch_warp_count = NVGPU_SM_WARPS,
    .gpu_va_bit_count = GMMU_ADDRESS_SPACE_BITS,
    .reserved = 0,
    .flags = 0x55,
    .twod_class = 0x902D,                   /* FERMI_TWOD_A */
    .threed_class = 0xB197,                 /* MAXWELL_B */
    .compute_class = 0xB1C0,                /* MAXWELL_COMPUTE_B */
    .gpfifo_class = 0xB06F,                 /* MAXWELL_CHANNEL_GPFIFO_A */
    .inline_to_memory_class = 0xA140,       /* KEPLER_INLINE_TO_MEMORY_B */
    .dma_copy_class = 0xB0B5,               /* MAXWELL_DMA_COPY_A */
    .max_fbps_count = 1,
    .fbp_en_mask = 0,                       /* disabled */
    .max_ltc_per_fbp = 2,
    .max_lts_per_ltc = 1,
    .max_tex_per_tpc = 0,                   /* not supported */
    .max_gpc_count = 1,
    .rop_l2_en_mask_0 = 0x21D70,            /* fuse_status_opt_rop_l2_fbp_r */
    .rop_l2_en_mask_1 = 0,
    .chipname = 0x6230326D67ull,            /* "gm20b", little-endian */
    .gr_compbit_store_base_hw = 0           /* not supported */
};
/* the characteristics as the guest reads them, NVGPU_CHARACTERISTICS_BYTES little-endian bytes */
static void gpu_characteristics(u8* c) {
    const NvgpuGpuCharacteristics* g = &gm20b_characteristics;
#define PUT32(f) snx_st_le32(c + (u32)offsetof(NvgpuGpuCharacteristics, f), g->f)
#define PUT64(f) snx_st_le64(c + (u32)offsetof(NvgpuGpuCharacteristics, f), g->f)
    PUT32(arch); PUT32(impl); PUT32(rev); PUT32(num_gpc);
    PUT64(l2_cache_size); PUT64(on_board_video_memory_size);
    PUT32(num_tpc_per_gpc); PUT32(bus_type); PUT32(big_page_size); PUT32(compression_page_size);
    PUT32(pde_coverage_bit_count); PUT32(available_big_page_sizes); PUT32(gpc_mask); PUT32(sm_arch_sm_version);
    PUT32(sm_arch_spa_version); PUT32(sm_arch_warp_count); PUT32(gpu_va_bit_count); PUT32(reserved);
    PUT64(flags);
    PUT32(twod_class); PUT32(threed_class); PUT32(compute_class); PUT32(gpfifo_class);
    PUT32(inline_to_memory_class); PUT32(dma_copy_class);
    PUT32(max_fbps_count); PUT32(fbp_en_mask); PUT32(max_ltc_per_fbp); PUT32(max_lts_per_ltc);
    PUT32(max_tex_per_tpc); PUT32(max_gpc_count); PUT32(rop_l2_en_mask_0); PUT32(rop_l2_en_mask_1);
    PUT64(chipname); PUT64(gr_compbit_store_base_hw);
#undef PUT32
#undef PUT64
}
/* The Ounce's 0xC0E04705 request returns Ampere characteristics in Ioctl3's second output. Its first 0x70 bytes
   retain the older layout; the ioctl limits the inline output to 0xD0 bytes. */
static void gpu_characteristics_s2(u8* c) {
    memset(c, 0, 0xD0);
    snx_st_le32(c + 0x00, 0x170); /* arch */
    snx_st_le32(c + 0x04, 0xE);   /* impl */
    snx_st_le32(c + 0x08, 0xA1);  /* rev */
    snx_st_le32(c + 0x0C, 1);     /* num_gpc */
    snx_st_le64(c + 0x10, 0x100000);
    snx_st_le32(c + 0x20, 6);       /* num_tpc_per_gpc */
    snx_st_le32(c + 0x24, 0x20);    /* AXI */
    snx_st_le32(c + 0x2C, 0x10000); /* compression_page_size */
    snx_st_le32(c + 0x30, 0x15);    /* pde_coverage_bit_count */
    snx_st_le32(c + 0x38, 1);       /* gpc_mask */
    snx_st_le32(c + 0x3C, 0x808);   /* sm_arch_sm_version */
    snx_st_le32(c + 0x40, 0x806);   /* sm_arch_spa_version */
    snx_st_le32(c + 0x44, 0x60);    /* sm_arch_warp_count */
    snx_st_le32(c + 0x48, 0x28);    /* gpu_va_bit_count */
    snx_st_le64(c + 0x50, 0x935FAF1EDC0155ull);
    snx_st_le32(c + 0x58, 0x902D); /* twod_class */
    snx_st_le32(c + 0x5C, 0xC797); /* AMPERE_B */
    snx_st_le32(c + 0x60, 0xC7C0); /* AMPERE_COMPUTE_B */
    snx_st_le32(c + 0x64, 0xC76F); /* AMPERE_CHANNEL_GPFIFO_B */
    snx_st_le32(c + 0x68, 0xA140); /* inline_to_memory_class */
    snx_st_le32(c + 0x6C, 0xC7B5); /* AMPERE_DMA_COPY_B */
    /* Seven u16 ioctl limits, beginning at 0x70. */
    const u16 limits[8] = {0x1F, 0xF, 0x2B, 0x21, 0xD, 0xFFFF, 0xFFFF, 0xFFFF};
    memcpy(c + 0x70, limits, sizeof limits);
    snx_st_le32(c + 0x80, 0);               /* max_fbps_count */
    snx_st_le32(c + 0x84, 1);               /* fbp_en_mask */
    snx_st_le32(c + 0x88, 1);               /* emc_en_mask */
    snx_st_le32(c + 0x8C, 1);               /* max_ltc_per_fbp */
    snx_st_le32(c + 0x90, 4);               /* max_lts_per_ltc */
    snx_st_le32(c + 0x98, 1);               /* max_gpc_count */
    snx_st_le64(c + 0xA8, 0x6761313066ull); /* "ga10f" */
    snx_st_le32(c + 0xB4, 2);
    snx_st_le32(c + 0xB8, 0x40);
    snx_st_le32(c + 0xBC, 3);
    snx_st_le32(c + 0xC0, 7);
    snx_st_le32(c + 0xC4, 1);
    snx_st_le32(c + 0xC8, 1);
}
static_assert(sizeof(NvgpuGpuCharacteristics) == NVGPU_CHARACTERISTICS_BYTES, "the guest's IoctlGpuCharacteristics");
static_assert(offsetof(NvgpuGpuCharacteristics, chipname) == 0x90, "the guest's IoctlGpuCharacteristics");
/* ZCULL_GET_INFO's answer, Eden's ZCullGetInfo values: the GM20B's ZCULL alignment and region geometry */
static const NvgpuGpuZcullGetInfoArgs gm20b_zcull_info = {
    .width_align_pixels = 0x20,
    .height_align_pixels = 0x20,
    .pixel_squares_by_aliquots = 0x400,
    .aliquot_total = 0x800,
    .region_byte_multiplier = 0x20,
    .region_header_size = 0x20,
    .subregion_header_size = 0xC0,
    .subregion_width_align_pixels = 0x20,
    .subregion_height_align_pixels = 0x40,
    .subregion_count = 0x10
};
static void ctrlgpu_zcull_info(u8* d) {
    const NvgpuGpuZcullGetInfoArgs* z = &gm20b_zcull_info;
#define PUT32(f) snx_st_le32(d + (u32)offsetof(NvgpuGpuZcullGetInfoArgs, f), z->f)
    PUT32(width_align_pixels); PUT32(height_align_pixels); PUT32(pixel_squares_by_aliquots); PUT32(aliquot_total);
    PUT32(region_byte_multiplier); PUT32(region_header_size); PUT32(subregion_header_size);
    PUT32(subregion_width_align_pixels); PUT32(subregion_height_align_pixels); PUT32(subregion_count);
#undef PUT32
}
static_assert(sizeof(NvgpuGpuZcullGetInfoArgs) == 40, "the guest's IoctlNvgpuGpuZcullGetInfoArgs");
static u32 ioctl_ctrlgpu(u32 cmd, u8* d, u32 n, u8* extra, u32 nextra, int s2) {
    static const u8 sms[NVGPU_NUM_SMS * 2] = {0, 0, 0, 1}; /* {gpc, tpc} of each SM */
    /* Six TPCs with two SMs each; the Ounce query has a 24-byte inline output. */
    static const u8 s2_sms[24] = {0, 0, 0, 0, 0, 1, 0, 1, 0, 2, 0, 2, 0, 3, 0, 3, 0, 4, 0, 4, 0, 5, 0, 5};
    (void)n;
    switch (nv_ioctl_cmd(cmd)) {
        case NVGPU_GPU_ZCULL_GET_CTX_SIZE:
            snx_st_le32(d + CTRL_GPU_ZCULL_CTX_SIZE, NVGPU_ZCULL_CTX_SIZE);
            return NV_RESULT_SUCCESS;
        case NVGPU_GPU_ZCULL_GET_INFO: ctrlgpu_zcull_info(d); return NV_RESULT_SUCCESS;
        case NVGPU_GPU_ZBC_SET_TABLE:
        case NVGPU_GPU_ZBC_QUERY_TABLE: return NV_RESULT_SUCCESS;
        case NVGPU_GPU_GET_CHARACTERISTICS: { /* the buffer address is left as it came */
            if (nv_ioctl_length(cmd) == 0xE0) {
                u8 c[0xD0];
                gpu_characteristics_s2(c);
                snx_st_le64(d + CTRL_GPU_CHARACTERISTICS_BUF_SIZE, sizeof c);
                copy_extra(extra, nextra, c, sizeof c);
                return NV_RESULT_SUCCESS;
            }
            u8 c[NVGPU_CHARACTERISTICS_BYTES];
            gpu_characteristics(c);
            snx_st_le64(d + CTRL_GPU_CHARACTERISTICS_BUF_SIZE, sizeof c);
            memcpy(d + CTRL_GPU_CHARACTERISTICS_GC, c, sizeof c);
            copy_extra(extra, nextra, c, sizeof c);
            return NV_RESULT_SUCCESS;
        }
        case NVGPU_GPU_GET_TPC_MASKS:
            snx_st_le32(d + CTRL_GPU_TPC_MASKS_MASK, s2 ? 0x3F : NVGPU_TPC_MASK);
            if (nextra >= 4) copy_extra(extra, nextra, d + CTRL_GPU_TPC_MASKS_MASK, 4);
            return NV_RESULT_SUCCESS;
        case NVGPU_GPU_NUM_VSMS:
            if (s2 && nv_ioctl_dir(cmd) == NV_IOCTL_DIR_RW) {
                memcpy(d, s2_sms, n < sizeof s2_sms ? n : sizeof s2_sms);
                copy_extra(extra, nextra, s2_sms, sizeof s2_sms);
                return NV_RESULT_SUCCESS;
            }
            snx_st_le32(d + CTRL_GPU_NUM_VSMS, NVGPU_NUM_SMS);
            snx_st_le32(d + CTRL_GPU_NUM_VSMS_RESERVED, 0);
            copy_extra(extra, nextra, sms, sizeof sms);
            return NV_RESULT_SUCCESS;
        case NVGPU_GPU_VSMS_MAPPING: /* and NVGPU_GPU_ZBC_GET_ACTIVE_SLOT_MASK: the direction tells them apart */
            if (nv_ioctl_dir(cmd) == NV_IOCTL_DIR_RW) { /* VSMS_MAPPING (0xC0044714): in the ioctl's own buffer */
                memcpy(d, sms, sizeof sms);
                copy_extra(extra, nextra, sms, sizeof sms);
            } else {
                snx_st_le32(d + CTRL_GPU_ACTIVE_SLOT, NVGPU_ACTIVE_SLOT);
                snx_st_le32(d + CTRL_GPU_ACTIVE_SLOT_MASK, NVGPU_ACTIVE_SLOT_MASK);
            }
            return NV_RESULT_SUCCESS;
        case NVGPU_GPU_PMU_GET_GPU_LOAD:
            snx_st_le32(d + CTRL_GPU_PMU_GPU_LOAD, NVGPU_PMU_GPU_LOAD);
            return NV_RESULT_SUCCESS;
        case NVGPU_GPU_GET_GPU_TIME: /* the graphics unit's ticks, which its reports' timestamps hold too */
            snx_st_le64(d + CTRL_GPU_GPU_TIME, guest_gpu_ticks());
            return NV_RESULT_SUCCESS;
        case NVGPU_GPU_GET_ENGINE_INFO: {
            /* nvgpu's engine IDs: graphics, graphics copy and asynchronous copy. */
            u8 info[3 * 16] = {0};
            for (u32 i = 0; i < 3; i++) {
                snx_st_le32(info + i * 16 + 0, i);
                snx_st_le32(info + i * 16 + 4, 0);
                snx_st_le32(info + i * 16 + 8, i);
            }
            snx_st_le32(d + 0, sizeof info);
            copy_extra(extra, nextra, info, sizeof info);
            return NV_RESULT_SUCCESS;
        }
        default: WARN_LIMIT(16, "nvdrv: nvhost-ctrl-gpu ioctl %08x not implemented\n", cmd); return NV_RESULT_SUCCESS;
    }
}

/* /dev/nvhost-gpu: a GPU channel. SUBMIT_GPFIFO has its entries after the header, SUBMIT_GPFIFO_EX (Ioctl2) in the
   second input. The GPU thread runs them: the ioctl never waits */
static u32 gpu_submit_gpfifo(NvFile* f, u32 cmd, u8* d, u32 n, const u8* extra, u32 nextra) {
    u32 num = snx_ld_le32(d + GPU_SUBMIT_NUM_ENTRIES), flags = snx_ld_le32(d + GPU_SUBMIT_FLAGS);
    u32 fid = snx_ld_le32(d + GPU_SUBMIT_FENCE_ID), fval = snx_ld_le32(d + GPU_SUBMIT_FENCE_VALUE);
    int ex = nv_ioctl_cmd(cmd) == NVHOST_GPU_SUBMIT_GPFIFO_EX;
    u32 room = ex ? (extra ? nextra / GPFIFO_ENTRY_BYTES : 0)
                  : (n > GPU_SUBMIT_HEADER_BYTES ? (n - GPU_SUBMIT_HEADER_BYTES) / GPFIFO_ENTRY_BYTES : 0);
    const u8* entries = ex ? extra : d + GPU_SUBMIT_HEADER_BYTES;
    u32 sp, host = 0, incs, wait_id = NV_FENCE_NO_SYNCPT, promised;
    if (num > room) {
        WARN_LIMIT(8, "nvdrv: SUBMIT_GPFIFO of %u entries in a buffer of %u\n", num, room);
        num = room;
    }
    if ((flags & GPU_SUBMIT_FENCE_WAIT) && fid != NV_FENCE_NO_SYNCPT) wait_id = fid;
    if (flags & GPU_SUBMIT_FENCE_INCREMENT) host = GPU_SUBMIT_HOST_INCREMENTS;
    /* the fence promises every increment: with increment_value the entries make fval of them themselves, and the job
       adds only the host's after them, as Ryujinx's SubmitGpfifo does. Adding fval there too ran the syncpoint ahead
       of every later fence, so NVN's waits returned at once and a game's main thread spun on the semaphores behind
       them */
    incs = host + ((flags & GPU_SUBMIT_INCREMENT_VALUE) ? fval : 0);
    sp = gpu_channel_syncpt(f);
    /* the promise and the queueing in one hold, so promises reach the GPU thread in order */
    pm_lock(&g_host.nvdrv.submit_lk);
    promised = syncpt_promise(sp, incs);
    gpu_submit(entries, num, sp, host, wait_id, fval, promised);
    pm_unlock(&g_host.nvdrv.submit_lk);
    snx_st_le32(d + GPU_SUBMIT_FENCE_ID, sp);
    snx_st_le32(d + GPU_SUBMIT_FENCE_VALUE, promised);
    return NV_RESULT_SUCCESS;
}
static u32 ioctl_gpu(NvFile* f, u32 cmd, u8* d, u32 n, u8* extra, u32 nextra) {
    switch (nv_ioctl_cmd(cmd)) {
        /* channel setup nothing here depends on */
        case NVHOST_GPU_SET_NVMAP_FD:
        case NVHOST_GPU_SET_TIMEOUT:
        case NVHOST_GPU_FREE_OBJ_CTX:
        case NVHOST_GPU_ZCULL_BIND:
        case NVHOST_GPU_SET_ERROR_NOTIFIER:
        case NVHOST_GPU_SET_PRIORITY:
        case NVHOST_GPU_UNNAMED_17:
        case NVHOST_GPU_SET_TIMESLICE: return NV_RESULT_SUCCESS;
        case NVHOST_GPU_OPEN: f->s2 = 1; return NV_RESULT_SUCCESS;
        case NVHOST_GPU_GET_USER_SYNCPOINT: {
            u32 sp = gpu_channel_syncpt(f);
            f->s2 = 1;
            /* The 16-byte form used by NVN has the GPU VA and syncpoint ID. */
            if (n < 16) return NV_RESULT_BAD_PARAMETER;
            snx_st_le64(d + 0, 0);
            snx_st_le64(d + 8, sp);
            return NV_RESULT_SUCCESS;
        }
        case NVHOST_GPU_SUBMIT_GPFIFO:
        case NVHOST_GPU_SUBMIT_GPFIFO_EX: return gpu_submit_gpfifo(f, cmd, d, n, extra, nextra);
        case NVHOST_GPU_ALLOC_OBJ_CTX: /* the class names the object */
            snx_st_le64(d + GPU_ALLOC_OBJ_CTX_OBJ_ID, snx_ld_le32(d + GPU_ALLOC_OBJ_CTX_CLASS_NUM));
            return NV_RESULT_SUCCESS;
        case NVHOST_GPU_SET_USER_DATA:
            pm_lock(&g_host.nvdrv.lock);
            f->user_data = snx_ld_le64(d + GPU_USER_DATA);
            pm_unlock(&g_host.nvdrv.lock);
            return NV_RESULT_SUCCESS;
        case NVHOST_GPU_GET_USER_DATA:
            pm_lock(&g_host.nvdrv.lock);
            snx_st_le64(d + GPU_USER_DATA, f->user_data);
            pm_unlock(&g_host.nvdrv.lock);
            return NV_RESULT_SUCCESS;
        case NVHOST_GPU_GET_ERROR_NOTIFICATION: memset(d, 0, n); return NV_RESULT_SUCCESS; /* none */
        case NVHOST_GPU_ALLOC_GPFIFO_EX2: { /* the channel's fence as it stands */
            u32 sp = gpu_channel_syncpt(f);
            snx_st_le32(d + GPU_ALLOC_GPFIFO_FENCE_ID, sp);
            snx_st_le32(d + GPU_ALLOC_GPFIFO_FENCE_VALUE, syncpt_read(sp));
            return NV_RESULT_SUCCESS;
        }
        default: WARN_LIMIT(16, "nvdrv: nvhost-gpu ioctl %08x not implemented\n", cmd); return NV_RESULT_SUCCESS;
    }
}

/* The Ounce's native TSG groups GPU channel fds. The frontend schedules each fd in order already;
   retain the binding so duplicate and invalid binds do not silently succeed. */
static u32 ioctl_tsg(u32 fd, u32 cmd, const u8* d, u32 n) {
    u32 channel_fd, subcontext = 0, result = NV_RESULT_SUCCESS;
    if (cmd == 0xc0045408u) return n == 4 && snx_ld_le32(d + 0) ? NV_RESULT_SUCCESS : NV_RESULT_BAD_PARAMETER;
    if (cmd != 0xc0045401u && cmd != 0xc0045402u && cmd != 0xc018540bu) return NV_RESULT_NOT_IMPLEMENTED;
    if (n != (cmd == 0xc018540bu ? 24u : 4u)) return NV_RESULT_BAD_PARAMETER;
    channel_fd = snx_ld_le32(d + 0);
    if (cmd == 0xc018540bu) {
        subcontext = snx_ld_le32(d + 4);
        if (subcontext >= 64) return NV_RESULT_BAD_PARAMETER;
        for (u32 i = 8; i < 24; i++)
            if (d[i]) return NV_RESULT_BAD_PARAMETER;
    }
    pm_lock(&g_host.nvdrv.lock);
    if (channel_fd >= NV_FDS || g_hle.nvdrv.nvf[channel_fd].dev != DEV_GPU || g_hle.nvdrv.nvf[channel_fd].closed)
        result = NV_RESULT_BAD_PARAMETER;
    else {
        NvFile* channel = &g_hle.nvdrv.nvf[channel_fd];
        if (cmd == 0xc0045402u) {
            if (channel->tsg_fd != fd + 1)
                result = NV_RESULT_BAD_PARAMETER;
            else
                channel->tsg_fd = channel->tsg_subcontext = 0;
        } else if (channel->tsg_fd) {
            result = NV_RESULT_INVALID_STATE;
        } else {
            channel->tsg_fd = fd + 1;
            channel->tsg_subcontext = subcontext;
            channel->s2 = 1;
        }
    }
    pm_unlock(&g_host.nvdrv.lock);
    return result;
}

static int nns_nvdrv_INvDrvServices_Open(SvcObj* self, IpcBuf path, u32* fd, u32* error) {
    static const struct {
        const char* path;
        int dev;
    } devices[] = {{"/dev/nvmap", DEV_NVMAP},        {"/dev/nvhost-as-gpu", DEV_AS},
                   {"/dev/nvhost-ctrl", DEV_CTRL},   {"/dev/nvhost-ctrl-gpu", DEV_CTRLGPU},
                   {"/dev/nvhost-gpu", DEV_GPU},     {"/dev/nvhost-tsg-gpu", DEV_TSG},
                   {"/dev/nvhost-nvdec", DEV_NVDEC}, {"/dev/nvhost-vic", DEV_VIC}};
    char name[64]; /* longer than any device's path */
    int dev = DEV_OTHER; /* opens all the same; its ioctls warn */
    size_t k;
    memset(name, 0, sizeof name);
    if (path.addr) memcpy(name, GP(path.addr), path.size < sizeof name - 1 ? (size_t)path.size : sizeof name - 1);
    for (k = 0; k < sizeof devices / sizeof devices[0]; k++)
        if (!strcmp(name, devices[k].path)) dev = devices[k].dev;
    /* an NVDEC or VIC fd is a host1x channel of its own, with its registers, syncpoints and decoder */
    int h1x_dev = dev == DEV_NVDEC || dev == DEV_VIC;
    H1Ch* h1x = h1x_dev ? host1x_open(dev == DEV_VIC) : NULL;
    int slot = -1;
    pm_lock(&g_host.nvdrv.lock);
    for (int i = 1; i < NV_FDS && (h1x || !h1x_dev); i++)
        if (!g_hle.nvdrv.nvf[i].dev) {
            slot = i;
            memset(&g_hle.nvdrv.nvf[i], 0, sizeof g_hle.nvdrv.nvf[i]);
            g_hle.nvdrv.nvf[i].dev = dev;
            g_hle.nvdrv.nvf[i].h1x = h1x;
            break;
        }
    pm_unlock(&g_host.nvdrv.lock);
    if (slot < 0) host1x_close(h1x);
    LOG("nvdrv: open %s -> %d\n", name, slot);
    *fd = (u32)slot;
    *error = slot < 0 ? NV_RESULT_FILE_OPERATION_FAILED : NV_RESULT_SUCCESS; /* every fd taken (or no memory) */
    R_SUCCEED();
}
/* what goes with a closed fd: the channel and its syncpoint once the GPU thread has run the jobs queued on it (freed
   now, the id could go to a new channel those jobs would then increment), an NVDEC or VIC channel with its decoder
   and syncpoints, and the fd's references to its events */
static void nv_release(NvFile* old, NvEvent* slots) {
    if (old->dev == DEV_GPU && old->syncpt)
        gpu_call(gpu_channel_retire, (void*)(uintptr_t)old->syncpt, &old->syncpt, 1);
    host1x_close(old->h1x);
    for (u32 k = 0; k < NV_CHANNEL_EVENTS; k++)
        if (old->ev[k]) kobj_unref(kobj_at(old->ev[k]));
    for (u32 k = 0; slots && k < NV_CTRL_EVENT_SLOTS; k++) /* a ctrl fd's events: the game's handles keep them */
        if (slots[k].ev) kobj_unref(kobj_at(slots[k].ev));
}
/* the scratch buffer an ioctl's in and out data go through, 16 KiB: the sizes the devices see are clamped to it */
#define NV_SCRATCH 0x4000
/* the (device, ioctl) pairs logged already: each is logged on its first use. The size field is left out of the pair:
   a channel's submit carries its entry count there, and every count was logged as a new ioctl. With the table full,
   nothing new is logged: it said "first use" for every pair it couldn't hold, which logged nearly every submit (a
   lock and a log write a frame in one game) */
static int nv_first_use(int dev, u32 cmd) {
    HleNvdrv* nv = &g_hle.nvdrv;
    u32 i;
    int first = 1;
    cmd = nv_ioctl_without_length(cmd);
    pm_lock(&g_host.nvdrv.seen_lock);
    for (i = 0; i < nv->nseen && first; i++)
        if (nv->seen[i].dev == dev && nv->seen[i].cmd == cmd) first = 0;
    if (first) {
        if (nv->nseen < sizeof nv->seen / sizeof nv->seen[0]) {
            nv->seen[nv->nseen].dev = dev;
            nv->seen[nv->nseen].cmd = cmd;
            nv->nseen++;
        } else
            first = 0;
    }
    pm_unlock(&g_host.nvdrv.seen_lock);
    return first;
}
/* a guest buffer, or none when it lies outside guest memory */
static u8* nv_buffer(IpcBuf b) { return b.addr && b.size <= AS_SIZE && b.addr <= AS_SIZE - b.size ? GP(b.addr) : NULL; }
void nv_ioctl_abandon(u32 fd) {
    pm_lock(&g_host.nvdrv.lock);
    if (fd < NV_FDS && g_hle.nvdrv.nvf[fd].users) g_hle.nvdrv.nvf[fd].users--;
    pm_unlock(&g_host.nvdrv.lock);
}
/* Ioctl, Ioctl2 (extra is a second input) and Ioctl3 (extra is a second output): the ioctl's in and out buffers go
   through the scratch buffer, the extra one straight to the device. A GPU channel takes Ioctl2's and Ioctl3's, as-gpu
   and ctrl-gpu only Ioctl3's. ipc is the command, for the log */
static u32 nv_ioctl(u32 fd, u32 cmd, IpcBuf in, IpcBuf out, IpcBuf extra, int extra_out, u32 ipc) {
    u8 d[NV_SCRATCH];
    u8 *src = nv_buffer(in), *dst = nv_buffer(out), *x = NULL;
    u64 nin = src ? in.size : 0, nout = dst ? out.size : 0, n;
    u32 nx = 0, r;
    NvFile* f;
    NvFile old;
    NvEvent slot_copy[NV_CTRL_EVENT_SLOTS], *slots = NULL;
    int dev, release = 0;
    pm_lock(&g_host.nvdrv.lock);
    if (fd >= NV_FDS || !g_hle.nvdrv.nvf[fd].dev || g_hle.nvdrv.nvf[fd].closed) {
        pm_unlock(&g_host.nvdrv.lock);
        return NV_RESULT_INVALID_STATE;
    }
    f = &g_hle.nvdrv.nvf[fd];
    f->users++; /* the entry and its channel stay until this ioctl leaves (Close) */
    dev = f->dev;
    if (kthread_cur()) kthread_cur()->req_nvfd = fd + 1;
    pm_unlock(&g_host.nvdrv.lock);
    if (nv_first_use(dev, cmd))
        LOG("nvdrv: ioctl %08x on device %d (command %u), buffers %llx/%llx/%llx\n", cmd, dev, ipc,
            (unsigned long long)in.size, (unsigned long long)out.size, (unsigned long long)extra.size);
    memset(d, 0, sizeof d);
    if (nin > sizeof d) nin = sizeof d;
    if (nout > sizeof d) nout = sizeof d;
    if (nin) memcpy(d, src, (size_t)nin);
    /* the size the command names, or the larger buffer's without one. as, gpu and the host1x channels read past it,
       up to the input */
    n = nv_ioctl_length(cmd);
    if (!n) n = in.size > out.size ? in.size : out.size;
    if (dev == DEV_AS || dev == DEV_GPU || dev == DEV_NVDEC || dev == DEV_VIC) n = n > in.size ? n : in.size;
    if (n > sizeof d) n = sizeof d;
    /* Ioctl2's second buffer is an input, Ioctl3's an output: a GPU channel takes both, as-gpu and ctrl-gpu Ioctl3's */
    if (dev == DEV_GPU || (extra_out && (dev == DEV_AS || dev == DEV_CTRLGPU))) {
        x = nv_buffer(extra);
        nx = x ? (extra.size > UINT32_MAX ? UINT32_MAX : (u32)extra.size) : 0;
    }
    switch (dev) {
        case DEV_NVMAP: r = ioctl_nvmap(cmd, d, (u32)n); break;
        case DEV_AS:
            pm_lock(&g_host.nvdrv.aslock);
            r = ioctl_as(cmd, d, (u32)n, x, nx);
            pm_unlock(&g_host.nvdrv.aslock);
            break;
        case DEV_CTRL: r = ioctl_ctrl(fd, cmd, d, (u32)n); break;
        case DEV_CTRLGPU:
            if (cmd == 0xC0E04705u) f->s2 = 1;
            r = ioctl_ctrlgpu(cmd, d, (u32)n, x, nx, f->s2);
            break;
        case DEV_GPU: r = ioctl_gpu(f, cmd, d, (u32)n, x, nx); break;
        case DEV_TSG: r = ioctl_tsg(fd, cmd, d, (u32)n); break;
        case DEV_NVDEC:
        case DEV_VIC: r = host1x_ioctl(f->h1x, cmd, d, (u32)n); break;
        default:
            WARN_LIMIT(16, "nvdrv: ioctl %08x on a device that has none\n", cmd);
            r = NV_RESULT_SUCCESS;
            break;
    }
    if (nout) memcpy(dst, d, (size_t)nout);
    pm_lock(&g_host.nvdrv.lock);
    if (kthread_cur()) kthread_cur()->req_nvfd = 0;
    if (!--f->users && f->closed) { /* closed meanwhile: this was the last one using it */
        old = *f;
        memset(f, 0, sizeof *f);
        slots = nvev_detach(fd, slot_copy);
        release = 1;
    }
    pm_unlock(&g_host.nvdrv.lock);
    if (release) nv_release(&old, slots);
    return r;
}
static int nns_nvdrv_INvDrvServices_Ioctl(SvcObj* self, u32 fd, u32 request, IpcBuf in, IpcBuf out, u32* error) {
    IpcBuf none = {0, 0, 0};
    *error = nv_ioctl(fd, request, in, out, none, 0, 1);
    R_SUCCEED();
}
static int nns_nvdrv_INvDrvServices_Ioctl2(SvcObj* self, u32 fd, u32 request, IpcBuf in, IpcBuf inline_in, IpcBuf out,
                                           u32* error) {
    *error = nv_ioctl(fd, request, in, out, inline_in, 0, 11);
    R_SUCCEED();
}
static int nns_nvdrv_INvDrvServices_Ioctl3(SvcObj* self, u32 fd, u32 request, IpcBuf in, IpcBuf out, IpcBuf inline_out,
                                           u32* error) {
    *error = nv_ioctl(fd, request, in, out, inline_out, 1, 12);
    R_SUCCEED();
}
static int nns_nvdrv_INvDrvServices_Close(SvcObj* self, u32 fd, u32* error) {
    NvFile old;
    NvEvent slot_copy[NV_CTRL_EVENT_SLOTS], *slots = NULL;
    int release = 0, open = 0;
    pm_lock(&g_host.nvdrv.lock);
    if (fd < NV_FDS && g_hle.nvdrv.nvf[fd].dev && !g_hle.nvdrv.nvf[fd].closed) {
        open = 1;
        if (g_hle.nvdrv.nvf[fd].dev == DEV_TSG) {
            for (u32 i = 1; i < NV_FDS; i++)
                if (g_hle.nvdrv.nvf[i].dev == DEV_GPU && g_hle.nvdrv.nvf[i].tsg_fd == fd + 1)
                    g_hle.nvdrv.nvf[i].tsg_fd = g_hle.nvdrv.nvf[i].tsg_subcontext = 0;
        }
        if (g_hle.nvdrv.nvf[fd].users) { /* the last ioctl releases it */
            g_hle.nvdrv.nvf[fd].closed = 1;
        } else {
            old = g_hle.nvdrv.nvf[fd];
            memset(&g_hle.nvdrv.nvf[fd], 0, sizeof g_hle.nvdrv.nvf[fd]);
            slots = nvev_detach(fd, slot_copy);
            release = 1;
        }
    }
    pm_unlock(&g_host.nvdrv.lock);
    if (release) nv_release(&old, slots);
    /* an fd that isn't open, or closed already: the NvError the ioctls answer for it */
    *error = open ? NV_RESULT_SUCCESS : NV_RESULT_INVALID_STATE;
    R_SUCCEED();
}
/* the ctrl fd's ids name event slots, a channel's ids its own events */
static int nns_nvdrv_INvDrvServices_QueryEvent(SvcObj* self, u32 fd, u32 event_id, u32* error, u32* event) {
    KEvent* e = NULL;
    int held = 0;
    pm_lock(&g_host.nvdrv.lock);
    int dev = fd < NV_FDS && !g_hle.nvdrv.nvf[fd].closed ? g_hle.nvdrv.nvf[fd].dev : DEV_NONE;
    if (dev != DEV_NONE && dev != DEV_CTRL && event_id >= 1 && event_id < NV_CHANNEL_EVENTS) {
        if (!g_hle.nvdrv.nvf[fd].ev[event_id]) {
            KEvent* k = kevent_new("nv channel event");
            kobj_ref(&k->o); /* the fd's reference, dropped on close */
            g_hle.nvdrv.nvf[fd].ev[event_id] = kobj_id(&k->o);
        }
        e = kev(g_hle.nvdrv.nvf[fd].ev[event_id]);
        kobj_ref(&e->o); /* a Close before h_new would drop the last reference */
        held = 1;
    }
    if (!e && dev == DEV_CTRL && nv_event_value_names_slot(event_id)) {
        nvev_lock(); /* with nv.lock held: a Close meanwhile would leave the fd's new table behind */
        e = nvev_get(fd, nv_ctrl_event_slot(event_id));
        if (e) {
            kobj_ref(&e->o); /* the fd's reference goes when it closes, which can come before h_new */
            held = 1;
        }
        nvev_unlock();
    }
    pm_unlock(&g_host.nvdrv.lock);
    LOG_LIMIT(8, "nvdrv: QueryEvent fd %u (device %d) id %x\n", fd, dev, event_id);
    if (dev == DEV_NONE) { /* an fd that isn't open: the NvError the ioctls answer for it, and no handle to leak */
        *event = 0;
        *error = NV_RESULT_INVALID_STATE;
        R_SUCCEED();
    }
    if (!e) e = kevent_new("nv query");
    *event = h_new(&e->o);
    if (held) kobj_unref(&e->o);
    R_UNLESS(*event, SNX_RC_SVC_OUT_OF_HANDLES);
    *error = NV_RESULT_SUCCESS;
    R_SUCCEED();
}
static SvcObj* new_nvdrv(void) { return nns_nvdrv_INvDrvServices_new(); }

void nv_init(void) {
    g_hle.nvdrv.nvh_next = 1;
    g_hle.nvdrv.big_page_bits = AS_BIG_PAGE_BITS_64K; /* MemoryManager's default big_page_bits */
    g_hle.nvdrv.as_range_start = (u64)1 << (AS_BIG_PAGE_BITS_64K + AS_VA_START_SHIFT);
    g_hle.nvdrv.as_range_end = AS_DEFAULT_VA_RANGE;
    g_hle.nvdrv.as_range_split = VA_BASE;
    pm_init(&g_host.nvdrv.lock);
    pm_init(&g_host.nvdrv.aslock);
    pm_init(&g_host.nvdrv.alias_lock);
    pm_init(&g_host.nvdrv.later_lock);
    pm_init(&g_host.nvdrv.nvev_lk);
    pm_init(&g_host.nvdrv.sync_lk);
    pm_init(&g_host.nvdrv.submit_lk);
    pc_init(&g_host.nvdrv.sync_cv);
    nns_nvdrv_INvDrvServices_register(new_nvdrv);
}
/* the functions a save state may hold of this file (state_fns.h) */
STATE_FN_TABLE(g_nvdrv_state_fns,
               STATE_FN("nvdrv", gpu_channel_retire));

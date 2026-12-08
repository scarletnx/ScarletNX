/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#include <stdlib.h>
#include "nx/gpu/guest_pools.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"

static struct {
    PMutex lock;
    GpuPool* v;
    u32 n, cap;
    _Atomic u32 changes; /* moves at each pool made or gone */
} g_guest_pools = {.lock = PMUTEX_INIT};
static _Atomic u32 g_gpu_map_gen = 1;

void gpu_pool_add(u64 gva, u64 size, int virtual) {
    if (!gva || !size) return;
    pm_lock(&g_guest_pools.lock);
    if (g_guest_pools.n == g_guest_pools.cap) {
        u32 cap = g_guest_pools.cap ? g_guest_pools.cap * 2 : 256;
        GpuPool* grown = cap > g_guest_pools.cap ? realloc(g_guest_pools.v, (size_t)cap * sizeof *grown) : NULL;
        if (!grown) fatal("Out of memory for the list of %u memory pools", cap);
        g_guest_pools.v = grown;
        g_guest_pools.cap = cap;
    }
    g_guest_pools.v[g_guest_pools.n++] = (GpuPool){gva, size, virtual};
    atomic_fetch_add_explicit(&g_guest_pools.changes, 1, memory_order_release);
    pm_unlock(&g_guest_pools.lock);
}

void gpu_pool_remove(u64 gva) {
    pm_lock(&g_guest_pools.lock);
    for (u32 i = 0; i < g_guest_pools.n; i++)
        if (g_guest_pools.v[i].gva == gva) {
            g_guest_pools.v[i] = g_guest_pools.v[--g_guest_pools.n];
            atomic_fetch_add_explicit(&g_guest_pools.changes, 1, memory_order_release);
            break;
        }
    pm_unlock(&g_guest_pools.lock);
}

u32 gpu_pools(GpuPool* out, u32 cap) {
    pm_lock(&g_guest_pools.lock);
    u32 n = g_guest_pools.n;
    for (u32 i = 0; i < n && i < cap; i++) out[i] = g_guest_pools.v[i];
    pm_unlock(&g_guest_pools.lock);
    return n;
}

u32 gpu_map_gen(void) { return atomic_load_explicit(&g_gpu_map_gen, memory_order_acquire); }
void gpu_map_changed(void) {
    u32 g = atomic_load_explicit(&g_gpu_map_gen, memory_order_relaxed) + 1;
    atomic_store_explicit(&g_gpu_map_gen, g ? g : 1, memory_order_release);
}

/* a pool of the index: its GPU range, and the guest address its range maps to as one run (0: not one run) */
typedef struct {
    u64 gva, size, cpu;
} PoolRun;
static _Thread_local struct {
    PoolRun* v;
    u32 n, cap, last;   /* last: the entry the last lookup found */
    u32 changes, gen;   /* g_guest_pools.changes and gpu_map_gen() when it was made */
} t_pool_index;
static int pool_run_cmp(const void* a, const void* b) {
    const PoolRun *x = a, *y = b;
    return x->gva < y->gva ? -1 : x->gva > y->gva;
}
/* the index made again: the generation first, so that a change during the walk makes it again at the next lookup */
static void pool_index_make(u32 changes, u32 gen) {
    __typeof__(t_pool_index)* x = &t_pool_index;
    pm_lock(&g_guest_pools.lock);
    if (g_guest_pools.n > x->cap) {
        PoolRun* grown = realloc(x->v, (size_t)g_guest_pools.n * sizeof *grown);
        if (!grown) fatal("Out of memory for the index of %u memory pools", g_guest_pools.n);
        x->v = grown;
        x->cap = g_guest_pools.n;
    }
    x->n = 0;
    for (u32 i = 0; i < g_guest_pools.n; i++)
        if (!g_guest_pools.v[i].virtual) x->v[x->n++] = (PoolRun){g_guest_pools.v[i].gva, g_guest_pools.v[i].size, 0};
    pm_unlock(&g_guest_pools.lock);
    for (u32 i = 0; i < x->n; i++) {
        u64 cpu = 0;
        if (gmmu_run(x->v[i].gva, x->v[i].size, &cpu) == x->v[i].size) x->v[i].cpu = cpu;
    }
    qsort(x->v, x->n, sizeof *x->v, pool_run_cmp);
    x->last = 0;
    x->changes = changes;
    x->gen = gen;
}
u64 gpu_pool_cpu(u64 gva, u64 len, u32* gen, int* how) {
    __typeof__(t_pool_index)* x = &t_pool_index;
    /* the generation before the walk: a change after it moves it, and the translation is made again */
    const u32 g = gpu_map_gen(), changes = atomic_load_explicit(&g_guest_pools.changes, memory_order_acquire);
    *gen = g;
    *how = 0;
    if (!len) return 0;
    if (x->changes != changes || x->gen != g) pool_index_make(changes, g);
    const PoolRun* p = x->last < x->n ? &x->v[x->last] : NULL;
    if (!p || gva < p->gva || gva - p->gva >= p->size) {
        p = NULL;
        u32 lo = 0, hi = x->n; /* the last pool that starts at or below gva */
        while (lo < hi) {
            u32 mid = lo + (hi - lo) / 2;
            if (x->v[mid].gva <= gva)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo && gva - x->v[lo - 1].gva < x->v[lo - 1].size) {
            x->last = lo - 1;
            p = &x->v[lo - 1];
        }
    }
    /* a range inside a pool that is one run: no walk */
    if (p && p->cpu && len <= p->size - (gva - p->gva)) {
        *how = 1;
        return p->cpu + (gva - p->gva);
    }
    u64 cpu = 0;
    if (gmmu_run(gva, len, &cpu) < len) return 0;
    *how = 2;
    return cpu;
}

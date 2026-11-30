/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Generations by address (addr_gens.h). A bump is a release and a read an acquire: a reader that sees a bump sees
   what the writer did before it (a result counted, a page stamped) */
#include <stdatomic.h>
#include "nx/gpu/vk/addr_gens.h"
#include "nx/runtime/platform/log.h"

static struct {
    _Atomic u32 slot[ADDR_GENS_SLOTS];
    _Atomic u32 all;
    _Atomic u32 reads; /* addr_gens_reads */
    _Atomic u32 mark[ADDR_GENS_REGIONS]; /* the count of the last read over each region (addr_gens_read_since) */
} g_addr_gens[ADDR_GENS_SPACES];

/* a granule's slot, by the bits of its address that the GMMU translates (ADDR_GENS_BITS) */
static u32 slot_of(u64 granule) {
    granule &= (1ull << (ADDR_GENS_BITS - ADDR_GENS_SHIFT)) - 1;
    return (u32)((granule * 0x9E3779B97F4A7C15ull) >> 51) & (ADDR_GENS_SLOTS - 1);
}
/* the granules of [a, a + size), first and last, up to the top of the address space: 0 for none */
static u64 granules(u64 a, u64 size, u64* first) {
    if (!size) return 0;
    const u64 end = a + size - 1 < a ? ~0ull : a + size - 1;
    *first = a >> ADDR_GENS_SHIFT;
    return (end >> ADDR_GENS_SHIFT) - *first + 1;
}
u32 addr_gens_reads(int space) { return atomic_load_explicit(&g_addr_gens[space].reads, memory_order_acquire); }
/* the spaces that ADDR_GENS_TEX sums */
static int tex_sums(int space) { return space == ADDR_GENS_GPU || space == ADDR_GENS_WRITE || space == ADDR_GENS_TAKE; }
int addr_gens_read_since(int space, u64 a, u64 size, u32 since) {
    if (!size) return 0;
    const u64 r0 = a >> ADDR_GENS_REGION_SHIFT, e = (a + size - 1) >> ADDR_GENS_REGION_SHIFT;
    if (e < r0 || e - r0 >= ADDR_GENS_REGION_MAX) return 1;
    for (u64 r = r0; r <= e; r++)
        if ((i32)(atomic_load_explicit(&g_addr_gens[space].mark[r & (ADDR_GENS_REGIONS - 1)], memory_order_acquire) -
                  since) > 0)
            return 1;
    return 0;
}
void addr_gens_bump_all(int space) {
    atomic_fetch_add_explicit(&g_addr_gens[space].all, 1, memory_order_release);
    if (tex_sums(space)) atomic_fetch_add_explicit(&g_addr_gens[ADDR_GENS_TEX].all, 1, memory_order_release);
}
void addr_gens_bump(int space, u64 a, u64 size) {
    u64 first, n = granules(a, size, &first);
    if (n > ADDR_GENS_SLOTS) {
        addr_gens_bump_all(space);
        return;
    }
    if (tex_sums(space)) /* after the change it stands for, as the space's own bump */
        for (u64 g = first, k = n; k--; g++)
            atomic_fetch_add_explicit(&g_addr_gens[ADDR_GENS_TEX].slot[slot_of(g)], 1, memory_order_release);
    _Atomic u32* slot = g_addr_gens[space].slot;
    if (space == ADDR_GENS_GPU) /* its writers hold pend_lock: a load and a store, with no locked add */
        for (u64 g = first; n--; g++) {
            _Atomic u32* s = &slot[slot_of(g)];
            atomic_store_explicit(s, atomic_load_explicit(s, memory_order_relaxed) + 1, memory_order_release);
        }
    else
        for (u64 g = first; n--; g++) atomic_fetch_add_explicit(&slot[slot_of(g)], 1, memory_order_release);
}
int addr_gens_tex_events(void) {
    return g_settings.texture_events || g_settings.texture_events_shadow || g_settings.tic_state;
}
/* a read of space over [a, a + size): its count, and the count on each region it touches (addr_gens_read_since) */
static void read_note(int space, u64 a, u64 size) {
    const u32 read = atomic_fetch_add_explicit(&g_addr_gens[space].reads, 1, memory_order_acq_rel) + 1;
    for (u64 r = a >> ADDR_GENS_REGION_SHIFT, e = (a + size - 1) >> ADDR_GENS_REGION_SHIFT; r <= e; r++)
        atomic_store_explicit(&g_addr_gens[space].mark[r & (ADDR_GENS_REGIONS - 1)], read, memory_order_release);
}
int addr_gens_read(int space, u64 a, u64 size, u32* gen) {
    u64 first, n = granules(a, size, &first);
    if (!n || n > ADDR_GENS_READ_MAX) return 0;
    /* before the sum: a writer that sees the count moved bumps again, and a bump that the sum misses moves the next.
       A read of ADDR_GENS_TEX reads the spaces it sums too, whose writers ask their own counts */
    read_note(space, a, size);
    if (space == ADDR_GENS_TEX)
        for (int k = 0; k < ADDR_GENS_SPACES; k++)
            if (tex_sums(k)) read_note(k, a, size);
    u32 sum = atomic_load_explicit(&g_addr_gens[space].all, memory_order_acquire);
    for (u64 g = first; n--; g++) sum += atomic_load_explicit(&g_addr_gens[space].slot[slot_of(g)], memory_order_acquire);
    *gen = sum;
    return 1;
}

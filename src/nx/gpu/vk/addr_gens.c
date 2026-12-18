/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Generations by address (addr_gens.h). A bump is a release and a read an acquire: a reader that sees a bump sees
   what the writer did before it (a result counted, a page stamped) */
#include <stdatomic.h>
#include "nx/gpu/vk/addr_gens.h"
#include "nx/runtime/platform/log.h"

_Atomic u32 g_addr_gens_reads[ADDR_GENS_SPACES];
_Atomic u64 g_addr_gens_log_head;
static struct {
    _Atomic u32 slot[ADDR_GENS_SLOTS];
    _Atomic u32 all;
    _Atomic u32 mark[ADDR_GENS_REGIONS]; /* the count of the last read over each region (addr_gens_read_since) */
} g_addr_gens[ADDR_GENS_SPACES];

/* The log of ADDR_GENS_TEX's bumps by slot (addr_gens_log_drain), on once a reader asks for it: each entry is the
   slot, the kind of the bump (ADDR_GENS_LOG_GPU for ADDR_GENS_GPU's, ADDR_GENS_LOG_OTHER for the others,
   ADDR_GENS_LOG_ALL for every range) and its number in the log plus one, so that a reader tells an entry written from
   one not written yet or written over */
#define LOG_BITS     14
#define LOG_SEQ      20 /* the entry's number from this bit up */
#define LOG_SPAN_MAX 64 /* granules a bump logs one by one at most: past them, every range */
static struct {
    _Atomic int on;
    _Atomic u64 e[1u << LOG_BITS];
} g_log;
static void log_put(u32 slot, u32 kind) {
    const u64 n = atomic_fetch_add_explicit(&g_addr_gens_log_head, 1, memory_order_acq_rel);
    atomic_store_explicit(&g_log.e[n & ((1u << LOG_BITS) - 1)], (n + 1) << LOG_SEQ | (u64)kind << 13 | slot,
                          memory_order_release);
}
void addr_gens_log_start(void) { atomic_store_explicit(&g_log.on, 1, memory_order_release); }
u64 addr_gens_log_head(void) { return atomic_load_explicit(&g_addr_gens_log_head, memory_order_acquire); }
u64 addr_gens_log_drain(u64 tail, void (*fn)(u32 slot, u32 kind, void* ctx), void* ctx) {
    const u64 head = atomic_load_explicit(&g_addr_gens_log_head, memory_order_acquire);
    if (head - tail > (1u << LOG_BITS)) { /* written over: every range */
        fn(0, ADDR_GENS_LOG_ALL, ctx);
        return head;
    }
    for (; tail != head; tail++) {
        const u64 v = atomic_load_explicit(&g_log.e[tail & ((1u << LOG_BITS) - 1)], memory_order_acquire);
        if (v >> LOG_SEQ != tail + 1) { /* not written yet, or written over: every range */
            fn(0, ADDR_GENS_LOG_ALL, ctx);
            continue;
        }
        fn((u32)v & (ADDR_GENS_SLOTS - 1), (u32)(v >> 13) & 3, ctx);
    }
    return head;
}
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
u32 addr_gens_slots(u64 a, u64 size, u32* out, u32 cap) {
    u64 first, n = granules(a, size, &first);
    if (!n || n > cap) return 0;
    for (u64 k = 0; k < n; k++) out[k] = slot_of(first + k);
    return (u32)n;
}
u32 addr_gens_reads(int space) { return atomic_load_explicit(&g_addr_gens_reads[space], memory_order_acquire); }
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
    if (tex_sums(space) && atomic_load_explicit(&g_log.on, memory_order_acquire)) log_put(0, ADDR_GENS_LOG_ALL);
}
void addr_gens_bump(int space, u64 a, u64 size) {
    u64 first, n = granules(a, size, &first);
    if (n > ADDR_GENS_SLOTS) {
        addr_gens_bump_all(space);
        return;
    }
    if (tex_sums(space)) { /* after the change it stands for, as the space's own bump */
        for (u64 g = first, k = n; k--; g++)
            atomic_fetch_add_explicit(&g_addr_gens[ADDR_GENS_TEX].slot[slot_of(g)], 1, memory_order_release);
        if (atomic_load_explicit(&g_log.on, memory_order_acquire)) { /* after the bumps, which a reader then sees */
            const u32 kind = space == ADDR_GENS_GPU ? ADDR_GENS_LOG_GPU : ADDR_GENS_LOG_OTHER;
            if (n > LOG_SPAN_MAX)
                log_put(0, ADDR_GENS_LOG_ALL);
            else
                for (u64 g = first, k = n; k--; g++) log_put(slot_of(g), kind);
        }
    }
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
    return 1; /* the TIC states read the texture events */
}
/* a read of space over [a, a + size): its count, and the count on each region it touches (addr_gens_read_since) */
static inline void mark_regions(int space, u64 a, u64 size, u32 read) {
    for (u64 r = a >> ADDR_GENS_REGION_SHIFT, e = (a + size - 1) >> ADDR_GENS_REGION_SHIFT; r <= e; r++)
        atomic_store_explicit(&g_addr_gens[space].mark[r & (ADDR_GENS_REGIONS - 1)], read, memory_order_release);
}
static void read_note(int space, u64 a, u64 size) {
    const u32 read = atomic_fetch_add_explicit(&g_addr_gens_reads[space], 1, memory_order_acq_rel) + 1;
    mark_regions(space, a, size, read);
}
int addr_gens_read(int space, u64 a, u64 size, u32* gen) {
    u64 first, n = granules(a, size, &first);
    if (!n || n > ADDR_GENS_READ_MAX) return 0;
    /* before the sum: a writer that sees the count moved bumps again, and a bump that the sum misses moves the next.
       A read of ADDR_GENS_TEX reads the spaces it sums too, whose writers ask their own counts; only ADDR_GENS_WRITE
       tracks readers via addr_gens_reads / addr_gens_read_since */
    if (space == ADDR_GENS_WRITE || space == ADDR_GENS_TEX) read_note(ADDR_GENS_WRITE, a, size);
    u32 sum = atomic_load_explicit(&g_addr_gens[space].all, memory_order_acquire);
    for (u64 g = first; n--; g++) sum += atomic_load_explicit(&g_addr_gens[space].slot[slot_of(g)], memory_order_acquire);
    *gen = sum;
    return 1;
}
int addr_gens_read_tex_ix_at(u64 tic_at, u64 tsc_at, int tex_space, u64 gva, u64 size, u32* read_mark, u32* hgen,
                             u32* tgen) {
    u64 f0, f1, f2;
    const u64 n0 = granules(tic_at, 32, &f0);
    const u64 n1 = granules(tsc_at, 32, &f1);
    const u64 n2 = granules(gva, size, &f2);
    if (!n0 || n0 > ADDR_GENS_READ_MAX || !n1 || n1 > ADDR_GENS_READ_MAX || !n2 || n2 > ADDR_GENS_READ_MAX) return 0;
    u32 read = read_mark ? *read_mark : 0;
    if (!read) {
        read = atomic_fetch_add_explicit(&g_addr_gens_reads[ADDR_GENS_WRITE], 1, memory_order_acq_rel) + 1;
        if (read_mark) *read_mark = read;
    }
    mark_regions(ADDR_GENS_WRITE, tic_at, 32, read);
    mark_regions(ADDR_GENS_WRITE, tsc_at, 32, read);
    if (tex_space == ADDR_GENS_WRITE || tex_space == ADDR_GENS_TEX) mark_regions(ADDR_GENS_WRITE, gva, size, read);
    const u32 all_tex = atomic_load_explicit(&g_addr_gens[ADDR_GENS_TEX].all, memory_order_acquire);
    const _Atomic u32* const tex_slots = g_addr_gens[ADDR_GENS_TEX].slot;
    u32 hsum = all_tex + all_tex;
    for (u64 g = f0, k = n0; k--; g++) hsum += atomic_load_explicit(&tex_slots[slot_of(g)], memory_order_acquire);
    for (u64 g = f1, k = n1; k--; g++) hsum += atomic_load_explicit(&tex_slots[slot_of(g)], memory_order_acquire);
    *hgen = hsum;
    const u32 all_sp = tex_space == ADDR_GENS_TEX
                           ? all_tex
                           : atomic_load_explicit(&g_addr_gens[tex_space].all, memory_order_acquire);
    const _Atomic u32* const sp_slots = g_addr_gens[tex_space].slot;
    u32 tsum = all_sp;
    for (u64 g = f2, k = n2; k--; g++) tsum += atomic_load_explicit(&sp_slots[slot_of(g)], memory_order_acquire);
    *tgen = tsum;
    return 1;
}
int addr_gens_read_gpu3(u64 tic_at, u64 tsc_at, u64 gva, u64 size, u32* gen) {
    u64 f0, f1, f2;
    const u64 n0 = granules(tic_at, 32, &f0);
    const u64 n1 = granules(tsc_at, 32, &f1);
    const u64 n2 = granules(gva, size, &f2);
    if (!n0 || n0 > ADDR_GENS_READ_MAX || !n1 || n1 > ADDR_GENS_READ_MAX || !n2 || n2 > ADDR_GENS_READ_MAX) return 0;
    const u32 all_g = atomic_load_explicit(&g_addr_gens[ADDR_GENS_GPU].all, memory_order_acquire);
    const _Atomic u32* const slots = g_addr_gens[ADDR_GENS_GPU].slot;
    u32 sum = all_g * 3u;
    for (u64 g = f0, k = n0; k--; g++) sum += atomic_load_explicit(&slots[slot_of(g)], memory_order_acquire);
    for (u64 g = f1, k = n1; k--; g++) sum += atomic_load_explicit(&slots[slot_of(g)], memory_order_acquire);
    for (u64 g = f2, k = n2; k--; g++) sum += atomic_load_explicit(&slots[slot_of(g)], memory_order_acquire);
    *gen = sum;
    return 1;
}

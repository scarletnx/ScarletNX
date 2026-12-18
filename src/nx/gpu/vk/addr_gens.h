/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Generations by address (docs/dev/draw-cost.md, item 3): a small hashed table of counts for each kind of address,
   one count for each slot. A write to a range adds one to the slot of each granule of ADDR_GENS_SHIFT bytes that the
   range touches. A reader adds up the slots of the granules of what it read: the sum moves after any write to them,
   and also after a write to a granule whose slot is the same (a collision, which only costs a check). A range wider
   than the table moves the count of every range (all). Counts only grow, so a sum that stays the same tells that no
   write came to the granules since the sum was read, as long as each write bumps after it is visible where the reader
   looks (pending_pages.c bumps after it counts a result, buffer.c after it stamps a page written).

   ADDR_GENS_GPU: by GPU address. pending_pages.c bumps it for the GPU pages that gain or lose a result of g_pend_any
   (and its tables), and for the pages whose mapping changes. Its writers hold vk_lock and pend_lock, so a bump there
   is a load and a store.
   ADDR_GENS_CPU: by guest address (the offset of a host pointer into guest memory). The write tracking (buffer.c)
   bumps it when it stamps pages written, on the scanner thread or on a check's thread.
   ADDR_GENS_WRITE: by GPU address, always, for the TIC states (render.c vk_tex_events_on): each GPU-side write once the
   write record has published it (maxwell3d.c's write watch by GPU address), each draw to a render target, and each
   surface made or freed in the surface table, over their ranges.
   ADDR_GENS_TAKE: by GPU address. surface.c bumps it over a render target's range each time it moves the take count
   (vk_rt_take_gen): the target enters or leaves the list of drawn targets, is parked or taken out of parking, or is
   written again after a search returned it. A texture's search for drawn targets over it (texture.c tex_take_drawn)
   then runs again only when a target over its own range changed.
   ADDR_GENS_TEX: by GPU address, each bump of ADDR_GENS_GPU, ADDR_GENS_WRITE and ADDR_GENS_TAKE together, so that one
   read tells whether any of them moved over a range (render.c tex_events_kept: a kept texture's answer depends on
   them all). */
#ifndef SNX_VK_ADDR_GENS_H
#define SNX_VK_ADDR_GENS_H
#include <stdatomic.h>
#include "common/cpu/aarch64/cpu.h"

enum { ADDR_GENS_GPU, ADDR_GENS_CPU, ADDR_GENS_WRITE, ADDR_GENS_TAKE, ADDR_GENS_TEX, ADDR_GENS_SPACES };
#define ADDR_GENS_BITS     40   /* the GMMU drops a GPU address's bits past these (nvdrv.c): so do the generations */
#define ADDR_GENS_SHIFT    18   /* 256 KiB granules */
#define ADDR_GENS_SLOTS    8192 /* a power of two */
#define ADDR_GENS_READ_MAX 512  /* granules a read adds up at most (128 MiB): past them it tells nothing */

/* [a, a + size) of the space written: one more in the slot of each of its granules, or in all where the range has more
   granules than the table has slots */
void addr_gens_bump(int space, u64 a, u64 size);
/* every range of the space written (a change that no range describes) */
void addr_gens_bump_all(int space);
/* the sum of the slots of the granules of [a, a + size) and of all into *gen: 1, or 0 where the range has more than
   ADDR_GENS_READ_MAX granules (or none): then the sum tells nothing */
int addr_gens_read(int space, u64 a, u64 size, u32* gen);
/* combined read for tex_ix_gen: ADDR_GENS_TEX over tic_at(32) + tsc_at(32) into *hgen, and tex_space over [gva, gva +
   size) into *tgen, sharing one read count (*read_mark, lazily allocated when 0) across all ranges and slots */
int addr_gens_read_tex_ix_at(u64 tic_at, u64 tsc_at, int tex_space, u64 gva, u64 size, u32* read_mark, u32* hgen,
                             u32* tgen);
/* combined ADDR_GENS_GPU read over tic_at(32), tsc_at(32) and [gva, gva + size) into *gen */
int addr_gens_read_gpu3(u64 tic_at, u64 tsc_at, u64 gva, u64 size, u32* gen);
/* The log of ADDR_GENS_TEX's bumps, for a reader that keeps entries by address and lets the events clear them (render.c
   tex_ix, option B of docs/dev/draw-path-rewrite.md). addr_gens_log_start turns it on. addr_gens_log_drain gives fn each
   bump logged since tail, by slot and kind, and returns the new tail (start from addr_gens_log_head). Where the log
   cannot tell (written over, or an entry not written yet), fn gets ADDR_GENS_LOG_ALL. From any thread */
enum { ADDR_GENS_LOG_GPU, ADDR_GENS_LOG_OTHER, ADDR_GENS_LOG_ALL };
void addr_gens_log_start(void);
u64 addr_gens_log_head(void);
u64 addr_gens_log_drain(u64 tail, void (*fn)(u32 slot, u32 kind, void* ctx), void* ctx);
/* the slots of the granules of [a, a + size) into out: how many, 0 where there are more than cap (or none) */
u32 addr_gens_slots(u64 a, u64 size, u32* out, u32 cap);
/* item 7b's events are counted in ADDR_GENS_WRITE, which the TIC states always read */
int addr_gens_tex_events(void);
/* the count of the space's reads (addr_gens_read): a writer whose last bump came after the last read can leave out
   the next bump of the same range, as no reader took a sum between them */
extern _Atomic u32 g_addr_gens_reads[ADDR_GENS_SPACES];
extern _Atomic u64 g_addr_gens_log_head;
static inline u32 addr_gens_reads_fast(int space) {
    return atomic_load_explicit(&g_addr_gens_reads[space], memory_order_acquire);
}
static inline u64 addr_gens_log_head_fast(void) {
    return atomic_load_explicit(&g_addr_gens_log_head, memory_order_acquire);
}
u32 addr_gens_reads(int space);
/* whether a read of the space took a sum over [a, a + size) after the read that addr_gens_reads counted as since,
   by regions of ADDR_GENS_REGION_SHIFT bytes (a region whose slot another shares, or a range of more than
   ADDR_GENS_REGION_MAX regions, says yes). A writer that no read met since its last bump leaves out the next */
int addr_gens_read_since(int space, u64 a, u64 size, u32 since);
#define ADDR_GENS_REGION_SHIFT 21   /* 2 MiB */
#define ADDR_GENS_REGIONS      4096 /* a power of two */
#define ADDR_GENS_REGION_MAX   64
#endif

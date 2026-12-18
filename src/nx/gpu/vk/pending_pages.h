/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The guest pages pending GPU results cover, counted per page, so a read or write of guest memory finds out with one
   pass over its pages whether any result is pending there, instead of checking every result. Both Eden (MemoryTracker,
   one bit per page, de7e6e01) and Ryujinx (region tracking, a2c00350) key what the GPU wrote by guest address and
   translate a GPU range once, when it is made: GPU addresses that alias the same guest pages meet without more work */
#ifndef SNX_VK_PENDING_PAGES_H
#define SNX_VK_PENDING_PAGES_H
#include "common/cpu/aarch64/cpu.h"

/* Every guest page under 2^40 in a two-level table: leaves of 4096 pages made when a result first covers one, each
   with a count per page, a count for each group of 64 pages a result covers whole, a bitmap of each group's pages that
   have one, and its pages in all, so a lookup skips what no result covers and a wide range changes one count a group.
   Zeroed is empty. A change is made with vk_lock held, and takes pend_lock too; a lookup holds either one (the
   renderer's threads vk_lock, a thread that must not wait for the renderer pend_lock), or none: render.c's texture
   memo reads with atomic loads (pending_pages.c's PEND_LOAD), and adds after the counts tells it when to look again.
   The same counts are kept again by GPU page, at every GPU page that shows a counted guest page: a page gains them when
   they are added, through the GMMU's index of mappings by guest address (gmmu_aliases), and when a mapping change
   points it at a counted guest page (pend_remap). Asking about a GPU range, hundreds of thousands of times a frame,
   then needs no translation of it */
typedef struct PendLeaf PendLeaf;
typedef struct PendPages PendPages;
struct PendPages {
    /* atomic: a lookup with no lock reads them (pending_pages.c's PEND_LOAD and PEND_LEAF) */
    _Atomic(PendLeaf*) leaf[1u << 16];
    _Atomic(PendLeaf*) gpu[1u << 16]; /* by GPU page: each one's count is that of the guest page the GMMU maps it to */
    _Atomic u64 total; /* every page's count added up */
    _Atomic u64 adds; /* results added so far: unchanged, no result covers what was checked without a hit since */
    /* pages past 2^40 results cover, read as covering every page. Written under pend_lock. Atomic: the texture memo
       of draws reads it with no lock, and each change also bumps all of ADDR_GENS_GPU after it */
    _Atomic u64 overflow;
    /* a table every page this one gains or loses is counted in as well, NULL for none: one table then answers whether
       anything at all is pending on a page (g_pend_any) */
    PendPages* also;
    int listed;     /* in pend_remap's tables: it has counted a guest page */
    int adds_alone; /* a result added counts in this table's adds only, not in those of the tables after it */
};
/* the lock of every table's changes (above): reentrant, taken after vk_lock and before mem.c's lock and the GMMU's.
   A mapping change holds it while it changes memory (gpu/vk/renderer.c), so nothing the renderer holds over guest
   memory is added meanwhile (own_begin's caller takes it too) */
void pend_lock(void);
void pend_unlock(void);
/* the guest pages pending compute results, graphics results and queued releases cover, all together: a read that meets
   none of them needs none of their checks (vk_mem_pending) */
extern PendPages g_pend_any;
extern PendPages g_vk_out_pages, g_vk_cs_pages, g_vk_img_pages, g_vk_cbv_pend;
/* the same but for writes in place (uma.c's out_pages): the producers count in it, and it in g_pend_any. Where newer
   bytes of a page are elsewhere, which a read in place must not take (pend_set_any_watch) */
extern PendPages g_pend_blk;
/* the guest pages behind [gva, gva + size) (a GPU range, translated through the GMMU now) gain a result (delta 1) or
   lose one (-1). A result loses its pages with the mappings it gained them with: a mapping change lands every result
   over it first */
void pend_add(PendPages* t, u64 gva, u64 size, int delta);
/* nonzero when a result covers a guest page behind [gva, gva + size), read from the GPU pages. It may also answer yes
   for guest memory freed under the mapping, which the GMMU reads as unmapped and the index doesn't */
int pend_hit(const PendPages* t, u64 gva, u64 size);
/* nonzero when a result covers a guest page of guest memory [a, a + size), read from the guest pages (size ~0: any) */
int pend_hit_guest(const PendPages* t, u64 a, u64 size);
/* the GMMU changed the pages of [gva, gva + size): their counts become those of the guest pages they show now, in every
   table that counts guest pages. In the renderer's mapping bracket, after the change. A result added before only gained
   the GPU pages that showed its guest pages then, and a new mapping of them must count it too: the change lands only
   the results over the pages it changes (vk_buf_mem_need_map and the like), not those over the guest pages it maps */
void pend_remap(u64 gva, u64 size);
/* the guest pages first to last (addresses >> 12) gain or lose a result: for results that keep their own translated
   pages */
void pend_add_pages(PendPages* t, u64 first, u64 last, int delta);
/* the same for pages counted by their GPU address, with no translation: for what is compared by GPU address */
void pend_add_va(PendPages* t, u64 gva, u64 size, int delta);
int pend_hit_va(const PendPages* t, u64 gva, u64 size);
/* nonzero when no result covers any page: once every result is removed, each with the mappings it was added with */
int pend_empty(const PendPages* t);
/* nonzero when a result covers a guest page first to last (guest addresses >> 12), as pend_add_pages counts them */
int pend_hit_pages(const PendPages* t, u64 first, u64 last);
/* the guest pages 64 * g to 64 * g + 63 that a result covers, a bit each (bit 0 the first page) */
u64 pend_guest_group(const PendPages* t, u64 g);
/* fn(first, last) after the guest pages first to last (addresses >> 12) gained or lost a result in g_pend_blk, with
   vk_lock and pend_lock held: uma.c's page tables keep which pages of a region some other place holds newer bytes of,
   and the mirror's sync which pages it must not serve (mirror.c). Two watches at most */
void pend_set_any_watch(void (*fn)(u64 first, u64 last));
/* gain(first, last) before another table than own gains the guest pages first to last (addresses >> 12), and
   gain_va(gva, size) before it gains GPU range [gva, gva + size) by address (pend_add_va), while own counts a page.
   With vk_lock and pend_lock held, before the counts change: cbver.c lands its pages there first. One watch */
void pend_set_gain_watch(PendPages* own, void (*gain)(u64 first, u64 last), void (*gain_va)(u64 gva, u64 size));
/* nonzero when t counts more than than on a guest page first to last: a result that than does not count is there.
   With vk_lock or pend_lock held */
int pend_hit_beyond(const PendPages* t, const PendPages* than, u64 first, u64 last);
/* how deep this thread holds pend_lock: 0 when it does not */
int pend_lock_depth(void);
/* pend_guest_group's bits of t less the pages where than counts as much as t: a result that than does not count is
   there. With vk_lock or pend_lock held */
u64 pend_guest_group_beyond(const PendPages* t, const PendPages* than, u64 g);
/* in a watch of pend_set_any_watch: the table whose pages changed (the one given to the add), else NULL */
const PendPages* pend_watch_table(void);

#endif
